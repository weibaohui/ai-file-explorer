#ifndef AFE_INDEX_INTERNAL_H
#define AFE_INDEX_INTERNAL_H

#include "../global_index.h"

#define IDX_REC_DEAD        1u
#define IDX_REC_PARTIAL     2u
#define IDX_REC_STALE       4u
#define IDX_CHILD_DIR       1u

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
    struct stat backing;              /* 上次读写的文件身份和长度，追加前核对 */
    int watermark;
};

static inline uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static inline void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static inline uint64_t fnv64(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ull;
    }
    return h;
}

static inline bool rec_inactive(const idx_rec *r) { return (r->flags & (IDX_REC_DEAD | IDX_REC_STALE)) != 0; }

bool afe_idx_rel_is_safe(const char *rel);
bool afe_idx_add_record(afe_index_db *db, const char *rel, uint64_t mtime_ns, uint8_t flags,
                       const char *children, uint32_t child_bytes, uint32_t child_count);
void afe_idx_compact_db(afe_index_db *db);
void afe_idx_replace_db(afe_index_db *db, afe_index_db *next);

#endif
