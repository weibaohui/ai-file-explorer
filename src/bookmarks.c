/*
 * bookmarks.c —— 收藏夹：把文件夹拖到侧栏上、或在里面按 ⌘B，就多一项
 *
 * 存成一行一个路径的纯文本，默认在
 *   ~/.FileExplorer/bookmarks.txt
 * 名字可以在「收藏夹」管理窗口里自己起（ui_bookmarks.c）：起了名字的，在路径后面加一个制表符和名字；
 * 没起的就是文件夹名，不另外存——改起来只有一个来源。文件里的顺序就是侧栏、菜单里的顺序，
 * 管理窗口里能挪。文件不在就当没有收藏，存不了（磁盘满、没权限）也不影响本次使用，
 * 只是下次启动就不在了。
 * 这里只管增删改排序和存盘，界面上怎么画在 ui_sidebar.c、ui_favorites.c 和 ui_bookmarks.c，怎么拖进来在 drag.c。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* 自己起的名字：两头的空白去掉，中间的制表符、换行换成空格（文件里一行一项、制表符分隔着路径）。
 * 太长了就截短，不切断一个字：末尾那个字没抄全的，整个去掉 */
static void name_clean(char *out, size_t cap, const char *in) {
    size_t n = 0;
    if (!cap) return;
    for (const char *p = in ? in : ""; *p && n + 1 < cap; p++)
        out[n++] = (*p == '\t' || *p == '\n' || *p == '\r') ? ' ' : *p;
    out[n] = 0;
    size_t s = n;
    while (s && ((unsigned char)out[s - 1] & 0xC0) == 0x80) s--;    /* 末尾的续字节 */
    if (s) {
        unsigned char c = (unsigned char)out[s - 1];
        size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        if (n - s + 1 != need) n = s - 1;                            /* 起头字节在了，续字节没来齐 */
    } else if (n) n = 0;                                             /* 光有续字节：不是字 */
    out[n] = 0;
    size_t b = 0;
    while (b < n && out[b] == ' ') b++;
    while (n > b && out[n - 1] == ' ') n--;
    if (b) memmove(out, out + b, n - b);
    out[n - b] = 0;
}

void afe_bookmarks_load(afe_app *a) {
    a->bookmarks.count = 0;
    char file[AFE_PATH_MAX];
    afe_user_data_file("AFE_BOOKMARKS_FILE", "bookmarks.txt", file, sizeof file);
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + AFE_NAME_MAX + 8];
    while (a->bookmarks.count < AFE_BOOKMARKS_MAX && fgets(line, sizeof line, fp)) {
        /* 只去掉行尾的换行：路径里的空格是有意义的，不能顺手 trim */
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        /* 路径后面可以跟一个制表符和自己起的名字；没有制表符的就是光一条路径（早先的文件都是这样）*/
        char *tab = strchr(line, '\t');
        if (tab) *tab = 0;
        if (!line[0] || line[0] != '/') continue;             /* 空行、注释、不是绝对路径的都跳过 */
        afe_bookmark *b = &a->bookmarks.items[a->bookmarks.count++];
        memset(b, 0, sizeof *b);
        snprintf(b->path, sizeof b->path, "%s", line);
        if (tab) name_clean(b->name, sizeof b->name, tab + 1);
    }
    fclose(fp);
}

void afe_bookmarks_save(afe_app *a) {
    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    afe_user_data_file("AFE_BOOKMARKS_FILE", "bookmarks.txt", file, sizeof file);
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) { afe_save_result(a, SAVE_BOOKMARKS, false); return; }
    fprintf(fp, "# FileExplorer 的收藏夹：一行一个文件夹的路径，可以手动增删；路径后面加一个制表符和名字，就是给它起的名字\n");
    for (int i = 0; i < a->bookmarks.count; i++) {
        const afe_bookmark *b = &a->bookmarks.items[i];
        if (b->name[0]) fprintf(fp, "%s\t%s\n", b->path, b->name);
        else fprintf(fp, "%s\n", b->path);
    }
    afe_save_result(a, SAVE_BOOKMARKS, afe_user_data_end(fp, file, tmp));
}

bool afe_bookmarks_add(afe_app *a, const char *path) {
    if (!path || !*path || a->bookmarks.count >= AFE_BOOKMARKS_MAX) return false;
    afe_bookmark *b = &a->bookmarks.items[a->bookmarks.count];
    memset(b, 0, sizeof *b);
    snprintf(b->path, sizeof b->path, "%s", path);
    a->bookmarks.count++;
    return true;
}

void afe_bookmarks_remove(afe_app *a, int index) {
    if (index < 0 || index >= a->bookmarks.count) return;
    for (int i = index; i < a->bookmarks.count - 1; i++) a->bookmarks.items[i] = a->bookmarks.items[i + 1];
    a->bookmarks.count--;
    afe_bookmarks_save(a);
}

bool afe_sidebar_has(const afe_app *a, const char *path) {
    for (int i = 0; i < a->bookmarks.count; i++) if (!strcmp(a->bookmarks.items[i].path, path)) return true;
    for (int i = 0; i < a->sidebar.place_count; i++) if (!strcmp(a->sidebar.places[i].path, path)) return true;
    return false;
}

