/*
 * nav.c —— 路径工具与历史栈
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void afe_path_join(char *out, size_t cap, const char *dir, const char *name) {
    size_t dl = strlen(dir);
    if (dl && dir[dl - 1] == '/') snprintf(out, cap, "%s%s", dir, name);
    else if (dl)                  snprintf(out, cap, "%s/%s", dir, name);
    else                          snprintf(out, cap, "/%s", name);
}

const char *afe_path_last(const char *path) {
    if (!path || !*path) return "/";
    const char *end = path + strlen(path);
    while (end > path && end[-1] == '/') end--;
    if (end == path) return "/";
    const char *slash = end;
    while (slash > path && slash[-1] != '/') slash--;
    return slash;
}

const char *afe_name_ext(const char *name) {
    /* ".bashrc" 这种开头就是点的不算扩展名 */
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return NULL;
    return dot;
}

bool afe_path_parent(const char *path, char *out, size_t cap) {
    if (!path || !*path || !strcmp(path, "/")) return false;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;
    while (len > 0 && path[len - 1] != '/') len--;
    if (len == 0) { snprintf(out, cap, "/"); return true; }
    while (len > 1 && path[len - 1] == '/') len--;
    if (len == 0) len = 1;
    if (len >= cap) len = cap - 1;
    memcpy(out, path, len);
    out[len] = 0;
    return true;
}

/* 展开 ~、折叠重复斜杠、消掉 . 和 ..，不访问磁盘 */
void afe_path_normalize(const char *in, char *out, size_t cap) {
    char buf[AFE_PATH_MAX];
    const char *src = in ? in : "/";
    if (src[0] == '~' && (src[1] == '/' || src[1] == 0)) {
        const char *home = getenv("HOME");
        snprintf(buf, sizeof buf, "%s%s", home ? home : "/", src + 1);
    } else {
        snprintf(buf, sizeof buf, "%s", src);
    }

    char *segs[256];
    int n = 0;
    bool absolute = buf[0] == '/';
    char *p = buf;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        bool at_end = *p == 0;
        if (len == 1 && start[0] == '.') {
            /* 当前目录，跳过 */
        } else if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (n > 0) n--;
        } else if (n < (int)(sizeof segs / sizeof *segs)) {
            *p = 0;
            segs[n++] = start;
        }
        /* 最后一段后面就是结尾符：到此为止。再多走一步会越过结尾符，
         * 把栈上的残留字节当成路径的一部分读进来 */
        if (at_end) break;
        p++;
    }

    size_t used = 0;
    if (absolute) { if (cap > 1) out[used++] = '/'; }
    for (int i = 0; i < n; i++) {
        size_t len = strlen(segs[i]);
        if (used + len + 2 >= cap) break;
        if (i > 0) out[used++] = '/';
        memcpy(out + used, segs[i], len);
        used += len;
    }
    if (used == 0) out[used++] = absolute ? '/' : '.';
    out[used] = 0;
}

bool afe_path_resolve(const char *base, const char *in, char *out, size_t cap) {
    char text[AFE_PATH_MAX];
    snprintf(text, sizeof text, "%s", in ? in : "");
    size_t n = strlen(text);
    while (n && (unsigned char)text[n - 1] <= ' ') text[--n] = 0;      /* 只去掉两头的空白：中间的有意义 */
    size_t start = 0;
    while (start < n && (unsigned char)text[start] <= ' ') start++;
    /* 从终端的命令里拷出来的路径常带着一层引号 */
    if (n - start >= 2 && (text[start] == '"' || text[start] == '\'') && text[n - 1] == text[start]) {
        text[--n] = 0;
        start++;
    }
    if (start >= n) { out[0] = 0; return false; }

    char full[AFE_PATH_MAX * 2];
    if (text[start] == '/' || text[start] == '~') snprintf(full, sizeof full, "%s", text + start);
    else snprintf(full, sizeof full, "%s/%s", base && *base ? base : "/", text + start);
    afe_path_normalize(full, out, cap);           /* 顺手去掉结尾的斜杠、折掉 . 和 .. */
    return out[0] == '/';
}

/* 把路径切成面包屑段：第 0 段是根（"Macintosh HD"），其后依次是各级目录 */
int afe_path_segments(const char *path, char segs[][96], int max) {
    if (max <= 0) return 0;
    snprintf(segs[0], sizeof segs[0], "Macintosh HD");
    int n = 1;
    const char *p = path;
    while (*p && n < max) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len >= sizeof segs[0]) len = sizeof segs[0] - 1;
        memcpy(segs[n], start, len);
        segs[n][len] = 0;
        n++;
    }
    return n;
}

/* 前 seg_count 段对应的路径（seg_count = 1 即根目录） */
void afe_path_prefix(const char *path, int seg_count, char *out, size_t cap) {
    if (seg_count <= 1) { snprintf(out, cap, "/"); return; }
    const char *p = path;
    int seen = 0;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        seen++;
        if (seen == seg_count) {
            size_t len = (size_t)(p - path);
            if (len >= cap) len = cap - 1;
            memcpy(out, path, len);
            out[len] = 0;
            return;
        }
        while (*p && *p != '/') p++;
    }
    snprintf(out, cap, "%s", path);
}

/* ------------------------------------------------------------------ */
/* 历史栈                                                              */
/* ------------------------------------------------------------------ */

bool afe_hist_can_back(const afe_pane *p)    { return p->hist_pos > 0; }
bool afe_hist_can_forward(const afe_pane *p) { return p->hist_pos < p->hist_n - 1; }

void afe_hist_push(afe_pane *p, const char *path) {
    if (p->hist_n > 0 && !strcmp(p->hist[p->hist_pos], path)) return;
    /* 丢弃前方的历史 */
    p->hist_n = p->hist_pos + 1;
    if (p->hist_n == AFE_HIST_MAX) {
        memmove(p->hist, p->hist + 1, (size_t)(AFE_HIST_MAX - 1) * sizeof p->hist[0]);
        p->hist_n--;
    }
    snprintf(p->hist[p->hist_n], sizeof p->hist[0], "%s", path);
    p->hist_pos = p->hist_n++;
}

bool afe_hist_back(afe_pane *p, char *out, size_t cap) {
    if (!afe_hist_can_back(p)) return false;
    p->hist_pos--;
    snprintf(out, cap, "%s", p->hist[p->hist_pos]);
    return true;
}

bool afe_hist_forward(afe_pane *p, char *out, size_t cap) {
    if (!afe_hist_can_forward(p)) return false;
    p->hist_pos++;
    snprintf(out, cap, "%s", p->hist[p->hist_pos]);
    return true;
}
