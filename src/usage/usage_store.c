/*
 * usage_store.c —— 占用索引的存储层：内存 db、meta、.idx/.delta 读写、截断校验与压缩
 *
 * 索引文件按行写：S 行是快照代号头，D 行是一条目录记录，I 行作废一条记录。局部刷新
 * 的增量先写进 .delta，同一代快照才重放；旧版没有代号头的 .delta 只能配无代号旧索引。
 * 加载/写入/折叠对不兼容 .delta 的处置一致：记诊断、丢掉它，按 .idx 重新加载。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../nav.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define USAGE_VERSION          1
#define USAGE_DELTA_MAX_BYTES  (1ull << 20)
#define USAGE_DELTA_MAX_OPS    4096

/* ------------------------------------------------------------------ */
/* meta                                                                */
/* ------------------------------------------------------------------ */

static void meta_clear(afe_usage_meta *m) { memset(m, 0, sizeof *m); }

void usage_meta_load(const char *root, afe_usage_meta *m) {
    meta_clear(m);
    char path[AFE_PATH_MAX];
    usage_meta_path(root, path, sizeof path);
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

bool usage_meta_read_root(const char *path, char *root, size_t cap) {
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

bool usage_meta_save(const char *root, afe_usage_meta *m) {
    char path[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
    usage_meta_path(root, path, sizeof path);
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

bool usage_meta_mark_dirty(const char *root, bool *retry) {
    if (retry) *retry = false;
    afe_usage_meta m;
    usage_meta_load(root, &m);
    if (!m.present) return false;
    m.dirty = true;
    if (usage_meta_save(root, &m)) return true;
    if (retry) *retry = true;
    return false;
}

/* ------------------------------------------------------------------ */
/* 索引                                                                */
/* ------------------------------------------------------------------ */

afe_usage_db *usage_db_new(void) {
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

void usage_db_reset(afe_usage_db *db) {
    db->arena_len = 0;
    db->count = 0;
    db->live_count = 0;
    db->tree_root = -1;
    db->delta_pending = false;
    if (db->slots) memset(db->slots, 0, (size_t)db->slot_cap * sizeof *db->slots);
}

const char *usage_rec_path(const afe_usage_db *db, const usage_rec *r) { return db->arena + r->path_off; }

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
        int at = (int)(usage_hash_path(usage_rec_path(db, &db->rec[i])) & (uint64_t)(cap - 1));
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

usage_rec *usage_db_find(afe_usage_db *db, const char *path) {
    if (!db || !db->slots || !db->slot_cap) return NULL;
    char keybuf[AFE_PATH_MAX];
    const char *key = db_norm_key(path, keybuf, sizeof keybuf);
    int at = (int)(usage_hash_path(key) & (uint64_t)(db->slot_cap - 1));
    for (int n = 0; n < db->slot_cap; n++) {
        int i = db->slots[at];
        if (!i) return NULL;
        usage_rec *r = &db->rec[i - 1];
        if (!r->dead && !strcmp(usage_rec_path(db, r), key)) return r;
        at = (at + 1) & (db->slot_cap - 1);
    }
    return NULL;
}

static uint32_t db_tree_prio(const char *key) {
    uint64_t h = usage_hash_path(key);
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
    int cmp = strcmp(usage_rec_path(db, &db->rec[idx]), usage_rec_path(db, &db->rec[node]));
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
    int cmp = strcmp(path, usage_rec_path(db, &db->rec[node]));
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

void usage_db_vec_push(db_idx_vec *v, int idx) {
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

void usage_db_tree_collect_prefix(afe_usage_db *db, int node, const char *prefix,
                                   size_t plen, db_idx_vec *out) {
    if (node < 0 || out->oom) return;
    const usage_rec *r = &db->rec[node];
    const char *path = usage_rec_path(db, r);
    int cmp = db_prefix_cmp(path, prefix, plen);
    if (cmp < 0) {
        usage_db_tree_collect_prefix(db, r->tree_right, prefix, plen, out);
        return;
    }
    if (cmp > 0) {
        usage_db_tree_collect_prefix(db, r->tree_left, prefix, plen, out);
        return;
    }
    usage_db_vec_push(out, node);
    usage_db_tree_collect_prefix(db, r->tree_left, prefix, plen, out);
    usage_db_tree_collect_prefix(db, r->tree_right, prefix, plen, out);
}

usage_rec *usage_db_set(afe_usage_db *db, const char *path, int64_t mtime, uint64_t bytes,
                         uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    if (!db) return NULL;
    if (!db->slot_cap && !db_rehash(db, 1024)) return NULL;
    char keybuf[AFE_PATH_MAX];
    const char *key = db_norm_key(path, keybuf, sizeof keybuf);
    usage_rec *r = usage_db_find(db, key);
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
        int at = (int)(usage_hash_path(key) & (uint64_t)(db->slot_cap - 1));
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

void usage_db_kill_idx(afe_usage_db *db, int idx) {
    if (!db || idx < 0 || idx >= db->count) return;
    usage_rec *r = &db->rec[idx];
    if (r->dead) return;
    db->tree_root = db_tree_erase(db, db->tree_root, usage_rec_path(db, r));
    r->dead = true;
    if (db->live_count > 0) db->live_count--;
}

void usage_db_kill(afe_usage_db *db, const char *path) {
    usage_rec *r = usage_db_find(db, path);
    if (r) usage_db_kill_idx(db, (int)(r - db->rec));
}

size_t usage_db_bytes(const afe_usage_db *db) {
    return db->arena_len + (size_t)db->count * sizeof *db->rec + (size_t)db->slot_cap * sizeof *db->slots;
}

int usage_db_live_count(const afe_usage_db *db) {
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
    return usage_db_set(db, f[0], mt, bytes, disk, (uint32_t)files, (uint32_t)dirs, (uint8_t)f[6][0]) != NULL;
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
    double t0 = diag ? usage_now_ms() : 0;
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
            if (*path && !strchr(path, '\t') && !strchr(path, '\r')) usage_db_kill(db, path);
        }
        else if (line[0] == 'D' && line[1] == '\t') {
            (void)db_parse_record(db, line + 2);
        }
        if (usage_db_bytes(db) > USAGE_MAX_BYTES || db->count >= USAGE_MAX_DIRS) break;
    }
    free(line);
    fclose(fp);
    if (delta && !saw_line) compatible = usage_delta_compatible(USAGE_HDR_NONE, 0, db->generation);
    if (out_bytes) *out_bytes = total;
    if (diag) afe_diag_io_read(total, usage_now_ms() - t0);
    return compatible;
}

/* 一份 db 同一时间只代表一个根：换根先清空，免得把上一个卷的记录混进来。 */
void usage_db_use_root(afe_usage_db *db, const char *root, uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!db) return;
    if (db->loaded && !strcmp(db->root, root)) return;
    usage_db_reset(db);
    db->generation = 0;
    db->delta_bytes = 0;
    db->delta_ops = 0;
    snprintf(db->root, sizeof db->root, "%s", root);
    char file[AFE_PATH_MAX], dfile[AFE_PATH_MAX];
    usage_idx_path(root, file, sizeof file);
    usage_delta_path(root, dfile, sizeof dfile);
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

void usage_db_reload_root(afe_usage_db *db, const char *root) {
    if (!db) return;
    db->loaded = false;
    usage_db_use_root(db, root, NULL);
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
bool usage_db_truncate_partial_tail(const char *file) {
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

bool usage_db_compact(afe_usage_db *db, const char *file, uint64_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    char tmp[AFE_PATH_MAX + 16];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    bool diag = afe_diagnostics();
    double t0 = diag ? usage_now_ms() : 0;
    uint64_t total = 0;
    int header = fprintf(fp, "S\t%020llu\n", (unsigned long long)db->generation);
    if (header > 0) total += (uint64_t)header;
    for (int i = 0; i < db->count; i++) {
        usage_rec *r = &db->rec[i];
        if (r->dead) continue;
        const char *path = usage_rec_path(db, r);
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
        if (diag) afe_diag_io_write(total, usage_now_ms() - t0);
        return false;
    }
    bool ok = afe_user_data_end_durable(fp, file, tmp);
    if (out_bytes) *out_bytes = total;
    if (diag) afe_diag_io_write(total, usage_now_ms() - t0);
    return ok;
}

static bool db_compact_root(afe_usage_db *db, const char *root, uint64_t *out_bytes);

void usage_diag_full(usage_req *r, const char *reason, bool updated) {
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

bool usage_compact_request(usage_req *r, const char *reason) {
    const bool diag = afe_diagnostics();
    double t0 = diag ? usage_now_ms() : 0;
    double c0 = diag ? usage_now_ms() : 0;
    uint64_t bytes = 0;
    bool ok = db_compact_root(r->db, r->root, &bytes);
    if (!strcmp(reason, "delta-limit")) usage_test_crash("delta-after-compact");
    r->full_compact_bytes = bytes;
    r->full_compact_ms = diag ? usage_now_ms() - c0 : 0;
    r->full_records = usage_db_live_count(r->db);
    r->full_total_ms = diag ? usage_now_ms() - t0 : 0;
    r->full_updated = ok;
    usage_diag_full(r, reason, ok);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 局部刷新的增量日志（.delta）                                         */
/* ------------------------------------------------------------------ */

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

void usage_delta_add_invalid(usage_delta *d, const char *path) {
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

void usage_delta_add_record(usage_delta *d, const char *path, int64_t mtime, uint64_t bytes,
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

void usage_delta_free(usage_delta *d) {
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

bool usage_db_delta_write(const char *root, afe_usage_db *db, const usage_delta *d, delta_io *out) {
    memset(out, 0, sizeof *out);
    if (!d || d->oom) return false;
    char dfile[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
    usage_delta_path(root, dfile, sizeof dfile);
    FILE *fp = afe_user_data_begin(dfile, tmp, sizeof tmp);
    if (!fp) return false;
    bool diag = afe_diagnostics();
    double r0 = diag ? usage_now_ms() : 0;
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
        out->read_ms = usage_now_ms() - r0;
        w0 = usage_now_ms();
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
        out->write_ms = usage_now_ms() - w0;
        if (out->read_bytes) afe_diag_io_read(out->read_bytes, out->read_ms);
        if (out->write_bytes) afe_diag_io_write(out->write_bytes, out->write_ms);
    }
    return ok;
}

bool usage_db_delta_remove(const char *root) {
    char dfile[AFE_PATH_MAX];
    usage_delta_path(root, dfile, sizeof dfile);
    if (unlink(dfile) != 0) return errno == ENOENT;
    return afe_user_data_sync_parent(dfile);
}

bool usage_db_delta_limit_hit(const afe_usage_db *db) {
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
bool usage_db_delta_fold(const char *root, afe_usage_db *db, delta_io *out) {
    memset(out, 0, sizeof *out);
    char file[AFE_PATH_MAX], dfile[AFE_PATH_MAX];
    usage_idx_path(root, file, sizeof file);
    usage_delta_path(root, dfile, sizeof dfile);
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
        usage_db_reload_root(db, root);
        return true;
    }
    if (!usage_db_truncate_partial_tail(file)) { fclose(src); return false; }
    FILE *dst = fopen(file, "ab");
    if (!dst) { fclose(src); return false; }
    bool diag = afe_diagnostics();
    double r0 = diag ? usage_now_ms() : 0;
    long long cut = 0;
    bool ok = start >= 0 && delta_scan_tail(src, &cut) && cut >= start &&
              delta_copy(src, dst, start, cut - start, out);
    if (diag) out->read_ms = usage_now_ms() - r0;
    double w0 = diag ? usage_now_ms() : 0;
    if (fflush(dst) != 0 || fsync(fileno(dst)) != 0) ok = false;
    if (fclose(dst) != 0) ok = false;
    if (fclose(src) != 0) ok = false;
    if (diag) {
        out->write_ms = usage_now_ms() - w0;
        if (out->read_bytes) afe_diag_io_read(out->read_bytes, out->read_ms);
        if (out->write_bytes) afe_diag_io_write(out->write_bytes, out->write_ms);
    }
    if (!ok) return false;
    if (unlink(dfile) != 0 && errno != ENOENT) return false;
    return db_sync_delta_parent(dfile);
}

static bool db_compact_root(afe_usage_db *db, const char *root, uint64_t *out_bytes) {
    char file[AFE_PATH_MAX];
    usage_idx_path(root, file, sizeof file);
    if (!usage_db_compact(db, file, out_bytes)) return false;
    usage_test_crash("compact-before-delta-remove");
    if (!usage_db_delta_remove(root)) return false;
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

