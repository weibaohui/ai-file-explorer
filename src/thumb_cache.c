/*
 * thumb_cache.c —— 缩略图的磁盘缓存
 *
 * 缓存放在应用缓存目录（macOS 上是 ~/Library/Caches/com.weibaohui.FileExplorer/thumbnails/），
 * 和用户数据分开，删掉也不会丢设置。文件名是键的 128 位哈希，文件头里再存一份键里的
 * 路径哈希、修改时间、大小、种类、目标尺寸、格式、宽高和像素校验和：读的时候对不上、
 * 截断或者像素被改过，都当成损坏，删掉后回退成重新解码。
 *
 * 每项存的是不预乘 RGBA，大小有上限（缩略图最长边 512 时最多 1 MiB）。容量默认 256 MiB、
 * 最多 10000 项、30 天没用过期；第一次使用时扫一遍目录并按修改时间清理，写超限时也清理。
 * 打不开缓存目录（权限、只读卷、路径被占）只把磁盘缓存停掉，不影响内存缓存和缩略图显示。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "thumb_cache.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TC_MAGIC          "AFETHMB1"
#define TC_VERSION        1u
#define TC_HEADER_SIZE    80
#define TC_NAME_LEN       36          /* 32 位十六进制哈希 + ".tmb" */
#define TC_TMP_PREFIX     ".tmp-"
#define TC_TMP_STALE_SEC  (24 * 3600)
#define TC_MAX_FILE_BYTES ((uint64_t)AFE_THUMB_CACHE_MAX_DIM * AFE_THUMB_CACHE_MAX_DIM * 4 + TC_HEADER_SIZE)
#define TC_STATE_NAME     ".state"
#define TC_STATE_MAGIC    "AFETCST1"
#define TC_STATE_SIZE     40

bool afe_thumb_cache_dir(char *out, size_t cap) {
    if (!out || !cap) return false;
    const char *env = getenv("AFE_THUMB_CACHE_DIR");
    if (env && *env) return snprintf(out, cap, "%s", env) < (int)cap;
#if defined(__APPLE__)
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    return snprintf(out, cap, "%s/Library/Caches/com.weibaohui.FileExplorer/thumbnails", home) < (int)cap;
#else
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg)
        return snprintf(out, cap, "%s/ai-file-explorer/thumbnails", xdg) < (int)cap;
    const char *home = getenv("HOME");
    if (!home || !*home) return false;
    return snprintf(out, cap, "%s/.cache/ai-file-explorer/thumbnails", home) < (int)cap;
#endif
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put64(uint8_t *p, uint64_t v) {
    put32(p, (uint32_t)v);
    put32(p + 4, (uint32_t)(v >> 32));
}

