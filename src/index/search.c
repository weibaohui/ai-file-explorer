/* 在只读快照中匹配文件名，按优先级合并跨根结果。 */
#include "internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
