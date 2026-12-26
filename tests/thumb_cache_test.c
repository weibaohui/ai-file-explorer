#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/thumb_cache.h"
#include "../src/thumb_queue.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define CHECK_MSG(expr, msg) do { if (!(expr)) { fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #expr, msg); return 1; } } while (0)

static int remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path) == 0 ? 0 : -1;
    DIR *dp = opendir(path);
    if (!dp) {
        chmod(path, 0700);
        dp = opendir(path);
        if (!dp) return -1;
    }
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[AFE_PATH_MAX];
        snprintf(child, sizeof child, "%s/%s", path, de->d_name);
        struct stat cst;
        if (lstat(child, &cst) == 0 && S_ISDIR(cst.st_mode)) chmod(child, 0700);
        if (remove_tree(child) != 0) rc = -1;
    }
    closedir(dp);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

static void make_temp_root(char *root, size_t cap) {
    snprintf(root, cap, "/tmp/afe-thumb-cache-test.XXXXXX");
    if (!mkdtemp(root)) {
        fprintf(stderr, "mkdtemp failed: %s\n", strerror(errno));
        exit(2);
    }
}

static void fill_pixels(uint8_t *p, int w, int h, unsigned seed) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t *q = p + ((size_t)y * w + x) * 4;
            q[0] = (uint8_t)(x * 17 + y * 3 + seed);
            q[1] = (uint8_t)(y * 29 + seed * 7);
            q[2] = (uint8_t)((x + y) * 11 + seed * 13);
            q[3] = (uint8_t)(x == 0 && y == 0 ? 0 : 255 - (x + y) % 64);
        }
}

static void make_key(afe_thumb_cache_key *key, const char *path, int64_t mtime, uint64_t size,
                     uint8_t kind, int limit) {
    afe_thumb_cache_make_key(key, path, mtime, 0, size, kind, limit, AFE_THUMB_CACHE_FORMAT_RGBA8);
}

static bool has_tmb(const char *dir) {
    DIR *dp = opendir(dir);
    if (!dp) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(dp)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n > 4 && !strcmp(de->d_name + n - 4, ".tmb")) { found = true; break; }
    }
    closedir(dp);
    return found;
}

static int list_tmb(const char *dir, char names[][64], int max) {
    DIR *dp = opendir(dir);
    if (!dp) return 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && n < max) {
        size_t len = strlen(de->d_name);
        if (len > 4 && !strcmp(de->d_name + len - 4, ".tmb"))
            snprintf(names[n++], 64, "%s", de->d_name);
    }
    closedir(dp);
    return n;
}

static bool find_tmb(const char *dir, char *out, size_t cap) {
    char names[64][64];
    int n = list_tmb(dir, names, 64);
    if (!n) return false;
    snprintf(out, cap, "%s/%s", dir, names[0]);
    return true;
}

static bool find_new_tmb(const char *dir, const char before[][64], int before_n, char *out, size_t cap) {
    char names[64][64];
    int n = list_tmb(dir, names, 64);
    for (int i = 0; i < n; i++) {
        bool seen = false;
        for (int j = 0; j < before_n; j++)
            if (!strcmp(names[i], before[j])) { seen = true; break; }
        if (!seen) {
            snprintf(out, cap, "%s/%s", dir, names[i]);
            return true;
        }
    }
    return false;
}

