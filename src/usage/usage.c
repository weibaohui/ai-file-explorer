/*
 * usage.c —— 闲时磁盘占用索引
 *
 * 只在接电源、夜间窗口内、用户闲着的时候，在独立的 usage 队列（limit 1）上慢慢扫。
 * 索引按目录一条记录、自底向上写：一个目录的子树扫完才落一条，父目录在它后面。走到某个
 * 目录时先看它自己这一条：mtime 没变而且是完整记录，就把整棵子树的总量直接加给父级，
 * 不再 opendir——续跑也就是从根再走一遍，没走完的目录自然要进去，走完的 O(1) 跳过。
 *
 * 要重扫的目录先把旧记录标成作废（I 行）再进去：万一中途关应用、窗口结束，父目录没有
 * 新记录，下次一定会再进；已经写完的子目录照常命中。索引里旧记录后面跟着新记录，
 * 加载时后者覆盖前者，完整跑完再原子替换成去掉作废项的压缩版。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../monotonic.h"
#include "../nav.h"
#include "../ops.h"
#include "../platform/native.h"
#include "../platform/idle.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define USAGE_VERSION          1
#define USAGE_MAX_DIRS         2000000
#define USAGE_MAX_BYTES        (256ull << 20)
#define USAGE_MAX_DEPTH        128
#define USAGE_BATCH            512
#define USAGE_WORKERS          2   /* 连同调用线程最多两个 worker：实测 CPU/帧耗时不退化 */
#define USAGE_QUEUE_CAP        64
#define USAGE_FLUSH_RECORDS    256
#define USAGE_FLUSH_MS         2000.0
#define USAGE_FULL_RESCAN_SEC  (30LL * 86400)
#define USAGE_DEFAULT_WINDOW   "01:30-05:00"
#define USAGE_DEFAULT_STALE    7
#define USAGE_COMPACT_IDLE_MS  60000.0
#define USAGE_DELTA_MAX_BYTES  (1ull << 20)
#define USAGE_DELTA_MAX_OPS    4096

#define REC_COMPLETE  'c'
#define REC_PARTIAL   'p'

typedef struct {
    uint32_t path_off;
    int64_t mtime;
    uint64_t bytes, disk;
    uint32_t files, dirs;
    uint8_t flags;
    bool dead;
    int tree_left, tree_right;    /* 按路径排序的 treap 子节点下标，-1 没有 */
    uint32_t tree_prio;
} usage_rec;

struct afe_usage_db {
    char *arena;
    size_t arena_len, arena_cap;
    usage_rec *rec;
    int count, cap;
    int *slots;                   /* 存记录下标 + 1，0 是空槽 */
    int slot_cap;
    int tree_root;                /* treap 根（记录下标），-1 空 */
    int live_count;               /* 活记录数，局部刷新/汇总不再线性数 */
    bool loaded;
    bool delta_pending;           /* .delta 里还有没并回 .idx 的增量 */
    uint64_t generation;          /* 全量快照代号；只重放基于同一代快照的 delta */
    uint64_t delta_bytes;
    int delta_ops;
    char root[AFE_PATH_MAX];      /* 这份索引是哪个根的：换根时先清空再读 */
};

typedef struct {
    uint64_t dev, ino;
} usage_ino;

typedef struct {
    usage_ino *key;
    size_t cap, count;
    bool capped;
} usage_ino_set;

typedef struct usage_task {
    struct usage_task *parent;
    size_t path_len;
    int64_t mtime;
    uint64_t bytes, disk;
    uint32_t files, dirs;
    int pending;
    int level;
    bool entries_done;
    bool incomplete;
    bool aborted;
    char path[];
} usage_task;

typedef struct {
    usage_req *r;
    afe_job *j;
    afe_usage_db *db;
    char path[AFE_PATH_MAX];
    afe_pool *pool;
    pthread_mutex_t lock;
    volatile int stop;
    volatile int limits_entries;
    volatile int window_busy;
    FILE *out;
    int written;
    uint64_t pend_bytes;
    int pend_items;
    double last_flush;
    bool diag;
    uint64_t diag_bytes;
    double diag_write_ms;
    usage_ino_set inos;
} usage_scan;

typedef struct {
    char *path;
    char root[AFE_PATH_MAX];
    uint64_t dev, ino;
    bool has_identity, ok;
} usage_trash_item;

typedef struct {
    afe_app *a;
    usage_trash_item *items;
    int count, ok_count, failed;
    char error[512];
    volatile int worker_done;
} usage_trash_req;

static void usage_trash_req_free(usage_trash_req *r) {
    if (!r) return;
    for (int i = 0; i < r->count; i++) free(r->items[i].path);
    free(r->items);
    free(r);
}

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static int64_t now_sec(void) { return (int64_t)time(NULL); }
static double now_ms(void) { return afe_now_ms(); }

static void usage_dir_path(char *out, size_t cap) {
    afe_user_data_file("AFE_USAGE_DIR", "usage", out, cap);
}

static void usage_list_path(char *out, size_t cap) {
    afe_user_data_file("AFE_USAGE_LIST", "usage.txt", out, cap);
}

static int64_t mtime_ns(const struct stat *st) {
#if defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#else
    return (int64_t)st->st_mtime * 1000000000LL;
#endif
}

static uint64_t hash_path(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ull; }
    return h;
}

static void usage_root(const afe_app *a, char *out, size_t cap) {
    (void)a;
    const char *e = getenv("AFE_USAGE_ROOT");
    snprintf(out, cap, "%s", e && *e ? e : "/");
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
}

void afe_usage_root_path(const afe_app *a, char *out, size_t cap) { usage_root(a, out, cap); }

static bool usage_power_ok(void) {
    const char *e = getenv("AFE_USAGE_POWER");
    if (e && *e) return e[0] == '1';
    return afe_native_on_power();
}

static int usage_idle_sec(void) {
    const char *e = getenv("AFE_USAGE_IDLE_SEC");
    if (e && *e) return atoi(e);
    return 30;
}

static int64_t usage_idle_ms(const afe_app *a) {
    double system_idle = afe_native_system_idle_sec();
    if (system_idle >= 0) return (int64_t)(system_idle * 1000.0);
    return (int64_t)now_ms() - __atomic_load_n(&a->usage.last_input_ms, __ATOMIC_RELAXED);
}

static double usage_compact_idle_ms(void) {
    const char *e = getenv("AFE_USAGE_COMPACT_IDLE_MS");
    if (e && *e) {
        double v = atof(e);
        if (v >= 0.0) return v;
    }
    return USAGE_COMPACT_IDLE_MS;
}

static bool parse_hhmm(const char *s, int *min) {
    int h = 0, m = 0, digits = 0;
    while (*s == ' ') s++;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        if (++digits > 2) return false;
        h = h * 10 + (*s++ - '0');
    }
    if (*s++ != ':') return false;
    if (*s < '0' || *s > '9') return false;
    digits = 0;
    while (*s >= '0' && *s <= '9') {
        if (++digits > 2) return false;
        m = m * 10 + (*s++ - '0');
    }
    while (*s == ' ') s++;
    if (*s || h > 23 || m > 59) return false;
    *min = h * 60 + m;
    return true;
}

static bool parse_window(const char *text, int *start, int *end) {
    if (!text || !*text) return false;
    const char *dash = strchr(text, '-');
    if (!dash) return false;
    char a[32], b[32];
    size_t n = (size_t)(dash - text);
    if (n >= sizeof a) return false;
    memcpy(a, text, n);
    a[n] = 0;
    snprintf(b, sizeof b, "%s", dash + 1);
    return parse_hhmm(a, start) && parse_hhmm(b, end);
}

static int parse_stale_days(const afe_app *a) {
    const char *v = afe_settings_get(a, "usage.stale_days");
    int d = v && *v ? atoi(v) : USAGE_DEFAULT_STALE;
    return d >= 1 && d <= 3650 ? d : USAGE_DEFAULT_STALE;
}

static void local_now(int *minute, int64_t *day_key) {
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    if (minute) *minute = lt.tm_hour * 60 + lt.tm_min;
    if (day_key) *day_key = (int64_t)(lt.tm_year + 1900) * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday;
}

static bool inside_window(int start, int end, int now_min) {
    if (start == end) return true;
    if (start < end) return now_min >= start && now_min < end;
    return now_min >= start || now_min < end;
}

static int secs_to_window(int start, int now_min) {
    int d = start - now_min;
    if (d <= 0) d += 24 * 60;
    return d * 60;
}

static void meta_path(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.meta", dir, (unsigned long long)hash_path(root));
}

static void idx_path(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.idx", dir, (unsigned long long)hash_path(root));
}

static void delta_path(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.delta", dir, (unsigned long long)hash_path(root));
}

static void usage_test_crash(const char *point) {
    const char *scenario = getenv("AFE_SELFTEST");
    const char *want = getenv("AFE_USAGE_TEST_CRASH");
    if (scenario && *scenario && want && !strcmp(want, point)) _exit(86);
}

static bool usage_test_fail(const char *point) {
    const char *scenario = getenv("AFE_SELFTEST");
    const char *want = getenv("AFE_USAGE_TEST_FAIL");
    return scenario && *scenario && want && !strcmp(want, point);
}

static uint64_t usage_generation(void) {
    static uint64_t sequence;
    uint64_t value = ((uint64_t)now_sec() << 32) ^ (uint64_t)(uintptr_t)&value ^
                     (uint64_t)getpid() ^ (uint64_t)time(NULL) ^ ++sequence;
    return value ? value : 1;
}

static void nag_path(char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/nagged", dir);
}

/* ------------------------------------------------------------------ */
/* meta                                                                */
/* ------------------------------------------------------------------ */

static void meta_clear(afe_usage_meta *m) { memset(m, 0, sizeof *m); }

static void meta_load(const char *root, afe_usage_meta *m) {
    meta_clear(m);
    char path[AFE_PATH_MAX];
    meta_path(root, path, sizeof path);
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + 32];
    while (fgets(line, sizeof line, fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        char *nl = strchr(eq, '\n');
        if (nl) *nl = 0;
        if (!strcmp(line, "version")) { /* 版本先只认 1，别的当没有 */ if (atoi(eq) != USAGE_VERSION) { meta_clear(m); } }
        else if (!strcmp(line, "root")) { /* 根路径本身不决定有没有数据 */ }
        else if (!strcmp(line, "last_complete")) m->last_complete = (int64_t)strtoll(eq, NULL, 10);
        else if (!strcmp(line, "last_full")) m->last_full = (int64_t)strtoll(eq, NULL, 10);
        else if (!strcmp(line, "bytes")) m->bytes = strtoull(eq, NULL, 10);
        else if (!strcmp(line, "disk")) m->disk = strtoull(eq, NULL, 10);
        else if (!strcmp(line, "files")) m->files = strtoull(eq, NULL, 10);
        else if (!strcmp(line, "dirs")) m->dirs = strtoull(eq, NULL, 10);
        else if (!strcmp(line, "space_total")) m->space_total = strtoull(eq, NULL, 10);
        else if (!strcmp(line, "space_free")) m->space_free = strtoull(eq, NULL, 10);
        else if (!strcmp(line, "incomplete")) m->incomplete = atoi(eq) != 0;
        else if (!strcmp(line, "dirty")) m->dirty = atoi(eq) != 0;
    }
    fclose(fp);
    m->present = m->last_complete > 0;
}

static bool meta_read_root(const char *path, char *root, size_t cap) {
    if (!root || cap == 0) return false;
    root[0] = 0;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }
    FILE *fp = fdopen(fd, "r");
    if (!fp) {
        close(fd);
        return false;
    }
    char line[AFE_PATH_MAX + 32];
    while (fgets(line, sizeof line, fp)) {
        if (strncmp(line, "root=", 5) != 0) continue;
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (line[5] == '/') snprintf(root, cap, "%s", line + 5);
        break;
    }
    fclose(fp);
    return root[0] != 0;
}

