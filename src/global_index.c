/*
 * global_index.c —— 全局文件名索引的紧凑实现，见 global_index.h 的文件格式说明。
 * 这一层不碰界面、不调度线程：调用方（global_search.c / 测试 / 基准）负责授权根目录、
 * 电源和空闲门限、取消标志与进度显示。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "global_index.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define IDX_MAGIC          0x58444946u  /* 'FIDX' */
#define IDX_REC_MAGIC      0x52444946u  /* 'FIDR' */
#define IDX_FIXED_HEADER   72u
#define IDX_REC_HEADER     12u
#define IDX_FLAG_INCOMPLETE 1u
#define IDX_REC_DEAD        1u
#define IDX_REC_PARTIAL     2u
#define IDX_REC_STALE       4u
#define IDX_CHILD_DIR       1u
#define IDX_HASH_MIN        1024
#define IDX_PROGRESS_EVERY  4096u

typedef struct {
    uint32_t rel_off, rel_len;
    uint32_t child_off, child_bytes;
    uint32_t child_count;
    uint64_t mtime_ns;
    uint8_t flags;
} idx_rec;

struct afe_index_db {
    char root[AFE_PATH_MAX];
    uint64_t root_dev, root_ino;
    int64_t last_full_sec, last_update_sec;
    bool incomplete;
    bool needs_rewrite;

    idx_rec *rec;
    int rec_count, rec_cap;
    char *arena;
    size_t arena_len, arena_cap;
    int *slots;                        /* 记录下标 + 1；0 是空槽 */
    int slot_cap;
    int live_dirs;
    uint64_t live_entries;

    uint64_t file_records;
    int watermark;
};

typedef struct {
    afe_index_db *db;
    const afe_index_db *fallback;    /* 权限/IO 暂时读不到时，用重建前的旧记录兜底 */
    const afe_index_opts *opts;
    uint64_t dirs, files;
    uint64_t entries_base, entries_added, max_entries;
    bool incomplete;
    afe_index_status status;
} walk_ctx;

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static uint32_t fnv32(const void *data, size_t n) {
    const uint8_t *p = data;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static uint64_t fnv64(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ull;
    }
    return h;
}

static bool grow(void **ptr, int *cap, int need, size_t elem) {
    if (need <= *cap) return true;
    int next = *cap ? *cap : 16;
    while (next < need) {
        if (next > (1 << 28)) return false;
        next *= 2;
    }
    void *p = realloc(*ptr, (size_t)next * elem);
    if (!p) return false;
    *ptr = p;
    *cap = next;
    return true;
}

static bool arena_reserve(afe_index_db *db, size_t add) {
    /* 记录偏移是 uint32_t，不能让增长后的偏移绕回旧名字。 */
    if (add > UINT32_MAX - db->arena_len) return false;
    size_t need = db->arena_len + add;
    if (db->arena && need <= db->arena_cap) return true;
    size_t cap = db->arena_cap ? db->arena_cap : 4096;
    while (cap < need) {
        if (cap > UINT32_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    char *p = realloc(db->arena, cap);
    if (!p) return false;
    db->arena = p;
    db->arena_cap = cap;
    return true;
}

static uint32_t arena_put(afe_index_db *db, const void *data, size_t n) {
    uint32_t off = (uint32_t)db->arena_len;
    if (n) memcpy(db->arena + db->arena_len, data, n);
    db->arena_len += n;
    return off;
}

static const idx_rec *slot_rec(const afe_index_db *db, int slot) {
    int i = db->slots[slot] - 1;
    return i >= 0 && i < db->rec_count ? &db->rec[i] : NULL;
}

static bool rec_inactive(const idx_rec *r) { return (r->flags & (IDX_REC_DEAD | IDX_REC_STALE)) != 0; }

static int find_live_slot(const afe_index_db *db, const char *rel) {
    if (!db->slot_cap) return -1;
    uint64_t h = fnv64(rel);
    int mask = db->slot_cap - 1;
    int i = (int)(h & (uint64_t)mask);
    for (int probes = 0; probes < db->slot_cap; probes++) {
        int slot = (i + probes) & mask;
        if (!db->slots[slot]) return -1;
        const idx_rec *r = slot_rec(db, slot);
        if (r && !rec_inactive(r) && r->rel_len == strlen(rel) &&
            !memcmp(db->arena + r->rel_off, rel, r->rel_len))
            return slot;
    }
    return -1;
}

static void hash_fill(afe_index_db *db) {
    for (int i = 0; i < db->rec_count; i++) {
        idx_rec *r = &db->rec[i];
        if (rec_inactive(r)) continue;
        char rel[AFE_PATH_MAX];
        if (r->rel_len >= sizeof rel) continue;
        memcpy(rel, db->arena + r->rel_off, r->rel_len);
        rel[r->rel_len] = 0;
        uint64_t h = fnv64(rel);
        int mask = db->slot_cap - 1;
        int at = (int)(h & (uint64_t)mask);
        for (int probes = 0; probes < db->slot_cap; probes++) {
            int slot = (at + probes) & mask;
            if (!db->slots[slot]) { db->slots[slot] = i + 1; break; }
        }
    }
}

static bool hash_rebuild(afe_index_db *db, int want) {
    int cap = IDX_HASH_MIN;
    while (cap < want * 2) {
        if (cap > (1 << 27)) return false;
        cap *= 2;
    }
    int *slots = calloc((size_t)cap, sizeof *slots);
    if (!slots) return false;
    free(db->slots);
    db->slots = slots;
    db->slot_cap = cap;
    hash_fill(db);
    return true;
}

static bool hash_put(afe_index_db *db, const char *rel, int index) {
    uint64_t h = fnv64(rel);
    int mask = db->slot_cap - 1;
    int at = (int)(h & (uint64_t)mask);
    for (int probes = 0; probes < db->slot_cap; probes++) {
        int slot = (at + probes) & mask;
        if (!db->slots[slot]) {
            db->slots[slot] = index + 1;
            return true;
        }
        const idx_rec *r = slot_rec(db, slot);
        if (r && rec_inactive(r)) {
            db->slots[slot] = index + 1;
            return true;
        }
    }
    return false;
}

static bool rel_matches_subtree(const idx_rec *r, const char *arena, const char *rel) {
    size_t n = strlen(rel);
    if (!n) return true;
    if (r->rel_len < n || memcmp(arena + r->rel_off, rel, n)) return false;
    return r->rel_len == n || arena[r->rel_off + n] == '/';
}

static void stale_rec(afe_index_db *db, int index) {
    idx_rec *r = &db->rec[index];
    if (rec_inactive(r)) return;
    r->flags |= IDX_REC_STALE;
    if (db->live_dirs > 0) db->live_dirs--;
    if (db->live_entries >= r->child_count) db->live_entries -= r->child_count;
    else db->live_entries = 0;
}

typedef struct {
    char *data;
    size_t len, cap;
    uint32_t count;
} child_buf;

static bool child_add_n(child_buf *b, const char *name, size_t n, bool is_dir) {
    if (n > UINT16_MAX) return true;
    size_t need = b->len + 3 + n;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < need) {
            if (cap > (size_t)-1 / 2) return false;
            cap *= 2;
        }
        char *p = realloc(b->data, cap);
        if (!p) return false;
        b->data = p;
        b->cap = cap;
    }
    b->data[b->len++] = is_dir ? IDX_CHILD_DIR : 0;
    wr16((uint8_t *)b->data + b->len, (uint16_t)n);
    b->len += 2;
    memcpy(b->data + b->len, name, n);
    b->len += n;
    b->count++;
    return true;
}

static bool child_add(child_buf *b, const char *name, bool is_dir) {
    return child_add_n(b, name, strlen(name), is_dir);
}

static bool join_rel(char *out, size_t cap, const char *rel, const char *name);

