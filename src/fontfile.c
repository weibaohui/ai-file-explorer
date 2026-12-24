/*
 * fontfile.c —— 只读字体文件的表目录、name 和 cmap，不依赖 CUI/AppKit。
 *
 * 本机和内嵌字体都只认 TrueType（glyf）轮廓：CUI 用 stb_truetype 读字体，
 * 而 CFF/woff 这些不走这里。TTC 取 face 0，和 CUI 加载 .ttc 的行为一致。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "fontfile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    bool has_glyf, has_cff, has_cmap, has_name;
    bool has_head, has_hhea, has_hmtx, has_maxp, has_loca;
    uint32_t cmap_offset, cmap_length;
    uint32_t name_offset, name_length;
    uint32_t head_offset, hhea_offset, maxp_offset;
    uint32_t hmtx_offset, hmtx_length, loca_offset, loca_length, glyf_offset, glyf_length;
} sfnt_tables;

static uint16_t be16(const unsigned char *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static bool in_file(uint32_t offset, uint32_t length, long file_size) {
    return file_size >= 0 && (long)offset >= 0 && (long)length >= 0 &&
           (long)offset <= file_size && (long)length <= file_size - (long)offset;
}

static bool read_tables(FILE *fp, sfnt_tables *out, long file_size) {
    memset(out, 0, sizeof *out);
    unsigned char head[12];
    if (fseek(fp, 0, SEEK_SET) != 0 || fread(head, 1, 12, fp) != 12) return false;
    uint32_t face = 0;
    if (!memcmp(head, "ttcf", 4)) {
        unsigned char off[4];
        if (fread(off, 1, 4, fp) != 4) return false;
        face = be32(off);
    }
    if (face > (uint32_t)file_size || file_size - (long)face < 12) return false;
    if (fseek(fp, (long)face, SEEK_SET) != 0 || fread(head, 1, 12, fp) != 12) return false;
    bool sfnt = (head[0] == 0 && head[1] == 1 && head[2] == 0 && head[3] == 0) ||
                !memcmp(head, "true", 4) || !memcmp(head, "OTTO", 4);
    if (!sfnt) return false;
    uint16_t num_tables = be16(head + 4);
    if (num_tables == 0 || num_tables > 4096) return false;
    if ((long)face + 12 + (long)num_tables * 16 > file_size) return false;
    for (uint16_t i = 0; i < num_tables; i++) {
        unsigned char rec[16];
        if (fread(rec, 1, 16, fp) != 16) return false;
        uint32_t offset = be32(rec + 8), length = be32(rec + 12);
        if (!memcmp(rec, "glyf", 4) && in_file(offset, length, file_size)) {
            out->has_glyf = true;
            out->glyf_offset = offset;
            out->glyf_length = length;
        } else if (!memcmp(rec, "CFF ", 4) || !memcmp(rec, "CFF2", 4)) {
            out->has_cff = true;
        } else if (!memcmp(rec, "head", 4) && in_file(offset, length, file_size)) {
            out->has_head = true;
            out->head_offset = offset;
        } else if (!memcmp(rec, "hhea", 4) && in_file(offset, length, file_size)) {
            out->has_hhea = true;
            out->hhea_offset = offset;
        } else if (!memcmp(rec, "hmtx", 4) && in_file(offset, length, file_size)) {
            out->has_hmtx = true;
            out->hmtx_offset = offset;
            out->hmtx_length = length;
        } else if (!memcmp(rec, "maxp", 4) && in_file(offset, length, file_size)) {
            out->has_maxp = true;
            out->maxp_offset = offset;
        } else if (!memcmp(rec, "loca", 4) && in_file(offset, length, file_size)) {
            out->has_loca = true;
            out->loca_offset = offset;
            out->loca_length = length;
        } else if (!memcmp(rec, "name", 4) && in_file(offset, length, file_size)) {
            out->has_name = true;
            out->name_offset = offset;
            out->name_length = length;
        } else if (!memcmp(rec, "cmap", 4) && in_file(offset, length, file_size)) {
            out->has_cmap = true;
            out->cmap_offset = offset;
            out->cmap_length = length;
        }
    }
    return true;
}

static int name_score(uint16_t platform, uint16_t encoding, uint16_t language) {
    if (platform == 3 && (encoding == 1 || encoding == 10 || encoding == 0) && language == 0x0409) return 0;
    if (platform == 3 && (encoding == 1 || encoding == 10 || encoding == 0)) return 1;
    if (platform == 0) return 2;
    if (platform == 1 && language == 0) return 3;
    return 4;
}

typedef struct {
    bool found;
    int score;
    uint16_t platform, encoding, language, length, offset;
} name_choice;

static bool utf16be_to_utf8(const unsigned char *src, size_t n, char *out, size_t cap, bool *complete) {
    size_t used = 0;
    *complete = false;
    for (size_t i = 0; i + 1 < n;) {
        uint32_t cp = be16(src + i);
        i += 2;
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n) {
            uint32_t low = be16(src + i);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        unsigned char buf[4];
        size_t len;
        if (cp < 0x80) { buf[0] = (unsigned char)cp; len = 1; }
        else if (cp < 0x800) {
            buf[0] = (unsigned char)(0xC0 | (cp >> 6));
            buf[1] = (unsigned char)(0x80 | (cp & 0x3F));
            len = 2;
        } else if (cp < 0x10000) {
            buf[0] = (unsigned char)(0xE0 | (cp >> 12));
            buf[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
            buf[2] = (unsigned char)(0x80 | (cp & 0x3F));
            len = 3;
        } else {
            buf[0] = (unsigned char)(0xF0 | (cp >> 18));
            buf[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
            buf[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
            buf[3] = (unsigned char)(0x80 | (cp & 0x3F));
            len = 4;
        }
        if (used + len >= cap) return false;
        memcpy(out + used, buf, len);
        used += len;
    }
    out[used] = 0;
    *complete = true;
    return true;
}

static bool read_name(FILE *fp, const sfnt_tables *t, char *family, size_t cap) {
    if (family && cap) family[0] = 0;
    if (!t->has_name || t->name_length < 6 || !family || cap == 0) return false;
    unsigned char hdr[6];
    if (fseek(fp, (long)t->name_offset, SEEK_SET) != 0 || fread(hdr, 1, 6, fp) != 6) return false;
    uint16_t count = be16(hdr + 2), storage = be16(hdr + 4);
    if (count == 0 || count > 2048 || (uint32_t)6 + (uint32_t)count * 12 > t->name_length) return false;
    name_choice best[3] = {0};
    for (uint16_t i = 0; i < count; i++) {
        unsigned char rec[12];
        if (fread(rec, 1, 12, fp) != 12) return false;
        uint16_t platform = be16(rec + 0), encoding = be16(rec + 2), language = be16(rec + 4);
        uint16_t name_id = be16(rec + 6), length = be16(rec + 8), offset = be16(rec + 10);
        int slot = name_id == 1 ? 0 : name_id == 16 ? 1 : name_id == 4 ? 2 : -1;
        if (slot < 0) continue;
        int score = name_score(platform, encoding, language);
        if (best[slot].found && best[slot].score <= score) continue;
        best[slot] = (name_choice){ true, score, platform, encoding, language, length, offset };
    }
    for (int slot = 0; slot < 3; slot++) {
        if (!best[slot].found || best[slot].length == 0) continue;
        uint32_t at = (uint32_t)storage + best[slot].offset;
        if (at > t->name_length || best[slot].length > t->name_length - at) continue;
        unsigned char *buf = malloc(best[slot].length);
        if (!buf) return false;
        if (fseek(fp, (long)(t->name_offset + at), SEEK_SET) != 0 ||
            fread(buf, 1, best[slot].length, fp) != best[slot].length) {
            free(buf);
            return false;
        }
        if (family && cap) {
            if (best[slot].platform == 3 || best[slot].platform == 0) {
                bool complete = false;
                if (!utf16be_to_utf8(buf, best[slot].length, family, cap, &complete) || !complete) {
                    free(buf);
                    return false;
                }
            } else {
                if (best[slot].length >= cap) {
                    free(buf);
                    return false;
                }
                memcpy(family, buf, best[slot].length);
                family[best[slot].length] = 0;
            }
        }
        free(buf);
        return family && cap && family[0];
    }
    return false;
}

static bool open_font(const char *path, FILE **out_fp, sfnt_tables *t, long *file_size) {
    *out_fp = NULL;
    if (!path || !*path) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long size = ftell(fp);
    if (size < 12 || !read_tables(fp, t, size)) { fclose(fp); return false; }
    *out_fp = fp;
    *file_size = size;
    return true;
}

bool afe_fontfile_inspect(const char *path, char *family, size_t cap, bool *glyf) {
    if (family && cap) family[0] = 0;
    if (glyf) *glyf = false;
    FILE *fp = NULL;
    sfnt_tables t;
    long size = 0;
    if (!open_font(path, &fp, &t, &size)) return false;
    if (glyf) *glyf = t.has_glyf && !t.has_cff;
    read_name(fp, &t, family, cap);
    fclose(fp);
    return true;
}

static uint16_t table_u16(FILE *fp, uint32_t offset, uint32_t at) {
    unsigned char b[2];
    if (fseek(fp, (long)(offset + at), SEEK_SET) != 0 || fread(b, 1, 2, fp) != 2) return 0;
    return be16(b);
}

static bool table_valid(FILE *fp, const sfnt_tables *t, long file_size) {
    if (!t->has_cmap || t->cmap_length < 4 || !t->has_head || t->head_offset > (uint32_t)file_size ||
        file_size - (long)t->head_offset < 54 || !t->has_hhea ||
        t->hhea_offset > (uint32_t)file_size || file_size - (long)t->hhea_offset < 36 ||
        !t->has_hmtx || !t->has_maxp || t->maxp_offset > (uint32_t)file_size ||
        file_size - (long)t->maxp_offset < 6 || !t->has_loca || !t->has_glyf)
        return false;

    uint16_t units = table_u16(fp, t->head_offset, 50);
    uint16_t num_glyphs = table_u16(fp, t->maxp_offset, 4);
    uint16_t h_metrics = table_u16(fp, t->hhea_offset, 34);
    if (units != 0 && units != 1) return false;
    if (num_glyphs == 0 || h_metrics == 0 || h_metrics > num_glyphs) return false;
    uint64_t loca_size = units == 0 ? (uint64_t)(num_glyphs + 1) * 2 : (uint64_t)(num_glyphs + 1) * 4;
    if (loca_size > t->loca_length) return false;
    uint64_t hmtx_size = (uint64_t)h_metrics * 4 + (uint64_t)(num_glyphs - h_metrics) * 2;
    if (hmtx_size > t->hmtx_length) return false;

    unsigned char *loca = malloc((size_t)loca_size);
    if (!loca) return false;
    bool ok = fseek(fp, (long)t->loca_offset, SEEK_SET) == 0 &&
              fread(loca, 1, (size_t)loca_size, fp) == loca_size;
    if (ok) {
        uint64_t previous = 0;
        for (uint32_t i = 0; i <= num_glyphs && ok; i++) {
            uint64_t at = units == 0 ? (uint64_t)be16(loca + (size_t)i * 2) * 2
                                     : ((uint64_t)loca[(size_t)i * 4] << 24) |
                                           ((uint64_t)loca[(size_t)i * 4 + 1] << 16) |
                                           ((uint64_t)loca[(size_t)i * 4 + 2] << 8) |
                                           loca[(size_t)i * 4 + 3];
            if (at < previous || at > t->glyf_length) ok = false;
            else previous = at;
        }
    }
    free(loca);
    return ok;
}

bool afe_fontfile_loadable(const char *path, char *family, size_t cap, bool *glyf) {
    if (family && cap) family[0] = 0;
    if (glyf) *glyf = false;
    FILE *fp = NULL;
    sfnt_tables t;
    long size = 0;
    if (!open_font(path, &fp, &t, &size)) return false;
    bool loadable = t.has_glyf && !t.has_cff && table_valid(fp, &t, size);
    if (loadable) loadable = read_name(fp, &t, family, cap) && family[0] != 0;
    fclose(fp);
    if (glyf) *glyf = loadable;
    return loadable;
}

static bool cmap_format4(const unsigned char *sub, size_t len, uint32_t cp) {
    if (cp > 0xFFFF || len < 16) return false;
    uint16_t seg2 = be16(sub + 6);
    if (seg2 == 0 || (seg2 & 1u) || seg2 > 0x7FFE) return false;
    size_t segs = seg2 / 2;
    if (16 + segs * 8 > len) return false;
    const unsigned char *end = sub + 14;
    const unsigned char *start = sub + 16 + segs * 2;
    const unsigned char *delta = sub + 16 + segs * 4;
    const unsigned char *range = sub + 16 + segs * 6;
    for (size_t i = 0; i < segs; i++) {
        uint16_t e = be16(end + i * 2), s = be16(start + i * 2);
        if (cp < s || cp > e) continue;
        uint16_t d = be16(delta + i * 2), r = be16(range + i * 2);
        uint16_t gid;
        if (!r) {
            gid = (uint16_t)((cp + d) & 0xFFFFu);
        } else {
            uint64_t at = (uint64_t)(16 + segs * 6 + i * 2) + r + 2ull * (cp - s);
            if (at + 2 > (uint64_t)len) return false;
            gid = be16(sub + at);
            if (gid) gid = (uint16_t)((gid + d) & 0xFFFFu);
        }
        return gid != 0;
    }
    return false;
}

static bool cmap_format12(const unsigned char *sub, size_t len, uint32_t cp) {
    if (len < 16) return false;
    uint32_t groups = be32(sub + 12);
    if (groups > (len - 16) / 12) return false;
    uint32_t lo = 0, hi = groups;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        const unsigned char *g = sub + 16 + (size_t)mid * 12;
        uint32_t start = be32(g), end = be32(g + 4);
        if (cp < start) hi = mid;
        else if (cp > end) lo = mid + 1;
        else return be32(g + 8) + (cp - start) != 0;
    }
    return false;
}

bool afe_fontfile_has_codepoint(const char *path, uint32_t codepoint) {
    FILE *fp = NULL;
    sfnt_tables t;
    long size = 0;
    if (!open_font(path, &fp, &t, &size)) return false;
    if (!t.has_cmap || t.cmap_length < 4) { fclose(fp); return false; }
    unsigned char *cmap = malloc(t.cmap_length);
    if (!cmap) { fclose(fp); return false; }
    bool ok = fseek(fp, (long)t.cmap_offset, SEEK_SET) == 0 &&
              fread(cmap, 1, t.cmap_length, fp) == t.cmap_length;
    fclose(fp);
    if (!ok) { free(cmap); return false; }

    uint16_t count = be16(cmap + 2);
    size_t best_offset = 0;
    int best_score = 99;
    for (uint16_t i = 0; i < count && 4 + (size_t)(i + 1) * 8 <= t.cmap_length; i++) {
        const unsigned char *rec = cmap + 4 + (size_t)i * 8;
        uint16_t platform = be16(rec), encoding = be16(rec + 2);
        uint32_t offset = be32(rec + 4);
        if (offset > t.cmap_length || t.cmap_length - offset < 4) continue;
        uint16_t format = be16(cmap + offset);
        int score = 99;
        if (format == 12 && platform == 3 && encoding == 10) score = 0;
        else if (format == 12 && platform == 0) score = 1;
        else if (format == 4 && platform == 3 && encoding == 1) score = 2;
        else if (format == 4 && platform == 0) score = 3;
        if (score < best_score) { best_score = score; best_offset = offset; }
    }
    bool found = false;
    if (best_score < 99) {
        const unsigned char *sub = cmap + best_offset;
        size_t remaining = t.cmap_length - best_offset;
        uint16_t format = be16(sub);
        size_t sublen = remaining;
        if (format == 4 && remaining >= 4) sublen = be16(sub + 2) <= remaining ? be16(sub + 2) : remaining;
        else if (format == 12 && remaining >= 8) {
            uint32_t declared = be32(sub + 4);
            sublen = declared && declared <= remaining ? declared : remaining;
        }
        if (format == 12) found = cmap_format12(sub, sublen, codepoint);
        else if (format == 4) found = cmap_format4(sub, sublen, codepoint);
    }
    free(cmap);
    return found;
}
