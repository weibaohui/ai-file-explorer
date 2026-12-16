/*
 * nav.c —— 路径工具与历史栈
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "nav.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/types.h>
#include <unistd.h>
#endif

void afe_path_join(char *out, size_t cap, const char *dir, const char *name) {
    size_t dl = strlen(dir);
    if (dl && dir[dl - 1] == '/') snprintf(out, cap, "%s%s", dir, name);
    else if (dl)                  snprintf(out, cap, "%s/%s", dir, name);
    else                          snprintf(out, cap, "/%s", name);
}

bool afe_path_join_checked(char *out, size_t cap, const char *dir, const char *name) {
    if (!out || cap == 0) return false;
    size_t dl = strlen(dir), nl = strlen(name);
    bool slash = dl > 0 && dir[dl - 1] == '/';
    size_t need = (dl ? dl + (slash ? 0 : 1) : 1) + nl + 1;
    if (need > cap) { out[0] = 0; return false; }
    afe_path_join(out, cap, dir, name);
    return true;
}

/* 卷名：macOS 用 getattrlist 的 ATTR_VOL_NAME 问系统；读不到（或别的平台）用默认的 */
static void query_volume_name(const char *path, char *out, size_t cap) {
    out[0] = 0;
#if defined(__APPLE__)
    struct {
        uint32_t length;
        attrreference_t name;
        char data[256];
    } __attribute__((aligned(4), packed)) buf;
    struct attrlist al;
    memset(&al, 0, sizeof al);
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.volattr = ATTR_VOL_INFO | ATTR_VOL_NAME;
    if (path && *path && getattrlist(path, &al, &buf, sizeof buf, 0) == 0 &&
        buf.name.attr_length > 0) {
        /* attr_dataoffset 是相对于 attrreference_t 自己（不是缓冲区开头）的偏移 */
        const char *name = (const char *)&buf.name + buf.name.attr_dataoffset;
        size_t len = buf.name.attr_length;
        if (name >= (const char *)&buf && name <= (const char *)&buf + sizeof buf &&
            (size_t)((const char *)&buf + sizeof buf - name) >= len) {
            if (len && name[len - 1] == 0) len--;
            if (len >= cap) len = cap - 1;
            memcpy(out, name, len);
            out[len] = 0;
        }
    }
#endif
    if (!out[0]) snprintf(out, cap, "Macintosh HD");
}

/* 根卷的名字面包屑、标题栏、侧栏每帧都要用：问一次系统记下来，不在每帧里做系统调用 */
static char g_root_volume[96];
static pthread_once_t g_root_volume_once = PTHREAD_ONCE_INIT;
static void root_volume_init(void) { query_volume_name("/", g_root_volume, sizeof g_root_volume); }

void afe_path_volume_name(const char *path, char *out, size_t cap) {
    if (!out || !cap) return;
    if (path && !strcmp(path, "/")) {
        pthread_once(&g_root_volume_once, root_volume_init);
        snprintf(out, cap, "%s", g_root_volume);
        return;
    }
    query_volume_name(path, out, cap);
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

    /* 段数按实际需要长：以前固定 256 段，超出的段被悄悄丢掉 */
    char *inline_segs[64];
    char **segs = inline_segs;
    int seg_cap = (int)(sizeof inline_segs / sizeof *inline_segs);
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
        } else {
            if (n == seg_cap) {
                int next_cap = seg_cap * 2;
                char **grown = segs == inline_segs ? malloc((size_t)next_cap * sizeof *grown)
                                                   : realloc(segs, (size_t)next_cap * sizeof *grown);
                if (!grown) {
                    if (segs != inline_segs) free(segs);
                    fprintf(stderr, "afe: out of memory\n");
                    abort();
                }
                if (segs == inline_segs) memcpy(grown, inline_segs, (size_t)n * sizeof *grown);
                segs = grown;
                seg_cap = next_cap;
            }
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
    if (segs != inline_segs) free(segs);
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

/* 把路径切成面包屑段：第 0 段是根（系统卷名），其后依次是各级目录 */
int afe_path_segments(const char *path, char segs[][96], int max) {
    if (max <= 0) return 0;
    afe_path_volume_name("/", segs[0], sizeof segs[0]);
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