static bool meta_save(const char *root, afe_usage_meta *m) {
    char path[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
    meta_path(root, path, sizeof path);
    FILE *fp = afe_user_data_begin(path, tmp, sizeof tmp);
    if (!fp) return false;
    fprintf(fp, "version=%d\n", USAGE_VERSION);
    fprintf(fp, "root=%s\n", root);
    fprintf(fp, "last_complete=%lld\n", (long long)m->last_complete);
    fprintf(fp, "last_full=%lld\n", (long long)m->last_full);
    fprintf(fp, "bytes=%llu\n", (unsigned long long)m->bytes);
    fprintf(fp, "disk=%llu\n", (unsigned long long)m->disk);
    fprintf(fp, "files=%llu\n", (unsigned long long)m->files);
    fprintf(fp, "dirs=%llu\n", (unsigned long long)m->dirs);
    fprintf(fp, "space_total=%llu\n", (unsigned long long)m->space_total);
    fprintf(fp, "space_free=%llu\n", (unsigned long long)m->space_free);
    fprintf(fp, "incomplete=%d\n", m->incomplete ? 1 : 0);
    fprintf(fp, "dirty=%d\n", m->dirty ? 1 : 0);
    if (!afe_user_data_end_durable(fp, path, tmp)) return false;
    m->present = true;
    return true;
}

static bool meta_mark_dirty(const char *root, bool *retry) {
    if (retry) *retry = false;
    afe_usage_meta m;
    meta_load(root, &m);
    if (!m.present) return false;
    m.dirty = true;
    if (meta_save(root, &m)) return true;
    if (retry) *retry = true;
    return false;
}

/* ------------------------------------------------------------------ */
/* 索引                                                                */
/* ------------------------------------------------------------------ */

static size_t db_bytes(const afe_usage_db *db);

static afe_usage_db *db_new(void) {
    afe_usage_db *db = calloc(1, sizeof(afe_usage_db));
    if (db) db->tree_root = -1;
    return db;
}

void usage_db_free(afe_usage_db *db) {
    if (!db) return;
    free(db->arena);
    free(db->rec);
    free(db->slots);
    free(db);
}

static void db_reset(afe_usage_db *db) {
    db->arena_len = 0;
    db->count = 0;
    db->live_count = 0;
    db->tree_root = -1;
    db->delta_pending = false;
    if (db->slots) memset(db->slots, 0, (size_t)db->slot_cap * sizeof *db->slots);
}

static const char *rec_path(const afe_usage_db *db, const usage_rec *r) { return db->arena + r->path_off; }

static bool db_grow_arena(afe_usage_db *db, size_t need) {
    if (db->arena_len + need <= db->arena_cap) return true;
    size_t cap = db->arena_cap ? db->arena_cap : 4096;
    while (cap < db->arena_len + need) cap *= 2;
    char *p = realloc(db->arena, cap);
    if (!p) return false;
    db->arena = p;
    db->arena_cap = cap;
    return true;
}

static uint32_t db_put_path(afe_usage_db *db, const char *path) {
    size_t n = strlen(path) + 1;
    if (!db_grow_arena(db, n)) return UINT32_MAX;
    uint32_t off = (uint32_t)db->arena_len;
    memcpy(db->arena + db->arena_len, path, n);
    db->arena_len += n;
    return off;
}

static bool db_rehash(afe_usage_db *db, int cap) {
    int *slots = calloc((size_t)cap, sizeof *slots);
    if (!slots) return false;
    for (int i = 0; i < db->count; i++) {
        if (db->rec[i].dead) continue;
        int at = (int)(hash_path(rec_path(db, &db->rec[i])) & (uint64_t)(cap - 1));
        while (slots[at]) at = (at + 1) & (cap - 1);
        slots[at] = i + 1;
    }
    free(db->slots);
    db->slots = slots;
    db->slot_cap = cap;
    return true;
}

static const char *db_norm_key(const char *path, char *buf, size_t cap) {
    if (!strstr(path, "//")) return path;
    size_t out = 0;
    bool slash = false;
    for (; *path && out + 1 < cap; path++) {
        if (*path == '/' && slash) continue;
        slash = *path == '/';
        buf[out++] = *path;
    }
    buf[out] = 0;
    return buf;
}

static usage_rec *db_find(afe_usage_db *db, const char *path) {
    if (!db || !db->slots || !db->slot_cap) return NULL;
    char keybuf[AFE_PATH_MAX];
    const char *key = db_norm_key(path, keybuf, sizeof keybuf);
    int at = (int)(hash_path(key) & (uint64_t)(db->slot_cap - 1));
    for (int n = 0; n < db->slot_cap; n++) {
        int i = db->slots[at];
        if (!i) return NULL;
        usage_rec *r = &db->rec[i - 1];
        if (!r->dead && !strcmp(rec_path(db, r), key)) return r;
        at = (at + 1) & (db->slot_cap - 1);
    }
    return NULL;
}

static uint32_t db_tree_prio(const char *key) {
    uint64_t h = hash_path(key);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 29;
    return (uint32_t)h;
}

static int db_tree_rotate_right(afe_usage_db *db, int node) {
    int left = db->rec[node].tree_left;
    db->rec[node].tree_left = db->rec[left].tree_right;
    db->rec[left].tree_right = node;
    return left;
}

static int db_tree_rotate_left(afe_usage_db *db, int node) {
    int right = db->rec[node].tree_right;
    db->rec[node].tree_right = db->rec[right].tree_left;
    db->rec[right].tree_left = node;
    return right;
}

static int db_tree_insert(afe_usage_db *db, int node, int idx) {
    if (node < 0) return idx;
    int cmp = strcmp(rec_path(db, &db->rec[idx]), rec_path(db, &db->rec[node]));
    if (cmp < 0) {
        db->rec[node].tree_left = db_tree_insert(db, db->rec[node].tree_left, idx);
        if (db->rec[db->rec[node].tree_left].tree_prio < db->rec[node].tree_prio)
            node = db_tree_rotate_right(db, node);
    } else if (cmp > 0) {
        db->rec[node].tree_right = db_tree_insert(db, db->rec[node].tree_right, idx);
        if (db->rec[db->rec[node].tree_right].tree_prio < db->rec[node].tree_prio)
            node = db_tree_rotate_left(db, node);
    }
    return node;
}

static int db_tree_merge(afe_usage_db *db, int left, int right) {
    if (left < 0) return right;
    if (right < 0) return left;
    if (db->rec[left].tree_prio < db->rec[right].tree_prio) {
        db->rec[left].tree_right = db_tree_merge(db, db->rec[left].tree_right, right);
        return left;
    }
    db->rec[right].tree_left = db_tree_merge(db, left, db->rec[right].tree_left);
    return right;
}

static int db_tree_erase(afe_usage_db *db, int node, const char *path) {
    if (node < 0) return -1;
    int cmp = strcmp(path, rec_path(db, &db->rec[node]));
    if (cmp < 0) {
        db->rec[node].tree_left = db_tree_erase(db, db->rec[node].tree_left, path);
        return node;
    }
    if (cmp > 0) {
        db->rec[node].tree_right = db_tree_erase(db, db->rec[node].tree_right, path);
        return node;
    }
    int merged = db_tree_merge(db, db->rec[node].tree_left, db->rec[node].tree_right);
    db->rec[node].tree_left = db->rec[node].tree_right = -1;
    return merged;
}

typedef struct {
    int *v;
    int n, cap;
    bool oom;
} db_idx_vec;

static void db_vec_push(db_idx_vec *v, int idx) {
    if (v->oom) return;
    if (v->n >= v->cap) {
        int cap = v->cap ? v->cap * 2 : 16;
        int *p = realloc(v->v, (size_t)cap * sizeof *p);
        if (!p) { v->oom = true; return; }
        v->v = p;
        v->cap = cap;
    }
    v->v[v->n++] = idx;
}

static int db_prefix_cmp(const char *path, const char *prefix, size_t plen) {
    size_t n = strlen(path);
    size_t m = n < plen ? n : plen;
    int cmp = memcmp(path, prefix, m);
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    if (n < plen) return -1;           /* path 是 prefix 的真前缀，排在它前面 */
    return 0;                          /* path 以 prefix 开头 */
}

static void db_tree_collect_prefix(afe_usage_db *db, int node, const char *prefix,
                                   size_t plen, db_idx_vec *out) {
    if (node < 0 || out->oom) return;
    const usage_rec *r = &db->rec[node];
    const char *path = rec_path(db, r);
    int cmp = db_prefix_cmp(path, prefix, plen);
    if (cmp < 0) {
        db_tree_collect_prefix(db, r->tree_right, prefix, plen, out);
        return;
    }
    if (cmp > 0) {
        db_tree_collect_prefix(db, r->tree_left, prefix, plen, out);
        return;
    }
    db_vec_push(out, node);
    db_tree_collect_prefix(db, r->tree_left, prefix, plen, out);
    db_tree_collect_prefix(db, r->tree_right, prefix, plen, out);
}

static usage_rec *db_set(afe_usage_db *db, const char *path, int64_t mtime, uint64_t bytes,
                         uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    if (!db) return NULL;
    if (!db->slot_cap && !db_rehash(db, 1024)) return NULL;
    char keybuf[AFE_PATH_MAX];
    const char *key = db_norm_key(path, keybuf, sizeof keybuf);
    usage_rec *r = db_find(db, key);
    int idx;
    if (!r) {
        if (db->count * 2 >= db->slot_cap && !db_rehash(db, db->slot_cap * 2)) return NULL;
        if (db->count >= db->cap) {
            int cap = db->cap ? db->cap * 2 : 1024;
            usage_rec *p = realloc(db->rec, (size_t)cap * sizeof *p);
            if (!p) return NULL;
            db->rec = p;
            db->cap = cap;
        }
        r = &db->rec[db->count++];
        memset(r, 0, sizeof *r);
        r->tree_left = r->tree_right = -1;
        r->path_off = db_put_path(db, key);
        if (r->path_off == UINT32_MAX) { db->count--; return NULL; }
        r->tree_prio = db_tree_prio(key);
        idx = db->count - 1;
        int at = (int)(hash_path(key) & (uint64_t)(db->slot_cap - 1));
        while (db->slots[at]) at = (at + 1) & (db->slot_cap - 1);
        db->slots[at] = db->count;
        db->tree_root = db_tree_insert(db, db->tree_root, idx);
        db->live_count++;
    }
    r->mtime = mtime;
    r->bytes = bytes;
    r->disk = disk;
    r->files = files;
    r->dirs = dirs;
    r->flags = flags;
    r->dead = false;
    return r;
}

static void db_kill_idx(afe_usage_db *db, int idx) {
    if (!db || idx < 0 || idx >= db->count) return;
    usage_rec *r = &db->rec[idx];
    if (r->dead) return;
    db->tree_root = db_tree_erase(db, db->tree_root, rec_path(db, r));
    r->dead = true;
    if (db->live_count > 0) db->live_count--;
}

static void db_kill(afe_usage_db *db, const char *path) {
    usage_rec *r = db_find(db, path);
    if (r) db_kill_idx(db, (int)(r - db->rec));
}

static size_t db_bytes(const afe_usage_db *db) {
    return db->arena_len + (size_t)db->count * sizeof *db->rec + (size_t)db->slot_cap * sizeof *db->slots;
}

static int db_live_count(const afe_usage_db *db) {
    return db ? db->live_count : 0;
}

static bool parse_i64_field(const char *s, int64_t *out) {
    if (!s || !*s) return false;
    const char *p = s;
    bool neg = false;
    if (*p == '-') { neg = true; p++; }
    if (!*p) return false;
    uint64_t v = 0;
    for (; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        uint64_t d = (uint64_t)(*p - '0');
        if (v > (UINT64_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    if (neg) {
        if (v > (uint64_t)INT64_MAX + 1ull) return false;
        *out = v == (uint64_t)INT64_MAX + 1ull ? INT64_MIN : -(int64_t)v;
    } else {
        if (v > (uint64_t)INT64_MAX) return false;
        *out = (int64_t)v;
    }
    return true;
}

static bool parse_u64_field(const char *s, uint64_t max, uint64_t *out) {
    if (!s || !*s) return false;
    uint64_t v = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        uint64_t d = (uint64_t)(*s - '0');
        if (v > (max - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

typedef enum {
    USAGE_HDR_NONE,     /* 不是快照代号头：旧版文件的第一条记录 */
    USAGE_HDR_VALID,    /* S\t<十进制代号>\n */
    USAGE_HDR_INVALID,  /* 以 S\t 开头，但代号缺失/非法，或第一行没有换行 */
} usage_hdr_state;

/* 解析第一行是否是快照代号头。line 已去掉行尾换行，terminated 表示原来以换行结束。
 * 不以 "S\t" 开头时返回 NONE，调用方把这一行当普通记录处理。 */
static usage_hdr_state usage_header_parse(const char *line, size_t len, bool terminated,
                                          uint64_t *generation) {
    if (generation) *generation = 0;
    if (!line || len < 2 || line[0] != 'S' || line[1] != '\t') return USAGE_HDR_NONE;
    if (!terminated) return USAGE_HDR_INVALID;
    uint64_t gen = 0;
    if (!parse_u64_field(line + 2, UINT64_MAX, &gen)) return USAGE_HDR_INVALID;
    if (generation) *generation = gen;
    return USAGE_HDR_VALID;
}

/* .delta 只重放到同一代快照上；旧版没有代号头的增量只能配无代号旧索引（generation==0）。 */
static bool usage_delta_compatible(usage_hdr_state hdr, uint64_t delta_generation,
                                   uint64_t snapshot_generation) {
    if (hdr == USAGE_HDR_INVALID) return false;
    if (hdr == USAGE_HDR_NONE) return snapshot_generation == 0;
    return delta_generation == snapshot_generation;
}

static void usage_diag_delta_drop(const char *entry, usage_hdr_state hdr,
                                  uint64_t delta_generation, uint64_t snapshot_generation) {
    if (!afe_diagnostics()) return;
    const char *reason = hdr == USAGE_HDR_INVALID ? "invalid-header" :
                         hdr == USAGE_HDR_NONE ? "missing-header" : "generation-mismatch";
    fprintf(stderr,
            "afe usage delta drop entry=%s reason=%s delta_generation=%llu "
            "snapshot_generation=%llu\n",
            entry, reason, (unsigned long long)delta_generation,
            (unsigned long long)snapshot_generation);
}

static bool db_parse_record(afe_usage_db *db, char *line) {
    char *f[7];
    int k = 1;
    bool extra = false;
    f[0] = line;
    for (char *p = line; *p; p++) {
        if (*p != '\t') continue;
        *p = 0;
        if (k < 7) f[k++] = p + 1;
        else { extra = true; break; }
    }
    if (extra || k != 7) return false;
    if (!f[0][0] || strchr(f[0], '\r')) return false;
    int64_t mt;
    uint64_t bytes, disk, files, dirs;
    if (!parse_i64_field(f[1], &mt) ||
        !parse_u64_field(f[2], UINT64_MAX, &bytes) ||
        !parse_u64_field(f[3], UINT64_MAX, &disk) ||
        !parse_u64_field(f[4], UINT32_MAX, &files) ||
        !parse_u64_field(f[5], UINT32_MAX, &dirs))
        return false;
    if (!f[6][0] || f[6][1] || (f[6][0] != REC_COMPLETE && f[6][0] != REC_PARTIAL))
        return false;
    return db_set(db, f[0], mt, bytes, disk, (uint32_t)files, (uint32_t)dirs, (uint8_t)f[6][0]) != NULL;
}

static bool db_load(afe_usage_db *db, const char *file, uint64_t *out_bytes, bool delta,
                    int *out_ops, usage_hdr_state *out_hdr, uint64_t *out_hdr_gen) {
    db->loaded = true;
    if (out_bytes) *out_bytes = 0;
    if (out_ops) *out_ops = 0;
    if (out_hdr) *out_hdr = USAGE_HDR_NONE;
    if (out_hdr_gen) *out_hdr_gen = 0;
    FILE *fp = fopen(file, "r");
    if (!fp) return delta;
    bool compatible = !delta;
    bool saw_line = false;
    bool diag = afe_diagnostics();
    double t0 = diag ? now_ms() : 0;
    uint64_t total = 0;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, fp)) >= 0) {
        bool first_line = !saw_line;
        saw_line = true;
        total += (uint64_t)n;
        bool had_nl = n > 0 && line[n - 1] == '\n';
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (first_line) {
            uint64_t generation = 0;
            usage_hdr_state hdr = usage_header_parse(line, (size_t)n, had_nl, &generation);
            if (hdr == USAGE_HDR_NONE) {
                if (delta) compatible = usage_delta_compatible(hdr, 0, db->generation);
            } else {
                if (out_hdr) *out_hdr = hdr;
                if (out_hdr_gen) *out_hdr_gen = generation;
                if (delta) compatible = usage_delta_compatible(hdr, generation, db->generation);
                else if (hdr == USAGE_HDR_VALID) db->generation = generation;
                if (!had_nl) break;
                continue;
            }
        }
        if (!had_nl) break;                 /* 写到一半留下的残行：丢掉 */
        if (delta && !compatible) continue;
        if (delta && out_ops && (line[0] == 'I' || line[0] == 'D')) (*out_ops)++;
        if (line[0] == 'I' && line[1] == '\t') {
            const char *path = line + 2;
            if (*path && !strchr(path, '\t') && !strchr(path, '\r')) db_kill(db, path);
        }
        else if (line[0] == 'D' && line[1] == '\t') {
            (void)db_parse_record(db, line + 2);
        }
        if (db_bytes(db) > USAGE_MAX_BYTES || db->count >= USAGE_MAX_DIRS) break;
    }
    free(line);
    fclose(fp);
    if (delta && !saw_line) compatible = usage_delta_compatible(USAGE_HDR_NONE, 0, db->generation);
    if (out_bytes) *out_bytes = total;
    if (diag) afe_diag_io_read(total, now_ms() - t0);
    return compatible;
}

/* 一份 db 同一时间只代表一个根：换根先清空，免得把上一个卷的记录混进来。 */
static void db_use_root(afe_usage_db *db, const char *root, uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!db) return;
    if (db->loaded && !strcmp(db->root, root)) return;
    db_reset(db);
    db->generation = 0;
    db->delta_bytes = 0;
    db->delta_ops = 0;
    snprintf(db->root, sizeof db->root, "%s", root);
    char file[AFE_PATH_MAX], dfile[AFE_PATH_MAX];
    idx_path(root, file, sizeof file);
    delta_path(root, dfile, sizeof dfile);
    uint64_t total = 0, bytes = 0;
    (void)db_load(db, file, &bytes, false, NULL, NULL, NULL);
    total += bytes;
    int delta_ops = 0;
    usage_hdr_state delta_hdr = USAGE_HDR_NONE;
    uint64_t delta_generation = 0;
    bool delta_compatible = db_load(db, dfile, &bytes, true, &delta_ops,
                                    &delta_hdr, &delta_generation);
    total += bytes;
    db->delta_bytes = bytes;
    db->delta_ops = delta_ops;
    db->delta_pending = delta_compatible && access(dfile, F_OK) == 0;
    if (!delta_compatible) {
        usage_diag_delta_drop("load", delta_hdr, delta_generation, db->generation);
        if (unlink(dfile) == 0) (void)afe_user_data_sync_parent(dfile);
        db->delta_bytes = 0;
        db->delta_ops = 0;
    }
    if (out_bytes) *out_bytes = total;
}

static void db_reload_root(afe_usage_db *db, const char *root) {
    if (!db) return;
    db->loaded = false;
    db_use_root(db, root, NULL);
}

/* 只认完整行：返回最后一个换行之后的字节数（没有完整行时为 0）。
 * 断电留下的残行没有换行，不能原样传给下一次追加或重放。 */
static bool usage_complete_tail(int fd, off_t size, off_t *out_cut) {
    *out_cut = 0;
    if (size <= 0) return true;
    char buf[4096];
    off_t at = size;
    while (at > 0) {
        off_t want = at > (off_t)sizeof buf ? (off_t)sizeof buf : at;
        at -= want;
        if (pread(fd, buf, (size_t)want, at) != want) return false;
        for (off_t i = want - 1; i >= 0; i--) {
            if (buf[i] == '\n') {
                *out_cut = at + i + 1;
                return true;
            }
        }
    }
    return true;
}

/* 追加前把断电留下的半行截掉：.idx 是按行解析的，残行没有换行时下一条记录会粘在上面。
 *
 * ftruncate 成功是分界点：一旦它返回 0，磁盘上的文件已经改变，后面的 fsync/close 失败
 * 不能让调用方当作「还没截断」去重试——下次再进来看不到残行，也不会再 fsync。此时只记
 * 诊断并仍按截断完成返回，随后追加结束时的 fsync 会把截断和追加一起落盘；只有查找残行
 * 或 ftruncate 本身失败才返回 false，这时文件内容没有改变。 */
static bool db_truncate_partial_tail(const char *file) {
    int fd = open(file, O_RDWR);
    if (fd < 0) return errno == ENOENT;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return false;
    }
    off_t cut = 0;
    if (!usage_complete_tail(fd, st.st_size, &cut)) {
        close(fd);
        return false;
    }
    bool ok = true;
    bool truncated = false;
    if (cut < st.st_size) {
        if (ftruncate(fd, cut) == 0) {
            truncated = true;
            if (usage_test_fail("truncate-fsync") || fsync(fd) != 0) {
                if (afe_diagnostics())
                    fprintf(stderr, "afe usage truncate fsync=failed committed=1\n");
            }
        } else {
            ok = false;
        }
    }
    if (close(fd) != 0 && !truncated) ok = false;
    return ok;
}

static bool db_compact(afe_usage_db *db, const char *file, uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    char tmp[AFE_PATH_MAX + 16];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    bool diag = afe_diagnostics();
    double t0 = diag ? now_ms() : 0;
    uint64_t total = 0;
    int header = fprintf(fp, "S\t%020llu\n", (unsigned long long)db->generation);
    if (header > 0) total += (uint64_t)header;
    for (int i = 0; i < db->count; i++) {
        usage_rec *r = &db->rec[i];
        if (r->dead) continue;
        const char *path = rec_path(db, r);
        if (strchr(path, '\t') || strchr(path, '\n')) continue;
        int wrote = fprintf(fp, "D\t%s\t%lld\t%llu\t%llu\t%u\t%u\t%c\n", path, (long long)r->mtime,
                            (unsigned long long)r->bytes, (unsigned long long)r->disk, r->files,
                            r->dirs, r->flags == REC_COMPLETE ? REC_COMPLETE : REC_PARTIAL);
        if (wrote > 0) total += (uint64_t)wrote;
    }
    if (usage_test_fail("compact-write")) {
        fclose(fp);
        unlink(tmp);
        if (out_bytes) *out_bytes = total;
        if (diag) afe_diag_io_write(total, now_ms() - t0);
        return false;
    }
    bool ok = afe_user_data_end_durable(fp, file, tmp);
    if (out_bytes) *out_bytes = total;
    if (diag) afe_diag_io_write(total, now_ms() - t0);
    return ok;
}

static bool db_compact_root(afe_usage_db *db, const char *root, uint64_t *out_bytes);

static void usage_diag_full(usage_req *r, const char *reason, bool updated) {
    if (!afe_diagnostics()) return;
    fprintf(stderr,
            "afe usage full reason=%s scan_ms=%.1f load_ms=%.1f load_bytes=%llu write_ms=%.1f "
            "write_bytes=%llu compact_ms=%.1f compact_bytes=%llu total_ms=%.1f "
            "records=%d updated=%d%s\n",
            reason, r->full_scan_ms, r->full_load_ms, (unsigned long long)r->full_load_bytes,
            r->full_write_ms, (unsigned long long)r->full_write_bytes,
            r->full_compact_ms, (unsigned long long)r->full_compact_bytes,
            r->full_total_ms, r->full_records, updated ? 1 : 0,
            r->full_total_ms >= 200.0 ? " slow" : "");
    afe_diag_usage_full(reason, r->full_scan_ms, r->full_load_ms, r->full_write_ms,
                        r->full_compact_ms, r->full_total_ms, r->full_records,
                        r->full_load_bytes, r->full_write_bytes,
                        r->full_compact_bytes, updated);
}

static bool usage_compact_request(usage_req *r, const char *reason) {
    const bool diag = afe_diagnostics();
    double t0 = diag ? now_ms() : 0;
    double c0 = diag ? now_ms() : 0;
    uint64_t bytes = 0;
    bool ok = db_compact_root(r->db, r->root, &bytes);
    if (!strcmp(reason, "delta-limit")) usage_test_crash("delta-after-compact");
    r->full_compact_bytes = bytes;
    r->full_compact_ms = diag ? now_ms() - c0 : 0;
    r->full_records = db_live_count(r->db);
    r->full_total_ms = diag ? now_ms() - t0 : 0;
    r->full_updated = ok;
    usage_diag_full(r, reason, ok);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 局部刷新的增量日志（.delta）                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t len, cap;
    int ops;
    bool oom;
} usage_delta;

typedef struct {
    uint64_t write_bytes, read_bytes;
    double write_ms, read_ms;
    uint64_t bytes;
    int ops;
} delta_io;

static bool delta_reserve(usage_delta *d, size_t add) {
    if (add > SIZE_MAX - d->len - 1) { d->oom = true; return false; }
    size_t need = d->len + add + 1;
    if (need <= d->cap) return true;
    size_t cap = d->cap ? d->cap : 512;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    char *p = realloc(d->data, cap);
    if (!p) { d->oom = true; return false; }
    d->data = p;
    d->cap = cap;
    return true;
}

static void delta_add_invalid(usage_delta *d, const char *path) {
    if (!d || d->oom) return;
    if (!path || !*path || strchr(path, '\t') || strchr(path, '\n') || strchr(path, '\r')) return;
    size_t n = strlen(path);
    if (!delta_reserve(d, n + 3)) return;
    d->data[d->len++] = 'I';
    d->data[d->len++] = '\t';
    memcpy(d->data + d->len, path, n);
    d->len += n;
    d->data[d->len++] = '\n';
    d->ops++;
}

static void delta_add_record(usage_delta *d, const char *path, int64_t mtime, uint64_t bytes,
                             uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    if (!d || d->oom) return;
    if (!path || !*path || strchr(path, '\t') || strchr(path, '\n') || strchr(path, '\r')) return;
    char line[AFE_PATH_MAX + 160];
    int n = snprintf(line, sizeof line, "D\t%s\t%lld\t%llu\t%llu\t%u\t%u\t%c\n", path,
                     (long long)mtime, (unsigned long long)bytes, (unsigned long long)disk,
                     files, dirs, flags == REC_COMPLETE ? REC_COMPLETE : REC_PARTIAL);
    if (n <= 0 || (size_t)n >= sizeof line) { d->oom = true; return; }
    if (!delta_reserve(d, (size_t)n)) return;
    memcpy(d->data + d->len, line, (size_t)n);
    d->len += (size_t)n;
    d->ops++;
}

static void delta_free(usage_delta *d) {
    free(d->data);
    memset(d, 0, sizeof *d);
}

/* 只认完整行：断电留下的残行不往前传，免得下次补个换行把残行拼成完整记录 */
static bool delta_scan_tail(FILE *fp, long long *cut) {
    int fd = fileno(fp);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0) return false;
    off_t c = 0;
    if (!usage_complete_tail(fd, st.st_size, &c)) return false;
    *cut = (long long)c;
    return true;
}

/* 从流开头读快照代号头（只认第一行）；body_start 返回头部之后正文的偏移，
 * 没有合法头部时为 0，调用方从文件开头处理正文。 */
static usage_hdr_state usage_read_header(FILE *fp, uint64_t *generation, long long *body_start) {
    if (generation) *generation = 0;
    if (body_start) *body_start = 0;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n = getline(&line, &cap, fp);
    if (n < 0) {
        free(line);
        return USAGE_HDR_NONE;
    }
    bool had_nl = n > 0 && line[n - 1] == '\n';
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    usage_hdr_state hdr = usage_header_parse(line, (size_t)n, had_nl, generation);
    free(line);
    if (hdr != USAGE_HDR_VALID) {
        if (generation) *generation = 0;
        return hdr;
    }
    long long pos = ftell(fp);
    if (pos < 0) {
        if (generation) *generation = 0;
        return USAGE_HDR_INVALID;
    }
    if (body_start) *body_start = pos;
    return hdr;
}

static bool delta_copy(FILE *src, FILE *dst, long long start, long long bytes, delta_io *out) {
    if (fseek(src, start, SEEK_SET) != 0) return false;
    while (bytes > 0) {
        char buf[8192];
        size_t want = bytes > (long long)sizeof buf ? sizeof buf : (size_t)bytes;
        size_t n = fread(buf, 1, want, src);
        if (n == 0 || fwrite(buf, 1, n, dst) != n) return false;
        for (size_t i = 0; i < n; i++) if (buf[i] == '\n') out->ops++;
        out->read_bytes += n;
        out->write_bytes += n;
        out->bytes += n;
        bytes -= (long long)n;
    }
    return true;
}

static bool db_delta_write(const char *root, afe_usage_db *db, const usage_delta *d, delta_io *out) {
    memset(out, 0, sizeof *out);
    if (!d || d->oom) return false;
    char dfile[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
    delta_path(root, dfile, sizeof dfile);
    FILE *fp = afe_user_data_begin(dfile, tmp, sizeof tmp);
    if (!fp) return false;
    bool diag = afe_diagnostics();
    double r0 = diag ? now_ms() : 0;
    double w0 = r0;
    char header[64];
    int header_len = snprintf(header, sizeof header, "S\t%020llu\n",
                              (unsigned long long)db->generation);
    if (header_len <= 0 || fwrite(header, 1, (size_t)header_len, fp) != (size_t)header_len) {
        fclose(fp);
        unlink(tmp);
        return false;
    }
    out->write_bytes += (uint64_t)header_len;
    out->bytes += (uint64_t)header_len;
    FILE *old = fopen(dfile, "rb");
    bool ok = true;
    if (old) {
        uint64_t old_generation = 0;
        long long start = 0;
        usage_hdr_state hdr = usage_read_header(old, &old_generation, &start);
        bool compatible = usage_delta_compatible(hdr, old_generation, db->generation);
        if (!compatible)
            usage_diag_delta_drop("write", hdr, old_generation, db->generation);
        long long cut = 0;
        if (compatible && start >= 0 && delta_scan_tail(old, &cut) && cut >= start)
            ok = delta_copy(old, fp, start, cut - start, out);
        fclose(old);
        if (!ok) {
            fclose(fp);
            unlink(tmp);
            return false;
        }
    }
    if (diag) {
        out->read_ms = now_ms() - r0;
        w0 = now_ms();
    }
    if (d->len) {
        if (fwrite(d->data, 1, d->len, fp) != d->len) {
            fclose(fp);
            unlink(tmp);
            return false;
        }
        out->write_bytes += d->len;
        out->bytes += d->len;
        out->ops += d->ops;
    }
    ok = afe_user_data_end_durable(fp, dfile, tmp);
    if (ok) {
        db->delta_bytes = out->bytes;
        db->delta_ops = out->ops;
    }
    if (diag) {
        out->write_ms = now_ms() - w0;
        if (out->read_bytes) afe_diag_io_read(out->read_bytes, out->read_ms);
        if (out->write_bytes) afe_diag_io_write(out->write_bytes, out->write_ms);
    }
    return ok;
}

static bool db_delta_remove(const char *root) {
    char dfile[AFE_PATH_MAX];
    delta_path(root, dfile, sizeof dfile);
    if (unlink(dfile) != 0) return errno == ENOENT;
    return afe_user_data_sync_parent(dfile);
}

static bool db_delta_limit_hit(const afe_usage_db *db) {
    uint64_t max_bytes = USAGE_DELTA_MAX_BYTES;
    int max_ops = USAGE_DELTA_MAX_OPS;
    if (getenv("AFE_SELFTEST")) {
        const char *bytes = getenv("AFE_USAGE_TEST_DELTA_MAX_BYTES");
        if (bytes && *bytes) {
            char *end = NULL;
            unsigned long long v = strtoull(bytes, &end, 10);
            if (end && *end == 0 && v > 0) max_bytes = (uint64_t)v;
        }
        const char *ops = getenv("AFE_USAGE_TEST_DELTA_MAX_OPS");
        if (ops && atoi(ops) > 0) max_ops = atoi(ops);
    }
    return db->delta_bytes >= max_bytes || db->delta_ops >= max_ops;
}

static bool db_sync_delta_parent(const char *dfile) {
    if (usage_test_fail("delta-sync-parent")) return false;
    return afe_user_data_sync_parent(dfile);
}

/* 非全量重扫要在 .idx 后面接着追加；先把还没并回去的 .delta 原样追加到 .idx 再删掉。
 * 中途断电时 .delta 还在，重放一遍是幂等的。 */
static bool db_delta_fold(const char *root, afe_usage_db *db, delta_io *out) {
    memset(out, 0, sizeof *out);
    char file[AFE_PATH_MAX], dfile[AFE_PATH_MAX];
    idx_path(root, file, sizeof file);
    delta_path(root, dfile, sizeof dfile);
    FILE *src = fopen(dfile, "rb");
    if (!src) {
        /* 上次 unlink 成功但目录同步失败时重试：.delta 已不在，也要确认删除已持久化 */
        return errno == ENOENT ? db_sync_delta_parent(dfile) : false;
    }
    uint64_t delta_generation = 0;
    long long start = 0;
    usage_hdr_state hdr = usage_read_header(src, &delta_generation, &start);
    if (!usage_delta_compatible(hdr, delta_generation, db->generation)) {
        fclose(src);
        usage_diag_delta_drop("fold", hdr, delta_generation, db->generation);
        if (unlink(dfile) == 0) (void)afe_user_data_sync_parent(dfile);
        /* 内存里的记录可能来自刚被丢弃的旧增量；按磁盘上的 .idx 重新加载，
         * 避免把旧代际的数据再压回索引。 */
        db_reload_root(db, root);
        return true;
    }
    if (!db_truncate_partial_tail(file)) { fclose(src); return false; }
    FILE *dst = fopen(file, "ab");
    if (!dst) { fclose(src); return false; }
    bool diag = afe_diagnostics();
    double r0 = diag ? now_ms() : 0;
    long long cut = 0;
    bool ok = start >= 0 && delta_scan_tail(src, &cut) && cut >= start &&
              delta_copy(src, dst, start, cut - start, out);
    if (diag) out->read_ms = now_ms() - r0;
    double w0 = diag ? now_ms() : 0;
    if (fflush(dst) != 0 || fsync(fileno(dst)) != 0) ok = false;
    if (fclose(dst) != 0) ok = false;
    if (fclose(src) != 0) ok = false;
    if (diag) {
        out->write_ms = now_ms() - w0;
        if (out->read_bytes) afe_diag_io_read(out->read_bytes, out->read_ms);
        if (out->write_bytes) afe_diag_io_write(out->write_bytes, out->write_ms);
    }
    if (!ok) return false;
    if (unlink(dfile) != 0 && errno != ENOENT) return false;
    return db_sync_delta_parent(dfile);
}

/* ------------------------------------------------------------------ */
/* 硬链接去重（只收 st_nlink > 1 的文件）                               */
/* ------------------------------------------------------------------ */

static uint64_t ino_hash(uint64_t dev, uint64_t ino) {
    uint64_t h = dev * 1099511628211ull ^ ino;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

static bool ino_seen(usage_ino_set *s, uint64_t dev, uint64_t ino) {
    if (s->capped) return false;
    if (!s->cap) {
        s->cap = 1u << 16;
        s->key = calloc(s->cap, sizeof *s->key);
        if (!s->key) { s->capped = true; return false; }
    }
    if ((s->count + 1) * 10 >= s->cap * 7) {
        if (s->cap >= (1u << 20)) { s->capped = true; return false; }
        size_t cap = s->cap * 2;
        usage_ino *n = calloc(cap, sizeof *n);
        if (!n) { s->capped = true; return false; }
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->key[i].dev && !s->key[i].ino) continue;
            size_t at = (size_t)ino_hash(s->key[i].dev, s->key[i].ino) & (cap - 1);
            while (n[at].dev || n[at].ino) at = (at + 1) & (cap - 1);
            n[at] = s->key[i];
        }
        free(s->key);
        s->key = n;
        s->cap = cap;
    }
    size_t at = (size_t)ino_hash(dev, ino) & (s->cap - 1);
    for (size_t n = 0; n < s->cap; n++) {
        usage_ino *k = &s->key[at];
        if (!k->dev && !k->ino) { k->dev = dev; k->ino = ino; s->count++; return false; }
        if (k->dev == dev && k->ino == ino) return true;
        at = (at + 1) & (s->cap - 1);
    }
    return false;
}

static void ino_free(usage_ino_set *s) { free(s->key); memset(s, 0, sizeof *s); }

/* ------------------------------------------------------------------ */
/* 扫描                                                                */
/* ------------------------------------------------------------------ */

static bool scan_is_stopped(const usage_scan *c) {
    return __atomic_load_n(&c->stop, __ATOMIC_RELAXED) != 0;
}

static void scan_stop_locked(usage_scan *c) {
    __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
}

static void scan_write_locked(usage_scan *c, const char *path, int64_t mtime, uint64_t bytes,
                              uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    usage_req *r = c->r;
    if (db_live_count(c->db) >= USAGE_MAX_DIRS || db_bytes(c->db) >= USAGE_MAX_BYTES) {
        r->too_big = true;
        scan_stop_locked(c);
        return;
    }
    if (!db_set(c->db, path, mtime, bytes, disk, files, dirs, flags)) r->failed = true;
    if (strchr(path, '\t') || strchr(path, '\n')) { r->unreadable++; return; }
    if (!c->out) return;
    double w0 = c->diag ? now_ms() : 0;
    int wrote = fprintf(c->out, "D\t%s\t%lld\t%llu\t%llu\t%u\t%u\t%c\n", path, (long long)mtime,
                        (unsigned long long)bytes, (unsigned long long)disk, files, dirs, flags);
    if (c->diag) {
        if (wrote > 0) c->diag_bytes += (uint64_t)wrote;
        c->diag_write_ms += now_ms() - w0;
    }
    c->written++;
    if (ferror(c->out) || ftell(c->out) > (long)USAGE_MAX_BYTES) {
        r->too_big = true;
        scan_stop_locked(c);
    }
}

static void scan_invalidate_locked(usage_scan *c, const char *path) {
    usage_req *r = c->r;
    if (!c->db || !db_find(c->db, path)) return;
    db_kill(c->db, path);
    if (!c->out) return;
    double w0 = c->diag ? now_ms() : 0;
    int wrote = fprintf(c->out, "I\t%s\n", path);
    if (c->diag) {
        if (wrote > 0) c->diag_bytes += (uint64_t)wrote;
        c->diag_write_ms += now_ms() - w0;
    }
    if (ferror(c->out)) {
        r->failed = true;
        scan_stop_locked(c);
        return;
    }
    double f0 = c->diag ? now_ms() : 0;
    fflush(c->out);                         /* 作废先落盘：崩了以后父目录一定要再进 */
    if (c->diag) c->diag_write_ms += now_ms() - f0;
    if (ferror(c->out)) { r->failed = true; scan_stop_locked(c); }
}

static void scan_flush_locked(usage_scan *c, bool force) {
    if (!c->out) return;
    double t = now_ms();
    if (force || c->written >= USAGE_FLUSH_RECORDS || t - c->last_flush >= USAGE_FLUSH_MS) {
        double w0 = c->diag ? now_ms() : 0;
        fflush(c->out);
        if (c->diag) c->diag_write_ms += now_ms() - w0;
        c->written = 0;
        c->last_flush = t;
    }
}

static void scan_flush(usage_scan *c, bool force) {
    pthread_mutex_lock(&c->lock);
    scan_flush_locked(c, force);
    pthread_mutex_unlock(&c->lock);
}

static void scan_report(usage_scan *c, uint64_t *bytes, int *items) {
    if (*items) {
        afe_job_add(c->j, *bytes, *items);
        *bytes = 0;
        *items = 0;
        afe_usage *u = &c->r->a->usage;
        if (__atomic_load_n(&u->dbg_hold_progress, __ATOMIC_RELAXED)) {
            int held = 0;
            if (__atomic_compare_exchange_n(&u->dbg_held, &held, 1, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                /* 自测：停在检查点上等驱动发出取消；有上限，驱动异常时不把进程挂住。 */
                for (int i = 0; i < 2000 && !afe_job_cancelled(c->j); i++) usleep(1000);
            }
        }
    }
}

static void scan_set_why(usage_scan *c, const char *why) {
    usage_req *r = c->r;
    pthread_mutex_lock(&c->lock);
    if (!r->why[0]) snprintf(r->why, sizeof r->why, "%s", why);
    pthread_mutex_unlock(&c->lock);
}

static bool scan_limits_ok(usage_scan *c) {
    if (!afe_job_pause_point(c->j)) { scan_set_why(c, "cancelled"); return false; }
    return true;
}

static bool scan_claim_window_check(usage_scan *c) {
    int cur = __atomic_load_n(&c->limits_entries, __ATOMIC_RELAXED);
    while (cur >= USAGE_BATCH) {
        if (__atomic_compare_exchange_n(&c->limits_entries, &cur, cur - USAGE_BATCH, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

/* 窗口/电源/空闲门限：查系统状态比看取消标志贵，按处理过的条目数节流。 */
static bool scan_window_ok(usage_scan *c) {
    usage_req *r = c->r;
    if (r->manual) return true;
    if (__atomic_exchange_n(&c->window_busy, 1, __ATOMIC_ACQUIRE)) return true;
    bool ok = true;
    int minute = 0;
    local_now(&minute, NULL);
    if (!inside_window(r->start_min, r->end_min, minute)) {
        scan_set_why(c, "window");
        ok = false;
    } else if (!usage_power_ok()) {
        scan_set_why(c, "battery");
        ok = false;
    } else if (r->idle_sec > 0) {
        int64_t idle = usage_idle_ms(r->a);
        if (idle < (int64_t)r->idle_sec * 1000) {
            scan_set_why(c, "user");
            ok = false;
        }
    }
    __atomic_store_n(&c->window_busy, 0, __ATOMIC_RELEASE);
    return ok;
}

static bool scan_limits_full(usage_scan *c) {
    return scan_limits_ok(c) && scan_window_ok(c);
}

static bool path_under(const char *path, const char *root);
static void scan_prepare(usage_scan *c) {
    usage_req *r = c->r;
    errno = 0;
    if (!scan_limits_full(c)) r->stopped = true;
}

static usage_task *usage_task_new(usage_task *parent, const char *path, size_t len,
                                  int64_t mtime, int level) {
    usage_task *t = calloc(1, sizeof *t + len + 1);
    if (!t) return NULL;
    memcpy(t->path, path, len);
    t->path[len] = 0;
    t->path_len = len;
    t->mtime = mtime;
    t->parent = parent;
    t->level = level;
    return t;
}

/* 子目录扫完（或中止）以后写自己的记录、把总量加到父目录，父目录的子项也齐了就继续往上收。
 * 调用方持有 c->lock。 */
static void usage_task_complete_locked(usage_scan *c, usage_task *t) {
    usage_task *p = t->parent;
    if (!t->aborted && !scan_is_stopped(c)) {
        uint8_t flags = t->incomplete ? REC_PARTIAL : REC_COMPLETE;
        scan_write_locked(c, t->path, t->mtime, t->bytes, t->disk, t->files, t->dirs, flags);
    }
    if (p) {
        if (!t->aborted) {
            p->bytes += t->bytes;
            p->disk += t->disk;
            p->files += t->files;
            p->dirs += t->dirs;
        }
        if (t->incomplete || t->aborted) p->incomplete = true;
        p->pending--;
    }
    free(t);
    if (p && p->entries_done && p->pending == 0) usage_task_complete_locked(c, p);
}

static void usage_task_abort(usage_scan *c, usage_task *t) {
    pthread_mutex_lock(&c->lock);
    t->aborted = true;
    t->entries_done = true;
    if (t->pending == 0) usage_task_complete_locked(c, t);
    pthread_mutex_unlock(&c->lock);
}

static void usage_task_run(void *ctx, void *arg) {
    usage_scan *c = ctx;
    usage_req *r = c->r;
    usage_task *t = arg;

    if (scan_is_stopped(c)) { usage_task_abort(c, t); return; }
    if (!scan_limits_ok(c)) {
        __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
        usage_task_abort(c, t);
        return;
    }
    if (scan_claim_window_check(c)) {
        usleep(r->fast ? 1000 : 4000);   /* 测试里也留一个短检查点，别把界面挤掉 */
        if (!scan_window_ok(c)) {
            __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
            usage_task_abort(c, t);
            return;
        }
    }

    afe_dir_iter *it = afe_dir_iter_open(t->path);
    if (!it) {
        int err = errno;
        pthread_mutex_lock(&c->lock);
        if (!t->parent) {
            r->failed = true;
            if (!r->err) r->err = err;
            scan_stop_locked(c);
        }
        t->incomplete = true;
        t->entries_done = true;
        if (t->pending == 0) usage_task_complete_locked(c, t);
        pthread_mutex_unlock(&c->lock);
        return;
    }
    __atomic_add_fetch(&r->open_calls, 1, __ATOMIC_RELAXED);

    int dfd = afe_dir_iter_dirfd(it);
    char child[AFE_PATH_MAX];
    uint64_t own_bytes = 0, own_disk = 0;
    uint32_t own_files = 0, own_dirs = 0;
    bool own_incomplete = false;
    int seen = 0;
    uint64_t pend_bytes = 0;
    int pend_items = 0;

    for (;;) {
        if (scan_is_stopped(c)) { t->aborted = true; break; }
        afe_dirent_meta m;
        afe_iter_status status = afe_dir_iter_next(it, &m);
        if (status == AFE_ITER_END) break;
        if (status == AFE_ITER_ERROR) { own_incomplete = true; break; }

        const char *nm = m.name;
        size_t nl = m.name_len;
        /* 默认范围是整盘：外置卷、网络卷都挂在 /Volumes 下面，默认不跟进去；
         * 用户要盯的话，把那个卷加成重点对象（这时 root 不是 /，照常扫） */
        if (!strcmp(r->root, "/") && t->level == 0 && !strcmp(nm, "Volumes")) continue;
        size_t slash = t->path_len == 1 && t->path[0] == '/' ? 0 : 1;
        if (t->path_len + slash + nl >= sizeof child) { own_incomplete = true; continue; }
        memcpy(child, t->path, t->path_len);
        if (slash) child[t->path_len] = '/';
        memcpy(child + t->path_len + slash, nm, nl);
        child[t->path_len + slash + nl] = 0;
        size_t child_len = t->path_len + slash + nl;
        seen++;

        bool bulk_ok = m.from_bulk && m.valid && m.err == 0;
        if (bulk_ok && !S_ISDIR(m.mode) &&
            (!m.has_size || !m.has_alloc || !m.has_nlink || !m.has_identity))
            bulk_ok = false;
        struct stat st;
        bool have = false;
        bool is_dir = false;
        int64_t mt = -1;
        uint64_t fsize = 0, falloc = 0, fdev = 0, fino = 0;
        uint32_t fnlink = 1;
        if (bulk_ok) {
            have = true;
            is_dir = S_ISDIR(m.mode);
            mt = m.mtime_sec * 1000000000LL + m.mtime_nsec;
            fsize = m.size;
            falloc = m.alloc;
            fdev = m.dev;
            fino = m.ino;
            fnlink = m.nlink;
        } else if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            have = true;
            is_dir = S_ISDIR(st.st_mode);
            mt = mtime_ns(&st);
            fsize = (uint64_t)st.st_size;
            falloc = (uint64_t)st.st_blocks * 512;
            fdev = (uint64_t)st.st_dev;
            fino = (uint64_t)st.st_ino;
            fnlink = (uint32_t)st.st_nlink;
        } else {
            is_dir = S_ISDIR(m.mode) || m.objtype == AFE_OBJ_DIR;
        }

        if (is_dir) {
            own_dirs++;
            bool hit = false;
            if (!r->force_full) {
                pthread_mutex_lock(&c->lock);
                usage_rec *rec = db_find(c->db, child);
                if (rec && rec->mtime == mt && rec->flags == REC_COMPLETE) {
                    own_bytes += rec->bytes;
                    own_disk += rec->disk;
                    own_files += rec->files;
                    own_dirs += rec->dirs;
                    r->skip_calls++;
                    pend_items++;
                    hit = true;
                }
                pthread_mutex_unlock(&c->lock);
            }
            if (hit) {
                /* 整棵子树直接用缓存总量 */
            } else {
                if (!have) own_incomplete = true;
                if (t->level + 1 >= USAGE_MAX_DEPTH) {
                    own_incomplete = true;
                    pthread_mutex_lock(&c->lock);
                    scan_write_locked(c, child, mt, 0, 0, 0, 0, REC_PARTIAL);
                    pthread_mutex_unlock(&c->lock);
                } else {
                    usage_task *ct = NULL;
                    pthread_mutex_lock(&c->lock);
                    if (scan_is_stopped(c)) {
                        t->aborted = true;
                        pthread_mutex_unlock(&c->lock);
                        break;
                    }
                    ct = usage_task_new(t, child, child_len, mt, t->level + 1);
                    if (!ct) {
                        r->failed = true;
                        if (!r->err) r->err = ENOMEM;
                        scan_stop_locked(c);
                        own_incomplete = true;
                    } else {
                        scan_invalidate_locked(c, child);
                        t->pending++;
                    }
                    pthread_mutex_unlock(&c->lock);
                    if (ct && (!c->pool || !afe_pool_submit(c->pool, ct))) usage_task_run(c, ct);
                }
            }
        } else {
            if (!have) { own_incomplete = true; continue; }
            bool counted = true;
            if (fnlink > 1) {
                pthread_mutex_lock(&c->lock);
                if (ino_seen(&c->inos, fdev, fino)) counted = false;
                pthread_mutex_unlock(&c->lock);
            }
            if (counted) {
                own_files++;
                own_bytes += fsize;
                own_disk += falloc;
                pend_bytes += fsize;
            }
            pend_items++;
        }

        if (seen % USAGE_BATCH == 0) {
            scan_report(c, &pend_bytes, &pend_items);
            pthread_mutex_lock(&c->lock);
            scan_flush_locked(c, false);
            pthread_mutex_unlock(&c->lock);
            usleep(r->fast ? 1000 : 4000);   /* 每批让出一次，保持后台优先级 */
            if (!scan_limits_full(c)) {
                __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
                t->aborted = true;
                break;
            }
        }
    }
    afe_dir_iter_close(it);
    scan_report(c, &pend_bytes, &pend_items);
    if (seen) __atomic_add_fetch(&c->limits_entries, seen, __ATOMIC_RELAXED);

    pthread_mutex_lock(&c->lock);
    if (!t->aborted) {
        t->bytes += own_bytes;
        t->disk += own_disk;
        t->files += own_files;
        t->dirs += own_dirs;
        if (own_incomplete) t->incomplete = true;
    }
    t->entries_done = true;
    if (t->pending == 0) usage_task_complete_locked(c, t);
    scan_flush_locked(c, false);
    pthread_mutex_unlock(&c->lock);
}

static void scan_walk(usage_scan *c, int64_t root_mtime) {
    usage_req *r = c->r;
    c->pool = afe_pool_new(c, usage_task_run, USAGE_WORKERS, USAGE_QUEUE_CAP);
    usage_task *root = usage_task_new(NULL, c->path, strlen(c->path), root_mtime, 0);
    if (!root) {
        pthread_mutex_lock(&c->lock);
        r->failed = true;
        r->err = ENOMEM;
        scan_stop_locked(c);
        pthread_mutex_unlock(&c->lock);
        if (c->pool) { afe_pool_free(c->pool); c->pool = NULL; }
        return;
    }
    if (c->pool) {
        afe_pool_run(c->pool, root);
        afe_pool_free(c->pool);
        c->pool = NULL;
    } else {
        usage_task_run(c, root);
    }
    if (!scan_is_stopped(c)) {
        /* 根记录已经写进 db；从根记录取回来当这一趟的结果 */
        const char *root = c->path;
        char root2[AFE_PATH_MAX];
        snprintf(root2, sizeof root2, "%s", r->root);
        usage_rec *rec = db_find(c->db, r->partial ? root : root2);
        if (rec) {
            r->bytes = rec->bytes;
            r->disk = rec->disk;
            r->files = rec->files;
            r->dirs = rec->dirs;
            r->unreadable += rec->flags == REC_COMPLETE ? 0u : 1u;
            r->finished = true;
        } else {
            (void)root;
            r->failed = true;
            r->err = EIO;
        }
    }
}

static void partial_index_update(usage_req *r, afe_usage_db *db, usage_delta *delta) {
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s", r->path);
    size_t root_len = strlen(r->root);
    if (root_len == 0 || !path_under(path, r->root) || strlen(path) <= root_len) return;
    while (strcmp(path, r->root) != 0) {
        char *slash = strrchr(path, '/');
        if (!slash) break;
        if (slash == path) path[1] = 0;
        else *slash = 0;
        usage_rec *rec = db_find(db, path);
        if (!rec) continue;
        rec->bytes = (uint64_t)((int64_t)rec->bytes + (int64_t)r->bytes - (int64_t)r->old_bytes);
        rec->disk = (uint64_t)((int64_t)rec->disk + (int64_t)r->disk - (int64_t)r->old_disk);
        rec->files = (uint32_t)((int64_t)rec->files + (int64_t)r->files - (int64_t)r->old_files);
        rec->dirs = (uint32_t)((int64_t)rec->dirs + (int64_t)r->dirs - (int64_t)r->old_dirs);
        delta_add_record(delta, path, rec->mtime, rec->bytes, rec->disk, rec->files, rec->dirs, rec->flags);
    }
}

/* 用按路径排序的 treap 只找目标子树里的旧记录，不再遍历整份索引。
 * 返回 0 成功、1 内存失败、2 超过目录/字节上限。 */
static int partial_merge_subtree(afe_usage_db *shared, afe_usage_db *sub, const char *target,
                                 usage_delta *delta) {
    if (!shared || !sub || !delta) return 1;
    db_idx_vec old = {0};
    if (strcmp(target, "/") != 0) {
        usage_rec *exact = db_find(shared, target);
        if (exact) db_vec_push(&old, (int)(exact - shared->rec));
    }
    char prefix[AFE_PATH_MAX];
    int pn = snprintf(prefix, sizeof prefix, "%s%s", strcmp(target, "/") ? target : "", "/");
    if (pn <= 0 || (size_t)pn >= sizeof prefix) { free(old.v); return 1; }
    db_tree_collect_prefix(shared, shared->tree_root, prefix, (size_t)pn, &old);
    if (old.oom) { free(old.v); return 1; }
    int old_live = 0;
    for (int i = 0; i < old.n; i++)
        if (!shared->rec[old.v[i]].dead) old_live++;
    int sub_live = db_live_count(sub);
    if (shared->live_count - old_live + sub_live > USAGE_MAX_DIRS ||
        db_bytes(shared) + sub->arena_len + (size_t)sub_live * sizeof(usage_rec) > USAGE_MAX_BYTES) {
        free(old.v);
        return 2;
    }
    for (int i = 0; i < old.n; i++) {
        int idx = old.v[i];
        usage_rec *rec = &shared->rec[idx];
        if (rec->dead) continue;
        delta_add_invalid(delta, rec_path(shared, rec));
        db_kill_idx(shared, idx);
    }
    for (int i = 0; i < sub->count; i++) {
        usage_rec *rec = &sub->rec[i];
        if (rec->dead) continue;
        const char *path = rec_path(sub, rec);
        delta_add_record(delta, path, rec->mtime, rec->bytes, rec->disk,
                         rec->files, rec->dirs, rec->flags);
        if (!db_set(shared, path, rec->mtime, rec->bytes, rec->disk,
                    rec->files, rec->dirs, rec->flags)) {
            free(old.v);
            return 1;
        }
    }
    free(old.v);
    return delta->oom ? 1 : 0;
}

static bool partial_save_index(usage_req *r, afe_usage_db *db, usage_delta *delta) {
    const bool diag = afe_diagnostics();
    double all0 = diag ? now_ms() : 0;
    r->partial_write_bytes = 0;
    r->partial_read_bytes = 0;
    r->partial_write_ms = 0;
    r->partial_read_ms = 0;
    r->partial_compact_ms = 0;
    r->partial_load_ms = 0;
    delta_io io;
    if (!db_delta_write(r->root, db, delta, &io)) {
        r->partial_total_ms = diag ? now_ms() - all0 : 0;
        return false;
    }
    r->partial_write_bytes = io.write_bytes;
    r->partial_read_bytes = io.read_bytes;
    r->partial_write_ms = io.write_ms;
    r->partial_read_ms = io.read_ms;
    usage_rec *rootrec = db_find(db, r->root);
    if (!rootrec) {
        r->partial_total_ms = diag ? now_ms() - all0 : 0;
        return false;
    }
    r->partial_records = db_live_count(db);
    r->meta.bytes = rootrec->bytes;
    r->meta.disk = rootrec->disk;
    r->meta.files = rootrec->files;
    r->meta.dirs = rootrec->dirs;
    r->meta.incomplete = rootrec->flags != REC_COMPLETE;
    struct statvfs vfs;
    if (statvfs(r->root, &vfs) == 0) {
        r->meta.space_total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
        r->meta.space_free = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
    }
    r->meta.present = true;
    if (!strcmp(r->path, r->root)) {
        r->meta.last_complete = now_sec();
        r->meta.last_full = r->meta.last_complete;
        r->meta.dirty = false;
    }
    db->delta_pending = true;
    bool saved = meta_save(r->root, &r->meta);
    r->delta_bytes = db->delta_bytes;
    r->delta_ops = db->delta_ops;
    usage_test_crash("delta-saved");
    if (saved && db_delta_limit_hit(db)) {
        double c0 = diag ? now_ms() : 0;
        usage_test_crash("delta-before-compact");
        r->delta_compacted = usage_compact_request(r, "delta-limit");
        if (!r->delta_compacted) r->compact_failed = true;
        if (diag) r->partial_compact_ms = now_ms() - c0;
    }
    r->partial_total_ms = diag ? now_ms() - all0 : 0;
    return saved;
}

static void partial_scan(usage_req *r, afe_job *j) {
    double t0 = now_ms();
    usage_scan c;
    memset(&c, 0, sizeof c);
    pthread_mutex_init(&c.lock, NULL);
    afe_usage_db *sub = NULL;
    bool is_dir = false;
    c.r = r;
    c.j = j;
    if (!r->db) { r->db = db_new(); r->db_owned = true; }
    if (!r->db) { r->failed = true; r->err = ENOMEM; goto out; }
    scan_prepare(&c);
    if (r->stopped) goto out;
    db_use_root(r->db, r->root, NULL);
    snprintf(c.path, sizeof c.path, "%s", r->path);
    size_t n = strlen(c.path);
    while (n > 1 && c.path[n - 1] == '/') c.path[--n] = 0;
    snprintf(r->path, sizeof r->path, "%s", c.path);
    {
        usage_rec *oldrec = db_find(r->db, c.path);
        if (oldrec) {
            r->old_bytes = oldrec->bytes;
            r->old_disk = oldrec->disk;
            r->old_files = oldrec->files;
            r->old_dirs = oldrec->dirs;
        }
    }

    struct stat st;
    if (lstat(c.path, &st) != 0) {
        r->failed = true;
        r->err = errno ? errno : ENOTDIR;
        goto out;
    }
    if (!S_ISDIR(st.st_mode)) {
        r->bytes = (uint64_t)st.st_size;
        r->disk = (uint64_t)st.st_blocks * 512;
        r->files = 1;
        r->dirs = 0;
        r->unreadable = 0;
        r->finished = true;
        goto out;
    }
    is_dir = true;
    sub = db_new();
    if (!sub) {
        r->failed = true;
        r->err = ENOMEM;
        goto out;
    }
    c.db = sub;
    scan_walk(&c, mtime_ns(&st));

out:
    if (scan_is_stopped(&c)) r->stopped = true;
    r->records = c.db ? db_live_count(c.db) : 0;
    r->scan_ms = now_ms() - t0;
    ino_free(&c.inos);
    if (r->finished && !r->stopped && !r->failed) {
        usage_delta delta = {0};
        bool merged = true;
        const bool diag = afe_diagnostics();
        double m0 = diag ? now_ms() : 0;
        if (is_dir) {
            int rc = partial_merge_subtree(r->db, sub, r->path, &delta);
            if (rc != 0) {
                r->failed = true;
                r->err = rc == 2 ? EOVERFLOW : ENOMEM;
                if (rc == 2) r->too_big = true;
                merged = false;
            }
        } else {
            /* 目标不再是目录：旧的目录记录和替换前留下的子目录记录一起作废 */
            char prefix[AFE_PATH_MAX];
            int pn = snprintf(prefix, sizeof prefix, "%s/", r->path);
            if (pn > 0 && (size_t)pn < sizeof prefix) {
                db_idx_vec stale = {0};
                db_tree_collect_prefix(r->db, r->db->tree_root, prefix, (size_t)pn, &stale);
                for (int i = 0; i < stale.n; i++) {
                    usage_rec *stale_rec = &r->db->rec[stale.v[i]];
                    if (stale_rec->dead) continue;
                    delta_add_invalid(&delta, rec_path(r->db, stale_rec));
                    db_kill_idx(r->db, stale.v[i]);
                }
                free(stale.v);
            }
            usage_rec *oldrec = db_find(r->db, r->path);
            if (oldrec) {
                delta_add_invalid(&delta, r->path);
                db_kill_idx(r->db, (int)(oldrec - r->db->rec));
            }
        }
        if (merged) {
            partial_index_update(r, r->db, &delta);
            if (delta.oom) {
                r->failed = true;
                r->err = ENOMEM;
                merged = false;
            }
            r->partial_merge_ms = diag ? now_ms() - m0 : 0;
            r->partial_scan_ms = r->scan_ms;
            r->partial_scanned = r->records;
            if (merged && partial_save_index(r, r->db, &delta)) r->index_updated = true;
            else {
                r->failed = true;
                if (!r->err) r->err = EIO;
            }
            r->partial_updated = r->index_updated ? 1 : 0;
            if (diag) {
                r->partial_total_ms = now_ms() - t0;
                fprintf(stderr,
                        "afe usage partial scan_ms=%.1f merge_ms=%.1f write_ms=%.1f read_ms=%.1f "
                        "compact_ms=%.1f load_ms=%.1f total_ms=%.1f scanned=%d records=%d "
                        "bytes=%llu read_bytes=%llu updated=%d%s\n",
                        r->partial_scan_ms, r->partial_merge_ms, r->partial_write_ms,
                        r->partial_read_ms, r->partial_compact_ms, r->partial_load_ms,
                        r->partial_total_ms, r->partial_scanned, r->partial_records,
                        (unsigned long long)r->partial_write_bytes,
                        (unsigned long long)r->partial_read_bytes, r->partial_updated,
                        r->partial_total_ms >= 200.0 ? " slow" : "");
                afe_diag_usage_partial(r->partial_scan_ms, r->partial_merge_ms,
                                       r->partial_write_ms, r->partial_read_ms,
                                       r->partial_compact_ms, r->partial_load_ms,
                                       r->partial_total_ms, r->partial_scanned,
                                       r->partial_records, r->partial_write_bytes,
                                       r->partial_read_bytes, r->partial_updated != 0);
            }
        }
        delta_free(&delta);
        if (!r->index_updated) {
            db_reload_root(r->db, r->root);
        }
    }
    usage_db_free(sub);
    pthread_mutex_destroy(&c.lock);
}

void usage_scan_run(usage_req *r, afe_job *j) {
    if (r->partial) {
        partial_scan(r, j);
        return;
    }
    double t0 = now_ms();
    usage_scan c;
    memset(&c, 0, sizeof c);
    pthread_mutex_init(&c.lock, NULL);
    c.r = r;
    c.j = j;
    const bool diag = afe_diagnostics();
    c.diag = diag;
    if (!r->db) { r->db = db_new(); r->db_owned = true; }
    if (!r->db) { r->failed = true; r->err = ENOMEM; goto out; }
    scan_prepare(&c);
    if (r->stopped) goto out;
    {
        uint64_t loaded = 0;
        double l0 = diag ? now_ms() : 0;
        db_use_root(r->db, r->root, &loaded);
        r->full_load_bytes += loaded;
        if (diag) r->full_load_ms += now_ms() - l0;
    }
    c.db = r->db;
    snprintf(c.path, sizeof c.path, "%s", r->root);
    size_t n = strlen(c.path);
    while (n > 1 && c.path[n - 1] == '/') c.path[--n] = 0;
    snprintf(r->path, sizeof r->path, "%s", c.path);
    c.last_flush = now_ms();

    usage_rec *cached = NULL;
    struct stat st;
    int64_t mt = -1;
    if (lstat(c.path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        r->failed = true;
        r->err = errno ? errno : ENOTDIR;
        goto out;
    }
    mt = mtime_ns(&st);
    if (r->meta.dirty) r->force_full = true;
    if (!r->force_full) cached = db_find(c.db, c.path);
    if (cached && cached->mtime == mt && cached->flags == REC_COMPLETE) {
        r->bytes = cached->bytes;
        r->disk = cached->disk;
        r->files = cached->files;
        r->dirs = cached->dirs;
        r->unreadable = 0;
        r->skip_calls = 1;
        r->finished = true;
        goto out;
    }

    {
        char dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
        usage_dir_path(dir, sizeof dir);
        (void)mkdir(dir, 0700);
        idx_path(r->root, file, sizeof file);
        if (r->force_full) {
            /* 新快照先在内存里扫完，提交时再由 db_compact 写独立临时文件原子替换；
             * 提交前不删旧增量、不截断旧索引。 */
            db_reset(c.db);
        } else {
            if (r->db->delta_pending) {
                /* 非全量重扫在 .idx 后面追加：先把 .delta 并进 .idx，避免它以后再覆盖新记录 */
                delta_io dio;
                if (!db_delta_fold(r->root, r->db, &dio)) {
                    r->failed = true;
                    r->err = EIO;
                    goto out;
                }
                r->full_load_bytes += dio.read_bytes;
                r->full_write_bytes += dio.write_bytes;
                if (diag) {
                    r->full_load_ms += dio.read_ms;
                    r->full_write_ms += dio.write_ms;
                }
                r->db->delta_pending = false;
                r->db->delta_bytes = 0;
                r->db->delta_ops = 0;
            }
            if (!db_truncate_partial_tail(file)) {
                r->failed = true;
                r->err = EIO;
                goto out;
            }
            c.out = fopen(file, "a");
            if (!c.out) {
                r->failed = true;
                r->err = errno;
                goto out;
            }
            usage_test_crash("scan-after-fold");
        }
        c.last_flush = now_ms();
    }

    scan_walk(&c, mt);
    if (scan_is_stopped(&c)) r->stopped = true;
    if (r->too_big) r->stopped = true;
    scan_flush(&c, true);
    if (c.out) {
        double w0 = c.diag ? now_ms() : 0;
        if (fsync(fileno(c.out)) != 0) r->failed = true;
        fclose(c.out);
        c.out = NULL;
        if (c.diag) {
            c.diag_write_ms += now_ms() - w0;
            if (c.diag_bytes) afe_diag_io_write(c.diag_bytes, c.diag_write_ms);
        }
        r->full_write_bytes += c.diag_bytes;
        r->full_write_ms += c.diag_write_ms;
    }

out:
    if (c.out) fclose(c.out);
    if (scan_is_stopped(&c)) r->stopped = true;
    if (r->too_big) r->stopped = true;
    if (r->too_big) {
        r->meta.incomplete = true;
        if (r->meta.last_complete > 0 && !meta_save(r->root, &r->meta)) r->failed = true;
    }
    r->records = c.db ? db_live_count(c.db) : 0;
    r->scan_ms = now_ms() - t0;
    ino_free(&c.inos);
    bool compacted = false;
    if (r->finished) {
        afe_usage_meta saved_meta = r->meta;
        int64_t previous_full = r->meta.last_full;
        r->meta.last_complete = now_sec();
        if (r->force_full) r->meta.last_full = r->meta.last_complete;
        else r->meta.last_full = previous_full;
        r->meta.bytes = r->bytes;
        r->meta.disk = r->disk;
        r->meta.files = r->files;
        r->meta.dirs = r->dirs;
        struct statvfs vfs;
        if (statvfs(r->root, &vfs) == 0) {
            r->meta.space_total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
            r->meta.space_free = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        }
        r->meta.incomplete = r->unreadable > 0;
        bool was_dirty = r->meta.dirty;
        r->meta.dirty = false;
        char file[AFE_PATH_MAX];
        idx_path(r->root, file, sizeof file);
        double c0 = diag ? now_ms() : 0;
        uint64_t old_generation = c.db->generation;
        if (r->force_full) {
            uint64_t next = usage_generation();
            while (next == old_generation) next = usage_generation();
            c.db->generation = next;
        }
        usage_test_crash("full-before-commit");
        compacted = db_compact(c.db, file, &r->full_compact_bytes);
        usage_test_crash("full-after-commit");
        if (diag) r->full_compact_ms += now_ms() - c0;
        if (!compacted) {
            c.db->generation = old_generation;
            r->meta = saved_meta;
            r->failed = true;
        } else if (!meta_save(r->root, &r->meta)) {
            r->meta.dirty = was_dirty;
            r->failed = true;
        } else {
            if (!db_delta_remove(r->root)) {
                r->meta.dirty = was_dirty;
                r->failed = true;
                compacted = false;
            } else {
                r->db->delta_pending = false;
                r->db->delta_bytes = 0;
                r->db->delta_ops = 0;
            }
        }
        r->full_records = db_live_count(c.db);
        r->full_updated = compacted;
        r->full_scan_ms = r->scan_ms;
        if (diag) {
            r->full_total_ms = now_ms() - t0;
            usage_diag_full(r, "full", r->full_updated);
        }
    }
    if (r->force_full && (!r->finished || r->failed)) db_reload_root(c.db, r->root);
    pthread_mutex_destroy(&c.lock);
}

/* ------------------------------------------------------------------ */
/* 视图                                                                */
/* ------------------------------------------------------------------ */

/* ---- 文件类型分类和系统保护 ---------------------------------------- */

static char lower_ascii(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool ci_equal(const char *a, const char *b) {
    while (*a && *b) {
        if (lower_ascii(*a) != lower_ascii(*b)) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static bool ci_contains(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && lower_ascii(p[i]) == lower_ascii(needle[i])) i++;
        if (i == n) return true;
    }
    return false;
}

static bool has_component_ci(const char *path, const char *name) {
    const char *p = path;
    size_t n = strlen(name);
    while (*p) {
        while (*p == '/') p++;
        const char *s = p;
        while (*p && *p != '/') p++;
        if ((size_t)(p - s) == n) {
            size_t i = 0;
            while (i < n && lower_ascii(s[i]) == lower_ascii(name[i])) i++;
            if (i == n) return true;
        }
    }
    return false;
}

static bool has_suffix_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), xl = strlen(suffix);
    if (xl > sl) return false;
    const char *p = s + sl - xl;
    for (size_t i = 0; i < xl; i++)
        if (lower_ascii(p[i]) != lower_ascii(suffix[i])) return false;
    return true;
}

static bool ext_in(const char *ext, const char *const *list, size_t n) {
    if (!ext) return false;
    for (size_t i = 0; i < n; i++) if (ci_equal(ext, list[i])) return true;
    return false;
}

static uint8_t classify_file(const char *name) {
    const char *dot = afe_name_ext(name);
    if (!dot || !dot[1]) return AFE_USAGE_CAT_OTHER;
    const char *ext = dot + 1;
    /* 图片、音频、视频放在同一个「媒体」分类里 */
    static const char *const media[] = { "mp4", "mov", "mkv", "avi", "webm", "m4v", "flv", "wmv", "mpg", "mpeg", "ts", "3gp",
                                         "jpg", "jpeg", "png", "gif", "heic", "heif", "webp", "bmp", "tif", "tiff", "svg",
                                         "mp3", "wav", "flac", "aac", "m4a", "ogg", "opus" };
    static const char *const archive[] = { "zip", "rar", "7z", "tar", "gz", "tgz", "bz2", "xz", "zst", "dmg", "iso", "img",
                                           "pkg", "xip", "cab", "tbz", "tbz2", "txz" };
    static const char *const system[] = { "app", "framework", "bundle", "kext", "plugin", "dylib", "so", "a", "o", "obj",
                                          "plist", "dll", "exe", "sys", "ko", "pkg" };
    static const char *const docs[] = { "txt", "md", "markdown", "pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx",
                                        "pages", "numbers", "key", "rtf", "csv", "c", "h", "m", "mm", "cc", "cpp", "hpp",
                                        "py", "js", "ts", "jsx", "tsx", "json", "xml", "yaml", "yml", "toml", "html", "css",
                                        "scss", "sh", "bash", "zsh", "go", "rs", "java", "rb", "php", "sql", "swift", "kt",
                                        "vue", "svelte", "lua", "pl" };
    static const char *const cache[] = { "tmp", "cache", "log", "pyc", "pyo" };
    if (ext_in(ext, media, sizeof media / sizeof media[0])) return AFE_USAGE_CAT_MEDIA;
    if (ext_in(ext, archive, sizeof archive / sizeof archive[0])) return AFE_USAGE_CAT_ARCHIVE;
    if (ext_in(ext, system, sizeof system / sizeof system[0])) return AFE_USAGE_CAT_SYSTEM;
    if (ext_in(ext, docs, sizeof docs / sizeof docs[0])) return AFE_USAGE_CAT_DOCS;
    if (ext_in(ext, cache, sizeof cache / sizeof cache[0])) return AFE_USAGE_CAT_CACHE;
    return AFE_USAGE_CAT_OTHER;
}

static bool path_is_cache(const char *path) {
    static const char *const names[] = { "Caches", ".cache", "cache", "node_modules", "DerivedData",
                                         ".gradle", "__pycache__", ".pytest_cache", ".next", ".turbo" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (has_component_ci(path, names[i])) return true;
    return false;
}

/* 目录自己带的类别（不是从子项推出来的）：系统受保护目录、应用包、开发/系统缓存。 */
static uint8_t classify_dir_override(const char *path, const char *name, bool protected) {
    if (protected) return AFE_USAGE_CAT_SYSTEM;
    if (has_suffix_ci(name, ".app") || has_suffix_ci(name, ".framework") ||
        has_suffix_ci(name, ".bundle") || has_suffix_ci(name, ".kext") ||
        has_suffix_ci(name, ".plugin")) return AFE_USAGE_CAT_SYSTEM;
    if (path_is_cache(path)) return AFE_USAGE_CAT_CACHE;
    return 255;
}

static bool path_protected_component(const char *path) {
    if (!path || path[0] != '/') return true;
    if (path[1] == '.') return true;                           /* 根目录下的隐藏系统项 */
    static const char *const hidden[] = {
        ".Trash", ".Trashes", ".timemachine", ".Spotlight-V100",
        ".fseventsd", ".DocumentRevisions-V100", ".MobileBackups",
    };
    for (size_t i = 0; i < sizeof hidden / sizeof hidden[0]; i++)
        if (has_component_ci(path, hidden[i])) return true;
    return false;
}

static bool path_protected_literal(const char *path) {
    if (!path || path[0] != '/') return true;
    if (!strcmp(path, "/")) return true;
    static const char *const roots[] = {
        "/System", "/Library", "/Applications", "/usr", "/bin", "/sbin",
        "/private", "/dev", "/cores", "/opt", "/tmp", "/var", "/etc", "/Network",
    };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        size_t n = strlen(roots[i]);
        if (!strncmp(path, roots[i], n) && (path[n] == 0 || path[n] == '/')) return true;
    }
    if (!strcmp(path, "/Volumes") || !strcmp(path, "/Users") || !strcmp(path, "/home"))
        return true;
    if (!strncmp(path, "/Volumes/", 9)) {
        const char *rest = path + 9;
        if (*rest && !strchr(rest, '/')) return true;          /* 卷的根本身不能删 */
    }
    return false;
}

static bool path_within(const char *path, const char *root) {
    size_t n = strlen(root);
    if (n == 1 && root[0] == '/') return path[0] == '/';
    return !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

static bool selftest_usage_root_exempt(const char *path) {
    const char *scenario = getenv("AFE_SELFTEST");
    const char *root = getenv("AFE_USAGE_ROOT");
    if (!scenario || !*scenario || !root || !*root || !strcmp(root, "/")) return false;
    char resolved[AFE_PATH_MAX];
    const char *check = path;
    if (realpath(path, resolved)) check = resolved;
    char root_resolved[AFE_PATH_MAX];
    if (realpath(root, root_resolved)) root = root_resolved;
    return path_within(check, root);
}

bool afe_usage_path_protected(const char *path) {
    if (path_protected_component(path)) return true;
    char resolved[AFE_PATH_MAX];
    const char *check = path;
    if (realpath(path, resolved)) check = resolved;
    if (path_protected_component(check)) return true;
    if (selftest_usage_root_exempt(check)) return false;
    return path_protected_literal(check);
}

/* ---- 当前目录的树 --------------------------------------------------- */

typedef struct {
    char name[AFE_UTF8_NAME_CAP];
    uint64_t bytes, disk;
    uint32_t files, dirs;
    int64_t mtime;
    uint8_t is_dir, category, incomplete, protected_path, cat_override, live_totals;
} tree_entry;

typedef struct {
    usage_req *r;
    afe_job *j;
    afe_usage_db *db;
    afe_usage_node *nodes;
    uint8_t *no_rec;
    int count;
    int max_depth;
    int max_entries;
    bool incomplete, truncated;
} tree_build;

static bool entry_before(const tree_entry *x, const tree_entry *y) {
    if (x->disk != y->disk) return x->disk > y->disk;
    if (x->bytes != y->bytes) return x->bytes > y->bytes;
    return strcmp(x->name, y->name) < 0;
}

static void tree_append_child(tree_build *b, int parent, tree_entry *e) {
    if (b->count >= AFE_USAGE_TREE_MAX) { b->truncated = true; return; }
    int idx = b->count++;
    afe_usage_node *n = &b->nodes[idx];
    n->parent = (uint32_t)parent;
    n->first_child = n->next_sibling = UINT32_MAX;
    n->bytes = e->bytes;
    n->disk = e->disk;
    n->files = e->files;
    n->dirs = e->dirs;
    n->mtime = e->mtime;
    n->is_dir = e->is_dir;
    n->category = e->category;
    n->cat_override = e->cat_override;
    n->incomplete = e->incomplete;
    n->protected_path = e->protected_path;
    n->depth = b->nodes[parent].depth + 1;
    if (b->no_rec) b->no_rec[idx] = e->live_totals;
    snprintf(n->name, sizeof n->name, "%s", e->name);
    if (n->depth > b->max_depth) b->max_depth = n->depth;
    afe_usage_node *p = &b->nodes[parent];
    if (p->first_child == UINT32_MAX) {
        p->first_child = (uint32_t)idx;
    } else {
        uint32_t at = p->first_child;
        while (b->nodes[at].next_sibling != UINT32_MAX) at = b->nodes[at].next_sibling;
        b->nodes[at].next_sibling = (uint32_t)idx;
    }
}

static void tree_build_children(tree_build *b, int parent, const char *path, int depth) {
    if (depth > AFE_USAGE_TREE_DEPTH) return;
    if (b->count >= AFE_USAGE_TREE_MAX) { b->truncated = true; return; }
    if (b->j && !afe_job_pause_point(b->j)) { b->r->view_state = 3; b->r->err = ECANCELED; return; }
    DIR *dp = opendir(path);
    if (!dp) {
        b->nodes[parent].incomplete = 1;
        b->incomplete = true;
        return;
    }
    tree_entry *top = malloc(AFE_USAGE_TREE_FANOUT * sizeof *top);
    if (!top) {
        closedir(dp);
        b->incomplete = true;
        b->nodes[parent].incomplete = 1;
        return;
    }
    int n = 0;
    bool truncated = false;
    int entries = 0;
    struct dirent *de;
    for (;;) {
        errno = 0;
        de = readdir(dp);
        if (!de) {
            if (errno) {
                b->incomplete = true;
                b->nodes[parent].incomplete = 1;
            }
            break;
        }
        if (afe_is_dot_name(de->d_name)) continue;
        if (++entries % 64 == 0) {
            if (b->j && !afe_job_pause_point(b->j)) {
                b->r->view_state = 3;
                b->r->err = ECANCELED;
                free(top);
                closedir(dp);
                return;
            }
            if (entries > b->max_entries) { truncated = true; break; }
        }
        if (depth == 1 && !strcmp(b->r->path, "/") && !strcmp(de->d_name, "Volumes")) continue;
        char full[AFE_PATH_MAX];
        if (strlen(de->d_name) >= AFE_UTF8_NAME_CAP ||
            !afe_path_join_checked(full, sizeof full, path, de->d_name)) {
            b->incomplete = true;
            b->nodes[parent].incomplete = 1;
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        tree_entry e;
        memset(&e, 0, sizeof e);
        snprintf(e.name, sizeof e.name, "%s", de->d_name);
        e.is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        if (depth >= AFE_USAGE_TREE_DEPTH && e.is_dir) truncated = true;
        e.mtime = (int64_t)st.st_mtime;
        e.protected_path = afe_usage_path_protected(full) ? 1 : 0;
        if (e.is_dir) {
            usage_rec *rec = db_find(b->db, full);
            if (rec) {
                e.bytes = rec->bytes;
                e.disk = rec->disk;
                e.files = rec->files;
                e.dirs = rec->dirs;
                e.incomplete = rec->flags != REC_COMPLETE;
            } else {
                e.incomplete = 1;
                e.live_totals = 1;
            }
            uint8_t cat = classify_dir_override(full, e.name, e.protected_path != 0);
            if (cat != 255) { e.category = cat; e.cat_override = 1; }
            else e.category = 255;
        } else {
            e.bytes = (uint64_t)st.st_size;
            e.disk = (uint64_t)st.st_blocks * 512;
            e.files = 1;
            e.category = classify_file(e.name);
        }
        int pos;
        if (n < AFE_USAGE_TREE_FANOUT) {
            pos = n++;
        } else if (entry_before(&e, &top[n - 1])) {
            pos = n - 1;
            truncated = true;
        } else {
            truncated = true;
            continue;
        }
        while (pos > 0 && entry_before(&e, &top[pos - 1])) {
            top[pos] = top[pos - 1];
            pos--;
        }
        top[pos] = e;
    }
    closedir(dp);
    if (truncated && b->no_rec && b->no_rec[parent]) b->nodes[parent].incomplete = 1;
    if (truncated) b->truncated = true;

    int first_new = b->count;
    for (int i = 0; i < n; i++) tree_append_child(b, parent, &top[i]);
    free(top);
    int last_new = b->count;

    /* 待补总量的目录（索引里没有记录的，或者根本身的记录也没有）：子项都建好以后从子项汇总 */
    if (first_new >= last_new) return;
    if (depth < AFE_USAGE_TREE_DEPTH) {
        uint32_t idx = (uint32_t)first_new;
        while (idx != UINT32_MAX && (int)idx < last_new) {
            afe_usage_node *nptr = &b->nodes[idx];
            uint32_t next = nptr->next_sibling;
            if (nptr->is_dir) {
                char child[AFE_PATH_MAX];
                if (!afe_path_join_checked(child, sizeof child, path, nptr->name)) { b->incomplete = true; return; }
                tree_build_children(b, (int)idx, child, depth + 1);
                if (b->r->view_state == 3) return;
            }
            idx = next;
        }
    }
}

static void tree_sum_missing(tree_build *b, const uint8_t *no_rec) {
    for (int i = b->count - 1; i >= 0; i--) {
        afe_usage_node *n = &b->nodes[i];
        if (!n->is_dir) continue;
        uint64_t bytes = 0, disk = 0;
        uint32_t files = 0, dirs = 0;
        uint64_t cat_disk[AFE_USAGE_CAT_COUNT] = {0};
        for (uint32_t c = n->first_child; c != UINT32_MAX; c = b->nodes[c].next_sibling) {
            afe_usage_node *ch = &b->nodes[c];
            bytes += ch->bytes;
            disk += ch->disk;
            files += ch->files;
            if (ch->is_dir) dirs += 1 + ch->dirs;
            if (ch->category < AFE_USAGE_CAT_COUNT && ch->category != AFE_USAGE_CAT_ALL)
                cat_disk[ch->category] += ch->disk ? ch->disk : ch->bytes;
        }
        if (no_rec[i]) {
            n->bytes = bytes;
            n->disk = disk;
            n->files = files;
            n->dirs = dirs;
        }
        if (n->category == 255) {
            uint8_t best = AFE_USAGE_CAT_OTHER;
            uint64_t best_v = 0;
            for (int c = AFE_USAGE_CAT_MEDIA; c < AFE_USAGE_CAT_COUNT; c++) {
                if (cat_disk[c] > best_v) { best_v = cat_disk[c]; best = (uint8_t)c; }
            }
            n->category = best;
        }
    }
}

static bool node_path_in(const char *root, const afe_usage_node *nodes, int node, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    int chain[AFE_USAGE_TREE_DEPTH + 4], n = 0;
    while (node > 0) {
        if (n == (int)(sizeof chain / sizeof chain[0])) return false;
        chain[n++] = node;
        node = (int)nodes[node].parent;
    }
    size_t len = strlen(root);
    if (!len || len >= cap) return false;
    memcpy(out, root, len + 1);
    while (n) {
        const char *name = nodes[chain[--n]].name;
        size_t size = strlen(name);
        bool slash = out[len - 1] != '/';
        if (!size || size + slash >= cap - len) { out[0] = 0; return false; }
        if (slash) out[len++] = '/';
        memcpy(out + len, name, size + 1);
        len += size;
    }
    return true;
}

static bool view_build_tree(usage_req *r, afe_job *j) {
    afe_usage_node *nodes = calloc(AFE_USAGE_TREE_MAX, sizeof *nodes);
    uint8_t *no_rec = calloc(AFE_USAGE_TREE_MAX, 1);
    if (!nodes || !no_rec) {
        free(nodes);
        free(no_rec);
        return false;
    }
    tree_build b = { .r = r, .j = j, .db = r->db, .nodes = nodes, .no_rec = no_rec, .count = 1, .max_entries = 16384 };
    afe_usage_node *root = &nodes[0];
    root->parent = root->first_child = root->next_sibling = UINT32_MAX;
    root->is_dir = 1;
    root->protected_path = afe_usage_path_protected(r->path) ? 1 : 0;
    snprintf(root->name, sizeof root->name, "%s", strcmp(r->path, "/") ? afe_path_last(r->path) : "/");
    uint8_t root_cat = classify_dir_override(r->path, root->name, root->protected_path != 0);
    root->category = root_cat == 255 ? 255 : root_cat;
    root->cat_override = root_cat != 255;

    usage_rec *rec = db_find(r->db, r->path);
    if (!strcmp(r->path, r->root) && !rec) {
        root->incomplete = 0;
        r->tree = nodes;
        r->tree_count = 1;
        r->tree_depth = 0;
        r->tree_incomplete = false;
        r->tree_truncated = false;
        r->tree_index_missing = true;
        free(no_rec);
        return true;
    }

    DIR *probe = opendir(r->path);
    if (!probe) {
        r->view_state = 3;
        r->err = errno;
        free(nodes);
        free(no_rec);
        return false;
    }
    closedir(probe);

    if (rec) {
        root->bytes = rec->bytes;
        root->disk = rec->disk;
        root->files = rec->files;
        root->dirs = rec->dirs;
        root->incomplete = rec->flags != REC_COMPLETE;
    } else if (!strcmp(r->path, r->root) && r->meta.present) {
        root->bytes = r->meta.bytes;
        root->disk = r->meta.disk;
        root->files = r->meta.files;
        root->dirs = r->meta.dirs;
        root->incomplete = r->meta.incomplete ? 1 : 0;
    } else {
        root->incomplete = 1;
        no_rec[0] = 1;
    }

    tree_build_children(&b, 0, r->path, 1);
    if (r->view_state == 3) {
        free(nodes);
        free(no_rec);
        return false;
    }
    tree_sum_missing(&b, no_rec);
    free(no_rec);

    r->tree = nodes;
    r->tree_count = b.count;
    r->tree_depth = b.max_depth;
    r->tree_incomplete = b.incomplete || (root->incomplete != 0);
    r->tree_truncated = b.truncated;
    r->tree_index_missing = false;
    return true;
}

static void view_rows_from_tree(usage_req *r) {
    afe_usage_node *root = r->tree;
    int n = 0;
    uint64_t disk = 0, bytes = 0;
    afe_usage_node *nodes = r->tree;
    for (uint32_t c = root->first_child; c != UINT32_MAX; c = nodes[c].next_sibling) {
        disk += nodes[c].disk;
        bytes += nodes[c].bytes;
        if (n >= AFE_USAGE_ROWS_MAX) continue;
        afe_usage_row *row = &r->rows[n++];
        memset(row, 0, sizeof *row);
        snprintf(row->name, sizeof row->name, "%s", nodes[c].name);
        if (!node_path_in(r->path, nodes, (int)c, row->path, sizeof row->path)) { n--; continue; }
        row->bytes = nodes[c].bytes;
        row->disk = nodes[c].disk;
        row->is_dir = nodes[c].is_dir != 0;
        row->incomplete = nodes[c].incomplete != 0;
    }
    r->row_count = n;
    r->total_disk = root->disk ? root->disk : disk;
    r->total_bytes = root->bytes ? root->bytes : bytes;
}

static void view_roots(usage_req *r) {
    uint64_t total = 0;
    int n = 0;
    for (int i = 0; i < r->monitor_count && n < AFE_USAGE_ROWS_MAX; i++) {
        afe_usage_row *row = &r->rows[n];
        const afe_usage_monitor *m = &r->monitors[i];
        snprintf(row->name, sizeof row->name, "%s", m->name[0] ? m->name : afe_path_last(m->path));
        snprintf(row->path, sizeof row->path, "%s", m->path);
        row->is_dir = true;
        usage_rec *rec = db_find(r->db, m->path);
        if (rec) {
            row->bytes = rec->bytes;
            row->disk = rec->disk;
            row->incomplete = rec->flags != REC_COMPLETE;
        } else {
            afe_usage_meta mm;
            meta_load(m->path, &mm);
            if (mm.present) {
                row->bytes = mm.bytes;
                row->disk = mm.disk;
                row->incomplete = mm.incomplete;
            } else {
                row->incomplete = false;
            }
        }
        total += row->disk;
        n++;
    }
    char root[AFE_PATH_MAX];
    usage_root(r->a, root, sizeof root);
    if (n < AFE_USAGE_ROWS_MAX) {
        afe_usage_row *row = &r->rows[n++];
        snprintf(row->name, sizeof row->name, "整盘");
        snprintf(row->path, sizeof row->path, "%s", root);
        row->is_dir = true;
        usage_rec *rec = db_find(r->db, root);
        if (rec) {
            row->bytes = rec->bytes;
            row->disk = rec->disk;
            row->incomplete = rec->flags != REC_COMPLETE;
        } else if (r->meta.present) {
            row->bytes = r->meta.bytes;
            row->disk = r->meta.disk;
            row->incomplete = r->meta.incomplete;
        } else {
            row->incomplete = false;
        }
        total += row->disk;
    }
    r->row_count = n;
    r->total_disk = total;
    r->total_bytes = 0;
    for (int i = 0; i < n; i++) r->total_bytes += r->rows[i].bytes;
    r->view_state = 2;
}

static bool view_reconcile(usage_req *r) {
    if (!r->meta.space_total || !r->meta.space_free) return false;
    struct statvfs vfs;
    if (statvfs(r->root, &vfs) != 0) return false;
    uint64_t total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
    uint64_t freeb = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
    if (total != r->meta.space_total) return true;
    uint64_t base = r->meta.space_free ? r->meta.space_free : 1;
    uint64_t diff = freeb > r->meta.space_free ? freeb - r->meta.space_free : r->meta.space_free - freeb;
    return diff * 100 > base * 5;
}

void usage_view_run(usage_req *r, afe_job *j) {
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    if (!r->db) { r->db = db_new(); r->db_owned = true; }
    if (!r->db) { r->view_state = 3; r->err = ENOMEM; return; }
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    db_use_root(r->db, r->root, NULL);
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    meta_load(r->root, &r->meta);
    r->meta.stale = r->meta.present &&
                    (r->meta.dirty ||
                     now_sec() - r->meta.last_complete > (int64_t)r->stale_days * 86400);
    {
        struct statvfs sv;
        /* 容量标签是卷根，测量也用卷根，保证标签和测量属于同一个文件系统 */
        const char *vp = r->root;
        if (statvfs(vp, &sv) == 0) {
            r->space_total = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
            r->space_free = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
            snprintf(r->space_root, sizeof r->space_root, "%s", r->root);
        }
    }
    if (r->level == 0) {
        view_roots(r);
        r->recon_stale = view_reconcile(r);
        if (r->recon_stale) r->meta.stale = true;
        return;
    }
    if (!view_build_tree(r, j)) {
        if (r->view_state != 3) { r->view_state = 3; r->err = ENOMEM; }
        return;
    }
    view_rows_from_tree(r);
    r->view_state = 2;
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    r->recon_stale = view_reconcile(r);
    if (r->recon_stale) r->meta.stale = true;
}

/* ------------------------------------------------------------------ */
/* 任务提交与收尾                                                      */
/* ------------------------------------------------------------------ */

static bool db_compact_root(afe_usage_db *db, const char *root, uint64_t *out_bytes) {
    char file[AFE_PATH_MAX];
    idx_path(root, file, sizeof file);
    if (!db_compact(db, file, out_bytes)) return false;
    usage_test_crash("compact-before-delta-remove");
    if (!db_delta_remove(root)) return false;
    db->delta_pending = false;
    db->delta_bytes = 0;
    db->delta_ops = 0;
    return true;
}

void usage_compact_run(usage_req *r, afe_job *j) {
    r->full_updated = false;
    if (!r->db || !r->db->loaded || strcmp(r->db->root, r->root) != 0) {
        r->stopped = true;
        return;
    }
    if (!afe_job_pause_point(j)) {
        r->stopped = true;
        return;
    }
    bool ok = usage_compact_request(r, "idle");
    if (!ok) {
        r->failed = true;
        r->err = EIO;
    }
}

static void usage_start_view(afe_app *a, int level, const char *path);
static void usage_start_view_state(afe_app *a, int level, const char *path,
                                   const char *keep_sel, const char *keep_expand,
                                   bool keep_expand_on);
static void usage_start_scan(afe_app *a, const char *root, bool manual);
static void usage_start_compact(afe_app *a);
static void usage_sync_picked(afe_app *a);
static void usage_sync_cols(afe_app *a);
static void usage_dirty_add(afe_app *a, const char *root);
static void usage_flush_dirty(afe_app *a);
static void tree_subtract_path(afe_app *a, const char *path);

static void usage_reset_tree_view(afe_app *a) {
    memset(a->usage.expanded, 0, sizeof a->usage.expanded);
    a->usage.col_count = 1;
    a->usage.col_stack[0] = 0;
    a->usage.tree_cursor = -1;
    a->usage.hover_node = -1;
    a->usage.ctx_node = -1;
    a->usage.reveal_node = -1;
    a->usage.last_click_node = -1;
    a->usage.last_click_time = 0;
    for (int i = 0; i < a->usage.tree_count; i++) {
        afe_usage_node *n = &a->usage.tree[i];
        if (n->is_dir && n->depth <= 1 && n->first_child != UINT32_MAX) a->usage.expanded[i] = true;
    }
    a->usage.sel_node = a->usage.tree_count > 1 ? 1 : 0;
    afe_usage_recompute_filter(a);
    /* 过滤/搜索生效时，落在一个看得见的孩子上 */
    int pick = -1;
    for (uint32_t c = a->usage.tree_count ? a->usage.tree[0].first_child : UINT32_MAX;
         c != UINT32_MAX; c = a->usage.tree[c].next_sibling) {
        if (a->usage.tree[c].visible) { pick = (int)c; break; }
    }
    a->usage.sel_node = pick >= 0 ? pick : 0;
    if (a->usage.sel_node > 0)
        for (int p = (int)a->usage.tree[a->usage.sel_node].parent; p > 0; p = (int)a->usage.tree[p].parent)
            a->usage.expanded[p] = true;
}

static int usage_find_node_path(afe_app *a, const char *path) {
    afe_usage *u = &a->usage;
    if (!u->tree || !path || !*path) return -1;
    for (int i = 0; i < u->tree_count; i++) {
        char got[AFE_PATH_MAX];
        node_path_in(u->tree_root, u->tree, i, got, sizeof got);
        if (!strcmp(got, path)) return i;
    }
    return -1;
}

static void finish_compact(afe_app *a, usage_req *r) {
    afe_usage *u = &a->usage;
    if (r->failed) u->compact_retry_at = now_ms() + 60000.0;
    else if (r->stopped) u->compact_retry_at = now_ms() + 1000.0;
    else {
        u->compact_retry_at = 0;
        u->dbg_compacts++;
    }
}

static void finish_refresh(afe_app *a, usage_req *r, afe_job *j) {
    afe_usage *u = &a->usage;
    bool dialog_open = a->dialogs.usage;
    u->refreshing = false;
    if (r->compact_failed) u->compact_retry_at = now_ms() + 60000.0;
    u->dbg_refresh_open_calls = r->open_calls;
    u->dbg_finished = r->finished ? 1 : 0;
    u->dbg_partial_updated = r->partial_updated;
    u->dbg_partial_scanned = r->partial_scanned;
    u->dbg_partial_records = r->partial_records;
    u->dbg_partial_scan_ms = r->partial_scan_ms;
    u->dbg_partial_merge_ms = r->partial_merge_ms;
    u->dbg_partial_compact_ms = r->partial_compact_ms;
    u->dbg_partial_load_ms = r->partial_load_ms;
    u->dbg_partial_write_ms = r->partial_write_ms;
    u->dbg_partial_read_ms = r->partial_read_ms;
    u->dbg_partial_total_ms = r->partial_total_ms;
    u->dbg_partial_bytes = r->partial_write_bytes;
    u->dbg_delta_bytes = r->delta_bytes;
    u->dbg_delta_ops = r->delta_ops;
    u->dbg_delta_compacted = r->delta_compacted ? 1 : 0;
    u->dbg_partial_load_bytes = r->partial_read_bytes;
    if (u->refresh_node < 0) u->dbg_refresh_open_calls = -1;
    bool cancelled = afe_job_cancelled(j) || r->stopped;
    int node = u->refresh_node;
    bool found = node >= 0 && node < u->tree_count && !u->tree[node].removed;
    if (r->index_updated) {
        char def[AFE_PATH_MAX];
        usage_root(a, def, sizeof def);
        if (!strcmp(def, r->root)) u->meta = r->meta;
        if (dialog_open) {
            char sel_path[AFE_PATH_MAX] = "";
            if (u->sel_node >= 0 && u->sel_node < u->tree_count)
                node_path_in(u->tree_root, u->tree, u->sel_node, sel_path, sizeof sel_path);
            bool keep_expanded = false;
            if (found) {
                afe_usage_node *n = &u->tree[node];
                uint64_t old_bytes = n->bytes, old_disk = n->disk;
                uint32_t old_files = n->files, old_dirs = n->dirs;
                n->bytes = r->bytes;
                n->disk = r->disk;
                n->files = r->files;
                n->dirs = r->dirs;
                n->incomplete = r->unreadable > 0 ? 1 : 0;
                for (int at = (int)n->parent; at >= 0; at = (int)u->tree[at].parent) {
                    u->tree[at].bytes = u->tree[at].bytes > old_bytes ? u->tree[at].bytes - old_bytes : 0;
                    u->tree[at].disk = u->tree[at].disk > old_disk ? u->tree[at].disk - old_disk : 0;
                    u->tree[at].files = u->tree[at].files > old_files ? u->tree[at].files - old_files : 0;
                    u->tree[at].dirs = u->tree[at].dirs > old_dirs ? u->tree[at].dirs - old_dirs : 0;
                    u->tree[at].bytes += r->bytes;
                    u->tree[at].disk += r->disk;
                    u->tree[at].files += r->files;
                    u->tree[at].dirs += r->dirs;
                }
                u->total_bytes = u->total_bytes > old_bytes ? u->total_bytes - old_bytes + r->bytes : r->bytes;
                u->total_disk = u->total_disk > old_disk ? u->total_disk - old_disk + r->disk : r->disk;
                u->view_meta.bytes = u->view_meta.bytes > old_bytes ? u->view_meta.bytes - old_bytes + n->bytes : n->bytes;
                u->view_meta.disk = u->view_meta.disk > old_disk ? u->view_meta.disk - old_disk + n->disk : n->disk;
                u->view_meta.files = u->view_meta.files > old_files ? u->view_meta.files - old_files + n->files : n->files;
                u->view_meta.dirs = u->view_meta.dirs > old_dirs ? u->view_meta.dirs - old_dirs + n->dirs : n->dirs;
                u->view_meta.last_complete = r->meta.last_complete;
                u->view_meta.incomplete = r->meta.incomplete;
                keep_expanded = u->expanded[node];
                afe_note(a, "已刷新", CUI_TONE_SUCCESS);
            }
            afe_usage_recompute_filter(a);
            usage_sync_picked(a);
            u->refresh_node = -1;
            if (u->want_view) usage_start_view(a, u->want_level, u->want_path);
            else usage_start_view_state(a, u->level, u->path, sel_path, r->path, keep_expanded);
        }
    } else if (dialog_open && !cancelled) {
        if (r->err == ENOENT) {
            tree_subtract_path(a, r->path);
            usage_dirty_add(a, r->root);
            usage_flush_dirty(a);
            u->view_meta.dirty = true;
            u->view_meta.stale = true;
            if (u->tree) {
                afe_usage_recompute_filter(a);
                usage_sync_picked(a);
            }
            afe_note(a, "路径已不存在", CUI_TONE_WARNING);
        } else {
            afe_note(a, "刷新失败", CUI_TONE_WARNING);
        }
    }
    u->refresh_node = -1;
}

static void finish_scan(afe_app *a, usage_req *r) {
    a->usage.dbg_open_calls = r->open_calls;
    a->usage.dbg_skip_calls = r->skip_calls;
    a->usage.dbg_records = r->records;
    a->usage.dbg_finished = r->finished ? 1 : 0;
    a->usage.dbg_full_records = r->full_records;
    a->usage.dbg_full_scan_ms = r->full_scan_ms;
    a->usage.dbg_full_load_ms = r->full_load_ms;
    a->usage.dbg_full_load_bytes = r->full_load_bytes;
    a->usage.dbg_full_write_ms = r->full_write_ms;
    a->usage.dbg_full_write_bytes = r->full_write_bytes;
    a->usage.dbg_full_compact_ms = r->full_compact_ms;
    a->usage.dbg_full_compact_bytes = r->full_compact_bytes;
    if (r->too_big) r->too_big_done = true;
    if (r->finished) {
        a->usage.dbg_scans++;
        char def[AFE_PATH_MAX];
        usage_root(a, def, sizeof def);
        if (!strcmp(def, r->root)) a->usage.meta = r->meta;
    }
    if (!r->manual && ((r->finished && !r->too_big) || r->failed || r->too_big_done))
        a->usage.roster_index++;
    if (a->dialogs.usage) usage_start_view(a, a->usage.level, a->usage.path);
}

static void finish_view(afe_app *a, usage_req *r, afe_job *j) {
    if (r->gen != a->usage.gen) return;
    if (!afe_job_cancelled(j)) {
        a->usage.view_state = r->view_state;
        a->usage.row_count = r->row_count;
        a->usage.total_bytes = r->total_bytes;
        a->usage.total_disk = r->total_disk;
        a->usage.view_meta = r->meta;
        for (int i = 0; i < a->usage.dirty_root_count; i++) {
            if (!strcmp(a->usage.dirty_roots[i], r->root)) {
                a->usage.view_meta.dirty = true;
                a->usage.view_meta.stale = true;
                break;
            }
        }
        a->usage.recon_stale = r->recon_stale;
        memcpy(a->usage.rows, r->rows, (size_t)r->row_count * sizeof r->rows[0]);
        if (a->usage.sel >= r->row_count) a->usage.sel = r->row_count ? 0 : -1;
        free(a->usage.tree);
        a->usage.tree = r->tree;
        r->tree = NULL;
        a->usage.tree_count = r->tree_count;
        a->usage.tree_depth = r->tree_depth;
        a->usage.tree_incomplete = r->tree_incomplete;
        a->usage.tree_truncated = r->tree_truncated;
        a->usage.tree_index_missing = r->tree_index_missing;
        a->usage.dbg_tree_nodes = r->tree_count;
        a->usage.dbg_tree_depth = r->tree_depth;
        a->usage.dbg_treemap_tiles = 0;
        a->usage.space_total = r->space_total;
        a->usage.space_free = r->space_free;
        snprintf(a->usage.space_root, sizeof a->usage.space_root, "%s", r->space_root);
        snprintf(a->usage.tree_root, sizeof a->usage.tree_root, "%s", r->path);
        snprintf(a->usage.tree_index_root, sizeof a->usage.tree_index_root, "%s", r->root);
        a->usage.tree_seq++;
        if (a->usage.view_state == 2 && a->usage.tree_count > 0) {
            usage_reset_tree_view(a);
            if (r->keep_sel[0] || r->keep_expand[0]) {
                int sel = usage_find_node_path(a, r->keep_sel);
                if (sel >= 0 && a->usage.tree[sel].visible) {
                    a->usage.sel_node = sel;
                    for (int p = (int)a->usage.tree[sel].parent; p > 0; p = (int)a->usage.tree[p].parent) {
                        a->usage.expanded[p] = true;
                        if ((uint32_t)a->usage.tree[p].parent >= (uint32_t)a->usage.tree_count) break;
                    }
                }
                int ex = usage_find_node_path(a, r->keep_expand);
                if (ex >= 0 && r->keep_expand_on && a->usage.tree[ex].is_dir)
                    a->usage.expanded[ex] = true;
                usage_sync_cols(a);
            }
            usage_sync_picked(a);
        }
    } else if (a->usage.view_state == 1) {
        a->usage.view_state = 0;
    }
}

void usage_apply_result(usage_req *r, afe_job *j) {
    afe_app *a = r->a;
    if (r->db_owned && r->db) {
        usage_db_free(a->usage.db);
        a->usage.db = r->db;
        r->db_owned = false;
    }
    if (a->usage.db && a->usage.db->root[0])
        snprintf(a->usage.db_root, sizeof a->usage.db_root, "%s", a->usage.db->root);
    else
        a->usage.db_root[0] = 0;
    a->usage.dbg_delta_pending = a->usage.db && a->usage.db->delta_pending;
    switch (r->kind) {
    case AFE_USAGE_JOB_COMPACT:
        finish_compact(a, r);
        return;
    case AFE_USAGE_JOB_SCAN:
        if (r->partial) { finish_refresh(a, r, j); return; }
        finish_scan(a, r);
        break;
    case AFE_USAGE_JOB_VIEW:
        finish_view(a, r, j);
        break;
    case AFE_USAGE_JOB_NONE:
        return;
    }
    if (a->usage.want_view) usage_start_view(a, a->usage.want_level, a->usage.want_path);
}

static bool monitor_path_allowed(const char *path) {
    return path && *path && !strchr(path, '\t') && !strchr(path, '\n') && !strchr(path, '\r');
}

static void usage_request_view(afe_app *a, int level, const char *path) {
    snprintf(a->usage.want_path, sizeof a->usage.want_path, "%s", path ? path : "");
    a->usage.want_level = level;
    a->usage.want_view = true;
    a->usage.gen++;
}

static void usage_stage_view(afe_app *a) {
    a->usage.view_state = 1;
    a->usage.row_count = 0;
    a->usage.sel = -1;
}

static void usage_apply_request(afe_app *a, int level, const char *path) {
    snprintf(a->usage.path, sizeof a->usage.path, "%s", path ? path : "");
    a->usage.level = level;
}

static void usage_start_view_state(afe_app *a, int level, const char *path,
                                   const char *keep_sel, const char *keep_expand,
                                   bool keep_expand_on) {
    if (!a->dialogs.usage) {
        a->usage.want_view = false;
        return;
    }
    if (a->usage.job) {
        usage_request_view(a, level, path);
        usage_stage_view(a);
        if (a->usage.job_kind == AFE_USAGE_JOB_VIEW) afe_job_cancel(a->usage.job);
        return;
    }
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_VIEW;
    r->gen = ++a->usage.gen;
    r->level = level;
    r->stale_days = afe_usage_stale_days(a);
    if (level == 0) usage_root(a, r->root, sizeof r->root);
    else snprintf(r->root, sizeof r->root, "%s", a->usage.root);
    r->monitor_count = AFE_MIN(a->usage.monitor_count, AFE_USAGE_MONITORS_MAX);
    memcpy(r->monitors, a->usage.monitors, (size_t)r->monitor_count * sizeof r->monitors[0]);
    snprintf(r->path, sizeof r->path, "%s", path ? path : r->root);
    if (keep_sel && *keep_sel) snprintf(r->keep_sel, sizeof r->keep_sel, "%s", keep_sel);
    if (keep_expand && *keep_expand) {
        snprintf(r->keep_expand, sizeof r->keep_expand, "%s", keep_expand);
        r->keep_expand_on = keep_expand_on;
    }
    r->db = a->usage.db;
    r->db_owned = false;
    a->usage.want_view = false;
    a->usage.view_state = 1;
    usage_apply_request(a, level, r->path);
    if (!usage_submit(a, r, "正在读取占用索引")) {
        a->usage.view_state = 3;
    }
}

static void usage_start_view(afe_app *a, int level, const char *path) {
    usage_start_view_state(a, level, path, NULL, NULL, false);
}

static void usage_start_scan(afe_app *a, const char *root, bool manual) {
    if (a->usage.job) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_SCAN;
    r->manual = manual;
    r->fast = a->test.enabled;
    r->stale_days = afe_usage_stale_days(a);
    r->idle_sec = usage_idle_sec();
    r->start_min = 0;
    r->end_min = 24 * 60;
    if (!parse_window(afe_usage_window_text(a), &r->start_min, &r->end_min)) {
        r->start_min = 90;
        r->end_min = 300;
    }
    snprintf(r->root, sizeof r->root, "%s", root);
    size_t root_len = strlen(r->root);
    while (root_len > 1 && r->root[root_len - 1] == '/') r->root[--root_len] = 0;
    meta_load(r->root, &r->meta);
    r->force_full = manual || r->meta.dirty || !r->meta.last_full ||
                    now_sec() - r->meta.last_full > USAGE_FULL_RESCAN_SEC;
    if (r->force_full) r->meta.last_full = 0;
    r->db = a->usage.db;
    r->db_owned = false;
    if (!usage_submit(a, r, manual ? "正在分析磁盘占用" : "闲时分析磁盘占用")) {
        a->usage.dbg_finished = 0;
    }
}

static void usage_start_compact(afe_app *a) {
    afe_usage *u = &a->usage;
    if (u->job || !u->db || !u->db->loaded || !u->db->delta_pending) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_COMPACT;
    r->manual = false;
    snprintf(r->root, sizeof r->root, "%s", u->db->root);
    r->db = u->db;
    r->db_owned = false;
    if (!usage_submit(a, r, "正在整理占用索引")) u->compact_retry_at = now_ms() + 60000.0;
}

static void usage_start_node_refresh(afe_app *a, const char *path, const afe_usage_node *node) {
    if (a->usage.job) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_SCAN;
    r->manual = true;
    r->partial = true;
    r->force_full = true;
    r->fast = a->test.enabled;
    snprintf(r->root, sizeof r->root, "%s",
             a->usage.tree_index_root[0] ? a->usage.tree_index_root : a->usage.root);
    size_t root_len = strlen(r->root);
    while (root_len > 1 && r->root[root_len - 1] == '/') r->root[--root_len] = 0;
    snprintf(r->path, sizeof r->path, "%s", path);
    if (node) {
        r->old_bytes = node->bytes;
        r->old_disk = node->disk;
        r->old_files = node->files;
        r->old_dirs = node->dirs;
    }
    meta_load(r->root, &r->meta);
    r->db = a->usage.db;
    r->db_owned = false;
    if (!usage_submit(a, r, "正在刷新选中项")) a->usage.dbg_finished = 0;
}

/* ------------------------------------------------------------------ */
/* 监控对象                                                            */
/* ------------------------------------------------------------------ */

static void monitors_load(afe_app *a) {
    if (a->usage.monitors_loaded) return;
    a->usage.monitors_loaded = true;
    a->usage.monitor_count = 0;
    char file[AFE_PATH_MAX];
    usage_list_path(file, sizeof file);
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + AFE_NAME_MAX + 8];
    while (fgets(line, sizeof line, fp) && a->usage.monitor_count < AFE_USAGE_MONITORS_MAX) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!line[0] || line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (tab) *tab++ = 0;
        if (line[0] != '/') continue;
        afe_usage_monitor *m = &a->usage.monitors[a->usage.monitor_count++];
        snprintf(m->path, sizeof m->path, "%s", line);
        snprintf(m->name, sizeof m->name, "%s", tab && *tab ? tab : afe_path_last(m->path));
    }
    fclose(fp);
}

static bool monitors_save(afe_app *a) {
    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
    usage_list_path(file, sizeof file);
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    fprintf(fp, "# 重点监控的路径，一行一个；制表符后可以跟显示名（同 bookmarks.txt）\n");
    for (int i = 0; i < a->usage.monitor_count; i++) {
        const afe_usage_monitor *m = &a->usage.monitors[i];
        if (m->name[0] && strcmp(m->name, afe_path_last(m->path))) fprintf(fp, "%s\t%s\n", m->path, m->name);
        else fprintf(fp, "%s\n", m->path);
    }
    return afe_user_data_end(fp, file, tmp);
}

/* ------------------------------------------------------------------ */
/* 公开接口                                                            */
/* ------------------------------------------------------------------ */

static void usage_dirty_add(afe_app *a, const char *root) {
    afe_usage *u = &a->usage;
    if (!root || root[0] != '/') return;
    for (int i = 0; i < u->dirty_root_count; i++)
        if (!strcmp(u->dirty_roots[i], root)) return;
    char (*grown)[AFE_PATH_MAX] =
        realloc(u->dirty_roots, (size_t)(u->dirty_root_count + 1) * sizeof *grown);
    if (!grown) return;
    u->dirty_roots = grown;
    snprintf(u->dirty_roots[u->dirty_root_count], AFE_PATH_MAX, "%s", root);
    u->dirty_root_count++;
}

static void usage_dirty_add_saved(afe_app *a, const char *path) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d) return;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) break;
        size_t n = strlen(de->d_name);
        if (n <= 5 || strcmp(de->d_name + n - 5, ".meta")) continue;
        char file[AFE_PATH_MAX];
        int len = snprintf(file, sizeof file, "%s/%s", dir, de->d_name);
        if (len < 0 || (size_t)len >= sizeof file) continue;
        char root[AFE_PATH_MAX];
        if (!meta_read_root(file, root, sizeof root)) continue;
        if (path_within(path, root) || path_within(root, path))
            usage_dirty_add(a, root);
    }
    closedir(d);
}

static void usage_flush_dirty(afe_app *a) {
    afe_usage *u = &a->usage;
    if (u->job || u->dirty_root_count <= 0) return;
    int keep = 0;
    for (int i = 0; i < u->dirty_root_count; i++) {
        bool retry = false;
        bool ok = meta_mark_dirty(u->dirty_roots[i], &retry);
        if (ok) {
            char def[AFE_PATH_MAX];
            usage_root(a, def, sizeof def);
            if (!strcmp(u->dirty_roots[i], def)) u->meta.dirty = true;
        } else if (retry) {
            if (keep != i)
                memcpy(u->dirty_roots[keep], u->dirty_roots[i], AFE_PATH_MAX);
            keep++;
        }
    }
    u->dirty_root_count = keep;
}

void afe_usage_note_removed(afe_app *a, const char *path) {
    if (!a || !path || path[0] != '/') return;
    afe_usage *u = &a->usage;
    char def[AFE_PATH_MAX];
    usage_root(a, def, sizeof def);
    if (def[0]) usage_dirty_add(a, def);
    const char *roots[] = {
        u->root, u->tree_root, u->tree_index_root, u->space_root,
        u->db_root, u->active_job_root,
    };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        const char *root = roots[i];
        if (!root || !root[0]) continue;
        if (path_within(path, root) || path_within(root, path))
            usage_dirty_add(a, root);
    }
    for (int i = 0; i < u->monitor_count; i++) {
        if (u->monitors[i].path[0] &&
            (path_within(path, u->monitors[i].path) ||
             path_within(u->monitors[i].path, path)))
            usage_dirty_add(a, u->monitors[i].path);
    }
    usage_dirty_add_saved(a, path);
    usage_flush_dirty(a);
    u->meta.dirty = true;
    u->view_meta.dirty = true;
    u->view_meta.stale = true;
    u->recon_stale = true;
}

