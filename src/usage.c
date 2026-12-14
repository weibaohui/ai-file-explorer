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

#include "app.h"
#include "monotonic.h"
#include "platform/native.h"
#include "platform/idle.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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
#define USAGE_FLUSH_RECORDS    256
#define USAGE_FLUSH_MS         2000.0
#define USAGE_FULL_RESCAN_SEC  (30LL * 86400)
#define USAGE_DEFAULT_WINDOW   "01:30-05:00"
#define USAGE_DEFAULT_STALE    7

#define REC_COMPLETE  'c'
#define REC_PARTIAL   'p'

typedef struct {
    uint32_t path_off;
    int64_t mtime;
    uint64_t bytes, disk;
    uint32_t files, dirs;
    uint8_t flags;
    bool dead;
} usage_rec;

struct afe_usage_db {
    char *arena;
    size_t arena_len, arena_cap;
    usage_rec *rec;
    int count, cap;
    int *slots;                   /* 存记录下标 + 1，0 是空槽 */
    int slot_cap;
    bool loaded;
};

typedef struct {
    uint64_t dev, ino;
} usage_ino;

typedef struct {
    usage_ino *key;
    size_t cap, count;
    bool capped;
} usage_ino_set;

typedef struct {
    DIR *dp;
    size_t len;
    int64_t mtime;
    uint64_t bytes, disk;
    uint32_t files, dirs;
    bool incomplete;
} usage_frame;

typedef struct {
    afe_app *a;
    int kind;                     /* 1 扫描，2 视图 */
    uint32_t gen;
    bool manual, force_full, fast;
    int stale_days;
    int start_min, end_min;
    int idle_sec;
    char root[AFE_PATH_MAX];
    char path[AFE_PATH_MAX];
    int level;
    int monitor_count;
    afe_usage_monitor monitors[AFE_USAGE_MONITORS_MAX];
    afe_usage_db *db;
    bool db_owned;
    afe_usage_meta meta;

    bool finished, stopped, failed, too_big;
    bool too_big_done;
    bool worker_done;
    bool orphaned;
    int err;
    uint64_t bytes, disk;
    uint32_t files, dirs, unreadable;
    int open_calls, skip_calls, records;
    double scan_ms;
    char why[64];

    int view_state;
    int row_count;
    afe_usage_row rows[AFE_USAGE_ROWS_MAX];
    uint64_t total_bytes, total_disk;
    bool recon_stale;
} usage_req;

typedef struct {
    usage_req *r;
    afe_job *j;
    afe_usage_db *db;
    char path[AFE_PATH_MAX];
    usage_frame stack[USAGE_MAX_DEPTH];
    int top;
    FILE *out;
    int written;
    int seen;
    uint64_t pend_bytes;
    int pend_items;
    double last_flush;
    usage_ino_set inos;
    bool stopped;
} usage_scan;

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

static bool is_dot(const char *name) {
    return name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0));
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
    char line[512];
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
    }
    fclose(fp);
    m->present = m->last_complete > 0;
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
    if (!afe_user_data_end(fp, path, tmp)) return false;
    m->present = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* 索引                                                                */
/* ------------------------------------------------------------------ */

static size_t db_bytes(const afe_usage_db *db);

static afe_usage_db *db_new(void) {
    return calloc(1, sizeof(afe_usage_db));
}

static void db_free(afe_usage_db *db) {
    if (!db) return;
    free(db->arena);
    free(db->rec);
    free(db->slots);
    free(db);
}