int afe_bookmark_index(const afe_app *a, const char *path) {
    if (!path) return -1;
    for (int i = 0; i < a->bookmarks.count; i++) if (!strcmp(a->bookmarks.items[i].path, path)) return i;
    return -1;
}

const char *afe_bookmark_icon(const char *path) {
    size_t n = strlen(path);
    if (n > 4 && !strcasecmp(path + n - 4, ".app")) return CUI_ICON_PACKAGE;
    return CUI_ICON_FOLDER;
}

void afe_bookmark_label(const afe_app *a, int index, char *buf, size_t cap) {
    const afe_bookmark *b = &a->bookmarks.items[index];
    if (b->name[0]) {                                    /* 自己起过名字的就是它 */
        snprintf(buf, cap, "%s", b->name);
        return;
    }
    const char *path = b->path;
    const char *name = afe_path_last(path);
    bool clash = false;
    for (int i = 0; i < a->bookmarks.count && !clash; i++)
        clash = i != index && !a->bookmarks.items[i].name[0] && !strcmp(afe_path_last(a->bookmarks.items[i].path), name);
    char parent[AFE_PATH_MAX];
    if (clash && afe_path_parent(path, parent, sizeof parent))
        snprintf(buf, cap, "%s › %s", afe_path_last(parent), name);
    else
        snprintf(buf, cap, "%s", name);
}

/* ------------------------------------------------------------------ */
/* 管理窗口里的增、改、排序（都存盘）                                     */
/* ------------------------------------------------------------------ */

bool afe_bookmarks_set_name(afe_app *a, int index, const char *name) {
    if (index < 0 || index >= a->bookmarks.count) return false;
    char clean[AFE_NAME_MAX];
    name_clean(clean, sizeof clean, name);
    if (!strcmp(clean, a->bookmarks.items[index].name)) return false;
    snprintf(a->bookmarks.items[index].name, sizeof a->bookmarks.items[index].name, "%s", clean);
    afe_bookmarks_save(a);
    return true;
}

bool afe_bookmarks_set_path(afe_app *a, int index, const char *path) {
    char norm[AFE_PATH_MAX];
    if (index < 0 || index >= a->bookmarks.count || !path) return false;
    afe_path_normalize(path, norm, sizeof norm);        /* 展开 ~、去掉结尾的斜杠 */
    if (norm[0] != '/') return false;                   /* 得是一条完整的路径 */
    int other = afe_bookmark_index(a, norm);
    if (other >= 0 && other != index) return false;     /* 这个文件夹已经收藏过了 */
    if (!strcmp(norm, a->bookmarks.items[index].path)) return false;
    if (afe_sidebar_has(a, norm)) return false;         /* 侧栏里本来就有的（内置的那几项、挂着的卷）：换成它，侧栏里就列了两遍 */
    snprintf(a->bookmarks.items[index].path, sizeof a->bookmarks.items[index].path, "%s", norm);
    afe_bookmarks_save(a);
    return true;
}

bool afe_bookmarks_move(afe_app *a, int index, int delta) {
    int to = index + delta;
    if (index < 0 || index >= a->bookmarks.count || (delta != -1 && delta != 1)) return false;
    if (to < 0 || to >= a->bookmarks.count) return false;
    afe_bookmark t = a->bookmarks.items[index];
    a->bookmarks.items[index] = a->bookmarks.items[to];
    a->bookmarks.items[to] = t;
    afe_bookmarks_save(a);
    return true;
}

int afe_bookmarks_add_path(afe_app *a, const char *path) {
    char norm[AFE_PATH_MAX];
    if (!path) return -1;
    afe_path_normalize(path, norm, sizeof norm);
    if (norm[0] != '/') return -1;
    if (afe_bookmark_index(a, norm) >= 0 || afe_sidebar_has(a, norm)) return -1;
    if (!afe_bookmarks_add(a, norm)) return -2;
    afe_bookmarks_save(a);
    return a->bookmarks.count - 1;
}

void afe_bookmark_toggle(afe_app *a, const char *path) {
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    char name[96];
    snprintf(name, sizeof name, "%s", afe_path_last(norm));
    int i = afe_bookmark_index(a, norm);
    if (i >= 0) {
        afe_bookmarks_remove(a, i);
        afe_note(a, "已取消收藏", CUI_TONE_INFO);
        return;
    }
    /* 个人收藏里内置的那几项（桌面、下载……）和挂着的卷本来就在侧栏里，不用再收藏 */
    if (afe_sidebar_has(a, norm)) {
        char msg[160];
        snprintf(msg, sizeof msg, "「%s」已经在侧栏里了", name);
        afe_note(a, msg, CUI_TONE_INFO);
        return;
    }
    if (!afe_bookmarks_add(a, norm)) {
        char msg[96];
        snprintf(msg, sizeof msg, "收藏夹已满（最多 %d 项）", AFE_BOOKMARKS_MAX);
        afe_note(a, msg, CUI_TONE_WARNING);
        return;
    }
    afe_bookmarks_save(a);
    char msg[200];
    snprintf(msg, sizeof msg, "已收藏「%s」，在侧栏和「收藏夹」菜单里都能找到；再按 " K_CMD "B 取消", name);
    afe_note(a, msg, CUI_TONE_SUCCESS);
}