void afe_usage_init(afe_app *a) {
    a->usage.dbg_compacts = 0;
    a->usage.compact_retry_at = 0;
    a->usage.last_input_ms = (int64_t)now_ms();
    a->usage.sel = -1;
    a->usage.sel_node = -1;
    a->usage.tree_cursor = -1;
    a->usage.hover_node = -1;
    a->usage.ctx_node = -1;
    a->usage.reveal_node = -1;
    a->usage.last_click_node = -1;
    a->usage.last_click_time = 0;
    a->usage.view_mode = AFE_USAGE_VIEW_TREEMAP;
    a->usage.split_ratio = 0.38f;
    a->usage.space_total = a->usage.space_free = 0;
    a->usage.space_root[0] = 0;
    a->usage.dbg_tree_nodes = a->usage.dbg_tree_depth = 0;
    a->usage.dbg_tree_match = a->usage.dbg_filter_match = a->usage.dbg_search_match = 0;
    a->usage.dbg_protected_blocked = 0;
    a->usage.dbg_treemap_tiles = 0;
    a->usage.dbg_trash_ok = a->usage.dbg_trash_failed = 0;
    a->usage.dbg_start_disabled = -1;
    a->usage.dbg_workspace_checks = 0;
    a->usage.tree_truncated = false;
    a->usage.tree_index_missing = false;
    a->usage.tree_root[0] = 0;
    a->usage.tree_index_root[0] = 0;
    a->usage.db_root[0] = 0;
    a->usage.active_job_root[0] = 0;
    a->usage.trash_job = NULL;
    a->usage.dirty_roots = NULL;
    a->usage.dirty_root_count = 0;
    a->usage.col_count = 1;
    a->usage.col_stack[0] = 0;
    a->usage.roster_index = 0;
    monitors_load(a);
    char root[AFE_PATH_MAX];
    usage_root(a, root, sizeof root);
    meta_load(root, &a->usage.meta);
    char nag[AFE_PATH_MAX];
    nag_path(nag, sizeof nag);
    FILE *fp = fopen(nag, "r");
    if (fp) {
        if (!fgets(a->usage.note_date, sizeof a->usage.note_date, fp)) a->usage.note_date[0] = 0;
        char *nl = strchr(a->usage.note_date, '\n');
        if (nl) *nl = 0;
        fclose(fp);
    }
}