static bool add_record(afe_index_db *db, const char *rel, uint64_t mtime_ns, uint8_t flags,
                       const char *children, uint32_t child_bytes, uint32_t child_count) {
    size_t rl = strlen(rel);
    if (rl >= AFE_PATH_MAX) return false;
    /* 先完成所有可能失败的扩容，随后才能废弃旧记录。 */
    if (!grow((void **)&db->rec, &db->rec_cap, db->rec_count + 1, sizeof *db->rec) ||
        !arena_reserve(db, rl + child_bytes)) return false;
    if (!(flags & IDX_REC_DEAD) && (db->live_dirs + 1) * 10 > db->slot_cap * 7 &&
        !hash_rebuild(db, db->live_dirs + 1)) return false;
    if (flags & IDX_REC_DEAD) {
        for (int i = 0; i < db->rec_count; i++)
            if (!rec_inactive(&db->rec[i]) && rel_matches_subtree(&db->rec[i], db->arena, rel))
                stale_rec(db, i);
    } else {
        int slot = find_live_slot(db, rel);
        if (slot >= 0) stale_rec(db, db->slots[slot] - 1);
    }
    uint32_t ro = arena_put(db, rel, rl);
    uint32_t co = 0;
    if (child_bytes) co = arena_put(db, children, child_bytes);
    idx_rec *r = &db->rec[db->rec_count];
    memset(r, 0, sizeof *r);
    r->rel_off = ro;
    r->rel_len = (uint32_t)rl;
    r->child_off = co;
    r->child_bytes = child_bytes;
    r->child_count = child_count;
    r->mtime_ns = mtime_ns;
    r->flags = flags;
    int index = db->rec_count++;
    if (!(flags & IDX_REC_DEAD)) {
        db->live_dirs++;
        db->live_entries += child_count;
        if (!hash_put(db, rel, index)) return false;
    }
    return true;
}

static bool record_matches_refresh(const idx_rec *r, const char *arena,
                                   const char *const *rels, const bool *subtrees, int count) {
    for (int i = 0; i < count; i++) {
        const char *rel = rels[i] ? rels[i] : "";
        bool subtree = subtrees && subtrees[i];
        if (subtree) {
            if (rel_matches_subtree(r, arena, rel)) return true;
        } else if (r->rel_len == strlen(rel) &&
                   !memcmp(arena + r->rel_off, rel, r->rel_len)) {
            return true;
        }
    }
    return false;
}

/* 增量只复制这次会读到的旧记录；权限拒绝时用它们兜底，避免每次都克隆整份大索引。 */
static afe_index_db *clone_refresh(const afe_index_db *src, const char *const *rels,
                                   const bool *subtrees, int count, bool *failed) {
    if (!src || !src->live_dirs) return NULL;
    if (failed) *failed = false;
    afe_index_db *dst = afe_index_new(src->root);
    if (!dst) { if (failed) *failed = true; return NULL; }
    dst->root_dev = src->root_dev;
    dst->root_ino = src->root_ino;
    dst->last_full_sec = src->last_full_sec;
    dst->last_update_sec = src->last_update_sec;
    dst->incomplete = src->incomplete;
    bool recursive = false;
    for (int k = 0; subtrees && k < count; k++) recursive |= subtrees[k];
    /* 普通文件事件只改变父目录的直接子项，按路径取旧记录即可。 */
    if (!recursive) {
        for (int k = 0; k < count; k++) {
            const char *rel = rels[k] ? rels[k] : "";
            int slot = find_live_slot(src, rel);
            if (slot < 0 || find_live_slot(dst, rel) >= 0) continue;
            const idx_rec *r = slot_rec(src, slot);
            if (!add_record(dst, rel, r->mtime_ns, r->flags, src->arena + r->child_off,
                            r->child_bytes, r->child_count)) goto fail;
        }
        return dst;
    }
    for (int i = 0; i < src->rec_count; i++) {
        const idx_rec *r = &src->rec[i];
        if (rec_inactive(r)) continue;
        if (!record_matches_refresh(r, src->arena, rels, subtrees, count)) continue;
        char rel[AFE_PATH_MAX];
        if (r->rel_len >= sizeof rel) continue;
        memcpy(rel, src->arena + r->rel_off, r->rel_len);
        rel[r->rel_len] = 0;
        const char *children = src->arena + r->child_off;
        if (!add_record(dst, rel, r->mtime_ns, r->flags, children, r->child_bytes, r->child_count))
            goto fail;
    }
    return dst;
fail:
    if (failed) *failed = true;
    afe_index_free(dst);
    return NULL;
}

static afe_index_status filter_child_excludes(const afe_index_db *db, const char *rel,
                                              const char *children, uint32_t child_bytes,
                                              uint32_t child_count, const afe_index_opts *opts,
                                              child_buf *out, bool *removed) {
    *removed = false;
    if (!opts || opts->exclude_count <= 0) return AFE_INDEX_OK;
    size_t p = 0;
    for (uint32_t i = 0; i < child_count; i++) {
        if (p + 3 > child_bytes) return AFE_INDEX_ERR_CORRUPT;
        const char *entry = children + p;
        uint8_t fl = (uint8_t)entry[0];
        uint16_t nl = rd16((const uint8_t *)entry + 1);
        if (p + 3 + nl > child_bytes) return AFE_INDEX_ERR_CORRUPT;
        const char *name = entry + 3;
        p += 3 + nl;
        bool keep = true;
        if (nl < AFE_PATH_MAX) {
            char child_name[AFE_PATH_MAX], child_rel[AFE_PATH_MAX];
            memcpy(child_name, name, nl);
            child_name[nl] = 0;
            if (join_rel(child_rel, sizeof child_rel, rel, child_name) &&
                afe_index_excluded(db, child_rel, opts))
                keep = false;
        }
        if (!keep) {
            *removed = true;
            continue;
        }
        if (!child_add_n(out, name, nl, (fl & IDX_CHILD_DIR) != 0))
            return AFE_INDEX_ERR_NOMEM;
    }
    return AFE_INDEX_OK;
}

static int filtered_child_count(const afe_index_db *db, const char *rel,
                                const char *children, uint32_t child_bytes,
                                uint32_t child_count, const afe_index_opts *opts) {
    if (!opts || opts->exclude_count <= 0) return (int)child_count;
    size_t p = 0;
    int kept = 0;
    for (uint32_t i = 0; i < child_count; i++) {
        if (p + 3 > child_bytes) return -1;
        const char *entry = children + p;
        uint16_t nl = rd16((const uint8_t *)entry + 1);
        if (p + 3 + nl > child_bytes) return -1;
        const char *name = entry + 3;
        p += 3 + nl;
        bool keep = true;
        if (nl < AFE_PATH_MAX) {
            char child_name[AFE_PATH_MAX], child_rel[AFE_PATH_MAX];
            memcpy(child_name, name, nl);
            child_name[nl] = 0;
            if (join_rel(child_rel, sizeof child_rel, rel, child_name) &&
                afe_index_excluded(db, child_rel, opts))
                keep = false;
        }
        if (keep) kept++;
    }
    return kept;
}

static afe_index_status restore_subtree(walk_ctx *w, const char *rel) {
    afe_index_db *db = w->db;
    const afe_index_db *fallback = w->fallback;
    const afe_index_opts *opts = w->opts;
    if (!fallback) return AFE_INDEX_OK;
    uint64_t need = 0;
    for (int i = 0; i < fallback->rec_count; i++) {
        const idx_rec *r = &fallback->rec[i];
        if (rec_inactive(r)) continue;
        if (!rel_matches_subtree(r, fallback->arena, rel)) continue;
        char child_rel[AFE_PATH_MAX];
        if (r->rel_len >= sizeof child_rel) continue;
        memcpy(child_rel, fallback->arena + r->rel_off, r->rel_len);
        child_rel[r->rel_len] = 0;
        if (opts && afe_index_excluded(db, child_rel, opts)) continue;
        int kept = filtered_child_count(db, child_rel, fallback->arena + r->child_off,
                                        r->child_bytes, r->child_count, opts);
        if (kept < 0) return AFE_INDEX_ERR_CORRUPT;
        need += (uint64_t)kept;
    }
    if (w->max_entries && w->entries_base + w->entries_added + need > w->max_entries) {
        /* 旧索引本身放不进当前硬上限：不恢复这一棵，保留不完整标记等下次重扫。 */
        w->incomplete = true;
        return AFE_INDEX_OK;
    }
    for (int i = 0; i < fallback->rec_count; i++) {
        const idx_rec *r = &fallback->rec[i];
        if (rec_inactive(r)) continue;
        if (!rel_matches_subtree(r, fallback->arena, rel)) continue;
        char child_rel[AFE_PATH_MAX];
        if (r->rel_len >= sizeof child_rel) continue;
        memcpy(child_rel, fallback->arena + r->rel_off, r->rel_len);
        child_rel[r->rel_len] = 0;
        if (opts && afe_index_excluded(db, child_rel, opts)) continue;
        const char *fail_rel = getenv("AFE_INDEX_TEST_FAIL_RESTORE_REL");
        if (fail_rel && *fail_rel && !strcmp(child_rel, fail_rel))
            return AFE_INDEX_ERR_NOMEM;
        const char *children = fallback->arena + r->child_off;
        child_buf filtered = {0};
        bool removed = false;
        afe_index_status fs = filter_child_excludes(db, child_rel, children, r->child_bytes,
                                                    r->child_count, opts, &filtered, &removed);
        if (fs != AFE_INDEX_OK) {
            free(filtered.data);
            return fs;
        }
        bool ok = add_record(db, child_rel, r->mtime_ns, r->flags,
                             removed ? filtered.data : children,
                             removed ? (uint32_t)filtered.len : r->child_bytes,
                             removed ? filtered.count : r->child_count);
        if (ok) w->entries_added += removed ? filtered.count : r->child_count;
        free(filtered.data);
        if (!ok) return AFE_INDEX_ERR_NOMEM;
    }
    return AFE_INDEX_OK;
}