static int set_mtime_ns(const char *path, int64_t ns) {
    struct timespec ts[2];
    ts[0].tv_sec = (time_t)(ns / 1000000000LL);
    ts[0].tv_nsec = (long)(ns % 1000000000LL);
    ts[1] = ts[0];
    return utimensat(AT_FDCWD, path, ts, 0);
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void put32_test(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void put64_test(uint8_t *p, uint64_t v) {
    put32_test(p, (uint32_t)v);
    put32_test(p + 4, (uint32_t)(v >> 32));
}

static int write_state_counts(const char *dir, uint64_t bytes, uint64_t entries) {
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s/.state", dir);
    uint8_t buf[40];
    memset(buf, 0, sizeof buf);
    memcpy(buf, "AFETCST1", 8);
    put32_test(buf + 8, 1);
    put64_test(buf + 16, bytes);
    put64_test(buf + 24, entries);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    bool ok = write(fd, buf, sizeof buf) == (ssize_t)sizeof buf;
    if (close(fd) != 0) ok = false;
    return ok ? 0 : -1;
}

static int write_header_field(const char *path, off_t off, const uint8_t *data, size_t n) {
    int fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    int ok = pwrite(fd, data, n, off) == (ssize_t)n ? 0 : -1;
    close(fd);
    return ok;
}

static int test_dir_override(void) {
    const char *old = getenv("AFE_THUMB_CACHE_DIR");
    char *saved = old ? strdup(old) : NULL;
    char buf[AFE_PATH_MAX];

    CHECK(setenv("AFE_THUMB_CACHE_DIR", "/tmp/afe-custom-thumbs", 1) == 0);
    CHECK(afe_thumb_cache_dir(buf, sizeof buf));
    CHECK(!strcmp(buf, "/tmp/afe-custom-thumbs"));

    CHECK(unsetenv("AFE_THUMB_CACHE_DIR") == 0);
#if defined(__APPLE__)
    CHECK(setenv("HOME", "/tmp/afe-home-test", 1) == 0);
    CHECK(afe_thumb_cache_dir(buf, sizeof buf));
    CHECK(!strcmp(buf, "/tmp/afe-home-test/Library/Caches/com.weibaohui.FileExplorer/thumbnails"));
#else
    CHECK(setenv("XDG_CACHE_HOME", "/tmp/afe-xdg-test", 1) == 0);
    CHECK(afe_thumb_cache_dir(buf, sizeof buf));
    CHECK(!strcmp(buf, "/tmp/afe-xdg-test/ai-file-explorer/thumbnails"));
#endif

    if (saved) {
        CHECK(setenv("AFE_THUMB_CACHE_DIR", saved, 1) == 0);
        free(saved);
    } else {
        CHECK(unsetenv("AFE_THUMB_CACHE_DIR") == 0);
    }
    return 0;
}

static int test_roundtrip_and_invalidation(const char *root) {
    char dir[AFE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/roundtrip", root);
    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, dir, 8u << 20, 30, 100);

    enum { W = 7, H = 5 };
    uint8_t rgba[W * H * 4];
    fill_pixels(rgba, W, H, 3);
    afe_thumb_cache_key key;
    make_key(&key, "/photos/a.png", 1700000000, 12345, 2, 512);
    CHECK(afe_thumb_cache_store(&cache, &key, W, H, rgba));

    afe_bitmap out = {0};
    CHECK(afe_thumb_cache_load(&cache, &key, &out));
    CHECK(out.w == W && out.h == H && out.pixels != NULL);
    CHECK(!memcmp(out.pixels, rgba, sizeof rgba));
    free(out.pixels);

    afe_thumb_cache_stats st;
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.lookups == 1 && st.hits == 1 && st.misses == 0);
    CHECK(st.writes == 1 && st.entries == 1);
    CHECK(st.bytes == 80u + sizeof rgba);
    CHECK(!st.disabled && st.limit_bytes == (8u << 20) && st.max_days == 30 && st.max_entries == 100);

    /* 键里的每一项变了都不能命中。 */
    afe_thumb_cache_key changed = key;
    changed.mtime += 1;
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out) && !out.pixels);
    afe_thumb_cache_make_key(&changed, key.path, key.mtime, 800000000, key.size,
                             key.kind, key.limit, key.format);
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out));
    changed = key; changed.size += 1;
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out));
    changed = key; changed.kind = AFE_KIND_PDF;
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out));
    changed = key; changed.limit = 256;
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out));
    changed = key; changed.format = 99;
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out));
    changed = key; snprintf(changed.path, sizeof changed.path, "/photos/b.png");
    CHECK(!afe_thumb_cache_load(&cache, &changed, &out));

    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.hits == 1 && st.misses == 7);

    /* 非法参数：不崩、不写。 */
    afe_thumb_cache_key bad;
    make_key(&bad, "", 1, 1, AFE_KIND_IMAGE, 512);
    CHECK(!afe_thumb_cache_store(&cache, &bad, 1, 1, rgba));
    bad = key; bad.limit = 0;
    CHECK(!afe_thumb_cache_store(&cache, &bad, 1, 1, rgba));
    bad = key; bad.limit = AFE_THUMB_CACHE_MAX_DIM + 1;
    CHECK(!afe_thumb_cache_store(&cache, &bad, 1, 1, rgba));
    bad = key; bad.format = 99;
    CHECK(!afe_thumb_cache_store(&cache, &bad, 1, 1, rgba));
    CHECK(!afe_thumb_cache_store(&cache, &key, 0, 1, rgba));
    CHECK(!afe_thumb_cache_store(&cache, &key, 513, 1, rgba));

    afe_thumb_cache_destroy(&cache);
    return 0;
}