bool afe_usage_enabled(const afe_app *a) {
    const char *v = afe_settings_get(a, "usage.enabled");
    return v && !strcmp(v, "1");
}

bool afe_usage_set_enabled(afe_app *a, bool on) {
    bool ok = afe_settings_set(a, "usage.enabled", on ? "1" : "0");
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    if (on) __atomic_store_n(&a->usage.last_input_ms, (int64_t)now_ms(), __ATOMIC_RELAXED);
    if (!on) {
        if ((a->usage.job_kind == AFE_USAGE_JOB_SCAN || a->usage.job_kind == AFE_USAGE_JOB_COMPACT) && a->usage.job)
            afe_job_cancel(a->usage.job);
    }
    return ok;
}

const char *afe_usage_window_text(const afe_app *a) {
    const char *v = afe_settings_get(a, "usage.window");
    return v && *v ? v : USAGE_DEFAULT_WINDOW;
}

bool afe_usage_window_valid(const char *text) {
    int s, e;
    return parse_window(text, &s, &e);
}

bool afe_usage_window_times(const afe_app *a, int *start_min, int *end_min) {
    return parse_window(afe_usage_window_text(a), start_min, end_min);
}

bool afe_usage_set_window(afe_app *a, const char *text) {
    if (!afe_usage_window_valid(text)) return false;
    bool ok = afe_settings_set(a, "usage.window", text);
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    return ok;
}