static void reset_db(afe_index_db *db) {
    free(db->rec);
    free(db->arena);
    free(db->slots);
    db->rec = NULL;
    db->arena = NULL;
    db->slots = NULL;
    db->rec_count = db->rec_cap = 0;
    db->arena_len = db->arena_cap = 0;
    db->slot_cap = 0;
    db->live_dirs = 0;
    db->live_entries = 0;
    db->file_records = 0;
    db->watermark = 0;
    db->needs_rewrite = false;
    db->incomplete = false;
}

static void compact_db(afe_index_db *db) {
    if (db->rec_count == db->live_dirs) return;
    /* 每条记录的相对路径和子项连续追加，按原顺序向前搬不会覆盖后续记录。 */
    int n = 0;
    size_t used = 0;
    for (int i = 0; i < db->rec_count; i++) {
        idx_rec r = db->rec[i];
        if (rec_inactive(&r)) continue;
        size_t bytes = (size_t)r.rel_len + r.child_bytes;
        if (bytes && r.rel_off != used) memmove(db->arena + used, db->arena + r.rel_off, bytes);
        r.rel_off = (uint32_t)used;
        r.child_off = r.rel_off + r.rel_len;
        db->rec[n++] = r;
        used += bytes;
    }
    db->rec_count = n;
    db->arena_len = used;
    if (db->arena_cap > 4096 && used < db->arena_cap / 2) {
        size_t cap = used > 4096 ? used : 4096;
        char *smaller = realloc(db->arena, cap);
        if (smaller) { db->arena = smaller; db->arena_cap = cap; }
    }
    /* 活记录不会变多，原表一定放得下。 */
    if (db->slot_cap) {
        memset(db->slots, 0, (size_t)db->slot_cap * sizeof *db->slots);
        hash_fill(db);
    }
}

afe_index_db *afe_index_new(const char *root) {
    afe_index_db *db = calloc(1, sizeof *db);
    if (!db) return NULL;
    snprintf(db->root, sizeof db->root, "%s", root ? root : "");
    size_t n = strlen(db->root);
    while (n > 1 && db->root[n - 1] == '/') db->root[--n] = 0;
    return db;
}

void afe_index_free(afe_index_db *db) {
    if (!db) return;
    reset_db(db);
    free(db);
}

const char *afe_index_db_root(const afe_index_db *db) { return db ? db->root : ""; }
uint64_t afe_index_entry_count(const afe_index_db *db) { return db ? db->live_entries : 0; }
uint64_t afe_index_dir_count(const afe_index_db *db) { return db ? (uint64_t)db->live_dirs : 0; }
bool afe_index_incomplete(const afe_index_db *db) { return db && db->incomplete; }
void afe_index_set_incomplete(afe_index_db *db, bool incomplete) { if (db) db->incomplete = incomplete; }
void afe_index_set_identity(afe_index_db *db, uint64_t dev, uint64_t ino) {
    if (!db) return;
    db->root_dev = dev;
    db->root_ino = ino;
}
void afe_index_set_times(afe_index_db *db, int64_t last_full_sec, int64_t last_update_sec) {
    if (!db) return;
    db->last_full_sec = last_full_sec;
    db->last_update_sec = last_update_sec;
}
int64_t afe_index_last_full_sec(const afe_index_db *db) { return db ? db->last_full_sec : 0; }
int64_t afe_index_last_update_sec(const afe_index_db *db) { return db ? db->last_update_sec : 0; }
uint64_t afe_index_record_count(const afe_index_db *db) { return db ? (uint64_t)db->rec_count : 0; }

bool afe_index_root_available(const afe_index_db *db, bool *identity_changed) {
    if (identity_changed) *identity_changed = false;
    if (!db || !db->root[0]) return false;
    struct stat st;
    if (lstat(db->root, &st) != 0) return false;
    if (S_ISLNK(st.st_mode)) {
        /* 授权根被换成链接：视为身份变化，不再把链接目标当成同一个根。 */
        if (identity_changed) *identity_changed = true;
        return false;
    }
    if (!S_ISDIR(st.st_mode)) return false;
    bool same = (!db->root_dev || (uint64_t)st.st_dev == db->root_dev) &&
                (!db->root_ino || (uint64_t)st.st_ino == db->root_ino);
    if (!same && identity_changed) *identity_changed = true;
    return same;
}

/* ------------------------------------------------------------------ */
/* 路径和排除                                                          */
/* ------------------------------------------------------------------ */

static bool path_is_under(const char *path, const char *prefix) {
    size_t n = strlen(prefix);
    if (!n) return true;
    if (n == 1 && prefix[0] == '/') return path[0] == '/';
    if (strncmp(path, prefix, n)) return false;
    return path[n] == 0 || path[n] == '/';
}

static bool builtin_skip(const char *root, const char *rel) {
    static const char *const names[] = {
        ".Spotlight-V100", ".fseventsd", ".TemporaryItems", ".DocumentRevisions-V100",
        ".Trash", ".Trashes", ".vol", ".MobileBackups",
    };
    if (!strcmp(root, "/")) {
        static const char *const sys[] = {
            "System/Volumes", "Volumes", "dev", "private/var/vm", "private/var/folders",
        };
        for (size_t i = 0; i < sizeof sys / sizeof sys[0]; i++)
            if (!strcmp(rel, sys[i]) || (strlen(rel) > strlen(sys[i]) &&
                !strncmp(rel, sys[i], strlen(sys[i])) && rel[strlen(sys[i])] == '/'))
                return true;
    }
    const char *base = strrchr(rel, '/');
    base = base ? base + 1 : rel;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (!strcmp(base, names[i])) return true;
    return false;
}

static bool join_abs(char *out, size_t cap, const char *root, const char *rel);

bool afe_index_excluded(const afe_index_db *db, const char *rel, const afe_index_opts *opts) {
    if (builtin_skip(db->root, rel)) return true;
    char abs[AFE_PATH_MAX];
    if (!join_abs(abs, sizeof abs, db->root, rel)) return false;
    /* 索引自己的文件、设置/会话文件不进来：否则保存索引会触发新的文件事件。 */
    char internal[AFE_PATH_MAX];
    const char *env = getenv("AFE_INDEX_DIR");
    if (env && *env) snprintf(internal, sizeof internal, "%s", env);
    else {
        const char *home = getenv("HOME");
        snprintf(internal, sizeof internal, "%s/.FileExplorer/index", home ? home : "");
    }
    if (path_is_under(abs, internal)) return true;
    const char *data_env = getenv("AFE_SETTINGS_FILE");
    if (data_env && *data_env) {
        char data[AFE_PATH_MAX];
        snprintf(data, sizeof data, "%s", data_env);
        char *slash = strrchr(data, '/');
        if (slash) {
            *slash = 0;
            if (path_is_under(abs, data)) return true;
        }
    }
    /* 没有环境变量覆盖时，设置、会话、书签、AI 记录和索引自己都在这里；别让保存自己触发自己。 */
    const char *home = getenv("HOME");
    if (home && *home) {
        char data[AFE_PATH_MAX];
        snprintf(data, sizeof data, "%s/.FileExplorer", home);
        if (path_is_under(abs, data)) return true;
    }
    if (!opts) return false;
    for (int i = 0; i < opts->exclude_count; i++) {
        const char *ex = opts->excludes[i];
        if (!ex || !*ex) continue;
        if (path_is_under(abs, ex) || path_is_under(rel, ex)) return true;
    }
    return false;
}