static int test_corruption(const char *root) {
    static const char *const cases[] = {
        "payload", "truncate", "magic", "header_mtime", "header_size", "dimensions",
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
        snprintf(dir, sizeof dir, "%s/corrupt-%s", root, cases[i]);
        afe_thumb_cache cache;
        afe_thumb_cache_init(&cache, dir, 4u << 20, 30, 100);

        uint8_t rgba[4 * 4 * 4];
        fill_pixels(rgba, 4, 4, (unsigned)i);
        afe_thumb_cache_key key;
        make_key(&key, "/u/photo.jpg", 100 + (int64_t)i, 999, AFE_KIND_IMAGE, 512);
        CHECK(afe_thumb_cache_store(&cache, &key, 4, 4, rgba));
        CHECK(find_tmb(dir, file, sizeof file));

        if (!strcmp(cases[i], "payload")) {
            uint8_t byte = 0xAA;
            CHECK(write_header_field(file, 80 + 7, &byte, 1) == 0);
        } else if (!strcmp(cases[i], "truncate")) {
            CHECK(truncate(file, 17) == 0);
        } else if (!strcmp(cases[i], "magic")) {
            CHECK(write_header_field(file, 0, (const uint8_t *)"BADMAGIC", 8) == 0);
        } else if (!strcmp(cases[i], "header_mtime")) {
            uint8_t mtime[8];
            memset(mtime, 0, sizeof mtime);
            memcpy(mtime, "bad", 3); /* 只改几个字节，保证和键对不上 */
            CHECK(write_header_field(file, 32, mtime, sizeof mtime) == 0);
        } else if (!strcmp(cases[i], "header_size")) {
            uint8_t size[8] = { 9, 0, 0, 0, 0, 0, 0, 0 };
            CHECK(write_header_field(file, 64, size, sizeof size) == 0);
        } else {
            uint8_t dims[4] = { 5, 0, 0, 0 };
            CHECK(write_header_field(file, 24, dims, sizeof dims) == 0);
        }

        afe_bitmap out = {0};
        CHECK(!afe_thumb_cache_load(&cache, &key, &out));
        CHECK(!out.pixels);
        CHECK(!has_tmb(dir));
        afe_thumb_cache_stats st;
        afe_thumb_cache_snapshot(&cache, &st);
        CHECK(st.corrupt == 1 && st.misses >= 1);
        CHECK(st.entries == 0 && st.bytes == 0);
        CHECK(!st.disabled);
        afe_thumb_cache_destroy(&cache);
    }

    /* 有效键的位置被换成没有写端的 FIFO：不能卡在 open 上；旧实现会一直等写入端。 */
    char fifo_dir[AFE_PATH_MAX], fifo_file[AFE_PATH_MAX];
    snprintf(fifo_dir, sizeof fifo_dir, "%s/corrupt-fifo", root);
    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, fifo_dir, 4u << 20, 30, 100);
    uint8_t rgba[4 * 4 * 4];
    fill_pixels(rgba, 4, 4, 77);
    afe_thumb_cache_key key;
    make_key(&key, "/u/fifo.jpg", 777, 888, AFE_KIND_IMAGE, 512);
    CHECK(afe_thumb_cache_store(&cache, &key, 4, 4, rgba));
    CHECK(find_tmb(fifo_dir, fifo_file, sizeof fifo_file));
    CHECK(unlink(fifo_file) == 0);
    CHECK(mkfifo(fifo_file, 0600) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        afe_bitmap out = {0};
        bool hit = afe_thumb_cache_load(&cache, &key, &out);
        free(out.pixels);
        _exit(hit ? 2 : 0);
    }
    int status = 0;
    bool exited = false;
    for (int i = 0; i < 200; i++) {
        pid_t got = waitpid(pid, &status, WNOHANG);
        if (got == pid) { exited = true; break; }
        if (got < 0) break;
        usleep(10000);
    }
    if (!exited) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    CHECK(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(unlink(fifo_file) == 0);
    afe_thumb_cache_destroy(&cache);
    return 0;
}