static uint64_t get64(const uint8_t *p) {
    return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

static uint64_t fnv1a(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t hash_mix(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

static uint64_t key_hash(const afe_thumb_cache_key *key, uint64_t seed) {
    uint64_t h = seed;
    h = fnv1a(h, key->path, strlen(key->path) + 1);
    uint8_t fields[32];
    put64(fields, (uint64_t)key->mtime);
    put64(fields + 8, key->size);
    put32(fields + 16, key->kind);
    put32(fields + 20, (uint32_t)key->limit);
    put32(fields + 24, key->format);
    put32(fields + 28, key->mtime_nsec + 1u);  /* 0 留给只记录整秒的旧键。 */
    return hash_mix(fnv1a(h, fields, sizeof fields));
}

static void cache_names(const afe_thumb_cache_key *key, char *name, size_t cap,
                        uint64_t *h1, uint64_t *h2) {
    uint64_t a = key_hash(key, 1469598103934665603ull);
    uint64_t b = key_hash(key, 0x9e3779b97f4a7c15ull);
    if (h1) *h1 = a;
    if (h2) *h2 = b;
    snprintf(name, cap, "%016llx%016llx.tmb", (unsigned long long)a, (unsigned long long)b);
}

void afe_thumb_cache_make_key(afe_thumb_cache_key *key, const char *path, int64_t mtime,
                              uint32_t mtime_nsec, uint64_t size, uint8_t kind, int limit, uint32_t format) {
    if (!key) return;
    memset(key, 0, sizeof *key);
    snprintf(key->path, sizeof key->path, "%s", path ? path : "");
    key->mtime = mtime;
    key->mtime_nsec = mtime_nsec;
    key->size = size;
    key->kind = kind;
    key->limit = limit;
    key->format = format;
}

void afe_thumb_cache_init(afe_thumb_cache *cache, const char *dir, uint64_t max_bytes,
                          int max_days, int max_entries) {
    if (!cache) return;
    memset(cache, 0, sizeof *cache);
    pthread_mutex_init(&cache->mu, NULL);
    cache->lock_fd = -1;
    snprintf(cache->dir, sizeof cache->dir, "%s", dir ? dir : "");
    cache->max_bytes = max_bytes;
    cache->max_days = max_days < 0 ? 0 : max_days;
    if (cache->max_days > AFE_THUMB_CACHE_MAX_DAYS) cache->max_days = AFE_THUMB_CACHE_MAX_DAYS;
    cache->max_entries = max_entries < 0 ? 0 : max_entries;
    if (cache->max_entries > AFE_THUMB_CACHE_MAX_ENTRIES) cache->max_entries = AFE_THUMB_CACHE_MAX_ENTRIES;
    cache->format = AFE_THUMB_CACHE_FORMAT_RGBA8;
    cache->disabled = !cache->dir[0] || cache->max_bytes == 0 || cache->max_entries == 0;
    cache->stats.limit_bytes = max_bytes;
    cache->stats.max_days = cache->max_days;
    cache->stats.max_entries = cache->max_entries;
    cache->stats.disabled = cache->disabled;
}

void afe_thumb_cache_destroy(afe_thumb_cache *cache) {
    if (!cache) return;
    if (cache->lock_fd >= 0) close(cache->lock_fd);
    pthread_mutex_destroy(&cache->mu);
    memset(cache, 0, sizeof *cache);
}

static bool read_full(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    while (n) {
        ssize_t got = read(fd, p, n);
        if (got < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (got == 0) {
            errno = EIO;
            return false;
        }
        p += got;
        n -= (size_t)got;
    }
    return true;
}

static bool write_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    while (n) {
        ssize_t put = write(fd, p, n);
        if (put < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (put == 0) {
            errno = EIO;
            return false;
        }
        p += put;
        n -= (size_t)put;
    }
    return true;
}

static bool ensure_dir(const char *dir) {
    if (!dir || !*dir) return false;
    char buf[AFE_PATH_MAX];
    if (snprintf(buf, sizeof buf, "%s", dir) >= (int)sizeof buf) {
        errno = ENAMETOOLONG;
        return false;
    }
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(buf, 0700) != 0 && errno != EEXIST) return false;
        *p = '/';
    }
    if (mkdir(buf, 0700) != 0 && errno != EEXIST) return false;
    struct stat st;
    if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (errno == 0) errno = ENOTDIR;
        return false;
    }
    return true;
}

typedef struct {
    char name[TC_NAME_LEN + 1];
    int64_t mtime;
    uint64_t size;
} tc_file;

static int64_t stat_mtime_ns(const struct stat *st) {
#if defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + (int64_t)st->st_mtimespec.tv_nsec;
#elif defined(__linux__)
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + (int64_t)st->st_mtim.tv_nsec;
#else
    return (int64_t)st->st_mtime * 1000000000LL;
#endif
}

static int64_t now_realtime_ns(void) {
#if defined(CLOCK_REALTIME)
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0)
        return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
    time_t now = time(NULL);
    return now == (time_t)-1 ? 0 : (int64_t)now * 1000000000LL;
}