static void db_reset(afe_usage_db *db) {
    db->arena_len = 0;
    db->count = 0;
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

static usage_rec *db_find(afe_usage_db *db, const char *path) {
    if (!db || !db->slots || !db->slot_cap) return NULL;
    int at = (int)(hash_path(path) & (uint64_t)(db->slot_cap - 1));
    for (int n = 0; n < db->slot_cap; n++) {
        int i = db->slots[at];
        if (!i) return NULL;
        usage_rec *r = &db->rec[i - 1];
        if (!r->dead && !strcmp(rec_path(db, r), path)) return r;
        at = (at + 1) & (db->slot_cap - 1);
    }
    return NULL;
}

static usage_rec *db_set(afe_usage_db *db, const char *path, int64_t mtime, uint64_t bytes,
                         uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    if (!db) return NULL;
    if (!db->slot_cap && !db_rehash(db, 1024)) return NULL;
    usage_rec *r = db_find(db, path);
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
        r->path_off = db_put_path(db, path);
        if (r->path_off == UINT32_MAX) { db->count--; return NULL; }
        int at = (int)(hash_path(path) & (uint64_t)(db->slot_cap - 1));
        while (db->slots[at]) at = (at + 1) & (db->slot_cap - 1);
        db->slots[at] = db->count;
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

static void db_kill(afe_usage_db *db, const char *path) {
    usage_rec *r = db_find(db, path);
    if (r) r->dead = true;
}

static size_t db_bytes(const afe_usage_db *db) {
    return db->arena_len + (size_t)db->count * sizeof *db->rec + (size_t)db->slot_cap * sizeof *db->slots;
}

static int db_live_count(const afe_usage_db *db) {
    int n = 0;
    for (int i = 0; i < db->count; i++) if (!db->rec[i].dead) n++;
    return n;
}

static void db_load(afe_usage_db *db, const char *file) {
    db->loaded = true;
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, fp)) >= 0) {
        bool had_nl = n > 0 && line[n - 1] == '\n';
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!had_nl) break;                 /* 写到一半留下的残行：丢掉 */
        if (n < 3) continue;
        if (line[0] == 'I' && line[1] == '\t') db_kill(db, line + 2);
        else if (line[0] == 'D' && line[1] == '\t') {
            char *f[7];
            int k = 0;
            f[k++] = line + 2;
            for (char *p = line + 2; *p && k < 7; p++)
                if (*p == '\t') { *p = 0; f[k++] = p + 1; }
            if (k < 7) continue;
            int64_t mt = (int64_t)strtoll(f[1], NULL, 10);
            uint64_t bytes = strtoull(f[2], NULL, 10);
            uint64_t disk = strtoull(f[3], NULL, 10);
            uint32_t files = (uint32_t)strtoul(f[4], NULL, 10);
            uint32_t dirs = (uint32_t)strtoul(f[5], NULL, 10);
            uint8_t flags = f[6][0] == REC_COMPLETE ? REC_COMPLETE : REC_PARTIAL;
            if (!strchr(f[0], '\t') && !strchr(f[0], '\n')) db_set(db, f[0], mt, bytes, disk, files, dirs, flags);
        }
        if (db_bytes(db) > USAGE_MAX_BYTES || db->count >= USAGE_MAX_DIRS) break;
    }
    free(line);
    fclose(fp);
}