static int test_cleanup_and_eviction(const char *root) {
    /* 首次使用清理过期项、残留临时文件和超大文件。 */
    char dir[AFE_PATH_MAX], old_file[AFE_PATH_MAX], fresh_path[AFE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/cleanup", root);
    CHECK(mkdir(dir, 0700) == 0);
    snprintf(old_file, sizeof old_file, "%s/.tmp-old", dir);
    snprintf(fresh_path, sizeof fresh_path, "%s/.tmp-new", dir);
    int fd = open(old_file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "old", 3) == 3);
    close(fd);
    fd = open(fresh_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "new", 3) == 3);
    close(fd);
    CHECK(set_mtime_ns(old_file, now_ns() - 48LL * 3600 * 1000000000LL) == 0);
    char huge[AFE_PATH_MAX];
    snprintf(huge, sizeof huge, "%s/0123456789abcdef0123456789abcdef.tmb", dir);
    fd = open(huge, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    uint64_t huge_size = (uint64_t)AFE_THUMB_CACHE_MAX_DIM * AFE_THUMB_CACHE_MAX_DIM * 4 + 1024;
    CHECK(ftruncate(fd, (off_t)huge_size) == 0);
    close(fd);

    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, dir, 4u << 20, 30, 100);
    afe_thumb_cache_key key;
    make_key(&key, "/x/a.png", 1, 1, AFE_KIND_IMAGE, 512);
    afe_bitmap out = {0};
    CHECK(!afe_thumb_cache_load(&cache, &key, &out));
    struct stat st;
    CHECK(lstat(old_file, &st) != 0 && errno == ENOENT);
    CHECK(lstat(fresh_path, &st) == 0);
    CHECK(lstat(huge, &st) != 0 && errno == ENOENT);
    afe_thumb_cache_stats stats;
    afe_thumb_cache_snapshot(&cache, &stats);
    CHECK(stats.expired == 1 && stats.corrupt == 1 && stats.entries == 0 && stats.bytes == 0);

    /* 过期：只删超过 max_days 没动过的项，新的留着。 */
    uint8_t rgba[4];
    fill_pixels(rgba, 1, 1, 9);
    afe_thumb_cache_key old_key, new_key;
    make_key(&old_key, "/x/old.png", 10, 10, AFE_KIND_IMAGE, 512);
    make_key(&new_key, "/x/new.png", 20, 20, AFE_KIND_IMAGE, 512);
    afe_thumb_cache_destroy(&cache);
    char expdir[AFE_PATH_MAX];
    snprintf(expdir, sizeof expdir, "%s/expire", root);
    afe_thumb_cache_init(&cache, expdir, 4u << 20, 30, 100);
    CHECK(afe_thumb_cache_store(&cache, &old_key, 1, 1, rgba));
    CHECK(afe_thumb_cache_store(&cache, &new_key, 1, 1, rgba));
    char files[64][64];
    int n = list_tmb(expdir, files, 64);
    CHECK(n == 2);
    /* 两个文件哪个是哪个由内容长度区分不了（这里一样大）；把两个都按 mtime
     * 设成一个老一个新，然后按 header 里的 mtime 字段找出老的那一个。 */
    char old_path[AFE_PATH_MAX] = "", new_path[AFE_PATH_MAX] = "";
    for (int i = 0; i < n; i++) {
        char path[AFE_PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", expdir, files[i]);
        uint8_t hdr[40];
        fd = open(path, O_RDONLY);
        CHECK(fd >= 0);
        CHECK(read(fd, hdr, sizeof hdr) == (ssize_t)sizeof hdr);
        close(fd);
        int64_t m = 0;
        for (int b = 7; b >= 0; b--) m = (m << 8) | hdr[32 + b];
        if (m == 10) snprintf(old_path, sizeof old_path, "%s", path);
        else if (m == 20) snprintf(new_path, sizeof new_path, "%s", path);
    }
    CHECK(old_path[0] && new_path[0]);
    CHECK(set_mtime_ns(old_path, now_ns() - 40LL * 86400 * 1000000000LL) == 0);
    CHECK(set_mtime_ns(new_path, now_ns() - 1000000000LL) == 0);

    afe_thumb_cache_stats before, after;
    afe_thumb_cache_snapshot(&cache, &before);
    afe_thumb_cache_prune(&cache);
    afe_thumb_cache_snapshot(&cache, &after);
    CHECK(after.expired == before.expired + 1);
    CHECK(after.entries == 1 && after.bytes == 80u + sizeof rgba);
    CHECK(!afe_thumb_cache_load(&cache, &old_key, &out));
    CHECK(afe_thumb_cache_load(&cache, &new_key, &out));
    free(out.pixels);

    /* 容量和条数淘汰：留下最新写的，最旧的先走。 */
    char evdir[AFE_PATH_MAX];
    snprintf(evdir, sizeof evdir, "%s/evict", root);
    afe_thumb_cache_destroy(&cache);
    afe_thumb_cache_init(&cache, evdir, 300, 0, 100);
    char names[16][64];
    int64_t base = (int64_t)time(NULL) - 1000;
    afe_thumb_cache_key keys[6];
    for (int i = 0; i < 6; i++) {
        int before_n = list_tmb(evdir, names, 16);
        char keypath[64];
        snprintf(keypath, sizeof keypath, "/evict/%d.png", i);
        make_key(&keys[i], keypath, i, 100 + (uint64_t)i, AFE_KIND_IMAGE, 512);
        CHECK(afe_thumb_cache_store(&cache, &keys[i], 1, 1, rgba));
        char new_file[AFE_PATH_MAX];
        char before_names[16][64];
        memcpy(before_names, names, sizeof before_names);
        CHECK(find_new_tmb(evdir, before_names, before_n, new_file, sizeof new_file));
        CHECK(set_mtime_ns(new_file, (base + i) * 1000000000LL) == 0);
    }
    afe_thumb_cache_snapshot(&cache, &stats);
    CHECK(stats.bytes <= 300);
    CHECK(stats.evictions >= 3);
    CHECK(stats.entries >= 1 && stats.entries <= 3);
    CHECK(!afe_thumb_cache_load(&cache, &keys[0], &out));
    CHECK(afe_thumb_cache_load(&cache, &keys[5], &out));
    free(out.pixels);

    afe_thumb_cache_destroy(&cache);
    CHECK(remove_tree(dir) == 0);
    CHECK(remove_tree(expdir) == 0);
    CHECK(remove_tree(evdir) == 0);
    return 0;
}