/* 不依赖 nav.c，保持索引核心可单独编译。 */
static bool join_rel(char *out, size_t cap, const char *rel, const char *name) {
    int n = rel && *rel ? snprintf(out, cap, "%s/%s", rel, name) : snprintf(out, cap, "%s", name);
    return n > 0 && (size_t)n < cap;
}

static bool join_abs(char *out, size_t cap, const char *root, const char *rel) {
    int n;
    if (!rel || !*rel) n = snprintf(out, cap, "%s", root);
    else if (!strcmp(root, "/")) n = snprintf(out, cap, "/%s", rel);
    else n = snprintf(out, cap, "%s/%s", root, rel);
    return n > 0 && (size_t)n < cap;
}

/* 刷新事件里的相对路径只能是根目录下的普通段；拒绝 . / .. 和空段，避免用事件路径跳出授权根。 */
static bool rel_is_safe(const char *rel) {
    if (!rel) return false;
    if (!*rel) return true;
    if (*rel == '/') return false;
    const char *p = rel;
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (!len || (len == 1 && start[0] == '.') ||
            (len == 2 && start[0] == '.' && start[1] == '.'))
            return false;
        if (*p == '/') p++;
        if (!*p && p[-1] == '/') return false;
    }
    return true;
}

/* 从根目录描述符逐段打开：每一段都不跟随符号链接，并且和根目录在同一个卷上。
 * 这样目录事件排队后即使该路径被换成指向根外的链接，也不会读到链接目标。 */
static int open_rel_dir_checked(const afe_index_db *db, const char *rel) {
    if (!db || !db->root[0] || !rel_is_safe(rel)) {
        errno = EINVAL;
        return -1;
    }
    int fd = open(db->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        int err = errno ? errno : ENOTDIR;
        close(fd);
        errno = err;
        return -1;
    }
    uint64_t dev = db->root_dev ? db->root_dev : (uint64_t)st.st_dev;
    if ((uint64_t)st.st_dev != dev) {
        close(fd);
        errno = EXDEV;
        return -1;
    }
    const char *p = rel;
    while (*p) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        char name[AFE_PATH_MAX];
        if (len >= sizeof name) {
            close(fd);
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(name, start, len);
        name[len] = 0;
        struct stat lst;
        if (fstatat(fd, name, &lst, AT_SYMLINK_NOFOLLOW) != 0) {
            int err = errno;
            close(fd);
            errno = err;
            return -1;
        }
        if (S_ISLNK(lst.st_mode)) {
            close(fd);
            errno = ELOOP;
            return -1;
        }
        if (!S_ISDIR(lst.st_mode)) {
            close(fd);
            errno = ENOTDIR;
            return -1;
        }
        int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) {
            int err = errno;
            close(fd);
            errno = err;
            return -1;
        }
        close(fd);
        fd = next;
        if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || (uint64_t)st.st_dev != dev) {
            int err = errno ? errno : EXDEV;
            close(fd);
            errno = err;
            return -1;
        }
        if (*p == '/') p++;
    }
    return fd;
}

/* readdir 回退路径没有设备号；进目录前按目录描述符补齐条目自身的身份。 */
static bool child_meta_identity(int dfd, afe_dirent_meta *meta) {
    if (meta->valid && meta->has_identity) return true;
    struct stat st;
    if (dfd < 0 || fstatat(dfd, meta->name, &st, AT_SYMLINK_NOFOLLOW) != 0) return false;
    meta->dev = (uint64_t)st.st_dev;
    meta->ino = (uint64_t)st.st_ino;
    meta->has_identity = true;
    meta->mode = (uint16_t)st.st_mode;
    meta->size = (uint64_t)st.st_size;
    meta->alloc = (uint64_t)st.st_blocks * 512u;
    meta->has_size = meta->has_alloc = true;
    meta->mtime_sec = (int64_t)st.st_mtime;
#if defined(__APPLE__)
    meta->mtime_nsec = (int64_t)st.st_mtimespec.tv_nsec;
#else
    meta->mtime_nsec = (int64_t)st.st_mtim.tv_nsec;
#endif
    meta->valid = true;
    meta->from_bulk = false;
    return true;
}

/* ------------------------------------------------------------------ */
/* 遍历                                                                */
/* ------------------------------------------------------------------ */

static bool cancelled(const afe_index_opts *opts) {
    return opts && opts->cancel && __atomic_load_n(opts->cancel, __ATOMIC_RELAXED);
}

static void progress(walk_ctx *w) {
    if (w->opts && w->opts->progress)
        w->opts->progress(w->opts->progress_user, w->dirs, w->files, w->incomplete);
}

static uint64_t dir_mtime_ns(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
#if defined(__APPLE__)
    return (uint64_t)st.st_mtimespec.tv_sec * 1000000000ull + (uint64_t)st.st_mtimespec.tv_nsec;
#else
    return (uint64_t)st.st_mtim.tv_sec * 1000000000ull + (uint64_t)st.st_mtim.tv_nsec;
#endif
}

static afe_index_status walk_dir(walk_ctx *w, const char *rel, int depth);

static bool budget_exhausted(const walk_ctx *w) {
    return w->max_entries && w->entries_base + w->entries_added >= w->max_entries;
}