static bool db_compact(afe_usage_db *db, const char *file) {
    char tmp[AFE_PATH_MAX + 16];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    for (int i = 0; i < db->count; i++) {
        usage_rec *r = &db->rec[i];
        if (r->dead) continue;
        const char *path = rec_path(db, r);
        if (strchr(path, '\t') || strchr(path, '\n')) continue;
        fprintf(fp, "D\t%s\t%lld\t%llu\t%llu\t%u\t%u\t%c\n", path, (long long)r->mtime,
                (unsigned long long)r->bytes, (unsigned long long)r->disk, r->files, r->dirs,
                r->flags == REC_COMPLETE ? REC_COMPLETE : REC_PARTIAL);
    }
    return afe_user_data_end(fp, file, tmp);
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

static void scan_write(usage_scan *c, const char *path, int64_t mtime, uint64_t bytes,
                       uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    usage_req *r = c->r;
    if (c->db->count >= USAGE_MAX_DIRS || db_bytes(c->db) >= USAGE_MAX_BYTES) {
        r->too_big = true;
        c->stopped = true;
        return;
    }
    if (!db_set(c->db, path, mtime, bytes, disk, files, dirs, flags)) r->failed = true;
    if (!c->out) return;
    if (strchr(path, '\t') || strchr(path, '\n')) { r->unreadable++; return; }
    fprintf(c->out, "D\t%s\t%lld\t%llu\t%llu\t%u\t%u\t%c\n", path, (long long)mtime,
            (unsigned long long)bytes, (unsigned long long)disk, files, dirs, flags);
    c->written++;
    if (ferror(c->out) || ftell(c->out) > (long)USAGE_MAX_BYTES) {
        r->too_big = true;
        c->stopped = true;
    }
}

static void scan_invalidate(usage_scan *c, const char *path) {
    usage_req *r = c->r;
    if (!c->db || !db_find(c->db, path)) return;
    db_kill(c->db, path);
    if (!c->out) return;
    fprintf(c->out, "I\t%s\n", path);
    if (ferror(c->out)) {
        r->failed = true;
        c->stopped = true;
        return;
    }
    fflush(c->out);                         /* 作废先落盘：崩了以后父目录一定要再进 */
    if (ferror(c->out)) { r->failed = true; c->stopped = true; }
}

static void scan_flush(usage_scan *c, bool force) {
    if (!c->out) return;
    double t = now_ms();
    if (force || c->written >= USAGE_FLUSH_RECORDS || t - c->last_flush >= USAGE_FLUSH_MS) {
        fflush(c->out);
        c->written = 0;
        c->last_flush = t;
    }
}

static void scan_progress(usage_scan *c) {
    if (c->pend_items) {
        afe_job_add(c->j, c->pend_bytes, c->pend_items);
        c->pend_bytes = 0;
        c->pend_items = 0;
    }
}

static bool scan_limits_ok(usage_scan *c);
static void scan_prepare(usage_scan *c) {
    usage_req *r = c->r;
    errno = 0;
    if (!scan_limits_ok(c)) r->stopped = true;
}

static bool scan_limits_ok(usage_scan *c) {
    usage_req *r = c->r;
    if (!afe_job_pause_point(c->j)) { snprintf(r->why, sizeof r->why, "cancelled"); return false; }
    if (r->manual) return true;
    int minute = 0;
    local_now(&minute, NULL);
    if (!inside_window(r->start_min, r->end_min, minute)) {
        snprintf(r->why, sizeof r->why, "window");
        return false;
    }
    if (!usage_power_ok()) { snprintf(r->why, sizeof r->why, "battery"); return false; }
    if (r->idle_sec > 0) {
        int64_t idle = usage_idle_ms(r->a);
        if (idle < (int64_t)r->idle_sec * 1000) { snprintf(r->why, sizeof r->why, "user"); return false; }
    }
    return true;
}

static void frame_finish(usage_scan *c) {
    usage_frame *f = &c->stack[c->top];
    c->path[f->len] = 0;
    scan_write(c, c->path, f->mtime, f->bytes, f->disk, f->files, f->dirs,
               f->incomplete ? REC_PARTIAL : REC_COMPLETE);
    if (c->top > 0) {
        usage_frame *p = &c->stack[c->top - 1];
        p->bytes += f->bytes;
        p->disk += f->disk;
        p->files += f->files;
        p->dirs += f->dirs;
        if (f->incomplete) p->incomplete = true;
    }
    closedir(f->dp);
    c->top--;
}

static void scan_walk(usage_scan *c, int64_t root_mtime) {
    usage_req *r = c->r;
    DIR *dp = opendir(c->path);
    if (!dp) { r->failed = true; r->err = errno; c->stopped = true; return; }
    r->open_calls++;
    c->top = 0;
    c->stack[0] = (usage_frame){ .dp = dp, .len = strlen(c->path), .mtime = root_mtime };
    while (c->top >= 0) {
        usage_frame *f = &c->stack[c->top];
        errno = 0;
        struct dirent *de = readdir(f->dp);
        if (!de) {
            if (errno != 0) f->incomplete = true;
            frame_finish(c);
            continue;
        }
        if (is_dot(de->d_name)) continue;
        /* 默认范围是整盘：外置卷、网络卷都挂在 /Volumes 下面，默认不跟进去；
         * 用户要盯的话，把那个卷加成重点对象（这时 root 不是 /，照常扫） */
        if (!strcmp(r->root, "/") && f->len == 1 && !strcmp(de->d_name, "Volumes")) continue;
        size_t nl = strlen(de->d_name);
        if (f->len + 1 + nl >= sizeof c->path) { f->incomplete = true; continue; }
        c->path[f->len] = '/';
        memcpy(c->path + f->len + 1, de->d_name, nl + 1);
        c->seen++;

        bool is_dir = de->d_type == DT_DIR;
        struct stat st;
        bool have = false;
        if (de->d_type == DT_UNKNOWN || de->d_type == DT_LNK || is_dir) {
            if (lstat(c->path, &st) == 0) {
                have = true;
                is_dir = de->d_type == DT_LNK ? false : S_ISDIR(st.st_mode);
            } else if (is_dir) {
                f->incomplete = true;
            }
        }

        if (is_dir) {
            f->dirs++;
            int64_t mt = have ? mtime_ns(&st) : -1;
            if (!have && lstat(c->path, &st) == 0) { have = true; mt = mtime_ns(&st); }
            usage_rec *cached = db_find(c->db, c->path);
            if (!r->force_full && cached && cached->mtime == mt && cached->flags == REC_COMPLETE) {
                f->bytes += cached->bytes;
                f->disk += cached->disk;
                f->files += cached->files;
                f->dirs += cached->dirs;
                r->skip_calls++;
                c->pend_items++;
            } else if (c->top + 1 >= USAGE_MAX_DEPTH) {
                f->incomplete = true;
                char *save = strdup(c->path);
                if (save) {
                    scan_write(c, save, mt, 0, 0, 0, 0, REC_PARTIAL);
                    free(save);
                }
            } else {
                DIR *sub = opendir(c->path);
                if (!sub) {
                    f->incomplete = true;
                    char *save = strdup(c->path);
                    if (save) {
                        scan_write(c, save, mt, 0, 0, 0, 0, REC_PARTIAL);
                        free(save);
                    }
                } else {
                    r->open_calls++;
                    scan_invalidate(c, c->path);
                    size_t len = f->len + 1 + nl;
                    c->top++;
                    c->stack[c->top] = (usage_frame){ .dp = sub, .len = len, .mtime = mt };
                }
            }
        } else {
            if (!have && lstat(c->path, &st) != 0) { f->incomplete = true; continue; }
            if (st.st_nlink > 1 && ino_seen(&c->inos, (uint64_t)st.st_dev, (uint64_t)st.st_ino)) {
                c->pend_items++;
            } else {
                f->files++;
                f->bytes += (uint64_t)st.st_size;
                f->disk += (uint64_t)st.st_blocks * 512;
                c->pend_bytes += (uint64_t)st.st_size;
                c->pend_items++;
            }
        }

        if (c->seen % USAGE_BATCH == 0) {
            scan_progress(c);
            scan_flush(c, false);
            if (!r->fast) usleep(4000);
            if (!scan_limits_ok(c)) { c->stopped = true; break; }
        }
    }
    scan_progress(c);
    while (c->top >= 0) {
        closedir(c->stack[c->top].dp);
        c->top--;
    }
    if (!c->stopped) {
        /* frame_finish 已经把根的总量写进 db；从根记录取回来当这一趟的结果 */
        const char *root = c->path;
        char root2[AFE_PATH_MAX];
        snprintf(root2, sizeof root2, "%s", r->root);
        usage_rec *rec = db_find(c->db, root2);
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

static void scan_run(usage_req *r, afe_job *j) {
    double t0 = now_ms();
    usage_scan c;
    memset(&c, 0, sizeof c);
    c.r = r;
    c.j = j;
    if (!r->db) { r->db = db_new(); r->db_owned = true; }
    if (!r->db) { r->failed = true; r->err = ENOMEM; goto out; }
    scan_prepare(&c);
    if (r->stopped) goto out;
    if (!r->db->loaded) {
        char file[AFE_PATH_MAX];
        idx_path(r->root, file, sizeof file);
        db_load(r->db, file);
    }
    c.db = r->db;
    snprintf(c.path, sizeof c.path, "%s", r->root);
    size_t n = strlen(c.path);
    while (n > 1 && c.path[n - 1] == '/') c.path[--n] = 0;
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
        c.out = fopen(file, r->force_full ? "w" : "a");
        if (!c.out) {
            r->failed = true;
            r->err = errno;
            goto out;
        }
        if (r->force_full) {
            /* 全量重扫从这一趟开始算：先记下 last_full 再截断。万一中途退出，下次不会又从头
             * 截一遍，而是照常从根重走、复用已经写完的子目录记录 */
            r->meta.last_full = now_sec();
            if (!meta_save(r->root, &r->meta)) r->failed = true;
            db_reset(c.db);
        }
        c.last_flush = now_ms();
    }

    scan_walk(&c, mt);
    if (c.stopped) r->stopped = true;
    if (r->too_big) r->stopped = true;
    scan_flush(&c, true);
    if (c.out) { fclose(c.out); c.out = NULL; }

out:
    if (c.stopped) r->stopped = true;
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
        char file[AFE_PATH_MAX];
        idx_path(r->root, file, sizeof file);
        compacted = db_compact(c.db, file);
        if (!compacted || !meta_save(r->root, &r->meta)) r->failed = true;
    }
}

/* ------------------------------------------------------------------ */
/* 视图                                                                */
/* ------------------------------------------------------------------ */

static int row_cmp(const void *a, const void *b) {
    const afe_usage_row *x = a, *y = b;
    if (x->disk != y->disk) return x->disk < y->disk ? 1 : -1;
    if (x->bytes != y->bytes) return x->bytes < y->bytes ? 1 : -1;
    return strcmp(x->name, y->name);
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
            row->incomplete = true;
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
        } else {
            row->incomplete = true;
        }
        total += row->disk;
    }
    r->row_count = n;
    r->total_disk = total;
    r->total_bytes = 0;
    for (int i = 0; i < n; i++) r->total_bytes += r->rows[i].bytes;
    r->view_state = 2;
}