int afe_usage_stale_days(const afe_app *a) { return parse_stale_days(a); }

bool afe_usage_set_stale_days(afe_app *a, int days) {
    if (days < 1 || days > 3650) return false;
    char buf[16];
    snprintf(buf, sizeof buf, "%d", days);
    return afe_settings_set(a, "usage.stale_days", buf);
}

void afe_usage_input(cui_ctx *ui, afe_app *a) {
    if (!afe_usage_enabled(a)) return;
    bool active = false;
    cui_vec2 mp = cui_mouse_pos(ui);
    if (!a->usage.have_mouse || mp.x != a->usage.last_mouse_x || mp.y != a->usage.last_mouse_y) {
        a->usage.have_mouse = true;
        a->usage.last_mouse_x = mp.x;
        a->usage.last_mouse_y = mp.y;
        active = true;
    }
    if (cui_mouse_down(ui, CUI_MOUSE_LEFT) || cui_mouse_down(ui, CUI_MOUSE_RIGHT) ||
        cui_mouse_clicked(ui, CUI_MOUSE_LEFT) || cui_mouse_clicked(ui, CUI_MOUSE_RIGHT))
        active = true;
    for (int k = 1; !active && k < CUI_KEY_COUNT; k++)
        if (cui_key_pressed(ui, (cui_key)k)) active = true;
    if (active) __atomic_store_n(&a->usage.last_input_ms, (int64_t)now_ms(), __ATOMIC_RELAXED);
}