static int test_state_cleanup_and_recovery(const char *root) {
    uint8_t rgba[4] = {1, 2, 3, 4};
    afe_thumb_cache cache;
    afe_bitmap out = {0};

    /* 有效 .state 不能让热启动跳过过期清理。 */
    char expdir[AFE_PATH_MAX];
    snprintf(expdir, sizeof expdir, "%s/state-expire", root);
    afe_thumb_cache_init(&cache, expdir, 4u << 20, 30, 100);
    afe_thumb_cache_key old_key;
    make_key(&old_key, "/state/old.png", 11, 11, AFE_KIND_IMAGE, 512);
    CHECK(afe_thumb_cache_store(&cache, &old_key, 1, 1, rgba));
    char old_file[AFE_PATH_MAX];
    CHECK(find_tmb(expdir, old_file, sizeof old_file));
    CHECK(set_mtime_ns(old_file, now_ns() - 40LL * 86400 * 1000000000LL) == 0);
    afe_thumb_cache_destroy(&cache);

    afe_thumb_cache_init(&cache, expdir, 4u << 20, 30, 100);
    CHECK(!afe_thumb_cache_load(&cache, &old_key, &out));
    afe_thumb_cache_stats st;
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.expired == 1 && st.entries == 0 && st.bytes == 0);
    CHECK(!has_tmb(expdir));
    afe_thumb_cache_destroy(&cache);

    /* 有效 .state 记录的旧上限不能压过当前更小的 thumb_cache_entries。 */
    char limdir[AFE_PATH_MAX];
    snprintf(limdir, sizeof limdir, "%s/state-lower-entries", root);
    afe_thumb_cache_init(&cache, limdir, 4u << 20, 30, 100);
    afe_thumb_cache_key key1, key2;
    make_key(&key1, "/state/one.png", 21, 21, AFE_KIND_IMAGE, 512);
    make_key(&key2, "/state/two.png", 22, 22, AFE_KIND_IMAGE, 512);
    CHECK(afe_thumb_cache_store(&cache, &key1, 1, 1, rgba));
    CHECK(afe_thumb_cache_store(&cache, &key2, 1, 1, rgba));
    char names[8][64];
    CHECK(list_tmb(limdir, names, 8) == 2);
    afe_thumb_cache_destroy(&cache);

    afe_thumb_cache_init(&cache, limdir, 4u << 20, 30, 1);
    CHECK(!afe_thumb_cache_load(&cache, &(afe_thumb_cache_key){0}, &out));
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.max_entries == 1 && st.entries == 1 && st.evictions >= 1);
    CHECK(list_tmb(limdir, names, 8) == 1);
    afe_thumb_cache_destroy(&cache);

    /* 字节上限降低后同样不能信任旧的 .state。 */
    char bytedir[AFE_PATH_MAX];
    snprintf(bytedir, sizeof bytedir, "%s/state-lower-bytes", root);
    afe_thumb_cache_init(&cache, bytedir, 4u << 20, 30, 100);
    CHECK(afe_thumb_cache_store(&cache, &key1, 1, 1, rgba));
    CHECK(afe_thumb_cache_store(&cache, &key2, 1, 1, rgba));
    afe_thumb_cache_destroy(&cache);

    afe_thumb_cache_init(&cache, bytedir, 100, 30, 100);
    CHECK(!afe_thumb_cache_load(&cache, &(afe_thumb_cache_key){0}, &out));
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.limit_bytes == 100 && st.entries == 1 && st.bytes == 84 && st.evictions >= 1);
    CHECK(list_tmb(bytedir, names, 8) == 1);
    afe_thumb_cache_destroy(&cache);

    /* 模拟 rename 后、.state 发布前崩溃：偏低的有效状态必须由目录实际内容纠正。 */
    char recdir[AFE_PATH_MAX];
    snprintf(recdir, sizeof recdir, "%s/state-recover", root);
    afe_thumb_cache_init(&cache, recdir, 4u << 20, 30, 100);
    afe_thumb_cache_key rec_key;
    make_key(&rec_key, "/state/recover.png", 31, 31, AFE_KIND_IMAGE, 512);
    CHECK(afe_thumb_cache_store(&cache, &rec_key, 1, 1, rgba));
    afe_thumb_cache_destroy(&cache);
    CHECK(write_state_counts(recdir, 0, 0) == 0);

    afe_thumb_cache_init(&cache, recdir, 4u << 20, 30, 100);
    CHECK(!afe_thumb_cache_load(&cache, &(afe_thumb_cache_key){0}, &out));
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.entries == 1 && st.bytes == 84);
    afe_thumb_cache_destroy(&cache);

    CHECK(remove_tree(expdir) == 0);
    CHECK(remove_tree(limdir) == 0);
    CHECK(remove_tree(bytedir) == 0);
    CHECK(remove_tree(recdir) == 0);
    return 0;
}

