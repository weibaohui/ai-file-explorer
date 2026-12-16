/* 侧栏位置的构建与显示偏好。卷推出后页签如何迁移由 state.c 决定。 */
#include "app.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ------------------------------------------------------------------ */
/* 侧栏的「个人收藏」                                                  */
/* ------------------------------------------------------------------ */

const afe_favorite afe_favorites[] = {
    {"home",         "个人",     "",             CUI_ICON_HOUSE},
    {"desktop",      "桌面",     "/Desktop",     CUI_ICON_MONITOR},
    {"documents",    "文稿",     "/Documents",   CUI_ICON_FILE_TEXT},
    {"downloads",    "下载",     "/Downloads",   CUI_ICON_DOWNLOAD},
    {"applications", "应用程序", "/Applications", CUI_ICON_PACKAGE},
    {"pictures",     "图片",     "/Pictures",    CUI_ICON_IMAGE},
    {"music",        "音乐",     "/Music",       CUI_ICON_MUSIC},
    {"movies",       "影片",     "/Movies",      CUI_ICON_VIDEO},
};
const int afe_favorite_count = (int)(sizeof afe_favorites / sizeof *afe_favorites);

#define PLACES_KEY "places_hidden"   /* 设置里：个人收藏中不在侧栏显示的那几项，逗号分隔；没有这一项就全显示 */

/* 第 index 项的文件夹：在不在；在的话把路径写出来 */
static bool favorite_path(int index, char *path, size_t cap) {
    const afe_favorite *f = &afe_favorites[index];
    const char *home = getenv("HOME");
    if (cap) path[0] = 0;
    if (!home) return false;
    if (f->rel[0]) snprintf(path, cap, "%s%s", home, f->rel);
    else snprintf(path, cap, "%s", home);
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* 隐藏名单（逗号分隔的 id）里有没有它。分隔符认半角逗号、全角逗号和空白：这个文件是给人手动改的 */
static bool hidden_list_has(const char *list, const char *id) {
    size_t n = strlen(id);
    for (const char *s = list; *s; ) {
        while (*s == ' ' || *s == '\t' || *s == ',' || !strncmp(s, "，", 3)) s += !strncmp(s, "，", 3) ? 3 : 1;
        if (!*s) break;
        const char *e = s;
        while (*e && *e != ' ' && *e != '\t' && *e != ',' && strncmp(e, "，", 3)) e++;
        if ((size_t)(e - s) == n && !strncmp(s, id, n)) return true;
        s = e;
    }
    return false;
}

static bool place_hidden(const afe_app *a, int index) {
    return hidden_list_has(afe_settings_get(a, PLACES_KEY), afe_favorites[index].id);
}

bool afe_favorite_shown(const afe_app *a, int index) {
    return index >= 0 && index < afe_favorite_count && (a->sidebar.favorite_exists & (1u << index)) != 0 && !place_hidden(a, index);
}

void afe_set_place_hidden(afe_app *a, int index, bool hidden) {
    if (index < 0 || index >= afe_favorite_count) return;
    /* 名单整个重写：这一项按新说的，别的保持原样（包括这个机器上已经没有的那些项）。
     * 一项都不隐藏时是空名单，等于把这一项设置删掉 */
    char list[AFE_SET_VALUE_MAX];
    size_t used = 0;
    list[0] = 0;
    for (int i = 0; i < afe_favorite_count; i++) {
        bool h = i == index ? hidden : place_hidden(a, i);
        if (!h) continue;
        int w = snprintf(list + used, sizeof list - used, "%s%s", used ? "," : "", afe_favorites[i].id);
        if (w < 0 || (size_t)w >= sizeof list - used) break;
        used += (size_t)w;
    }
    if (afe_settings_set(a, PLACES_KEY, list)) afe_places_rebuild(a);
}

/* /Volumes 下的挂载卷（跳过隐藏项和指向根卷的别名），供侧栏用 */
static int list_volumes(afe_place *out, int max) {
    if (max <= 0) return 0;
    DIR *dp = opendir("/Volumes");
    if (!dp) return 0;
    struct stat root;
    bool have_root = stat("/", &root) == 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && n < max) {
        const char *nm = de->d_name;
        if (nm[0] == '.') continue;
        char path[AFE_PATH_MAX];
        snprintf(path, sizeof path, "/Volumes/%s", nm);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        /* /Volumes/Macintosh HD 常常只是指向 / 的符号链接，别和根目录重复列 */
        if (have_root && st.st_dev == root.st_dev && st.st_ino == root.st_ino) continue;
        afe_place *pl = &out[n++];
        snprintf(pl->label, sizeof pl->label, "%s", nm);
        snprintf(pl->path, sizeof pl->path, "%s", path);
        pl->icon = CUI_ICON_SERVER;
        pl->is_volume = true;
    }
    closedir(dp);
    return n;
}

typedef struct {
    afe_app *app;
    unsigned exists;
    afe_place places[48];
    int count;
} places_request;

static void places_work(afe_job *j) {
    places_request *r = j->user;
    for (int i = 0; i < afe_favorite_count && !afe_job_cancelled(j); i++) {
        afe_place *pl = &r->places[r->count];
        if (!favorite_path(i, pl->path, sizeof pl->path)) continue;
        r->exists |= 1u << i;
        snprintf(pl->label, sizeof pl->label, "%s", afe_favorites[i].label);
        pl->icon = afe_favorites[i].icon;
        r->count++;
    }
    if (afe_job_cancelled(j)) return;
    afe_place *root = &r->places[r->count++];
    afe_path_volume_name("/", root->label, sizeof root->label);
    snprintf(root->path, sizeof root->path, "/");
    root->icon = CUI_ICON_SERVER;
    root->is_volume = true;
    r->count += list_volumes(r->places + r->count, 48 - r->count);
}

static void places_done(afe_job *j) {
    places_request *r = j->user;
    afe_app *a = r->app;
    bool mine = a->sidebar.scan_job == j;
    if (mine) {
        a->sidebar.scan_job = NULL;
    }
    /* 用户在任务管理器里停止的扫描不覆盖已有侧栏；原来的 detach 路径会先清槽位，不会走到这里。*/
    if (mine && !afe_job_cancelled(j)) {
        a->sidebar.favorite_exists = r->exists;
        int at = 0, n = 0;
        for (int i = 0; i < afe_favorite_count; i++) {
            if (!(r->exists & (1u << i))) continue;
            if (!place_hidden(a, i)) a->sidebar.places[n++] = r->places[at];
            at++;
        }
        while (at < r->count) a->sidebar.places[n++] = r->places[at++];
        a->sidebar.place_count = n;
    }
    free(r);
}

void afe_places_rebuild(afe_app *a) {
    afe_job_detach(&a->sidebar.scan_job);
    places_request *r = calloc(1, sizeof *r);
    if (r) {
        r->app = a;
        a->sidebar.scan_job = afe_job_run(a, AFE_JOB_SCAN, places_work, places_done, r, "读取侧栏位置");
    }
    if (!a->sidebar.scan_job) { free(r); afe_note(a, "无法读取侧栏位置", CUI_TONE_WARNING); }
}