static void view_dir(usage_req *r, afe_job *j) {
    usage_rec *self = db_find(r->db, r->path);
    uint64_t total_disk = self ? self->disk : 0;
    uint64_t total_bytes = self ? self->bytes : 0;
    afe_usage_row tmp[512];
    int n = 0;
    DIR *dp = opendir(r->path);
    if (!dp) { r->view_state = 3; r->err = errno; return; }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && n < (int)(sizeof tmp / sizeof tmp[0])) {
        if ((n & 63) == 0 && !afe_job_pause_point(j)) {
            r->view_state = 3;
            r->err = ECANCELED;
            closedir(dp);
            return;
        }
        if (is_dot(de->d_name)) continue;
        char full[AFE_PATH_MAX];
        if ((size_t)snprintf(full, sizeof full, "%s/%s", r->path, de->d_name) >= sizeof full) continue;
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        afe_usage_row *row = &tmp[n];
        memset(row, 0, sizeof *row);
        snprintf(row->name, sizeof row->name, "%s", de->d_name);
        snprintf(row->path, sizeof row->path, "%s", full);
        if (S_ISDIR(st.st_mode)) {
            row->is_dir = true;
            usage_rec *rec = db_find(r->db, full);
            if (rec) {
                row->bytes = rec->bytes;
                row->disk = rec->disk;
                row->incomplete = rec->flags != REC_COMPLETE;
            } else {
                row->incomplete = true;
            }
        } else {
            row->bytes = (uint64_t)st.st_size;
            row->disk = (uint64_t)st.st_blocks * 512;
        }
        if (!self) {
            total_disk += row->disk;
            total_bytes += row->bytes;
        }
        n++;
    }
    closedir(dp);
    qsort(tmp, (size_t)n, sizeof tmp[0], row_cmp);
    if (n > AFE_USAGE_ROWS_MAX) n = AFE_USAGE_ROWS_MAX;
    memcpy(r->rows, tmp, (size_t)n * sizeof tmp[0]);
    r->row_count = n;
    r->total_disk = total_disk;
    r->total_bytes = total_bytes;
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