static int test_disabled_and_permissions(const char *root) {
    uint8_t rgba[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    afe_thumb_cache_key key;
    make_key(&key, "/perm/a.png", 1, 2, AFE_KIND_IMAGE, 512);

    char disabled_dir[AFE_PATH_MAX];
    snprintf(disabled_dir, sizeof disabled_dir, "%s/disabled", root);
    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, disabled_dir, 0, 30, 100);
    afe_bitmap out = {0};
    CHECK(!afe_thumb_cache_load(&cache, &key, &out));
    CHECK(!afe_thumb_cache_store(&cache, &key, 2, 2, rgba));
    afe_thumb_cache_stats st;
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.disabled && st.lookups == 0 && !has_tmb(disabled_dir));
    afe_thumb_cache_destroy(&cache);

    afe_thumb_cache_init(&cache, disabled_dir, 1u << 20, 30, 0);
    CHECK(!afe_thumb_cache_store(&cache, &key, 2, 2, rgba));
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.disabled && st.max_entries == 0);
    afe_thumb_cache_destroy(&cache);

    /* 缓存目录位置被普通文件占了：降级关闭，不崩、不影响调用方。 */
    char blocker[AFE_PATH_MAX];
    snprintf(blocker, sizeof blocker, "%s/blocker", root);
    int fd = open(blocker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    close(fd);
    afe_thumb_cache_init(&cache, blocker, 1u << 20, 30, 100);
    CHECK(!afe_thumb_cache_store(&cache, &key, 2, 2, rgba));
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.disabled && st.io_errors >= 1);
    afe_thumb_cache_destroy(&cache);

    if (geteuid() != 0) {
        /* 只读目录里的有效项仍能命中；首次校验没有改动时不应尝试写 .state。 */
        char ro_hit_dir[AFE_PATH_MAX];
        snprintf(ro_hit_dir, sizeof ro_hit_dir, "%s/readonly-hit", root);
        afe_thumb_cache_init(&cache, ro_hit_dir, 1u << 20, 30, 100);
        CHECK(afe_thumb_cache_store(&cache, &key, 2, 2, rgba));
        afe_thumb_cache_destroy(&cache);
        CHECK(chmod(ro_hit_dir, 0500) == 0);
        afe_thumb_cache_init(&cache, ro_hit_dir, 1u << 20, 30, 100);
        CHECK(afe_thumb_cache_load(&cache, &key, &out));
        free(out.pixels);
        afe_thumb_cache_snapshot(&cache, &st);
        CHECK(!st.disabled && st.hits == 1 && st.io_errors == 0);
        afe_thumb_cache_destroy(&cache);
        CHECK(chmod(ro_hit_dir, 0700) == 0);

        /* 只读目录：写失败后关闭磁盘缓存，不抛错。 */
        char ro_dir[AFE_PATH_MAX];
        snprintf(ro_dir, sizeof ro_dir, "%s/readonly", root);
        CHECK(mkdir(ro_dir, 0700) == 0);
        CHECK(chmod(ro_dir, 0500) == 0);
        afe_thumb_cache_init(&cache, ro_dir, 1u << 20, 30, 100);
        CHECK(!afe_thumb_cache_store(&cache, &key, 2, 2, rgba));
        afe_thumb_cache_snapshot(&cache, &st);
        CHECK(st.disabled && st.write_errors >= 1 && st.io_errors >= 1);
        afe_thumb_cache_destroy(&cache);
        CHECK(chmod(ro_dir, 0700) == 0);

        /* 目录不可读：首次准备就降级关闭。 */
        char unreadable[AFE_PATH_MAX];
        snprintf(unreadable, sizeof unreadable, "%s/unreadable", root);
        CHECK(mkdir(unreadable, 0700) == 0);
        CHECK(chmod(unreadable, 0000) == 0);
        afe_thumb_cache_init(&cache, unreadable, 1u << 20, 30, 100);
        CHECK(!afe_thumb_cache_load(&cache, &key, &out));
        afe_thumb_cache_snapshot(&cache, &st);
        CHECK(st.disabled && st.io_errors >= 1);
        afe_thumb_cache_destroy(&cache);
        CHECK(chmod(unreadable, 0700) == 0);
    }
    return 0;
}