void afe_usage_tick(cui_ctx *ui, afe_app *a) {
    if (!afe_usage_enabled(a)) {
        if ((a->usage.job_kind == AFE_USAGE_JOB_SCAN || a->usage.job_kind == AFE_USAGE_JOB_COMPACT) && a->usage.job)
            afe_job_cancel(a->usage.job);
        return;
    }
    usage_flush_dirty(a);
    int start = 90, end = 300;
    if (!parse_window(afe_usage_window_text(a), &start, &end)) { start = 90; end = 300; }
    int minute = 0;
    local_now(&minute, NULL);
    bool inside = inside_window(start, end, minute);

    /* 过期提醒不看窗口：白天打开应用也该知道上次的数据是旧的；每天最多一次 */
    if (a->usage.meta.present &&
        now_sec() - a->usage.meta.last_complete > (int64_t)afe_usage_stale_days(a) * 86400) {
        int64_t day = 0;
        local_now(NULL, &day);
        char today[16];
        snprintf(today, sizeof today, "%lld", (long long)day);
        if (strcmp(today, a->usage.note_date)) {
            afe_note(a, "磁盘占用数据已经过期，打开「文件 → 空间分析…」可以重新分析", CUI_TONE_WARNING);
            char nag[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
            nag_path(nag, sizeof nag);
            FILE *fp = afe_user_data_begin(nag, tmp, sizeof tmp);
            if (fp) {
                fprintf(fp, "%s\n", today);
                (void)afe_user_data_end(fp, nag, tmp);
            }
            snprintf(a->usage.note_date, sizeof a->usage.note_date, "%s", today);
        }
    }

    if (inside && !a->usage.was_inside) a->usage.roster_index = 0;
    a->usage.was_inside = inside;

    if (a->usage.job) {
        usage_req *req = a->usage.job->user;
        bool manual = req && req->kind == AFE_USAGE_JOB_SCAN && req->manual;
        if ((a->usage.job_kind == AFE_USAGE_JOB_SCAN || a->usage.job_kind == AFE_USAGE_JOB_COMPACT) && !manual && !a->usage.job->unwatched) {
            int idle_sec = usage_idle_sec();
            int64_t idle = usage_idle_ms(a);
            bool allow = true;
            if (!inside || (idle_sec > 0 && idle < (int64_t)idle_sec * 1000)) allow = false;
            if (!allow) afe_job_cancel(a->usage.job);
        }
        return;
    }
    if (a->usage.want_view) {
        usage_start_view(a, a->usage.want_level, a->usage.want_path);
        return;
    }
    if (!inside) {
        int s = secs_to_window(start, minute);
        cui_request_wakeup(ui, (float)AFE_MIN(s, 300));
        return;
    }
    if (!usage_power_ok()) {
        cui_request_wakeup(ui, 300.0f);
        return;
    }
    int idle_sec = usage_idle_sec();
    int64_t idle = usage_idle_ms(a);
    if (idle_sec > 0 && idle < (int64_t)idle_sec * 1000) {
        int wait = (int)(((int64_t)idle_sec * 1000 - idle) / 1000);
        cui_request_wakeup(ui, (float)AFE_MAX(wait, 1));
        return;
    }

    /* 局部刷新先把增量留在 .delta 里，等真正空闲（距上次操作满一分钟）再整理成压缩索引 */
    if (a->usage.db && a->usage.db->loaded && a->usage.db->delta_pending &&
        now_ms() - (double)__atomic_load_n(&a->usage.last_input_ms, __ATOMIC_RELAXED) >=
            usage_compact_idle_ms() &&
        now_ms() >= a->usage.compact_retry_at) {
        usage_start_compact(a);
        if (a->usage.job) return;
    }

    int objects = a->usage.monitor_count + 1;
    if (a->usage.roster_index < objects) {
        char path[AFE_PATH_MAX];
        int i = a->usage.roster_index;
        if (i < a->usage.monitor_count) snprintf(path, sizeof path, "%s", a->usage.monitors[i].path);
        else usage_root(a, path, sizeof path);
        usage_start_scan(a, path, false);
        if (!a->usage.job) a->usage.roster_index++;
        return;
    }

    int s = secs_to_window(start, minute);
    cui_request_wakeup(ui, (float)AFE_MIN(s > 0 ? s : 60, 300));
}

void afe_usage_release(afe_app *a) {
    afe_usage_db *exit_db = NULL;
    usage_req *ur = NULL;
    if (a->usage.job) {
        ur = a->usage.job->user;
        if (ur) ur->orphaned = true;
        afe_job_detach(&a->usage.job);
    }
    usage_trash_req *tr = NULL;
    if (a->usage.trash_job) {
        tr = a->usage.trash_job->user;
        afe_job_detach(&a->usage.trash_job);
    }
    if (tr) {
        while (!__atomic_load_n(&tr->worker_done, __ATOMIC_ACQUIRE)) usleep(1000);
        for (int i = 0; i < tr->count; i++) {
            if (!tr->items[i].ok) continue;
            usage_dirty_add(a, tr->items[i].root[0] ? tr->items[i].root : a->usage.root);
        }
        usage_trash_req_free(tr);
    }
    if (ur) {
        while (!__atomic_load_n(&ur->worker_done, __ATOMIC_ACQUIRE)) usleep(1000);
        exit_db = ur->db_owned && ur->db ? ur->db : a->usage.db;
    } else {
        exit_db = a->usage.db;
    }
    if (exit_db && exit_db->loaded && exit_db->delta_pending) {
        usage_req compact;
        memset(&compact, 0, sizeof compact);
        compact.db = exit_db;
        snprintf(compact.root, sizeof compact.root, "%s", exit_db->root);
        (void)usage_compact_request(&compact, "exit");
    }
    if (ur) usage_request_free(ur);
    usage_db_free(a->usage.db);
    a->usage.db = NULL;
    a->usage.job_kind = AFE_USAGE_JOB_NONE;
    a->usage.trashing = false;
    usage_flush_dirty(a);
    free(a->usage.dirty_roots);
    a->usage.dirty_roots = NULL;
    a->usage.dirty_root_count = 0;
    free(a->usage.tree);
    a->usage.tree = NULL;
    a->usage.tree_count = 0;
    for (int i = 0; i < a->usage.pick_count; i++) {
        free(a->usage.picks[i].path);
        a->usage.picks[i].path = NULL;
    }
    a->usage.pick_count = 0;
    a->usage.pick_bytes = a->usage.pick_disk = 0;
}

void afe_usage_open(afe_app *a) {
    if (!a->dialogs.usage) {
        if (a->usage.monitor_count == 0) monitors_load(a);
        a->dialogs.usage = true;
        a->usage.pick_list_open = false;
        a->usage.pick_confirm_open = false;
        a->usage.space_total = a->usage.space_free = 0;
        a->usage.space_root[0] = 0;
        a->usage.filter = AFE_USAGE_CAT_ALL;
        a->usage.search[0] = 0;
        a->usage.search_open = false;
        a->usage.ctx_node = -1;
        a->usage.last_click_node = -1;
        a->usage.last_click_time = 0;
        a->usage.tree_truncated = false;
        a->usage.tree_index_missing = false;
        a->usage.dbg_start_disabled = -1;
        if (a->usage.split_ratio <= 0.0f) a->usage.split_ratio = 0.38f;
        /* 没有重点对象时直接看整盘的下一层：一打开就是「谁最占空间」 */
        a->usage.level = a->usage.monitor_count > 0 ? 0 : 1;
        usage_root(a, a->usage.root, sizeof a->usage.root);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", a->usage.root);
        a->usage.sel = 0;
        usage_start_view(a, a->usage.level, a->usage.root);
    }
}

void afe_usage_close(afe_app *a) {
    if (a->usage.job && a->usage.job_kind == AFE_USAGE_JOB_VIEW) afe_job_cancel(a->usage.job);
    a->dialogs.usage = false;
    a->usage.want_view = false;
    a->usage.gen++;
    a->usage.view_state = 0;
    a->usage.pick_list_open = false;
    a->usage.pick_confirm_open = false;
    a->usage.ctx_node = -1;
    a->usage.hover_node = -1;
    free(a->usage.tree);
    a->usage.tree = NULL;
    a->usage.tree_count = 0;
    a->usage.tree_cursor = -1;
}

void afe_usage_reanalyze(afe_app *a) {
    if (!afe_usage_enabled(a)) afe_usage_set_enabled(a, true);
    char root[AFE_PATH_MAX];
    if (a->usage.level == 0) usage_root(a, root, sizeof root);
    else snprintf(root, sizeof root, "%s", a->usage.root);
    usage_start_scan(a, root, true);
}

void afe_usage_stop(afe_app *a) {
    if (a->usage.job && a->usage.job_kind == AFE_USAGE_JOB_SCAN) afe_job_cancel(a->usage.job);
    if (a->usage.refreshing) {
        a->usage.refreshing = false;
        a->usage.refresh_node = -1;
    }
}

void afe_usage_refresh_node(afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node < 0 || node >= u->tree_count || u->tree[node].removed) return;
    if (u->job || u->view_state == 1) return;
    char path[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;
    u->refreshing = true;
    u->refresh_node = node;
    usage_start_node_refresh(a, path, &u->tree[node]);
    if (!u->job) { u->refreshing = false; u->refresh_node = -1; }
}

void afe_usage_refresh_view(afe_app *a) {
    if (a->usage.view_state == 1) {
        usage_request_view(a, a->usage.level, a->usage.path);
        usage_stage_view(a);
        return;
    }
    usage_start_view(a, a->usage.level, a->usage.path);
}

void afe_usage_drill(afe_app *a, int row) {
    if (a->usage.view_state == 1) return;
    if (row < 0 || row >= a->usage.row_count) return;
    afe_usage_row *r = &a->usage.rows[row];
    a->usage.sel = row;
    if (!r->is_dir) return;
    if (a->usage.level == 0) {
        snprintf(a->usage.root, sizeof a->usage.root, "%s", r->path);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", r->path);
        a->usage.level = 1;
    } else {
        snprintf(a->usage.path, sizeof a->usage.path, "%s", r->path);
    }
    a->usage.sel = 0;
    usage_start_view(a, a->usage.level, a->usage.path);
}

void afe_usage_up(afe_app *a) {
    if (a->usage.view_state == 1) return;
    if (a->usage.level == 0) return;
    if (!strcmp(a->usage.path, a->usage.root)) {
        a->usage.level = 0;
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.root);
        return;
    }
    char parent[AFE_PATH_MAX];
    size_t rl = strlen(a->usage.root);
    bool within;
    if (!afe_path_parent(a->usage.path, parent, sizeof parent)) within = false;
    else if (rl == 1 && a->usage.root[0] == '/') within = parent[0] == '/';
    else within = !strncmp(parent, a->usage.root, rl) && (parent[rl] == 0 || parent[rl] == '/');
    if (!within) {
        a->usage.level = 0;
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.root);
        return;
    }
    snprintf(a->usage.path, sizeof a->usage.path, "%s", parent);
    a->usage.sel = 0;
    usage_start_view(a, 1, a->usage.path);
}

