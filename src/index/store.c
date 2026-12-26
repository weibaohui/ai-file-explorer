/* 索引文件版本、记录编解码与原子提交。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define IDX_MAGIC          0x58444946u  /* 'FIDX' */
#define IDX_REC_MAGIC      0x52444946u  /* 'FIDR' */
#define IDX_FIXED_HEADER   72u
#define IDX_REC_HEADER     12u
#define IDX_FLAG_INCOMPLETE 1u

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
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
    ssize_t n;
    do { n = read(fd, header, sizeof header); } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof header) {
        close(fd);
        return n < 0 ? AFE_INDEX_ERR_IO : AFE_INDEX_ERR_CORRUPT;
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
    if (strlen(rel) != rel_len || !afe_idx_rel_is_safe(rel) || (flags & ~(IDX_REC_DEAD | IDX_REC_PARTIAL)))
        return AFE_INDEX_ERR_CORRUPT;
    p += rel_len;
    const char *children = (const char *)p;
    uint32_t remaining = (uint32_t)(body + len - p);
    /* 先按 child_count 校验每个名字的边界，再交给 afe_idx_add_record。 */
    const uint8_t *q = p;
    for (uint32_t i = 0; i < child_count; i++) {
        if ((size_t)(body + len - q) < 3) return AFE_INDEX_ERR_CORRUPT;
        uint16_t nl = rd16(q + 1);
        if ((size_t)(body + len - (q + 3)) < nl) return AFE_INDEX_ERR_CORRUPT;
        q += 3 + nl;
    }
    if (q != body + len) return AFE_INDEX_ERR_CORRUPT;
    return afe_idx_add_record(db, rel, mtime, flags, children, remaining, child_count)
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
        if (!next) st = AFE_INDEX_ERR_NOMEM;
        else if (fstat(fileno(fp), &next->backing)) st = AFE_INDEX_ERR_IO;
        else st = load_records(next, fp, meta);
    }
    if (fclose(fp) && st == AFE_INDEX_OK) st = AFE_INDEX_ERR_IO;
    if (st == AFE_INDEX_OK) afe_idx_replace_db(db, next);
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

static bool fsync_close(FILE *fp, struct stat *saved) {
    if (!fp) return false;
    bool ok = fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    /* 即使写入失败也取回本次写入后的长度，供同一对象再次提交时校验。 */
    struct stat current;
    if (fstat(fileno(fp), &current)) ok = false;
    else *saved = current;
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
    struct stat saved;
    if (!fsync_close(fp, &saved)) ok = false;
    if (!ok || rename(tmp, file) != 0) {
        unlink(tmp);
        return AFE_INDEX_ERR_IO;
    }
    /* 原子替换成功后才能改变记录下标，否则追加重试会漏掉水位之前的改动。 */
    afe_idx_compact_db(db);
    db->backing = saved;
    db->watermark = db->rec_count;
    db->file_records = (uint64_t)db->rec_count;
    db->needs_rewrite = false;
    return AFE_INDEX_OK;
}

static afe_index_status save_append(afe_index_db *db, const char *file) {
    /* 零记录快照也有文件头，只有从未加载或提交的库没有磁盘基线。 */
    if (!db->backing.st_size) return save_full(db, file);
    FILE *fp = fopen(file, "r+b");
    if (!fp) return AFE_INDEX_ERR_IO;
    /* 水位只对应加载时的文件。外部替换或截断后，调用方必须重新加载再决定如何写入。 */
    struct stat current;
    if (fstat(fileno(fp), &current) || current.st_dev != db->backing.st_dev ||
        current.st_ino != db->backing.st_ino || current.st_size != db->backing.st_size) {
        fclose(fp);
        return AFE_INDEX_ERR_IO;
    }
    if (db->needs_rewrite || db->watermark > db->rec_count ||
        db->file_records > (uint64_t)db->live_dirs * 2 + 1024) {
        fclose(fp);
        return save_full(db, file);
    }
    if (fseek(fp, 0, SEEK_END)) { fclose(fp); return AFE_INDEX_ERR_IO; }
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
    if (!fsync_close(fp, &db->backing)) ok = false;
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