typedef struct {
    afe_thumb_cache *cache;
    int index;
    int failures;
} writer_arg;

static void *writer_thread(void *user) {
    writer_arg *arg = user;
    for (int i = 0; i < 8; i++) {
        char path[64];
        snprintf(path, sizeof path, "/concurrent/t%d-%d.png", arg->index, i);
        uint8_t rgba[3 * 2 * 4];
        fill_pixels(rgba, 3, 2, (unsigned)(arg->index * 16 + i));
        afe_thumb_cache_key key;
        make_key(&key, path, 1000 + i, 2000 + (uint64_t)i, AFE_KIND_IMAGE, 512);
        if (!afe_thumb_cache_store(arg->cache, &key, 3, 2, rgba)) arg->failures++;
        afe_bitmap out = {0};
        if (!afe_thumb_cache_load(arg->cache, &key, &out) || out.w != 3 || out.h != 2 ||
            memcmp(out.pixels, rgba, sizeof rgba) != 0)
            arg->failures++;
        free(out.pixels);
    }
    return NULL;
}

static int test_concurrent(const char *root) {
    char dir[AFE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/concurrent", root);
    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, dir, 32u << 20, 0, 1000);
    pthread_t tids[4];
    writer_arg args[4];
    for (int i = 0; i < 4; i++) {
        args[i].cache = &cache;
        args[i].index = i;
        args[i].failures = 0;
        CHECK(pthread_create(&tids[i], NULL, writer_thread, &args[i]) == 0);
    }
    for (int i = 0; i < 4; i++) CHECK(pthread_join(tids[i], NULL) == 0);
    for (int i = 0; i < 4; i++) CHECK(args[i].failures == 0);
    afe_thumb_cache_stats st;
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.writes == 32 && st.entries == 32);
    CHECK(st.lookups == 32 && st.hits == 32 && st.misses == 0);
    CHECK(st.bytes == 32u * (80u + 3u * 2u * 4u));
    CHECK(!st.disabled && st.corrupt == 0);
    afe_thumb_cache_destroy(&cache);
    return 0;
}

static int test_cross_process_limit(const char *root) {
    char dir[AFE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/cross-process", root);
    int ready[2][2], go[2][2];
    pid_t pids[2];
    for (int i = 0; i < 2; i++) {
        CHECK(pipe(ready[i]) == 0 && pipe(go[i]) == 0);
    }
    for (int i = 0; i < 2; i++) {
        pids[i] = fork();
        CHECK(pids[i] >= 0);
        if (pids[i] == 0) {
            for (int j = 0; j < 2; j++) {
                close(ready[j][0]);
                close(go[j][1]);
                if (j != i) { close(ready[j][1]); close(go[j][0]); }
            }
            afe_thumb_cache cache;
            afe_thumb_cache_init(&cache, dir, 1u << 20, 30, 1);
            afe_thumb_cache_key key;
            char path[64];
            snprintf(path, sizeof path, "/cross/%d.png", i);
            make_key(&key, path, 10 + i, 100 + (uint64_t)i, AFE_KIND_IMAGE, 512);
            afe_bitmap out = {0};
            (void)afe_thumb_cache_load(&cache, &key, &out);
            char byte = 'r';
            if (write(ready[i][1], &byte, 1) != 1 || read(go[i][0], &byte, 1) != 1) _exit(3);
            uint8_t rgba[2 * 2 * 4];
            fill_pixels(rgba, 2, 2, (unsigned)i);
            bool ok = afe_thumb_cache_store(&cache, &key, 2, 2, rgba);
            afe_thumb_cache_destroy(&cache);
            _exit(ok ? 0 : 4);
        }
    }
    for (int i = 0; i < 2; i++) {
        close(ready[i][1]);
        close(go[i][0]);
    }
    char byte = 0;
    CHECK(read(ready[0][0], &byte, 1) == 1 && read(ready[1][0], &byte, 1) == 1);
    CHECK(write(go[0][1], "g", 1) == 1 && write(go[1][1], "g", 1) == 1);
    for (int i = 0; i < 2; i++) {
        close(ready[i][0]);
        close(go[i][1]);
        int status = 0;
        CHECK(waitpid(pids[i], &status, 0) == pids[i]);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }

    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, dir, 1u << 20, 30, 1);
    afe_thumb_cache_key key;
    make_key(&key, "/cross/missing.png", 99, 99, AFE_KIND_IMAGE, 512);
    afe_bitmap out = {0};
    CHECK(!afe_thumb_cache_load(&cache, &key, &out));
    afe_thumb_cache_stats st;
    afe_thumb_cache_snapshot(&cache, &st);
    CHECK(st.entries == 1 && st.entries <= 1);
    char names[8][64];
    CHECK(list_tmb(dir, names, 8) == 1);
    afe_thumb_cache_destroy(&cache);
    return 0;
}