void afe_usage_open_selected(afe_app *a) {
    int i = a->usage.sel;
    if (i < 0 || i >= a->usage.row_count) return;
    const afe_usage_row *r = &a->usage.rows[i];
    if (!r->is_dir) {
        char parent[AFE_PATH_MAX];
        if (afe_path_parent(r->path, parent, sizeof parent)) {
            a->dialogs.usage = false;
            afe_defer_tab_open(a, parent, afe_path_last(r->path));
        }
        return;
    }
    a->dialogs.usage = false;
    afe_defer_go(a, r->path);
}

void afe_usage_reveal_selected(afe_app *a) {
    int i = a->usage.sel;
    if (i < 0 || i >= a->usage.row_count) return;
    afe_reveal_path(a, a->usage.rows[i].path);
}

void afe_usage_add_current(afe_app *a) {
    const char *path = afe_active(a)->dir.path;
    if (!path || path[0] != '/') return;
    if (!monitor_path_allowed(path)) {
        afe_note(a, "这个路径包含换行或制表符，不能加成重点监控对象", CUI_TONE_WARNING);
        return;
    }
    for (int i = 0; i < a->usage.monitor_count; i++)
        if (!strcmp(a->usage.monitors[i].path, path)) return;
    if (a->usage.monitor_count >= AFE_USAGE_MONITORS_MAX) {
        afe_note(a, "重点监控对象已经到上限了", CUI_TONE_WARNING);
        return;
    }
    afe_usage_monitor *m = &a->usage.monitors[a->usage.monitor_count++];
    snprintf(m->path, sizeof m->path, "%s", path);
    snprintf(m->name, sizeof m->name, "%s", afe_path_last(path));
    if (!monitors_save(a)) {
        a->usage.monitor_count--;
        afe_note(a, "重点监控对象没有保存下来，请重试", CUI_TONE_WARNING);
        return;
    }
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    if (a->dialogs.usage) usage_start_view(a, a->usage.level, a->usage.path);
}

void afe_usage_remove_monitor(afe_app *a, int index) {
    if (index < 0 || index >= a->usage.monitor_count) return;
    afe_usage_monitor removed = a->usage.monitors[index];
    int previous_count = a->usage.monitor_count;
    memmove(&a->usage.monitors[index], &a->usage.monitors[index + 1],
            (size_t)(a->usage.monitor_count - index - 1) * sizeof a->usage.monitors[0]);
    a->usage.monitor_count--;
    if (!monitors_save(a)) {
        memmove(&a->usage.monitors[index + 1], &a->usage.monitors[index],
                (size_t)(previous_count - index - 1) * sizeof a->usage.monitors[0]);
        a->usage.monitors[index] = removed;
        a->usage.monitor_count = previous_count;
        afe_note(a, "重点监控对象没有保存下来，请重试", CUI_TONE_WARNING);
        return;
    }
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    if (a->dialogs.usage) {
        a->usage.level = 0;
        usage_root(a, a->usage.root, sizeof a->usage.root);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", a->usage.root);
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.path);
    }
}

/* ------------------------------------------------------------------ */
/* 空间分析工作区                                                      */
/* ------------------------------------------------------------------ */

bool afe_usage_node_path(const afe_app *a, int node, char *out, size_t cap) {
    if (!a->usage.tree || node < 0 || node >= a->usage.tree_count) return false;
    return node_path_in(a->usage.tree_root, a->usage.tree, node, out, cap);
}