static afe_index_status read_one(walk_ctx *w, const char *rel, int depth, bool recurse_new) {
    afe_index_db *db = w->db;
    if (afe_index_excluded(db, rel, w->opts)) return AFE_INDEX_OK;
    if (budget_exhausted(w)) {
        w->incomplete = true;
        return restore_subtree(w, rel);
    }
    char abs[AFE_PATH_MAX];
    if (!join_abs(abs, sizeof abs, db->root, rel)) {
        w->incomplete = true;
        return AFE_INDEX_OK;
    }
    int opened = open_rel_dir_checked(db, rel);
    afe_dir_iter *it = opened >= 0 ? afe_dir_iter_open_fd(opened) : NULL;
    if (!it) {
        int e = errno;
        if (e == EACCES || e == EPERM || e == ELOOP || e == EXDEV) {
            /* 权限被拒或路径被换成符号链接/另一个卷：保留上一次能读到的名字，
             * 只把索引标成不完整，绝不能读取授权根以外的目录。 */
            w->incomplete = true;
            return restore_subtree(w, rel);
        }
        if (e == ENOENT || e == ENOTDIR) {
            w->incomplete = true;
            return add_record(db, rel, 0, IDX_REC_DEAD, NULL, 0, 0) ?
                   AFE_INDEX_OK : AFE_INDEX_ERR_NOMEM;
        } else {
            w->incomplete = true;
            if (w->fallback) return restore_subtree(w, rel);
            return add_record(db, rel, 0, IDX_REC_PARTIAL, NULL, 0, 0) ?
                   AFE_INDEX_OK : AFE_INDEX_ERR_NOMEM;
        }
    }
    child_buf cb = {0};
    afe_dirent_meta meta;
    afe_iter_status st;
    uint64_t seen = 0;
    bool truncated = false;
    bool too_big = false;
    while (!cancelled(w->opts)) {
        st = afe_dir_iter_next(it, &meta);
        if (st != AFE_ITER_ENTRY) break;
        const char *name = meta.name;
        if (!name || !*name || afe_is_dot_name(name)) continue;
        size_t name_len = strlen(name);
        if (name_len > UINT16_MAX) continue;
        if (cb.len + 3 + name_len > AFE_INDEX_MAX_RECORD - 4096) {
            w->incomplete = true;
            too_big = true;
            break;
        }
        char child_rel[AFE_PATH_MAX];
        if (!join_rel(child_rel, sizeof child_rel, rel, name)) continue;
        if (afe_index_excluded(db, child_rel, w->opts)) continue;
        if (budget_exhausted(w)) {
            w->incomplete = true;
            truncated = true;
            break;
        }
        (void)child_meta_identity(afe_dir_iter_dirfd(it), &meta);
        bool is_dir = (meta.mode & S_IFMT) == S_IFDIR;
        bool is_link = (meta.mode & S_IFMT) == S_IFLNK;
        if (!child_add(&cb, name, is_dir && !is_link)) {
            free(cb.data);
            afe_dir_iter_close(it);
            return AFE_INDEX_ERR_NOMEM;
        }
        w->files++;
        w->entries_added++;
        seen++;
        if (is_dir && !is_link) {
            bool depth_ok = depth + 1 < (int)(w->opts && w->opts->max_depth ?
                                             w->opts->max_depth : AFE_INDEX_MAX_DEPTH);
            if (!depth_ok) {
                w->incomplete = true;
                afe_index_status rs = restore_subtree(w, child_rel);
                if (rs != AFE_INDEX_OK) {
                    free(cb.data);
                    afe_dir_iter_close(it);
                    return rs;
                }
            } else if (!meta.has_identity) {
                /* 没有可靠身份就不能判断是否越卷：不要递归。 */
                w->incomplete = true;
                afe_index_status rs = restore_subtree(w, child_rel);
                if (rs != AFE_INDEX_OK) {
                    free(cb.data);
                    afe_dir_iter_close(it);
                    return rs;
                }
            } else if (meta.dev == db->root_dev) {
                if (recurse_new) {
                    if (find_live_slot(db, child_rel) < 0) {
                        afe_index_status s = walk_dir(w, child_rel, depth + 1);
                        if (s != AFE_INDEX_OK) {
                            free(cb.data);
                            afe_dir_iter_close(it);
                            return s;
                        }
                    }
                } else {
                    afe_index_status s = walk_dir(w, child_rel, depth + 1);
                    if (s != AFE_INDEX_OK) {
                        free(cb.data);
                        afe_dir_iter_close(it);
                        return s;
                    }
                }
            }
        }
        if ((seen % IDX_PROGRESS_EVERY) == 0) progress(w);
    }
    if (cancelled(w->opts)) {
        free(cb.data);
        afe_dir_iter_close(it);
        return AFE_INDEX_ERR_CANCELLED;
    }
    bool iter_error = st == AFE_ITER_ERROR || afe_dir_iter_error(it);
    afe_dir_iter_close(it);
    if (too_big || cb.len > AFE_INDEX_MAX_RECORD - 4096 || iter_error) {
        free(cb.data);
        w->incomplete = true;
        afe_index_status rs = AFE_INDEX_OK;
        if (w->fallback && !budget_exhausted(w)) {
            /* 这次没能完整读到目录：旧记录整体保留，别先删后扫丢掉名字。 */
            rs = restore_subtree(w, rel);
        } else if (iter_error) {
            if (!add_record(db, rel, dir_mtime_ns(abs), IDX_REC_PARTIAL, NULL, 0, 0))
                rs = AFE_INDEX_ERR_NOMEM;
        }
        w->dirs++;
        progress(w);
        return rs;
    }
    if (truncated) {
        w->incomplete = true;
        if (!add_record(db, rel, dir_mtime_ns(abs), IDX_REC_PARTIAL, cb.data,
                        (uint32_t)cb.len, cb.count)) {
            free(cb.data);
            return AFE_INDEX_ERR_NOMEM;
        }
        free(cb.data);
        w->dirs++;
        progress(w);
        return AFE_INDEX_OK;
    }
    if (!add_record(db, rel, dir_mtime_ns(abs), 0, cb.data, (uint32_t)cb.len, cb.count)) {
        free(cb.data);
        return AFE_INDEX_ERR_NOMEM;
    }
    free(cb.data);
    w->dirs++;
    progress(w);
    return AFE_INDEX_OK;
}

static afe_index_status walk_dir(walk_ctx *w, const char *rel, int depth) {
    if (cancelled(w->opts)) return AFE_INDEX_ERR_CANCELLED;
    unsigned max_depth = w->opts && w->opts->max_depth ? w->opts->max_depth : AFE_INDEX_MAX_DEPTH;
    if (depth >= (int)max_depth) {
        w->incomplete = true;
        return AFE_INDEX_OK;
    }
    return read_one(w, rel, depth, false);
}

static bool remove_subtree_records(afe_index_db *db, const char *rel_dir);

/* 仅成功时交接所有权，失败时调用者仍能查询原来的快照。 */
static void replace_db(afe_index_db *db, afe_index_db *next) {
    reset_db(db);
    *db = *next;
    free(next);
}

afe_index_status afe_index_build(afe_index_db *db, const afe_index_opts *opts) {
    if (!db) return AFE_INDEX_ERR_IO;
    if (cancelled(opts)) return AFE_INDEX_ERR_CANCELLED;
    struct stat st;
    if (lstat(db->root, &st) != 0) {
        int e = errno;
        db->incomplete = true;
        return e == EACCES || e == EPERM ? AFE_INDEX_ERR_DENIED : AFE_INDEX_ERR_IO;
    }
    if (S_ISLNK(st.st_mode)) {
        /* 根目录本身是链接：不跟随；保留已有记录并标不完整。 */
        db->incomplete = true;
        return AFE_INDEX_ERR_DENIED;
    }
    if (!S_ISDIR(st.st_mode)) return AFE_INDEX_ERR_IO;
    bool same_root = !db->root_dev || (db->root_dev == (uint64_t)st.st_dev &&
                                       db->root_ino == (uint64_t)st.st_ino);
    afe_index_db *next = afe_index_new(db->root);
    if (!next) return AFE_INDEX_ERR_NOMEM;
    next->root_dev = (uint64_t)st.st_dev;
    next->root_ino = (uint64_t)st.st_ino;
    walk_ctx w = {
        .db = next, .fallback = same_root && db->live_dirs ? db : NULL, .opts = opts,
        .max_entries = opts ? opts->max_entries : 0,
    };
    afe_index_status status = walk_dir(&w, "", 0);
    progress(&w);
    if (cancelled(opts)) status = AFE_INDEX_ERR_CANCELLED;
    if (status == AFE_INDEX_OK && !next->live_dirs) status = AFE_INDEX_ERR_DENIED;
    if (status != AFE_INDEX_OK) {
        afe_index_free(next);
        return status;
    }
    next->incomplete = w.incomplete;
    next->last_update_sec = (int64_t)time(NULL);
    /* 不完整的重建只继承同一根的最近完整扫描时间。 */
    next->last_full_sec = !w.incomplete ? next->last_update_sec : (same_root ? db->last_full_sec : 0);
    next->watermark = next->rec_count;
    replace_db(db, next);
    return AFE_INDEX_OK;
}

afe_index_status afe_index_refresh(afe_index_db *db, const char *const *rel_dirs,
                                   const bool *subtrees, int count, const afe_index_opts *opts) {
    if (!db) return AFE_INDEX_ERR_IO;
    if (count < 0 || (count && !rel_dirs)) return AFE_INDEX_ERR_IO;
    if (cancelled(opts)) return AFE_INDEX_ERR_CANCELLED;
    bool clone_failed = false;
    afe_index_db *fallback = clone_refresh(db, rel_dirs, subtrees, count, &clone_failed);
    if (clone_failed) return AFE_INDEX_ERR_NOMEM;
    walk_ctx w = {
        .db = db, .fallback = fallback, .opts = opts, .status = AFE_INDEX_OK,
        .max_entries = opts && opts->max_entries ? opts->max_entries : 0,
    };
    for (int i = 0; i < count; i++) {
        const char *rel = rel_dirs[i] ? rel_dirs[i] : "";
        if (cancelled(opts)) { afe_index_free(fallback); return AFE_INDEX_ERR_CANCELLED; }
        bool subtree = subtrees && subtrees[i];
        if (subtree && !remove_subtree_records(db, rel)) {
            afe_index_free(fallback);
            return AFE_INDEX_ERR_NOMEM;
        }
        /* 每步以当前存活条目为准。子树已移除，浅刷新只扣本目录，重叠事件不重复扣减。 */
        w.entries_added = 0;
        w.entries_base = db->live_entries;
        if (!subtree) {
            int slot = find_live_slot(db, rel);
            if (slot >= 0) w.entries_base -= slot_rec(db, slot)->child_count;
        }
        afe_index_status status = subtree ? walk_dir(&w, rel, 0) : read_one(&w, rel, 0, true);
        if (status != AFE_INDEX_OK) {
            afe_index_free(fallback);
            return status;
        }
    }
    db->incomplete = w.incomplete ? true : db->incomplete;
    db->last_update_sec = (int64_t)time(NULL);
    progress(&w);
    afe_index_free(fallback);
    return AFE_INDEX_OK;
}

