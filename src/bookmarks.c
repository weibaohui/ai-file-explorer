/*
 * bookmarks.c —— 收藏夹：把文件夹拖到侧栏上、或在里面按 ⌘B，就多一项
 *
 * 存成一行一个路径的纯文本，默认在
 *   ~/Library/Application Support/ai-file-explorer/bookmarks.txt
 * 名字每次从路径里取，不另外存：改起来只有一个来源。文件不在就当没有收藏，
 * 存不了（磁盘满、没权限）也不影响本次使用，只是下次启动就不在了。
 * 这里只管增删和存盘，界面上怎么画在 ui_sidebar.c 和 ui_favorites.c，怎么拖进来在 drag.c。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void afe_bookmarks_load(afe_app *a) {
    a->bookmark_count = 0;
    char file[AFE_PATH_MAX];
    afe_user_data_file("AFE_BOOKMARKS_FILE", "bookmarks.txt", file, sizeof file);
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + 8];
    while (a->bookmark_count < AFE_BOOKMARKS_MAX && fgets(line, sizeof line, fp)) {
        /* 只去掉行尾的换行：路径里的空格是有意义的，不能顺手 trim */
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n || line[0] != '/') continue;             /* 空行、注释、不是绝对路径的都跳过 */
        snprintf(a->bookmarks[a->bookmark_count++].path, sizeof a->bookmarks[0].path, "%s", line);
    }
    fclose(fp);
}

void afe_bookmarks_save(const afe_app *a) {
    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    afe_user_data_file("AFE_BOOKMARKS_FILE", "bookmarks.txt", file, sizeof file);
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return;
    fprintf(fp, "# ai-file-explorer 的收藏夹：一行一个文件夹的路径，可以手动增删\n");
    for (int i = 0; i < a->bookmark_count; i++) fprintf(fp, "%s\n", a->bookmarks[i].path);
    afe_user_data_end(fp, file, tmp);
}

bool afe_bookmarks_add(afe_app *a, const char *path) {
    if (!path || !*path || a->bookmark_count >= AFE_BOOKMARKS_MAX) return false;
    snprintf(a->bookmarks[a->bookmark_count].path, sizeof a->bookmarks[0].path, "%s", path);
    a->bookmark_count++;
    return true;
}

void afe_bookmarks_remove(afe_app *a, int index) {
    if (index < 0 || index >= a->bookmark_count) return;
    for (int i = index; i < a->bookmark_count - 1; i++) a->bookmarks[i] = a->bookmarks[i + 1];
    a->bookmark_count--;
    afe_bookmarks_save(a);
}

bool afe_sidebar_has(const afe_app *a, const char *path) {
    for (int i = 0; i < a->bookmark_count; i++) if (!strcmp(a->bookmarks[i].path, path)) return true;
    for (int i = 0; i < a->place_count; i++) if (!strcmp(a->places[i].path, path)) return true;
    return false;
}

int afe_bookmark_index(const afe_app *a, const char *path) {
    if (!path) return -1;
    for (int i = 0; i < a->bookmark_count; i++) if (!strcmp(a->bookmarks[i].path, path)) return i;
    return -1;
}

const char *afe_bookmark_icon(const char *path) {
    size_t n = strlen(path);
    if (n > 4 && !strcasecmp(path + n - 4, ".app")) return CUI_ICON_PACKAGE;
    return CUI_ICON_FOLDER;
}

void afe_bookmark_label(const afe_app *a, int index, char *buf, size_t cap) {
    const char *path = a->bookmarks[index].path;
    const char *name = afe_path_last(path);
    bool clash = false;
    for (int i = 0; i < a->bookmark_count && !clash; i++)
        clash = i != index && !strcmp(afe_path_last(a->bookmarks[i].path), name);
    char parent[AFE_PATH_MAX];
    if (clash && afe_path_parent(path, parent, sizeof parent))
        snprintf(buf, cap, "%s › %s", afe_path_last(parent), name);
    else
        snprintf(buf, cap, "%s", name);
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