void afe_usage_recompute_filter(afe_app *a) {
    afe_usage *u = &a->usage;
    if (!u->tree || u->tree_count <= 0) {
        u->dbg_tree_match = 0;
        u->dbg_filter_match = 0;
        u->dbg_search_match = 0;
        u->sel_node = -1;
        usage_sync_cols(a);
        return;
    }
    const int filter = u->filter;
    const char *q = u->search;
    for (int i = u->tree_count - 1; i >= 1; i--) {
        afe_usage_node *n = &u->tree[i];
        n->self_match = n->visible = 0;
        n->match_bytes = n->match_disk = 0;
        n->match_files = 0;
        if (n->removed) continue;
        bool name_ok = !q[0] || ci_contains(n->name, q);
        if (!n->is_dir) {
            bool cat_ok = filter == AFE_USAGE_CAT_ALL || n->category == filter;
            if (name_ok && cat_ok) {
                n->self_match = n->visible = 1;
                n->match_bytes = n->bytes;
                n->match_disk = n->disk;
                n->match_files = 1;
            }
            continue;
        }
        uint64_t mb = 0, md = 0;
        uint32_t mf = 0;
        bool desc = false;
        for (uint32_t c = n->first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
            if (!u->tree[c].visible) continue;
            desc = true;
            mb += u->tree[c].match_bytes;
            md += u->tree[c].match_disk;
            mf += u->tree[c].match_files;
        }
        bool self = name_ok && (filter == AFE_USAGE_CAT_ALL ||
                                (n->cat_override && n->category == filter));
        if (self) {
            n->self_match = n->visible = 1;
            n->match_bytes = n->bytes;
            n->match_disk = n->disk;
            n->match_files = n->files;
        } else if (desc) {
            n->visible = 1;
            n->match_bytes = mb;
            n->match_disk = md;
            n->match_files = mf;
        }
    }

    afe_usage_node *root = &u->tree[0];
    root->self_match = 0;
    uint64_t rb = 0, rd = 0;
    uint32_t rf = 0;
    bool desc = false;
    for (uint32_t c = root->first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
        if (!u->tree[c].visible) continue;
        desc = true;
        rb += u->tree[c].match_bytes;
        rd += u->tree[c].match_disk;
        rf += u->tree[c].match_files;
    }
    bool all = filter == AFE_USAGE_CAT_ALL && !q[0];
    if (all) {
        root->visible = 1;
        root->match_bytes = root->bytes ? root->bytes : rb;
        root->match_disk = root->disk ? root->disk : rd;
        root->match_files = root->files ? root->files : rf;
    } else if (desc) {
        root->visible = 1;
        root->match_bytes = rb;
        root->match_disk = rd;
        root->match_files = rf;
    } else {
        root->visible = 0;
        root->match_bytes = root->match_disk = root->match_files = 0;
    }

    /* 被删掉的目录连同其子树一起隐藏，避免子项从已删除的分支里露出来 */
    for (int i = 1; i < u->tree_count; i++) {
        afe_usage_node *n = &u->tree[i];
        if (!n->visible) continue;
        uint32_t parent = n->parent;
        if (parent >= (uint32_t)u->tree_count || u->tree[parent].removed || !u->tree[parent].visible) {
            n->self_match = n->visible = 0;
            n->match_bytes = n->match_disk = 0;
            n->match_files = 0;
        }
    }

    bool constrained = filter != AFE_USAGE_CAT_ALL || q[0] != 0;
    if (constrained) {
        u->expanded[0] = true;
        for (int i = 1; i < u->tree_count; i++) {
            if (!u->tree[i].visible) continue;
            int p = (int)u->tree[i].parent;
            for (int guard = 0; p > 0 && guard <= AFE_USAGE_TREE_DEPTH + 1; guard++) {
                u->expanded[p] = true;
                uint32_t next = u->tree[p].parent;
                if (next >= (uint32_t)u->tree_count || next == (uint32_t)p) break;
                p = (int)next;
            }
        }
    }

    int shown = 0;
    int filter_matches = 0, search_matches = 0;
    for (int i = 0; i < u->tree_count; i++) {
        const afe_usage_node *n = &u->tree[i];
        if (n->visible) shown++;
        if (n->removed) continue;
        if (filter == AFE_USAGE_CAT_ALL || n->category == filter) filter_matches++;
        if (!q[0] || ci_contains(n->name, q)) search_matches++;
    }
    u->dbg_tree_match = shown;
    u->dbg_filter_match = filter_matches;
    u->dbg_search_match = search_matches;

    if (u->sel_node < 0 || u->sel_node >= u->tree_count || !u->tree[u->sel_node].visible) {
        int pick = -1;
        for (uint32_t c = root->first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
            if (u->tree[c].visible) { pick = (int)c; break; }
        }
        if (pick < 0 && root->visible) pick = 0;
        u->sel_node = pick;
        if (pick > 0) {
            for (int p = (int)u->tree[pick].parent; p >= 0; p = (int)u->tree[p].parent) {
                u->expanded[p] = true;
                if (p == 0) break;
            }
        }
    }
    usage_sync_cols(a);
}

static void usage_sync_picked(afe_app *a) {
    afe_usage *u = &a->usage;
    if (!u->tree) return;
    for (int i = 0; i < u->tree_count; i++) {
        u->tree[i].picked = 0;
        char path[AFE_PATH_MAX];
        node_path_in(u->tree_root, u->tree, i, path, sizeof path);
        for (int k = 0; k < u->pick_count; k++) {
            if (!strcmp(u->picks[k].path, path)) {
                u->tree[i].picked = 1;
                break;
            }
        }
    }
}

static void usage_sync_cols(afe_app *a) {
    afe_usage *u = &a->usage;
    for (int k = 0; k < AFE_USAGE_COL_MAX; k++) {
        u->col_stack[k] = -1;
    }
    u->col_stack[0] = 0;
    u->col_count = 1;
    if (!u->tree || u->tree_count <= 0) return;
    int sel = u->sel_node;
    if (sel <= 0 || sel >= u->tree_count || !u->tree[sel].visible) return;
    int chain[AFE_USAGE_TREE_DEPTH + 4];
    int n = 0;
    for (int at = sel; at > 0 && n < (int)(sizeof chain / sizeof chain[0]); at = (int)u->tree[at].parent)
        chain[n++] = at;
    for (int i = n - 1; i >= 0; i--) {
        int node = chain[i];
        int col = u->col_count - 1;
        if (col < 0 || col >= AFE_USAGE_COL_MAX) break;
        if ((int)u->tree[node].parent != u->col_stack[col]) break;
        if (u->tree[node].is_dir && u->col_count < AFE_USAGE_COL_MAX) {
            u->col_stack[u->col_count] = node;
            u->col_count++;
        }
    }
}

void afe_usage_select_node(afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node < 0 || node >= u->tree_count) return;
    bool changed = u->sel_node != node;
    u->sel_node = node;
    if (changed) u->reveal_node = node;
    for (int p = (int)u->tree[node].parent; p > 0; p = (int)u->tree[p].parent) u->expanded[p] = true;
    u->expanded[0] = true;
    u->tree_cursor = node;
    usage_sync_cols(a);
}

static void usage_begin_root(afe_app *a, const char *path, bool force_root) {
    if (!a->dialogs.usage || !path || path[0] != '/') return;
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    if (norm[0] != '/') return;
    afe_usage *u = &a->usage;
    size_t rl = strlen(u->root);
    bool within = false;
    if (u->root[0] == '/') {
        if (rl == 1) within = true;
        else within = !strncmp(norm, u->root, rl) && (norm[rl] == 0 || norm[rl] == '/');
    }
    if (force_root || !within) snprintf(u->root, sizeof u->root, "%s", norm);
    u->space_total = u->space_free = 0;
    u->space_root[0] = 0;
    snprintf(u->path, sizeof u->path, "%s", norm);
    u->level = 1;
    u->sel = 0;
    u->sel_node = -1;
    u->tree_cursor = -1;
    u->reveal_node = -1;
    u->hover_node = -1;
    u->last_click_node = -1;
    u->last_click_time = 0;
    u->search[0] = 0;
    u->ctx_node = -1;
    u->tree_index_missing = false;
    u->tree_truncated = false;
    usage_start_view(a, 1, norm);
}

void afe_usage_set_root(afe_app *a, const char *path) {
    usage_begin_root(a, path, false);
}

void afe_usage_set_volume_root(afe_app *a, const char *path) {
    usage_begin_root(a, path, true);
}

void afe_usage_drill_node(afe_app *a, int node) {
    char path[AFE_PATH_MAX];
    if (!a->usage.tree || node < 0 || node >= a->usage.tree_count) return;
    if (!a->usage.tree[node].is_dir) return;
    if (afe_usage_node_path(a, node, path, sizeof path)) afe_usage_set_root(a, path);
}

void afe_usage_set_filter(afe_app *a, int filter) {
    if (filter < 0 || filter >= AFE_USAGE_CAT_COUNT) return;
    a->usage.filter = filter;
    afe_usage_recompute_filter(a);
}

void afe_usage_set_view_mode(afe_app *a, int mode) {
    if (mode != AFE_USAGE_VIEW_TREEMAP && mode != AFE_USAGE_VIEW_COLUMNS) return;
    a->usage.view_mode = mode;
    a->usage.ctx_node = -1;
    a->usage.last_click_node = -1;
    a->usage.last_click_time = 0;
}

void afe_usage_col_choose(afe_app *a, int col, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || col < 0 || col >= AFE_USAGE_COL_MAX || col >= u->col_count) return;
    if (node < 0 || node >= u->tree_count || !u->tree[node].visible) return;
    if ((int)u->tree[node].parent != u->col_stack[col]) return;
    afe_usage_select_node(a, node);
}

bool afe_usage_node_picked(const afe_app *a, int node) {
    return a->usage.tree && node >= 0 && node < a->usage.tree_count && a->usage.tree[node].picked;
}

static void pick_recalc(afe_app *a) {
    afe_usage *u = &a->usage;
    u->pick_bytes = u->pick_disk = 0;
    for (int i = 0; i < u->pick_count; i++) {
        u->pick_bytes += u->picks[i].bytes;
        u->pick_disk += u->picks[i].disk;
    }
}

void afe_usage_pick_remove(afe_app *a, int index) {
    afe_usage *u = &a->usage;
    if (index < 0 || index >= u->pick_count) return;
    free(u->picks[index].path);
    if (index < u->pick_count - 1)
        memmove(&u->picks[index], &u->picks[index + 1],
                (size_t)(u->pick_count - index - 1) * sizeof u->picks[0]);
    u->pick_count--;
    pick_recalc(a);
    usage_sync_picked(a);
}

void afe_usage_pick_toggle(afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node <= 0 || node >= u->tree_count) return;
    afe_usage_node *n = &u->tree[node];
    if (n->removed || !n->visible) return;
    if (n->protected_path) {
        u->dbg_protected_blocked++;
        return;
    }
    char path[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;
    if (n->picked) {
        for (int i = 0; i < u->pick_count; i++)
            if (!strcmp(u->picks[i].path, path)) { afe_usage_pick_remove(a, i); return; }
        return;
    }
    for (int i = 0; i < u->pick_count; i++) {
        size_t pl = strlen(u->picks[i].path);
        if (!strncmp(path, u->picks[i].path, pl) && (path[pl] == '/' || path[pl] == 0)) return;
    }
    int replaced = 0;
    for (int i = 0; i < u->pick_count; i++)
        if (path_within(u->picks[i].path, path)) replaced++;
    if (u->pick_count - replaced >= AFE_USAGE_PICK_MAX) {
        afe_note(a, "待删列表已经到上限了", CUI_TONE_WARNING);
        return;
    }
    char *copy = strdup(path);
    if (!copy) return;
    struct stat st;
    bool have_identity = lstat(path, &st) == 0;
    /* 选了一个文件夹：先前选在它里面的子项就不重复算了 */
    for (int i = u->pick_count - 1; i >= 0; i--) {
        if (path_within(u->picks[i].path, path))
            afe_usage_pick_remove(a, i);
    }
    afe_usage_pick *p = &u->picks[u->pick_count];
    memset(p, 0, sizeof *p);
    p->path = copy;
    snprintf(p->root, sizeof p->root, "%s",
             u->tree_index_root[0] ? u->tree_index_root : (u->root[0] ? u->root : u->tree_root));
    snprintf(p->name, sizeof p->name, "%s", n->name);
    p->bytes = n->bytes;
    p->disk = n->disk;
    p->is_dir = n->is_dir != 0;
    p->has_identity = have_identity;
    if (have_identity) {
        p->dev = (uint64_t)st.st_dev;
        p->ino = (uint64_t)st.st_ino;
    }
    u->pick_count++;
    pick_recalc(a);
    usage_sync_picked(a);
}

static void tree_subtract_path(afe_app *a, const char *path) {
    afe_usage *u = &a->usage;
    if (!u->tree) return;
    int target = -1;
    for (int i = 1; i < u->tree_count; i++) {
        char p[AFE_PATH_MAX];
        node_path_in(u->tree_root, u->tree, i, p, sizeof p);
        if (!strcmp(p, path)) { target = i; break; }
    }
    if (target < 0 || u->tree[target].removed) return;
    uint64_t sb = u->tree[target].bytes, sd = u->tree[target].disk;
    uint32_t sf = u->tree[target].files;
    uint32_t sdirs = u->tree[target].dirs + (u->tree[target].is_dir ? 1u : 0u);
    for (int i = 1; i < u->tree_count; i++) {
        bool under = i == target;
        if (!under) {
            int p = (int)u->tree[i].parent;
            for (int guard = 0; p > 0 && guard <= AFE_USAGE_TREE_DEPTH + 1; guard++) {
                if (p == target) { under = true; break; }
                uint32_t next = u->tree[p].parent;
                if (next >= (uint32_t)u->tree_count || next == (uint32_t)p) break;
                p = (int)next;
            }
        }
        if (!under) continue;
        u->tree[i].removed = 1;
        u->tree[i].visible = 0;
        u->tree[i].picked = 0;
        u->tree[i].self_match = 0;
        u->tree[i].bytes = u->tree[i].disk = 0;
        u->tree[i].match_bytes = u->tree[i].match_disk = 0;
        u->tree[i].files = u->tree[i].match_files = 0;
    }
    for (int at = target; ; at = (int)u->tree[at].parent) {
        afe_usage_node *n = &u->tree[at];
        n->bytes = n->bytes > sb ? n->bytes - sb : 0;
        n->disk = n->disk > sd ? n->disk - sd : 0;
        n->files = n->files > sf ? n->files - sf : 0;
        n->dirs = n->dirs > sdirs ? n->dirs - sdirs : 0;
        if (at == 0) break;
    }
    u->total_bytes = u->total_bytes > sb ? u->total_bytes - sb : 0;
    u->total_disk = u->total_disk > sd ? u->total_disk - sd : 0;
    u->view_meta.bytes = u->view_meta.bytes > sb ? u->view_meta.bytes - sb : 0;
    u->view_meta.disk = u->view_meta.disk > sd ? u->view_meta.disk - sd : 0;
    u->view_meta.files = u->view_meta.files > sf ? u->view_meta.files - sf : 0;
    u->view_meta.dirs = u->view_meta.dirs > sdirs ? u->view_meta.dirs - sdirs : 0;
}

static bool path_under(const char *path, const char *root) {
    if (!path || !root || !*path || !*root) return false;
    size_t n = strlen(root);
    if (n == 1 && root[0] == '/') return path[0] == '/';
    return !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

static bool path_affects_view(const char *path, const char *view_root) {
    if (!path || !*path || !view_root || !*view_root) return false;
    return path_under(path, view_root) || path_under(view_root, path);
}

static const char *usage_view_path(const afe_usage *u) {
    if (u->view_state == 1) {
        if (u->want_view && u->want_path[0] == '/') return u->want_path;
        if (u->job && u->job_kind == AFE_USAGE_JOB_VIEW) {
            const usage_req *r = u->job->user;
            if (r && r->path[0]) return r->path;
        }
    }
    if (u->tree_root[0]) return u->tree_root;
    if (u->want_view && u->want_path[0] == '/') return u->want_path;
    return u->path;
}

static bool usage_trash_hits_path(const usage_trash_req *r, const char *path) {
    if (!path || !*path) return false;
    for (int i = 0; i < r->count; i++)
        if (r->items[i].ok && path_affects_view(r->items[i].path, path)) return true;
    return false;
}

static bool usage_trash_identity_ok(const usage_trash_item *it) {
    if (!it->has_identity) return false;
    struct stat st;
    if (lstat(it->path, &st) != 0) return false;
    return (uint64_t)st.st_dev == it->dev && (uint64_t)st.st_ino == it->ino;
}

static void usage_trash_work(afe_job *j) {
    usage_trash_req *r = j->user;
    for (int i = 0; i < r->count; i++) {
        if (!afe_job_pause_point(j)) break;
        char err[256] = "";
        bool ok;
        if (usage_trash_identity_ok(&r->items[i])) {
            ok = afe_op_trash(r->items[i].path, err, sizeof err);
        } else {
            ok = false;
            snprintf(err, sizeof err, "项目已变化，请重新选择");
        }
        afe_job_add(j, 0, 1);
        if (ok) {
            r->items[i].ok = true;
            r->ok_count++;
        } else {
            if (afe_job_cancelled(j)) break;
            r->failed++;
            if (!r->error[0]) snprintf(r->error, sizeof r->error, "%s", err);
        }
    }
    __atomic_store_n(&r->worker_done, 1, __ATOMIC_RELEASE);
}

static void usage_trash_done(afe_job *j) {
    usage_trash_req *r = j->user;
    afe_app *a = r->a;
    afe_usage *u = &a->usage;
    if (u->trash_job == j) u->trash_job = NULL;
    u->trashing = false;
    u->pick_confirm_open = false;
    u->dbg_trash_ok = r->ok_count;
    u->dbg_trash_failed = r->failed;
    bool view_removed = false;
    bool any_ok = false;
    bool view_affected = false;
    char next_root[AFE_PATH_MAX] = "";
    const char *view_path = usage_view_path(u);
    const char *view_root = u->root[0] ? u->root : u->tree_index_root;
    for (int i = 0; i < r->count; i++) {
        usage_trash_item *it = &r->items[i];
        if (!it->ok) continue;
        any_ok = true;
        if (a->dialogs.usage && !view_removed && view_path[0] &&
            path_under(view_path, it->path)) {
            view_removed = true;
            if (!afe_path_parent(it->path, next_root, sizeof next_root)) next_root[0] = 0;
        }
        if ((view_root[0] && it->root[0] && !strcmp(view_root, it->root)) ||
            path_affects_view(it->path, view_path))
            view_affected = true;
        tree_subtract_path(a, it->path);
        for (int k = u->pick_count - 1; k >= 0; k--) {
            if (!strcmp(u->picks[k].path, it->path)) afe_usage_pick_remove(a, k);
        }
        usage_dirty_add(a, it->root[0] ? it->root : view_root);
    }
    if (any_ok) {
        if (view_affected) {
            u->view_meta.dirty = true;
            u->view_meta.stale = true;
            u->recon_stale = true;
        }
        usage_flush_dirty(a);
    }
    if (view_removed && a->dialogs.usage) {
        afe_usage_set_root(a, next_root[0] ? next_root : "/");
    } else if (a->dialogs.usage && any_ok && u->job && u->job_kind == AFE_USAGE_JOB_VIEW && !u->want_view) {
        usage_req *vr = u->job->user;
        if (vr && usage_trash_hits_path(r, vr->path)) {
            usage_request_view(a, u->level, u->path);
            usage_stage_view(a);
            afe_job_cancel(u->job);
        } else {
            if (u->tree) afe_usage_recompute_filter(a);
            if (u->tree) usage_sync_picked(a);
        }
    } else if (!u->tree && a->dialogs.usage) {
        afe_usage_refresh_view(a);
    } else {
        if (u->tree) afe_usage_recompute_filter(a);
        if (u->tree) usage_sync_picked(a);
    }
    char msg[640];
    if (afe_job_cancelled(j)) snprintf(msg, sizeof msg, "已取消：移到废纸篓 %d 项", r->ok_count);
    else if (r->failed) snprintf(msg, sizeof msg, "%d 项没能移到废纸篓：%s", r->failed, r->error);
    else snprintf(msg, sizeof msg, "已移到废纸篓 %d 项", r->ok_count);
    afe_note(a, msg, r->failed ? CUI_TONE_DANGER : afe_job_cancelled(j) ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
    if (r->failed) afe_job_fail(j);
    usage_trash_req_free(r);
}

void afe_usage_trash_picks(afe_app *a) {
    afe_usage *u = &a->usage;
    if (u->trashing || u->pick_count <= 0) return;
    usage_trash_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->count = u->pick_count;
    r->items = calloc((size_t)r->count, sizeof *r->items);
    if (!r->items) {
        free(r);
        return;
    }
    for (int i = 0; i < r->count; i++) {
        usage_trash_item *it = &r->items[i];
        it->path = strdup(u->picks[i].path);
        if (!it->path) {
            usage_trash_req_free(r);
            return;
        }
        snprintf(it->root, sizeof it->root, "%s",
                 u->picks[i].root[0] ? u->picks[i].root : u->root);
        it->dev = u->picks[i].dev;
        it->ino = u->picks[i].ino;
        it->has_identity = u->picks[i].has_identity;
    }
    u->trashing = true;
    afe_job *job = afe_job_run(a, AFE_JOB_DELETE, usage_trash_work, usage_trash_done, r, "正在移到废纸篓");
    if (!job) {
        u->trashing = false;
        usage_trash_req_free(r);
        afe_note(a, "无法启动移到废纸篓任务", CUI_TONE_DANGER);
        return;
    }
    u->trash_job = job;
}

void afe_usage_reveal_node(afe_app *a, int node) {
    char path[AFE_PATH_MAX];
    if (afe_usage_node_path(a, node, path, sizeof path)) afe_reveal_path(a, path);
}

void afe_usage_open_node(afe_app *a, int node) {
    char path[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;
    if (a->usage.tree[node].is_dir) {
        a->dialogs.usage = false;
        afe_defer_go(a, path);
        return;
    }
    char parent[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) return;
    a->dialogs.usage = false;
    afe_defer_tab_open(a, parent, afe_path_last(path));
}