static bool normalize_rel_subtree(const char *rel_dir, char *rel, size_t cap) {
    const char *src = rel_dir ? rel_dir : "";
    size_t n = strlen(src);
    if (n >= cap) return false;
    memcpy(rel, src, n + 1);
    while (n > 1 && rel[n - 1] == '/') rel[--n] = 0;
    if (n == 1 && rel[0] == '/') rel[0] = 0;
    return true;
}

static bool remove_subtree_records(afe_index_db *db, const char *rel_dir) {
    char rel[AFE_PATH_MAX];
    if (!db || !normalize_rel_subtree(rel_dir, rel, sizeof rel)) return false;
    return add_record(db, rel, 0, IDX_REC_DEAD, NULL, 0, 0);
}

bool afe_index_remove_subtree(afe_index_db *db, const char *rel_dir) {
    char rel[AFE_PATH_MAX];
    if (!db || !normalize_rel_subtree(rel_dir, rel, sizeof rel)) return false;
    if (!add_record(db, rel, 0, IDX_REC_DEAD, NULL, 0, 0)) return false;
    if (!rel[0]) return true;

    const char *slash = strrchr(rel, '/');
    const char *base = slash ? slash + 1 : rel;
    char parent[AFE_PATH_MAX] = "";
    if (slash) {
        size_t plen = (size_t)(slash - rel);
        memcpy(parent, rel, plen);
        parent[plen] = 0;
    }
    int slot = find_live_slot(db, parent);
    if (slot < 0) return true;
    const idx_rec *pr = &db->rec[db->slots[slot] - 1];
    child_buf filtered = {0};
    bool removed = false;
    size_t p = 0;
    size_t blen = strlen(base);
    for (uint32_t i = 0; i < pr->child_count; i++) {
        if (p + 3 > pr->child_bytes) {
            free(filtered.data);
            return false;
        }
        const char *entry = db->arena + pr->child_off + p;
        bool is_dir = (entry[0] & IDX_CHILD_DIR) != 0;
        uint16_t nl = rd16((const uint8_t *)entry + 1);
        if (p + 3 + nl > pr->child_bytes) {
            free(filtered.data);
            return false;
        }
        const char *name = entry + 3;
        p += 3 + nl;
        if (nl == blen && !memcmp(name, base, blen)) {
            removed = true;
            continue;
        }
        if (!child_add_n(&filtered, name, nl, is_dir)) {
            free(filtered.data);
            return false;
        }
    }
    if (!removed) {
        free(filtered.data);
        return true;
    }
    bool ok = add_record(db, parent, pr->mtime_ns, pr->flags, filtered.data,
                         (uint32_t)filtered.len, filtered.count);
    free(filtered.data);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 持久化                                                              */
/* ------------------------------------------------------------------ */

/* header 固定 72 字节：0..67 是字段，68..71 是 CRC。上面为了可读先写字段，
 * 这里统一按最终布局重算。 */
static void header_finalize(uint8_t *h, const afe_index_db *db, uint64_t record_count,
                            uint64_t entry_count) {
    size_t root_len = strlen(db->root);
    memset(h, 0, IDX_FIXED_HEADER);
    wr32(h + 0, IDX_MAGIC);
    wr32(h + 4, AFE_INDEX_VERSION);
    wr32(h + 8, (uint32_t)(IDX_FIXED_HEADER + root_len));
    wr32(h + 12, db->incomplete ? IDX_FLAG_INCOMPLETE : 0);
    wr64(h + 16, db->root_dev);
    wr64(h + 24, db->root_ino);
    wr64(h + 32, (uint64_t)db->last_full_sec);
    wr64(h + 40, (uint64_t)db->last_update_sec);
    wr64(h + 48, record_count);
    wr64(h + 56, entry_count);
    wr16(h + 64, (uint16_t)root_len);
    h[66] = db->incomplete ? 1 : 0;
    h[67] = 0;
    wr32(h + 68, fnv32(h, 68));
}

static void header_read_meta(const uint8_t *h, afe_index_meta *m) {
    memset(m, 0, sizeof *m);
    m->present = true;
    m->root_dev = rd64(h + 16);
    m->root_ino = rd64(h + 24);
    m->last_full_sec = (int64_t)rd64(h + 32);
    m->last_update_sec = (int64_t)rd64(h + 40);
    m->records = rd64(h + 48);
    m->entries = rd64(h + 56);
    m->incomplete = h[66] != 0;
}

static afe_index_status read_header_file(FILE *fp, afe_index_meta *meta, uint8_t *header) {
    if (fread(header, 1, IDX_FIXED_HEADER, fp) != IDX_FIXED_HEADER)
        return ferror(fp) ? AFE_INDEX_ERR_IO : AFE_INDEX_ERR_CORRUPT;
    if (rd32(header) != IDX_MAGIC) return AFE_INDEX_ERR_CORRUPT;
    if (rd32(header + 4) != AFE_INDEX_VERSION) return AFE_INDEX_ERR_VERSION;
    if (rd32(header + 8) < IDX_FIXED_HEADER || rd32(header + 8) > IDX_FIXED_HEADER + AFE_PATH_MAX)
        return AFE_INDEX_ERR_CORRUPT;
    uint32_t crc = rd32(header + 68);
    uint32_t calc = fnv32(header, 68);
    if (crc != calc) return AFE_INDEX_ERR_CORRUPT;
    uint16_t root_len = rd16(header + 64);
    if (root_len >= AFE_PATH_MAX) return AFE_INDEX_ERR_CORRUPT;
    if (rd32(header + 8) != IDX_FIXED_HEADER + root_len) return AFE_INDEX_ERR_CORRUPT;
    header_read_meta(header, meta);
    /* 根路径在固定头之后；meta 已经按固定布局读不到真正的根，补读一次。 */
    if (fread(meta->root, 1, root_len, fp) != root_len)
        return ferror(fp) ? AFE_INDEX_ERR_IO : AFE_INDEX_ERR_CORRUPT;
    if (!root_len || memchr(meta->root, 0, root_len)) return AFE_INDEX_ERR_CORRUPT;
    meta->root[root_len] = 0;
    return AFE_INDEX_OK;
}

afe_index_status afe_index_read_meta(const char *file, afe_index_meta *meta) {
    if (!meta) return AFE_INDEX_ERR_IO;
    memset(meta, 0, sizeof *meta);
    FILE *fp = fopen(file, "rb");
    if (!fp) return errno == ENOENT ? AFE_INDEX_ERR_MISSING : AFE_INDEX_ERR_IO;
    uint8_t header[IDX_FIXED_HEADER];
    afe_index_status st = read_header_file(fp, meta, header);
    fclose(fp);
    if (st == AFE_INDEX_ERR_CORRUPT) meta->corrupt = true;
    if (st == AFE_INDEX_ERR_VERSION) meta->version_mismatch = true;
    return st;
}

afe_index_status afe_index_mark_file_incomplete(const char *file, bool incomplete) {
    int fd = open(file, O_RDWR | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? AFE_INDEX_ERR_MISSING : AFE_INDEX_ERR_IO;
    uint8_t header[IDX_FIXED_HEADER];
    if (read(fd, header, sizeof header) != (ssize_t)sizeof header) {
        close(fd);
        return AFE_INDEX_ERR_CORRUPT;
    }
    if (rd32(header) != IDX_MAGIC) { close(fd); return AFE_INDEX_ERR_CORRUPT; }
    if (rd32(header + 4) != AFE_INDEX_VERSION) { close(fd); return AFE_INDEX_ERR_VERSION; }
    if (rd32(header + 68) != fnv32(header, 68)) { close(fd); return AFE_INDEX_ERR_CORRUPT; }
    header[66] = incomplete ? 1 : 0;
    uint32_t flags = rd32(header + 12);
    flags = incomplete ? (flags | IDX_FLAG_INCOMPLETE) : (flags & ~IDX_FLAG_INCOMPLETE);
    wr32(header + 12, flags);
    wr32(header + 68, fnv32(header, 68));
    bool ok = pwrite(fd, header, sizeof header, 0) == (ssize_t)sizeof header && fsync(fd) == 0;
    close(fd);
    return ok ? AFE_INDEX_OK : AFE_INDEX_ERR_IO;
}

/* 文件提前结束时保留已读前缀，由提交记录数判定是否需要重建。 */
static afe_index_status read_record(FILE *fp, uint8_t **body_out, uint32_t *len_out) {
    uint8_t rh[IDX_REC_HEADER];
    if (fread(rh, 1, sizeof rh, fp) != sizeof rh)
        return ferror(fp) ? AFE_INDEX_ERR_IO : AFE_INDEX_OK;
    uint32_t len = rd32(rh + 4);
    if (rd32(rh) != IDX_REC_MAGIC || len < 20 || len > AFE_INDEX_MAX_RECORD)
        return AFE_INDEX_ERR_CORRUPT;
    uint8_t *body = malloc(len);
    if (!body) return AFE_INDEX_ERR_NOMEM;
    if (fread(body, 1, len, fp) != len) {
        free(body);
        return ferror(fp) ? AFE_INDEX_ERR_IO : AFE_INDEX_OK;
    }
    if (fnv32(body, len) != rd32(rh + 8)) { free(body); return AFE_INDEX_ERR_CORRUPT; }
    *body_out = body;
    *len_out = len;
    return AFE_INDEX_OK;
}

static afe_index_status parse_record(afe_index_db *db, const uint8_t *body, uint32_t len) {
    const uint8_t *p = body;
    uint32_t rel_len = rd32(p);
    p += 4;
    uint64_t mtime = rd64(p);
    p += 8;
    uint32_t child_count = rd32(p);
    p += 4;
    uint8_t flags = *p++;
    p += 3;
    if (rel_len >= AFE_PATH_MAX || rel_len > (uint32_t)(body + len - p)) return AFE_INDEX_ERR_CORRUPT;
    char rel[AFE_PATH_MAX];
    memcpy(rel, p, rel_len);
    rel[rel_len] = 0;
    if (strlen(rel) != rel_len || !rel_is_safe(rel) || (flags & ~(IDX_REC_DEAD | IDX_REC_PARTIAL)))
        return AFE_INDEX_ERR_CORRUPT;
    p += rel_len;
    const char *children = (const char *)p;
    uint32_t remaining = (uint32_t)(body + len - p);
    /* 先按 child_count 校验每个名字的边界，再交给 add_record。 */
    const uint8_t *q = p;
    for (uint32_t i = 0; i < child_count; i++) {
        if ((size_t)(body + len - q) < 3) return AFE_INDEX_ERR_CORRUPT;
        uint16_t nl = rd16(q + 1);
        if ((size_t)(body + len - (q + 3)) < nl) return AFE_INDEX_ERR_CORRUPT;
        q += 3 + nl;
    }
    if (q != body + len) return AFE_INDEX_ERR_CORRUPT;
    return add_record(db, rel, mtime, flags, children, remaining, child_count)
               ? AFE_INDEX_OK : AFE_INDEX_ERR_NOMEM;
}

static afe_index_status load_records(afe_index_db *db, FILE *fp, afe_index_meta *meta) {
    db->root_dev = meta->root_dev;
    db->root_ino = meta->root_ino;
    db->last_full_sec = meta->last_full_sec;
    db->last_update_sec = meta->last_update_sec;
    db->incomplete = meta->incomplete;
    uint64_t declared = meta->records;
    uint64_t parsed = 0;
    while (parsed < declared) {
        uint8_t *body = NULL;
        uint32_t len = 0;
        afe_index_status status = read_record(fp, &body, &len);
        if (status != AFE_INDEX_OK) return status;
        if (!body) break;
        status = parse_record(db, body, len);
        free(body);
        if (status != AFE_INDEX_OK) return status;
        parsed++;
    }
    /* 头部以外的追加尚未提交，不解析也不分配记录缓冲。 */
    bool extra = parsed == declared && fgetc(fp) != EOF;
    if (ferror(fp)) return AFE_INDEX_ERR_IO;
    bool needs_rebuild = parsed < declared || db->live_entries != meta->entries;
    db->needs_rewrite = needs_rebuild || extra;
    /* 缺失记录/尾部残缺/条目数不符意味着已提交的数据不完整，必须整根重扫；
     * 只有未提交的追加残留（extra）时，提交点之前的数据是完整的，整份重写丢掉尾部即可。 */
    if (needs_rebuild) db->incomplete = true;
    meta->needs_rebuild = needs_rebuild;
    meta->needs_rewrite = extra && !needs_rebuild;
    db->watermark = db->rec_count;
    db->file_records = parsed;
    meta->incomplete = db->incomplete;
    meta->records = parsed;
    meta->entries = db->live_entries;
    return AFE_INDEX_OK;
}

afe_index_status afe_index_load(afe_index_db *db, const char *file, afe_index_meta *meta) {
    if (!db || !file) return AFE_INDEX_ERR_IO;
    afe_index_meta local;
    if (!meta) meta = &local;
    memset(meta, 0, sizeof *meta);
    FILE *fp = fopen(file, "rb");
    if (!fp) return errno == ENOENT ? AFE_INDEX_ERR_MISSING : AFE_INDEX_ERR_IO;
    uint8_t header[IDX_FIXED_HEADER];
    afe_index_status st = read_header_file(fp, meta, header);
    if (st == AFE_INDEX_OK && strcmp(db->root, meta->root)) st = AFE_INDEX_ERR_CORRUPT;
    afe_index_db *next = NULL;
    if (st == AFE_INDEX_OK) {
        next = afe_index_new(db->root);
        st = next ? load_records(next, fp, meta) : AFE_INDEX_ERR_NOMEM;
    }
    if (fclose(fp) && st == AFE_INDEX_OK) st = AFE_INDEX_ERR_IO;
    if (st == AFE_INDEX_OK) replace_db(db, next);
    else afe_index_free(next);
    meta->corrupt = st == AFE_INDEX_ERR_CORRUPT;
    meta->version_mismatch = st == AFE_INDEX_ERR_VERSION;
    return st;
}

static bool write_record(FILE *fp, const afe_index_db *db, const idx_rec *r) {
    uint32_t len = 20 + r->rel_len + r->child_bytes;
    uint8_t *body = malloc(len ? len : 1);
    if (!body) return false;
    wr32(body, r->rel_len);
    wr64(body + 4, r->mtime_ns);
    wr32(body + 12, r->child_count);
    body[16] = r->flags;
    body[17] = body[18] = body[19] = 0;
    memcpy(body + 20, db->arena + r->rel_off, r->rel_len);
    if (r->child_bytes) memcpy(body + 20 + r->rel_len, db->arena + r->child_off, r->child_bytes);
    uint8_t rh[IDX_REC_HEADER];
    wr32(rh, IDX_REC_MAGIC);
    wr32(rh + 4, len);
    wr32(rh + 8, fnv32(body, len));
    bool ok = fwrite(rh, 1, sizeof rh, fp) == sizeof rh && fwrite(body, 1, len, fp) == len;
    free(body);
    return ok;
}

static bool fsync_close(FILE *fp) {
    if (!fp) return false;
    bool ok = fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    if (fclose(fp) != 0) ok = false;
    return ok;
}

static afe_index_status save_full(afe_index_db *db, const char *file) {
    char tmp[AFE_PATH_MAX + 16];
    if ((size_t)snprintf(tmp, sizeof tmp, "%s.tmp.XXXXXX", file) >= sizeof tmp)
        return AFE_INDEX_ERR_IO;
    int fd = mkstemp(tmp);
    if (fd < 0) return AFE_INDEX_ERR_IO;
    (void)fchmod(fd, 0600);
    FILE *fp = fdopen(fd, "wb");
    if (!fp) { close(fd); unlink(tmp); return AFE_INDEX_ERR_IO; }
    uint8_t header[IDX_FIXED_HEADER];
    header_finalize(header, db, (uint64_t)db->live_dirs, db->live_entries);
    bool ok = fwrite(header, 1, sizeof header, fp) == sizeof header &&
              fwrite(db->root, 1, strlen(db->root), fp) == strlen(db->root);
    for (int i = 0; ok && i < db->rec_count; i++)
        if (!rec_inactive(&db->rec[i])) ok = write_record(fp, db, &db->rec[i]);
    if (!fsync_close(fp)) ok = false;
    if (!ok || rename(tmp, file) != 0) {
        unlink(tmp);
        return AFE_INDEX_ERR_IO;
    }
    /* 原子替换成功后才能改变记录下标，否则追加重试会漏掉水位之前的改动。 */
    compact_db(db);
    db->watermark = db->rec_count;
    db->file_records = (uint64_t)db->rec_count;
    db->needs_rewrite = false;
    return AFE_INDEX_OK;
}

static afe_index_status save_append(afe_index_db *db, const char *file) {
    if (db->needs_rewrite || db->watermark > db->rec_count || db->file_records == 0)
        return save_full(db, file);
    if (db->file_records > (uint64_t)db->live_dirs * 2 + 1024)
        return save_full(db, file);
    FILE *fp = fopen(file, "r+b");
    if (!fp) return save_full(db, file);
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return save_full(db, file); }
    int appended = 0;
    bool ok = true;
    for (int i = db->watermark; i < db->rec_count && ok; i++) {
        if (db->rec[i].flags & IDX_REC_STALE) continue;
        ok = write_record(fp, db, &db->rec[i]);
        if (ok) appended++;
    }
    if (ok) {
        uint64_t records = db->file_records + (uint64_t)appended;
        uint8_t header[IDX_FIXED_HEADER];
        header_finalize(header, db, records, db->live_entries);
        if (fseek(fp, 0, SEEK_SET) != 0 || fwrite(header, 1, sizeof header, fp) != sizeof header)
            ok = false;
    }
    if (!fsync_close(fp)) ok = false;
    if (!ok) {
        db->needs_rewrite = true;  /* 文件尾可能已有半次追加，不能再接着写。 */
        return save_full(db, file);
    }
    db->watermark = db->rec_count;
    db->file_records += (uint64_t)appended;
    return AFE_INDEX_OK;
}

afe_index_status afe_index_save(afe_index_db *db, const char *file, bool append) {
    if (!db || !file) return AFE_INDEX_ERR_IO;
    return append ? save_append(db, file) : save_full(db, file);
}

/* ------------------------------------------------------------------ */
/* 搜索                                                                */
/* ------------------------------------------------------------------ */

static char ascii_fold_char(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static void fold_copy(char *dst, size_t cap, const char *src, size_t n) {
    if (!cap) return;
    if (n >= cap) n = cap - 1;
    for (size_t i = 0; i < n; i++) dst[i] = ascii_fold_char(src[i]);
    dst[n] = 0;
}

/* 每个目录只有一条活记录。先保留指向索引的引用，入选后再生成完整路径。 */
typedef struct {
    const idx_rec *dir;
    const char *name;
    uint16_t len;
    bool is_dir;
} index_hit;

static bool hit_exists(const index_hit *hits, int count, const index_hit *hit) {
    /* 同一目录的候选连续出现，去重只需检查这一段。 */
    for (int i = count - 1; i >= 0 && hits[i].dir == hit->dir; i--)
        if (hits[i].len == hit->len && !memcmp(hits[i].name, hit->name, hit->len)) return true;
    return false;
}

int afe_index_search(const afe_index_db *db, const char *query,
                     afe_index_result *results, int max) {
    if (!db || !query || !*query || !results || max <= 0) return 0;
    char needle[AFE_NAME_MAX];
    size_t nl = strlen(query);
    if (nl >= sizeof needle) return 0;
    fold_copy(needle, sizeof needle, query, nl);
    index_hit *hits = calloc((size_t)max, 3 * sizeof *hits);
    if (!hits) return 0;
    int count[3] = {0};
    size_t root_len = strlen(db->root);
    const char *sep = !strcmp(db->root, "/") ? "" : "/";
    for (int i = 0; i < db->rec_count && count[0] < max; i++) {
        const idx_rec *r = &db->rec[i];
        if (rec_inactive(r) || !r->child_count) continue;
        const uint8_t *p = (const uint8_t *)db->arena + r->child_off;
        const uint8_t *end = p + r->child_bytes;
        size_t dir_len = root_len + strlen(sep) + r->rel_len + (r->rel_len != 0);
        for (uint32_t c = 0; c < r->child_count && end - p >= 3; c++) {
            uint8_t flags = *p++;
            uint16_t nlen = rd16(p);
            p += 2;
            if (end - p < nlen) break;
            const char *name = (const char *)p;
            p += nlen;
            char folded[AFE_PATH_MAX];
            if (nlen < nl || nlen >= sizeof folded || dir_len + nlen >= AFE_PATH_MAX) continue;
            /* 精确和前缀已经够一页时，只有后来出现的精确匹配能挤进来。 */
            int remaining = max - count[0] - count[1];
            if (remaining <= 0 && nlen != nl) continue;
            /* 子串名额也满了，只剩从首字节开始的匹配有用。 */
            if (count[2] >= remaining && ascii_fold_char(name[0]) != needle[0]) continue;
            fold_copy(folded, sizeof folded, name, nlen);
            const char *match = strstr(folded, needle);
            if (!match) continue;
            int score = match != folded ? 2 : (nlen == nl ? 0 : 1);
            if (score == 2 && count[2] >= remaining) continue;
            index_hit *bucket = hits + (size_t)score * max;
            index_hit hit = {r, name, nlen, (flags & IDX_CHILD_DIR) != 0};
            if (hit_exists(bucket, count[score], &hit)) continue;
            bucket[count[score]++] = hit;
            if (count[0] == max) break;
        }
    }
    int out = 0;
    for (int score = 0; score < 3; score++) {
        const index_hit *bucket = hits + (size_t)score * max;
        for (int i = 0; i < count[score] && out < max; i++) {
            const index_hit *hit = &bucket[i];
            const idx_rec *r = hit->dir;
            afe_index_result *res = &results[out++];
            int prefix = snprintf(res->path, sizeof res->path, "%s%s%.*s%s", db->root,
                                  sep, (int)r->rel_len, db->arena + r->rel_off, r->rel_len ? "/" : "");
            if (prefix < 0 || (size_t)prefix + hit->len >= sizeof res->path) { out--; continue; }
            res->name_off = (uint16_t)prefix;
            memcpy(res->path + prefix, hit->name, hit->len);
            res->path[prefix + hit->len] = 0;
            res->is_dir = hit->is_dir;
            res->match = score;
        }
    }
    free(hits);
    return out;
}

int afe_index_merge_results(afe_index_result *page, int count, const afe_index_result *next, int n) {
    if (n <= 0) return count;
    if (!count) {
        int take = AFE_MIN(n, AFE_INDEX_RESULTS_MAX);
        memcpy(page, next, (size_t)take * sizeof *page);
        return take;
    }
    if (count == AFE_INDEX_RESULTS_MAX && page[count - 1].match <= next[0].match) return count;

    const afe_index_result *order[AFE_INDEX_RESULTS_MAX];
    const char *seen[AFE_INDEX_RESULTS_MAX * 2 + 1] = {0};
    const size_t cap = sizeof seen / sizeof seen[0];
    int i = 0, j = 0, used = 0;
    while (used < AFE_INDEX_RESULTS_MAX && (i < count || j < n)) {
        bool old = j == n || (i < count && page[i].match <= next[j].match);
        const afe_index_result *hit = old ? &page[i++] : &next[j++];
        size_t slot = fnv64(hit->path) % cap;
        while (seen[slot] && strcmp(seen[slot], hit->path)) slot = (slot + 1) % cap;
        if (seen[slot]) continue;
        seen[slot] = hit->path;
        order[used++] = hit;
    }
    /* 旧页本身无重复项，保留的旧记录只会原地或向后移动，倒序写不覆盖待读项。 */
    for (int k = used - 1; k >= 0; k--)
        if (order[k] != &page[k]) page[k] = *order[k];
    return used;
}
