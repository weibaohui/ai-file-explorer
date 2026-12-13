/* 按路径保存文件夹视图。记录以 NUL 分隔，路径里的换行和竖线无需转义。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "app.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

struct afe_folder_view {
    struct afe_folder_view *next;
    afe_view_mode view;
    char path[];
};

static bool view_file(char *file, size_t cap) {
    if (getenv("AFE_SELFTEST") && !getenv("AFE_FOLDER_VIEWS_FILE")) return false;
    afe_user_data_file("AFE_FOLDER_VIEWS_FILE", "folder-views", file, cap);
    return true;
}

static bool update_view(afe_folder_view **at, const char *path, afe_view_mode view) {
    while (*at && strcmp((*at)->path, path)) at = &(*at)->next;
    if (view == AFE_VIEW_LIST) {
        if (*at) {
            afe_folder_view *old = *at;
            *at = old->next;
            free(old);
        }
        return true;
    }
    if (!*at) {
        size_t len = strlen(path) + 1;
        *at = malloc(sizeof **at + len);
        if (!*at) return false;
        (*at)->next = NULL;
        memcpy((*at)->path, path, len);
    }
    (*at)->view = view;
    return true;
}

static bool read_views(afe_folder_view **head, const char *file) {
    FILE *fp = fopen(file, "rb");
    if (!fp) return errno == ENOENT;
    char *record = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getdelim(&record, &cap, '\0', fp)) >= 0) {
        if (n < 3 || n > AFE_PATH_MAX + 1 || record[n - 1] != '\0' || record[1] != '/') continue;
        int view = record[0] - '0';
        if (view > AFE_VIEW_LIST && view < AFE_VIEW_COUNT &&
            !update_view(head, record + 1, (afe_view_mode)view)) break;
    }
    bool done = feof(fp) && !ferror(fp);
    free(record);
    fclose(fp);
    return done;
}

static void free_views(afe_folder_view **head) {
    while (*head) {
        afe_folder_view *old = *head;
        *head = old->next;
        free(old);
    }
}

void afe_folder_views_load(afe_app *a) {
    char file[AFE_PATH_MAX];
    if (view_file(file, sizeof file) && !read_views(&a->browser.folder_views, file))
        free_views(&a->browser.folder_views);
}

void afe_folder_views_free(afe_app *a) { free_views(&a->browser.folder_views); }

afe_view_mode afe_folder_view_get(const afe_app *a, const char *path) {
    for (const afe_folder_view *v = a->browser.folder_views; v; v = v->next)
        if (!strcmp(v->path, path)) return v->view;
    return AFE_VIEW_LIST;
}

static bool write_views(const char *file, const afe_folder_view *head) {
    char tmp[AFE_PATH_MAX + 8];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    for (const afe_folder_view *v = head; v; v = v->next)
        fprintf(fp, "%c%s%c", '0' + v->view, v->path, '\0');
    return afe_user_data_end(fp, file, tmp);
}

void afe_folder_view_save(afe_app *a, const char *path, afe_view_mode view) {
    if (!update_view(&a->browser.folder_views, path, view)) return;
    char file[AFE_PATH_MAX], dir[AFE_PATH_MAX], lock[AFE_PATH_MAX + 8];
    if (!view_file(file, sizeof file) || !afe_path_parent(file, dir, sizeof dir)) return;
    (void)mkdir(dir, 0755);

    /* 多个窗口进程同时改不同的目录时，在锁内读最新版本再合并这一项。 */
    snprintf(lock, sizeof lock, "%s.lock", file);
    int fd = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    bool saved = false;
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0) {
        afe_folder_view *latest = NULL;
        if (read_views(&latest, file) && update_view(&latest, path, view))
            saved = write_views(file, latest);
        free_views(&latest);
    }
    if (fd >= 0) close(fd);
    if (!saved) afe_note(a, "文件夹视图未能保存，本次更改仅在当前窗口生效", CUI_TONE_WARNING);
}