typedef struct {
    afe_thumb_cache *cache;
    afe_thumb_cache_key key;
    volatile int cancel;
    bool stored;
} cancel_arg;

static void *cancel_store_thread(void *user) {
    cancel_arg *arg = user;
    uint8_t rgba[2 * 2 * 4];
    fill_pixels(rgba, 2, 2, 5);
    arg->stored = afe_thumb_cache_store_cancellable(arg->cache, &arg->key, 2, 2, rgba, &arg->cancel);
    return NULL;
}

static int test_cancel_before_publish(const char *root) {
    char dir[AFE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/cancel-publish", root);
    afe_thumb_cache cache;
    afe_thumb_cache_init(&cache, dir, 1u << 20, 30, 100);
    cancel_arg arg = { .cache = &cache };
    make_key(&arg.key, "/cancel/final.png", 55, 66, AFE_KIND_IMAGE, 512);
    pthread_mutex_lock(&cache.mu);
    pthread_t tid;
    CHECK(pthread_create(&tid, NULL, cancel_store_thread, &arg) == 0);
    usleep(20000);
    __atomic_store_n(&arg.cancel, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&cache.mu);
    CHECK(pthread_join(tid, NULL) == 0);
    CHECK(!arg.stored && !has_tmb(dir));
    afe_thumb_cache_destroy(&cache);
    return 0;
}

static int test_queue(void) {
    afe_thumb_queue q = {0};
    char name[32];
    for (int i = 0; i < AFE_THUMB_QUEUE_MAX * 3; i++) {
        snprintf(name, sizeof name, "file-%d", i);
        afe_thumb_input *in = afe_thumb_enqueue(&q, name);
        CHECK(in);
        in->size = i;
        CHECK(!afe_thumb_enqueue(&q, name));
        if (q.count == AFE_THUMB_QUEUE_MAX) {
            CHECK(!afe_thumb_enqueue(&q, "overflow"));
            CHECK(afe_thumb_front(&q)->size == (uint64_t)(i + 1 - q.count));
            afe_thumb_pop(&q);
            CHECK(!afe_thumb_enqueue(&q, name));
        }
    }
    q.count = 0;
    CHECK(!afe_thumb_front(&q));
    CHECK(afe_thumb_enqueue(&q, name));
    CHECK(!strcmp(afe_thumb_front(&q)->path, name));
    afe_thumb_pop(&q);
    CHECK(!afe_thumb_front(&q));
    return 0;
}

int main(void) {
    CHECK(!test_queue());
    char root[AFE_PATH_MAX];
    make_temp_root(root, sizeof root);
    int failed = 0;
    failed |= test_dir_override();
    failed |= test_roundtrip_and_invalidation(root);
    failed |= test_corruption(root);
    failed |= test_cleanup_and_eviction(root);
    failed |= test_state_cleanup_and_recovery(root);
    failed |= test_disabled_and_permissions(root);
    failed |= test_concurrent(root);
    failed |= test_cross_process_limit(root);
    failed |= test_cancel_before_publish(root);
    CHECK(remove_tree(root) == 0);
    if (failed) {
        fprintf(stderr, "thumb cache tests failed\n");
        return 1;
    }
    printf("thumb cache tests: OK\n");
    return 0;
}