static void view_run(usage_req *r, afe_job *j) {
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    if (!r->db) { r->db = db_new(); r->db_owned = true; }
    if (!r->db) { r->view_state = 3; r->err = ENOMEM; return; }
    char file[AFE_PATH_MAX];
    idx_path(r->root, file, sizeof file);
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    if (!r->db->loaded) db_load(r->db, file);
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    meta_load(r->root, &r->meta);
    r->meta.stale = !r->meta.present || now_sec() - r->meta.last_complete > (int64_t)r->stale_days * 86400;
    if (r->level == 0) view_roots(r);
    else view_dir(r, j);
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    r->recon_stale = view_reconcile(r);
    if (r->recon_stale) r->meta.stale = true;
}

/* ------------------------------------------------------------------ */
/* 任务提交与收尾                                                      */
/* ------------------------------------------------------------------ */

static void usage_job_work(afe_job *j) {
    usage_req *r = j->user;
    if (r->kind == 1) scan_run(r, j);
    else view_run(r, j);
    __atomic_store_n(&r->worker_done, true, __ATOMIC_RELEASE);
}

static void usage_start_view(afe_app *a, int level, const char *path);
static void usage_start_scan(afe_app *a, const char *root, bool manual);

static void usage_done(afe_job *j) {
    usage_req *r = j->user;
    afe_app *a = r->a;
    if (a->usage.job == j) a->usage.job = NULL;
    a->usage.job_kind = 0;
    if (r->db_owned && r->db && r->orphaned) {
        db_free(r->db);
        r->db = NULL;
    } else if (r->db_owned && r->db) {
        db_free(a->usage.db);
        a->usage.db = r->db;
    }
    if (r->orphaned) {
        free(r);
        return;
    }
    if (r->kind == 1) {
        a->usage.dbg_open_calls = r->open_calls;
        a->usage.dbg_skip_calls = r->skip_calls;
        a->usage.dbg_records = r->records;
        a->usage.dbg_finished = r->finished ? 1 : 0;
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
    } else if (r->gen == a->usage.gen) {
        if (!afe_job_cancelled(j)) {
            a->usage.view_state = r->view_state;
            a->usage.row_count = r->row_count;
            a->usage.total_bytes = r->total_bytes;
            a->usage.total_disk = r->total_disk;
            a->usage.view_meta = r->meta;
            a->usage.recon_stale = r->recon_stale;
            memcpy(a->usage.rows, r->rows, (size_t)r->row_count * sizeof r->rows[0]);
            if (a->usage.sel >= r->row_count) a->usage.sel = r->row_count ? 0 : -1;
        } else if (a->usage.view_state == 1) {
            a->usage.view_state = 0;
        }
    }
    if (a->usage.want_view) usage_start_view(a, a->usage.want_level, a->usage.want_path);
    free(r);
}