static void touch_now(const char *path) {
    struct timespec ts[2] = { { 0, UTIME_NOW }, { 0, UTIME_NOW } };
    (void)utimensat(AT_FDCWD, path, ts, 0);
}

static int tc_file_cmp(const void *a, const void *b) {
    const tc_file *x = a, *y = b;
    if (x->mtime != y->mtime) return x->mtime < y->mtime ? -1 : 1;
    return strcmp(x->name, y->name);
}

static bool tc_cache_name(const char *name) {
    if (strlen(name) != TC_NAME_LEN || strcmp(name + 32, ".tmb")) return false;
    for (int i = 0; i < 32; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f')))
            return false;
    return true;
}

static void cache_io_error(afe_thumb_cache *cache, int err, bool force_disable) {
    cache->stats.io_errors++;
    if (force_disable || err == EACCES || err == EPERM || err == EROFS || err == ENOTDIR) {
        cache->disabled = true;
        cache->stats.disabled = true;
    }
}

static void cache_state_path(const afe_thumb_cache *cache, char *path, size_t cap) {
    snprintf(path, cap, "%s/" TC_STATE_NAME, cache->dir);
}

/* 共享目录里的容量状态：写入/清理都在跨进程目录锁里更新，避免各进程拿自己过时的计数
 * 分别判断上限。状态只用于避免每次操作都扫目录；每个进程第一次使用仍会按当前 limits
 * 扫一遍实际目录，写入前还会先让状态失效，rename 成功后再原子发布新状态。 */
static bool cache_state_load_locked(afe_thumb_cache *cache) {
    char path[AFE_PATH_MAX];
    cache_state_path(cache, path, sizeof path);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    uint8_t buf[TC_STATE_SIZE];
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == TC_STATE_SIZE &&
              read_full(fd, buf, sizeof buf);
    close(fd);
    if (!ok || memcmp(buf, TC_STATE_MAGIC, 8) || get32(buf + 8) != 1) return false;
    uint64_t bytes = get64(buf + 16);
    uint64_t entries = get64(buf + 24);
    if (entries > AFE_THUMB_CACHE_MAX_ENTRIES || bytes > (uint64_t)AFE_THUMB_CACHE_MAX_MB * 1024 * 1024 * 2)
        return false;
    cache->stats.bytes = bytes;
    cache->stats.entries = entries;
    return true;
}

static bool cache_state_over_limits(const afe_thumb_cache *cache) {
    return cache->stats.bytes > cache->max_bytes ||
           cache->stats.entries > (uint64_t)cache->max_entries;
}

static void cache_state_save_locked(afe_thumb_cache *cache) {
    char path[AFE_PATH_MAX], tmp[AFE_PATH_MAX];
    cache_state_path(cache, path, sizeof path);
    if (snprintf(tmp, sizeof tmp, "%s/" TC_TMP_PREFIX "state-XXXXXX", cache->dir) >= (int)sizeof tmp) return;
    int fd = mkstemp(tmp);
    if (fd < 0) {
        cache->stats.io_errors++;
        return;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    uint8_t buf[TC_STATE_SIZE];
    memset(buf, 0, sizeof buf);
    memcpy(buf, TC_STATE_MAGIC, 8);
    put32(buf + 8, 1);
    put64(buf + 16, cache->stats.bytes);
    put64(buf + 24, cache->stats.entries);
    bool ok = write_full(fd, buf, sizeof buf);
    int err = ok ? 0 : (errno ? errno : EIO);
    if (close(fd) != 0 && ok) {
        err = errno ? errno : EIO;
        ok = false;
    }
    if (!ok || rename(tmp, path) != 0) {
        if (ok) err = errno;
        (void)unlink(tmp);
        cache->stats.io_errors++;
        (void)err;
    }
}

static bool cache_state_invalidate_locked(afe_thumb_cache *cache) {
    char path[AFE_PATH_MAX];
    cache_state_path(cache, path, sizeof path);
    if (unlink(path) == 0 || errno == ENOENT) return true;
    cache_io_error(cache, errno, false);
    return false;
}

/* 必须持锁调用：扫描缓存目录，清掉过期项、坏掉的大文件和超过上限的最旧项。
 * make_room 为 true 时留出一成余量，避免之后每次写入都重新扫目录。
 * protect 是刚写进去的那一项（可以为 NULL）：时间戳精度不够时也不能把它当场淘汰。 */
static void cache_prune_locked(afe_thumb_cache *cache, bool make_room, const char *protect) {
    DIR *dp = opendir(cache->dir);
    if (!dp) {
        int err = errno;
        cache_io_error(cache, err, true);
        cache->stats.bytes = 0;
        cache->stats.entries = 0;
        return;
    }
    int64_t now_ns = now_realtime_ns();
    int64_t cutoff = cache->max_days > 0 && now_ns > 0
                         ? now_ns - (int64_t)cache->max_days * 86400LL * 1000000000LL
                         : 0;
    bool changed = false;
    tc_file *files = NULL;
    size_t count = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *name = de->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        char path[AFE_PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", cache->dir, name) >= (int)sizeof path) continue;
        bool temp = !strncmp(name, TC_TMP_PREFIX, strlen(TC_TMP_PREFIX));
        if (!temp && !tc_cache_name(name)) continue;
        struct stat st;
        if (lstat(path, &st) != 0) {
            if (errno != ENOENT) cache_io_error(cache, errno, false);
            continue;
        }
        if (!S_ISREG(st.st_mode)) continue;
        int64_t file_ns = stat_mtime_ns(&st);
        if (temp) {
            if (now_ns > 0 && file_ns + (int64_t)TC_TMP_STALE_SEC * 1000000000LL < now_ns) {
                if (unlink(path) == 0) {
                    cache->stats.expired++;
                    changed = true;
                } else if (errno != ENOENT) {
                    cache_io_error(cache, errno, false);
                }
            }
            continue;
        }
        if (st.st_size < TC_HEADER_SIZE || (uint64_t)st.st_size > TC_MAX_FILE_BYTES) {
            if (unlink(path) == 0) {
                cache->stats.corrupt++;
                changed = true;
            } else if (errno != ENOENT) {
                cache_io_error(cache, errno, false);
            }
            continue;
        }
        if (cutoff && file_ns < cutoff) {
            if (unlink(path) == 0) {
                cache->stats.expired++;
                changed = true;
            } else if (errno != ENOENT) {
                cache_io_error(cache, errno, false);
            }
            continue;
        }
        if (count == cap) {
            size_t next = cap ? cap * 2 : 64;
            tc_file *grown = realloc(files, next * sizeof *grown);
            if (!grown) {
                cache->stats.io_errors++;
                break;
            }
            files = grown;
            cap = next;
        }
        tc_file *f = &files[count++];
        snprintf(f->name, sizeof f->name, "%s", name);
        f->mtime = file_ns;
        f->size = (uint64_t)st.st_size;
    }
    closedir(dp);

    if (count > 1) qsort(files, count, sizeof *files, tc_file_cmp);
    uint64_t bytes = 0;
    for (size_t i = 0; i < count; i++) bytes += files[i].size;
    size_t keep = count;
    uint64_t goal_bytes = cache->max_bytes;
    size_t goal_entries = (size_t)cache->max_entries;
    if (make_room) {
        goal_bytes = cache->max_bytes * 9 / 10;
        if (cache->max_bytes > 0 && goal_bytes == 0) goal_bytes = 1;
        goal_entries = (size_t)cache->max_entries * 9 / 10;
        if (cache->max_entries > 0 && goal_entries == 0) goal_entries = 1;
    }
    for (size_t i = 0; i < count && keep > 0; i++) {
        if (bytes <= goal_bytes && keep <= goal_entries) break;
        if (make_room && keep <= 1) break;   /* 至少留下最新写进去的那一项 */
        if (protect && !strcmp(files[i].name, protect)) continue;
        char path[AFE_PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", cache->dir, files[i].name) >= (int)sizeof path) continue;
        if (unlink(path) == 0) {
            bytes -= files[i].size;
            keep--;
            cache->stats.evictions++;
            changed = true;
        } else if (errno != ENOENT) {
            cache_io_error(cache, errno, false);
            if (cache->disabled) break;
        }
    }
    uint64_t old_bytes = cache->stats.bytes;
    uint64_t old_entries = cache->stats.entries;
    cache->stats.bytes = bytes;
    cache->stats.entries = keep;
    free(files);
    if (changed || old_bytes != bytes || old_entries != keep) cache_state_save_locked(cache);
}

static bool cache_prepare_locked(afe_thumb_cache *cache) {
    if (cache->prepared) return !cache->disabled;
    cache->prepared = true;
    if (cache->disabled) return false;
    if (!ensure_dir(cache->dir)) {
        cache_io_error(cache, errno ? errno : EIO, true);
        return false;
    }
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_DIRECTORY
    flags |= O_DIRECTORY;
#endif
    cache->lock_fd = open(cache->dir, flags);
    struct stat st;
    if (cache->lock_fd < 0 || fstat(cache->lock_fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        if (cache->lock_fd >= 0) close(cache->lock_fd);
        cache->lock_fd = -1;
        cache_io_error(cache, errno ? errno : ENOTDIR, true);
        return false;
    }
    return true;
}

/* 进程内 mutex 之外再加共享目录锁。容量状态和清理都在这把锁里读写，多个进程共用同一目录时
 * 也按目录的实际状态排队。目录锁不创建额外文件，只读缓存目录也仍可命中旧项。 */
static bool cache_fs_lock_locked(afe_thumb_cache *cache) {
    if (!cache_prepare_locked(cache)) return false;
    while (flock(cache->lock_fd, LOCK_EX) != 0) {
        if (errno == EINTR) continue;
        cache_io_error(cache, errno, true);
        return false;
    }
    if (!cache->scanned) {
        cache->scanned = true;
        (void)cache_state_load_locked(cache);
        cache_prune_locked(cache, false, NULL);
    }
    return !cache->disabled;
}

static void cache_fs_unlock_locked(afe_thumb_cache *cache) {
    if (cache->lock_fd >= 0) (void)flock(cache->lock_fd, LOCK_UN);
}

void afe_thumb_cache_prune(afe_thumb_cache *cache) {
    if (!cache) return;
    pthread_mutex_lock(&cache->mu);
    if (!cache->disabled) {
        (void)cache_fs_lock_locked(cache);
        if (!cache->disabled) cache_prune_locked(cache, false, NULL);
        cache_fs_unlock_locked(cache);
    }
    pthread_mutex_unlock(&cache->mu);
}

void afe_thumb_cache_snapshot(afe_thumb_cache *cache, afe_thumb_cache_stats *out) {
    if (!cache || !out) return;
    pthread_mutex_lock(&cache->mu);
    *out = cache->stats;
    out->disabled = cache->disabled;
    pthread_mutex_unlock(&cache->mu);
}

static void cache_remove_invalid(afe_thumb_cache *cache, const char *path, uint64_t size) {
    (void)size;
    cache->stats.corrupt++;
    if (unlink(path) == 0 || errno == ENOENT) {
        /* 文件可能被外部截断或改过大小，按当前目录重算一次条数和字节数。 */
        cache_prune_locked(cache, false, NULL);
    } else {
        cache_io_error(cache, errno, false);
    }
}

bool afe_thumb_cache_load(afe_thumb_cache *cache, const afe_thumb_cache_key *key, afe_bitmap *out) {
    if (!cache || !key || !out) return false;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&cache->mu);
    if (cache->disabled) {
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    cache->stats.lookups++;
    if (!cache_fs_lock_locked(cache) || !key->path[0] || key->limit <= 0 ||
        key->limit > AFE_THUMB_CACHE_MAX_DIM || key->format != cache->format) {
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    char name[64], path[AFE_PATH_MAX];
    uint64_t h1 = 0, h2 = 0;
    cache_names(key, name, sizeof name, &h1, &h2);
    if (snprintf(path, sizeof path, "%s/%s", cache->dir, name) >= (int)sizeof path) {
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT) cache_io_error(cache, errno, false);
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        cache_io_error(cache, err, false);
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        cache->stats.corrupt++;
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    uint8_t header[TC_HEADER_SIZE];
    if (st.st_size < TC_HEADER_SIZE || !read_full(fd, header, sizeof header)) {
        close(fd);
        cache_remove_invalid(cache, path, (uint64_t)st.st_size);
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    uint32_t w = get32(header + 24), h = get32(header + 28);
    uint64_t payload_bytes = get64(header + 64), payload_hash = get64(header + 72);
    bool valid = !memcmp(header, TC_MAGIC, 8) &&
                 get32(header + 8) == TC_VERSION &&
                 get32(header + 12) == cache->format &&
                 get32(header + 16) == key->kind &&
                 get32(header + 20) == (uint32_t)key->limit &&
                 get64(header + 32) == (uint64_t)key->mtime &&
                 get64(header + 40) == key->size &&
                 get64(header + 48) == h1 && get64(header + 56) == h2 &&
                 w > 0 && h > 0 && w <= (uint32_t)key->limit && h <= (uint32_t)key->limit &&
                 w <= AFE_THUMB_CACHE_MAX_DIM && h <= AFE_THUMB_CACHE_MAX_DIM &&
                 payload_bytes == (uint64_t)w * (uint64_t)h * 4 &&
                 (uint64_t)st.st_size == (uint64_t)TC_HEADER_SIZE + payload_bytes;
    if (!valid) {
        close(fd);
        cache_remove_invalid(cache, path, (uint64_t)st.st_size);
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    uint8_t *pixels = malloc((size_t)payload_bytes);
    if (!pixels) {
        close(fd);
        cache->stats.io_errors++;
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (!read_full(fd, pixels, (size_t)payload_bytes)) {
        free(pixels);
        close(fd);
        cache_remove_invalid(cache, path, (uint64_t)st.st_size);
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    close(fd);
    if (fnv1a(1469598103934665603ull, pixels, (size_t)payload_bytes) != payload_hash) {
        free(pixels);
        cache_remove_invalid(cache, path, (uint64_t)st.st_size);
        cache->stats.misses++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    /* 命中就刷新修改时间，清理时按最近使用保留；刷新失败不影响命中。 */
    touch_now(path);
    cache->stats.hits++;
    out->pixels = pixels;
    out->w = (int)w;
    out->h = (int)h;
    cache_fs_unlock_locked(cache);
    pthread_mutex_unlock(&cache->mu);
    return true;
}

static bool cache_cancelled(const volatile int *cancel) {
    return cancel && __atomic_load_n(cancel, __ATOMIC_ACQUIRE) != 0;
}

bool afe_thumb_cache_store(afe_thumb_cache *cache, const afe_thumb_cache_key *key,
                           int w, int h, const uint8_t *rgba) {
    return afe_thumb_cache_store_cancellable(cache, key, w, h, rgba, NULL);
}

bool afe_thumb_cache_store_cancellable(afe_thumb_cache *cache, const afe_thumb_cache_key *key,
                                       int w, int h, const uint8_t *rgba, const volatile int *cancel) {
    if (!cache || !key || !rgba || w <= 0 || h <= 0) return false;
    if (cache_cancelled(cancel)) return false;
    pthread_mutex_lock(&cache->mu);
    if (cache->disabled) {
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (!key->path[0] || key->limit <= 0 || key->limit > AFE_THUMB_CACHE_MAX_DIM ||
        key->format != cache->format ||
        w > key->limit || h > key->limit || w > AFE_THUMB_CACHE_MAX_DIM ||
        h > AFE_THUMB_CACHE_MAX_DIM || (uint64_t)w > TC_MAX_FILE_BYTES / 4 / (uint64_t)h) {
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    uint64_t payload_bytes = (uint64_t)w * (uint64_t)h * 4;
    uint64_t total_bytes = (uint64_t)TC_HEADER_SIZE + payload_bytes;
    if (payload_bytes > TC_MAX_FILE_BYTES || total_bytes > cache->max_bytes) {
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (!cache_fs_lock_locked(cache) || cache_cancelled(cancel)) {
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (!cache_state_load_locked(cache) || cache_state_over_limits(cache))
        cache_prune_locked(cache, false, NULL);
    char name[64], path[AFE_PATH_MAX], tmp[AFE_PATH_MAX];
    uint64_t h1 = 0, h2 = 0;
    cache_names(key, name, sizeof name, &h1, &h2);
    if (snprintf(path, sizeof path, "%s/%s", cache->dir, name) >= (int)sizeof path ||
        snprintf(tmp, sizeof tmp, "%s/" TC_TMP_PREFIX "XXXXXX", cache->dir) >= (int)sizeof tmp) {
        cache->stats.write_errors++;
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    uint8_t header[TC_HEADER_SIZE];
    memset(header, 0, sizeof header);
    memcpy(header, TC_MAGIC, 8);
    put32(header + 8, TC_VERSION);
    put32(header + 12, cache->format);
    put32(header + 16, key->kind);
    put32(header + 20, (uint32_t)key->limit);
    put32(header + 24, (uint32_t)w);
    put32(header + 28, (uint32_t)h);
    put64(header + 32, (uint64_t)key->mtime);
    put64(header + 40, key->size);
    put64(header + 48, h1);
    put64(header + 56, h2);
    put64(header + 64, payload_bytes);
    put64(header + 72, fnv1a(1469598103934665603ull, rgba, (size_t)payload_bytes));

    int fd = mkstemp(tmp);
    if (fd < 0) {
        int err = errno;
        cache->stats.write_errors++;
        cache_io_error(cache, err, false);
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    (void)fchmod(fd, 0600);
    bool ok = write_full(fd, header, sizeof header) && write_full(fd, rgba, (size_t)payload_bytes);
    int err = ok ? 0 : (errno ? errno : EIO);
    if (close(fd) != 0 && ok) {
        err = errno ? errno : EIO;
        ok = false;
    }
    if (!ok) {
        (void)unlink(tmp);
        cache->stats.write_errors++;
        cache_io_error(cache, err, false);
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (cache_cancelled(cancel)) {
        (void)unlink(tmp);
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (!cache_state_invalidate_locked(cache)) {
        (void)unlink(tmp);
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    struct stat old;
    bool existed = lstat(path, &old) == 0 && S_ISREG(old.st_mode);
    if (rename(tmp, path) != 0) {
        err = errno;
        (void)unlink(tmp);
        cache->stats.write_errors++;
        cache_io_error(cache, err, false);
        cache_fs_unlock_locked(cache);
        pthread_mutex_unlock(&cache->mu);
        return false;
    }
    if (existed) {
        uint64_t old_bytes = (uint64_t)old.st_size;
        cache->stats.bytes = cache->stats.bytes >= old_bytes ? cache->stats.bytes - old_bytes : 0;
    } else {
        cache->stats.entries++;
    }
    cache->stats.bytes += total_bytes;
    cache->stats.writes++;
    cache->stats.write_bytes += total_bytes;
    if (cache->stats.bytes > cache->max_bytes || cache->stats.entries > (uint64_t)cache->max_entries)
        cache_prune_locked(cache, true, name);
    if (!cache->disabled) cache_state_save_locked(cache);
    cache_fs_unlock_locked(cache);
    pthread_mutex_unlock(&cache->mu);
    return true;
}