static bool usage_submit(afe_app *a, usage_req *r, const char *title) {
    r->a = a;
    a->usage.job = afe_job_run(a, AFE_JOB_USAGE, usage_job_work, usage_done, r, title);
    if (!a->usage.job) {
        if (r->db_owned) db_free(r->db);
        free(r);
        return false;
    }
    a->usage.job->wake_ms = 2000;
    afe_job_set_detail(a->usage.job, r->kind == 1 ? r->root : r->path);
    a->usage.job_kind = r->kind;
    return true;
}

static bool monitor_path_allowed(const char *path) {
    return path && *path && !strchr(path, '\t') && !strchr(path, '\n') && !strchr(path, '\r');
}

static void usage_request_view(afe_app *a, int level, const char *path) {
    snprintf(a->usage.want_path, sizeof a->usage.want_path, "%s", path ? path : "");
    a->usage.want_level = level;
    a->usage.want_view = true;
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

static void usage_start_view(afe_app *a, int level, const char *path) {
    if (!a->dialogs.usage) {
        a->usage.want_view = false;
        return;
    }
    if (a->usage.job) {
        usage_request_view(a, level, path);
        usage_stage_view(a);
        return;
    }
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = 2;
    r->gen = ++a->usage.gen;
    r->level = level;
    r->stale_days = afe_usage_stale_days(a);
    if (level == 0) usage_root(a, r->root, sizeof r->root);
    else snprintf(r->root, sizeof r->root, "%s", a->usage.root);
    r->monitor_count = AFE_MIN(a->usage.monitor_count, AFE_USAGE_MONITORS_MAX);
    memcpy(r->monitors, a->usage.monitors, (size_t)r->monitor_count * sizeof r->monitors[0]);
    snprintf(r->path, sizeof r->path, "%s", path ? path : r->root);
    r->db = a->usage.db;
    r->db_owned = false;
    a->usage.want_view = false;
    a->usage.view_state = 1;
    usage_apply_request(a, level, r->path);
    if (!usage_submit(a, r, "正在读取占用索引")) {
        a->usage.view_state = 3;
    }
}

static void usage_start_scan(afe_app *a, const char *root, bool manual) {
    if (a->usage.job) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = 1;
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
    size_t n = strlen(r->root);
    while (n > 1 && r->root[n - 1] == '/') r->root[--n] = 0;
    meta_load(r->root, &r->meta);
    r->force_full = manual || !r->meta.last_full || now_sec() - r->meta.last_full > USAGE_FULL_RESCAN_SEC;
    if (r->force_full) r->meta.last_full = 0;
    r->db = a->usage.db;
    r->db_owned = false;
    if (!usage_submit(a, r, manual ? "正在分析磁盘占用" : "闲时分析磁盘占用")) {
        a->usage.dbg_finished = 0;
    }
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

void afe_usage_init(afe_app *a) {
    a->usage.last_input_ms = (int64_t)now_ms();
    a->usage.sel = -1;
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
        if (a->usage.job_kind == 1 && a->usage.job) afe_job_cancel(a->usage.job);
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
        if (a->usage.job_kind == 1 && a->usage.job) afe_job_cancel(a->usage.job);
        return;
    }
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
        bool manual = req && req->kind == 1 && req->manual;
        if (a->usage.job_kind == 1 && !manual && !a->usage.job->foreground) {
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
    bool running = a->usage.job != NULL;
    if (running) {
        usage_req *r = a->usage.job->user;
        if (r) r->orphaned = true;
        afe_job_detach(&a->usage.job);
        while (!__atomic_load_n(&r->worker_done, __ATOMIC_ACQUIRE)) usleep(1000);
        if (r->db_owned && r->db) {
            db_free(r->db);
            r->db = NULL;
        } else {
            db_free(a->usage.db);
        }
        a->usage.db = NULL;
        free(r);
    }
    a->usage.job_kind = 0;
    if (!running) {
        db_free(a->usage.db);
        a->usage.db = NULL;
    }
}

void afe_usage_open(afe_app *a) {
    if (!a->dialogs.usage) {
        if (a->usage.monitor_count == 0) monitors_load(a);
        a->dialogs.usage = true;
        /* 没有重点对象时直接看整盘的下一层：一打开就是「谁最占空间」 */
        a->usage.level = a->usage.monitor_count > 0 ? 0 : 1;
        usage_root(a, a->usage.root, sizeof a->usage.root);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", a->usage.root);
        a->usage.sel = 0;
        usage_start_view(a, a->usage.level, a->usage.root);
    }
}

void afe_usage_close(afe_app *a) {
    a->dialogs.usage = false;
    a->usage.want_view = false;
    a->usage.gen++;
    a->usage.view_state = 0;
}

void afe_usage_reanalyze(afe_app *a) {
    char root[AFE_PATH_MAX];
    if (a->usage.level == 0) usage_root(a, root, sizeof root);
    else snprintf(root, sizeof root, "%s", a->usage.root);
    usage_start_scan(a, root, true);
}

void afe_usage_stop(afe_app *a) {
    if (a->usage.job && a->usage.job_kind == 1) afe_job_cancel(a->usage.job);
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
    if (!afe_path_parent(a->usage.path, parent, sizeof parent) || strlen(parent) < strlen(a->usage.root)) {
        a->usage.level = 0;
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.root);
        return;
    }
    snprintf(a->usage.path, sizeof a->usage.path, "%s", parent);
    a->usage.sel = 0;
    usage_start_view(a, 1, a->usage.path);
}

void afe_usage_select(afe_app *a, int row) {
    if (row >= 0 && row < a->usage.row_count) a->usage.sel = row;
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
