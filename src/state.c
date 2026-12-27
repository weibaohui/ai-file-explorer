/* 应用生命周期、文件操作入口、设置和根布局。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "photos/photos.h"
#include "monotonic.h"
#include "extensions.h"
#include "ai/ai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

void afe_app_init(afe_app *a, const char *start_path) {
    memset(a, 0, sizeof *a);
    afe_tasks_init(a);                /* 任务历史：jobs.c 释放任务前把结果抄进来 */
    char start[AFE_PATH_MAX];
    afe_path_normalize(start_path && *start_path ? start_path : getenv("HOME"), start, sizeof start);

    afe_user_data_upgrade();          /* 存放的位置换过：先把旧位置的文件挪过来，再去读 */
    afe_settings_load(a);             /* 上次的设置；没有的那几项按默认值 */
    afe_list_columns_load(a);         /* 列表列序跟着设置走；没存过或存坏了用新默认 */
    afe_global_search_init(a);        /* 可选全局文件名索引：默认关闭，读授权根目录 */
    afe_thumbs_init(a);               /* 缩略图磁盘缓存：容量/过期读设置，第一次用时才扫目录 */
    afe_theme_palette_load(a);
    afe_theme_init(a);
    afe_icons_init(a);
    a->sidebar.hidden = !strcmp(afe_settings_get(a, "sidebar_hidden"), "1");
    a->sidebar.width = (float)atoi(afe_settings_get(a, "sidebar_w"));
    afe_columns_load_widths(a);
    a->images.thumb_size = afe_settings_thumb_size(a);
    a->images.photo_size = afe_settings_photo_size(a);
    afe_ai_init(a);                   /* AI 文件管理（不带 AI 的构建里什么都不做）*/
    a->status.show_perf = strcmp(afe_settings_get(a, "show_perf"), "0") != 0;
    a->status.self_cpu = -1.0f;             /* 小窗里的 CPU 占用还没量过（量满一个整秒才有数）*/
    a->tabbar.menu = -1;
    a->tabbar.color_uid = 0;
    a->tabbar.color_open = false;
    a->ow.sel = -1;                 /* 设置框里打开方式的下拉框：还没选 */
    a->ow.last_count = -1;
    afe_places_rebuild(a);
    afe_folder_views_load(a);
    afe_bookmarks_load(a);           /* 上次拖到侧栏里的文件夹 */
    afe_usage_init(a);               /* 闲时占用索引：监控对象和默认根的 meta */
    afe_appclean_init(a);            /* 应用清理：扫描/清理任务的环境和回调 */

    /* 上次开着的标签页原样恢复。启动时指定了要打开哪个文件夹的话，再在后面给它开一个
     * （和访达一样：原来开着的都留着，不然从终端打开一次，上次的标签页就被冲掉了）*/
    if (afe_session_restore_on(a)) afe_session_restore(a);
    if (start_path && !*start_path) start_path = NULL;
    if (!start_path && a->browser.count > 0) return;   /* 没指定文件夹，上次的标签页就是全部 */
    afe_open_start_tab(a, start);
}

void afe_app_free(afe_app *a) {
    afe_jobs_cancel_all(a);          /* 暂停中的工作线程也醒来收手，退出不会被它卡住 */
    afe_fonts_free(a);
    afe_job_detach(&a->dialogs.goto_job);
    afe_job_detach(&a->dialogs.entry_job);
    afe_job_detach(&a->sidebar.scan_job);
    afe_permissions_release(a);
    afe_watch_release(a);            /* 文件监听先停：别在收尾的时候还回调进来 */
    afe_save_tick(a, true);          /* 退出之前把开着的标签页记下来 */
    for (int i = 0; i < a->browser.count; i++) afe_pane_free(&a->browser.tabs[i]);
    a->browser.count = 0;
    afe_folder_views_free(a);
    afe_transfers_release(a);
    afe_entry_release(a);
    afe_marquee_abort(a);            /* 拖到一半就退出：记下的那份选择放掉 */
    afe_openwith_release(a);         /* 问回来的应用列表 */
    afe_props_release(a);            /* 属性面板的后台任务 */
    afe_bmgr_release(a);             /* 收藏夹管理窗口里还在看的那个后台任务 */
    afe_ai_release(a);               /* AI：正在跑的请求、任务 */
    afe_appclean_release(a);         /* 应用清理：叫停任务、释放图标和结果 */
    afe_usage_release(a);            /* 闲时占用索引：正在扫的话叫停 */
    afe_global_search_release(a);    /* 全局索引：叫停任务、停掉自己的监听 */
    afe_ext_update_release(&a->ext_update);
}

/* ------------------------------------------------------------------ */
/* 侧栏卷的推出                                                        */
/* ------------------------------------------------------------------ */

/* 卸载并弹出是一个可能卡住一两秒的系统调用（卷上有文件在用还要先问用户），放到后台任务里做。
 * 完事：开在这个卷上的页签挪回本地磁盘，位置列表重读一遍，提示条报结果 */
typedef struct {
    afe_app *a;
    char path[AFE_PATH_MAX];          /* 要推出的卷，比如 /Volumes/安装盘 */
    char label[AFE_NAME_MAX];         /* 卷名：提示条里报给用户 */
    char err[256];                    /* 推不出来时系统给的原因 */
    bool ok;
} afe_eject_req;

static void eject_work(afe_job *j) {
    afe_eject_req *r = j->user;
    if (!afe_job_cancelled(j)) r->ok = afe_native_eject_volume(r->path, r->err, sizeof r->err);
}

/* 这个路径在卷上吗（就是这个卷自己，或在它的下层） */
static bool path_on_volume(const char *path, const char *volume) {
    size_t n = strlen(volume);
    if (!strcmp(path, volume)) return true;
    return strncmp(path, volume, n) == 0 && path[n] == '/';
}

static void eject_done(afe_job *j) {
    afe_eject_req *r = j->user;
    afe_app *a = r->a;
    a->sidebar.volume_ejecting = false;
    a->sidebar.volume_eject_job = NULL;
    if (r->ok) {
        char msg[AFE_NAME_MAX + 32];
        snprintf(msg, sizeof msg, "已推出：%s", r->label);
        afe_note(a, msg, CUI_TONE_SUCCESS);
        for (int i = 0; i < a->browser.count; i++)          /* 开在这个卷上的页签：挪回本地磁盘 */
            if (path_on_volume(a->browser.tabs[i].dir.path, r->path))
                afe_pane_leave_volume(a, i);
    } else {
        afe_note(a, r->err[0] ? r->err : "推不出来：卷还在被使用", CUI_TONE_WARNING);
    }
    afe_places_rebuild(a);                              /* 侧栏的「位置」重读一遍：卷走了就不列了 */
    free(r);
}

void afe_volume_eject(afe_app *a, const char *path) {
    if (!path || !*path || a->sidebar.volume_ejecting) return;  /* 已经有一个在推：先不接第二次 */
    if (!strcmp(path, "/")) return;                     /* 本地磁盘推不得，本来也不给按钮 */
    afe_eject_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    snprintf(r->path, sizeof r->path, "%s", path);
    for (int i = 0; i < a->sidebar.place_count; i++)            /* 卷名从位置列表上抄：提示条里报给用户 */
        if (a->sidebar.places[i].is_volume && !strcmp(a->sidebar.places[i].path, path)) {
            snprintf(r->label, sizeof r->label, "%s", a->sidebar.places[i].label);
            break;
        }
    if (!r->label[0]) snprintf(r->label, sizeof r->label, "%s", afe_path_last(path));
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在推出 %s", r->label);
    a->sidebar.volume_eject_job = afe_job_run(a, AFE_JOB_LOAD, eject_work, eject_done, r, title);
    if (!a->sidebar.volume_eject_job) { free(r); afe_note(a, "无法启动推出任务", CUI_TONE_DANGER); return; }
    a->sidebar.volume_ejecting = true;
}

void afe_open_item(afe_app *a, int item) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) return;
    char full[AFE_PATH_MAX];
    afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, item));
    if (p->dir.items[item].is_dir) {
        if (p->view == AFE_VIEW_COLUMNS) afe_columns_open_item(a, item);
        else afe_go(a, full, true);
        return;
    }
    char ext[40];
    const char *rule = afe_open_ext(afe_path_last(full), ext, sizeof ext) ? afe_open_rule(a, ext) : NULL;
    if (afe_disk_access_check_file(a, full, rule)) return;
    const char *path = full;
    afe_open_with(a, rule, &path, 1);
}

void afe_open_selected(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) return;
    if (p->sel.count == 1) { afe_open_item(a, p->sel.cursor); return; }
    /* 选了好几项（视图顺序）：文件交给应用打开——设过打开方式的按各自的规则，其余的交给系统默认的，
     * 用同一个应用的几项合成一条命令（编辑器一次就把它们都打开）；文件夹各开一个标签页——第一个开在
     * 当前标签页里，其余的开在它右边。路径要先收下来：一进文件夹，这里的目录就换了。
     * 打开失败由那条后台任务用提示条说，这里不用等 */
    static char dirs[AFE_MAX_TABS][AFE_PATH_MAX];
    static char files[AFE_OPEN_MAX][AFE_PATH_MAX];
    static const char *apps[AFE_OPEN_MAX];
    static bool done[AFE_OPEN_MAX];
    int nd = 0, nf = 0, skipped = 0;
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (!p->sel.flags[i]) continue;
        const char *name = afe_entry_name(&p->dir, i);
        if (p->dir.items[i].is_dir) {
            if (nd < AFE_MAX_TABS) afe_path_join(dirs[nd++], AFE_PATH_MAX, p->dir.path, name);
        } else if (nf < AFE_OPEN_MAX) {
            char ext[40];
            apps[nf] = afe_open_ext(name, ext, sizeof ext) ? afe_open_rule(a, ext) : NULL;
            done[nf] = false;
            afe_path_join(files[nf++], AFE_PATH_MAX, p->dir.path, name);
        } else {
            skipped++;
        }
    }
    char denied_path[AFE_PATH_MAX] = "";
    const char *denied_app = NULL;
    int denied_error = 0;
    for (int i = 0; i < nf; i++) {
        int error = afe_disk_access_probe(files[i]);
        if (error != EACCES && error != EPERM) continue;
        done[i] = true;
        if (!denied_path[0]) {
            snprintf(denied_path, sizeof denied_path, "%s", files[i]);
            denied_app = apps[i];
            denied_error = error;
        }
    }
    if (denied_path[0]) afe_disk_access_request_app(a, denied_path, denied_error, AFE_DISK_AUTH_FILE, denied_app);
    for (int i = 0; i < nf; i++) {                 /* 同一个应用的从前往后各合成一条命令 */
        if (done[i]) continue;
        const char *list[AFE_OPEN_MAX];
        int n = 0;
        for (int j = i; j < nf; j++) {
            if (done[j]) continue;
            bool same = apps[j] == apps[i] || (apps[j] && apps[i] && !strcmp(apps[j], apps[i]));
            if (!same) continue;
            list[n++] = files[j];
            done[j] = true;
        }
        afe_open_with(a, apps[i], list, n);
    }
    for (int k = 0; k < nd; k++) {
        if (k == 0) afe_go(a, dirs[k], true);
        else if (afe_tab_insert(a, dirs[k], a->browser.active + k) < 0) break;
    }
    if (skipped) {
        char msg[160];
        snprintf(msg, sizeof msg, "一次最多打开 %d 个文件，其余 %d 个没有打开", AFE_OPEN_MAX, skipped);
        afe_note(a, msg, CUI_TONE_WARNING);
    }
}

/* ------------------------------------------------------------------ */
/* 文件操作入口                                                        */
/* ------------------------------------------------------------------ */

void afe_new_folder(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    snprintf(a->dialogs.text, sizeof a->dialogs.text, "未命名文件夹");
    a->dialogs.new_folder = true;
}

void afe_new_file(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    snprintf(a->dialogs.text, sizeof a->dialogs.text, "未命名.txt");
    a->dialogs.new_file = true;
}

void afe_goto_open(afe_app *a) {
    afe_job_detach(&a->dialogs.goto_job);
    a->dialogs.goto_text[0] = 0;
    a->dialogs.goto_err[0] = 0;
    a->dialogs.goto_open = true;
}

typedef struct {
    afe_app *a;
    char path[AFE_PATH_MAX];
    int error;
    mode_t mode;
    afe_disk_auth_kind kind;
} goto_req;

static void goto_work(afe_job *j) {
    goto_req *r = j->user;
    struct stat st;
    if (afe_job_cancelled(j)) return;
    if (stat(r->path, &st)) r->error = errno;
    else r->mode = st.st_mode;
}

static bool disk_auth_path_is(const afe_app *a, const char *path) {
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    return a->dialogs.disk_auth_path[0] && !strcmp(a->dialogs.disk_auth_path, norm);
}

static void goto_apply(afe_app *a, const goto_req *r) {
    const char *path = r->path;
    if (r->error) {
        if (r->error == EACCES || r->error == EPERM) {
            afe_disk_access_request(a, path, r->error, r->kind);
            return;
        }
        afe_disk_access_failed(a, path, r->error);
        if (r->error == ENOENT || r->error == ENOTDIR) snprintf(a->dialogs.goto_err, sizeof a->dialogs.goto_err, "找不到这个路径：%s", path);
        else snprintf(a->dialogs.goto_err, sizeof a->dialogs.goto_err, "打不开这个路径（%s）：%s", strerror(r->error), path);
        return;
    }
    bool dir = S_ISDIR(r->mode);
    if (!dir && !S_ISREG(r->mode)) {
        afe_disk_access_failed(a, path, 0);
        snprintf(a->dialogs.goto_err, sizeof a->dialogs.goto_err, "它不是文件夹，也不是文件：%s", path);
        return;
    }
    if (a->browser.count >= AFE_MAX_TABS) {
        afe_disk_access_failed(a, path, 0);
        snprintf(a->dialogs.goto_err, sizeof a->dialogs.goto_err, "标签页已满（最多 %d 个），先关掉一个再打开", AFE_MAX_TABS);
        return;
    }
    a->dialogs.goto_open = false;
    if (dir) {
        if (!afe_tab_open(a, path, NULL)) afe_disk_access_failed(a, path, 0);
        return;
    }
    /* 输入的是文件：打开它所在的文件夹，选中它（同访达）*/
    char parent[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) snprintf(parent, sizeof parent, "/");
    if (disk_auth_path_is(a, path)) {
        char norm[AFE_PATH_MAX];
        afe_path_normalize(parent, norm, sizeof norm);
        snprintf(a->dialogs.disk_auth_after_load, sizeof a->dialogs.disk_auth_after_load, "%s", norm);
    }
    if (!afe_tab_open(a, parent, afe_path_last(path))) afe_disk_access_failed(a, path, 0);
}

static void goto_done(afe_job *j) {
    goto_req *r = j->user;
    afe_app *a = r->a;
    if (a->dialogs.goto_job == j) {
        a->dialogs.goto_job = NULL;
        if (a->dialogs.goto_open && !afe_job_cancelled(j)) goto_apply(a, r);
    }
    free(r);
}

/* 系统送来要打开的路径（设了「打开文件夹的默认应用」之后，LaunchServices 用 odoc Apple Event
 * 送来）：每个路径开一张新标签页，文件夹直接开，文件开它所在的文件夹并选中它（同 ⌘⇧G 的
 * 行为）。常驻把窗口收着的时候先把窗口调出来。从 Apple Event 的回调里进来，不在一帧里面，
 * 直接调 afe_tab_open 安全——视图里要用 afe_defer_tab_open 是因为正在画那一帧 */
void afe_open_paths_from_system(afe_app *a, const char *const *paths, int n) {
    bool full = false;
    for (int i = 0; i < n; i++) {
        const char *path = paths[i];
        if (!path || !*path) continue;
        struct stat st;
        if (stat(path, &st) != 0) {
            int error = errno;
            if (error == EACCES || error == EPERM) {
                afe_disk_access_request(a, path, error, AFE_DISK_AUTH_UNKNOWN);
            } else afe_disk_access_failed(a, path, error);
            continue;
        }
        if (a->browser.count >= AFE_MAX_TABS) { full = true; continue; }
        if (S_ISDIR(st.st_mode)) {
            if (!afe_tab_open(a, path, NULL) && disk_auth_path_is(a, path))
                afe_disk_access_failed(a, path, 0);
        } else {                                /* 是文件：开它所在的文件夹，选中它（同访达）*/
            char parent[AFE_PATH_MAX];
            if (!afe_path_parent(path, parent, sizeof parent)) snprintf(parent, sizeof parent, "/");
            if (disk_auth_path_is(a, path)) {
                char norm[AFE_PATH_MAX];
                afe_path_normalize(parent, norm, sizeof norm);
                snprintf(a->dialogs.disk_auth_after_load, sizeof a->dialogs.disk_auth_after_load, "%s", norm);
            }
            if (!afe_tab_open(a, parent, afe_path_last(path)) && disk_auth_path_is(a, path))
                afe_disk_access_failed(a, path, 0);
        }
    }
    if (full) {
        char msg[128];
        snprintf(msg, sizeof msg, "标签页已满（最多 %d 个），先关掉一个再打开", AFE_MAX_TABS);
        afe_note(a, msg, CUI_TONE_WARNING);
    }
    afe_native_show_window();
    if (a->test.enabled) {
        a->test.sysopen_calls++;
        char joined[sizeof a->test.sysopen_last];
        joined[0] = 0;
        for (int i = 0; i < n && paths[i] && *paths[i]; i++) {
            if (joined[0]) strncat(joined, "|", sizeof joined - strlen(joined) - 1);
            strncat(joined, paths[i], sizeof joined - strlen(joined) - 1);
        }
        snprintf(a->test.sysopen_last, sizeof a->test.sysopen_last, "%s", joined);
    }
}


void afe_goto_submit(afe_app *a) {
    afe_job_detach(&a->dialogs.goto_job);
    a->dialogs.goto_err[0] = 0;
    goto_req *r = calloc(1, sizeof *r);
    if (r && !afe_path_resolve(afe_active(a)->dir.path, a->dialogs.goto_text, r->path, sizeof r->path)) {
        snprintf(a->dialogs.goto_err, sizeof a->dialogs.goto_err, "请输入一个路径");
        free(r);
        return;
    }
    if (r) {
        r->a = a;
        a->dialogs.goto_job = afe_job_run(a, AFE_JOB_SCAN, goto_work, goto_done, r, "正在检查路径");
    }
    if (!a->dialogs.goto_job) {
        free(r);
        snprintf(a->dialogs.goto_err, sizeof a->dialogs.goto_err, "无法启动路径检查");
    }
}

void afe_rename(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (p->sel.count != 1 || p->sel.cursor < 0) {
        afe_note(a, "先选中一个项目再重命名", CUI_TONE_WARNING);
        return;
    }
    afe_path_join(a->dialogs.target, sizeof a->dialogs.target, p->dir.path, afe_entry_name(&p->dir, p->sel.cursor));
    snprintf(a->dialogs.text, sizeof a->dialogs.text, "%s", afe_entry_name(&p->dir, p->sel.cursor));
    a->dialogs.rename = true;
}

void afe_trash(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    afe_trash_confirm(a);
}

/* 按实际内容长：选中几千项时是一份完整的路径列表，不悄悄截掉后面的
 *（剪贴板接口要一整段文本，所以最后还是一次性传进去）*/
void afe_copy_path(afe_app *a) {
    afe_pane *p = afe_active(a);
    size_t cap = AFE_PATH_MAX * 2, used = 0;
    char *buf = malloc(cap);
    if (!buf) return;
    buf[0] = 0;
    if (p->sel.count < 1) {
        snprintf(buf, cap, "%s", p->dir.path);
    } else {
        char full[AFE_PATH_MAX];
        for (int i = 0; i < p->dir.count; i++) {
            if (!p->sel.flags[i]) continue;
            afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
            size_t len = strlen(full);
            size_t need = (used ? 1 : 0) + len;
            if (used + need + 1 > cap) {
                while (used + need + 1 > cap) cap *= 2;
                char *grown = realloc(buf, cap);
                if (!grown) { free(buf); return; }
                buf = grown;
            }
            if (used) buf[used++] = '\n';
            memcpy(buf + used, full, len);
            used += len;
            buf[used] = 0;
        }
    }
    cui_set_clipboard_text(a->ui, buf);
    free(buf);
    afe_note(a, "路径已拷贝", CUI_TONE_SUCCESS);
}

/* 在访达中显示这个路径。侧栏书签的右键菜单也用它 */
void afe_reveal_path(afe_app *a, const char *path) {
    afe_launch_command(a, "/usr/bin/open -R {path}", path, "在访达中显示", NULL, false);
}

#define AFE_REVEAL_MAX 60        /* 一次最多在访达里显示这么多项（参数表的长度有限）*/

void afe_reveal(afe_app *a) {
    afe_pane *p = afe_active(a);
    const char *target = p->dir.path;
    char full[AFE_PATH_MAX];
    if (p->sel.cursor >= 0) {
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, p->sel.cursor));
        target = full;
    }
    /* 选了好几项：一条 open -R 带上全部路径，访达里一次都选中 */
    if (p->sel.count > 1) {
        int n = p->sel.count > AFE_REVEAL_MAX ? AFE_REVEAL_MAX : p->sel.count;
        char (*paths)[AFE_PATH_MAX] = malloc((size_t)n * sizeof *paths);
        if (paths) {
            const char *argv[AFE_REVEAL_MAX + 3];
            int argc = 0;
            argv[argc++] = "/usr/bin/open";
            argv[argc++] = "-R";
            for (int r = 0; r < p->dir.view_count && argc - 2 < n; r++) {
                int i = p->dir.view[r];
                if (!p->sel.flags[i]) continue;
                int k = argc++ - 2;
                afe_path_join(paths[k], AFE_PATH_MAX, p->dir.path, afe_entry_name(&p->dir, i));
                argv[k + 2] = paths[k];
            }
            argv[argc] = NULL;
            afe_launch_argv(a, argv, argc, "在访达中显示", NULL, false);
            free(paths);
            if (p->sel.count > n) {
                char msg[96];
                snprintf(msg, sizeof msg, "选中的项目太多，访达里只显示了前 %d 个", n);
                afe_note(a, msg, CUI_TONE_WARNING);
            }
            return;
        }
    }
    afe_reveal_path(a, target);
}

void afe_terminal(afe_app *a) {
    afe_pane *p = afe_active(a);
    /* 只选了一个文件夹：就在那个文件夹里开终端 */
    const char *target = p->dir.path;
    char full[AFE_PATH_MAX];
    if (p->sel.count == 1 && p->sel.cursor >= 0 && p->dir.items[p->sel.cursor].is_dir) {
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, p->sel.cursor));
        target = full;
    }
    afe_terminal_open(a, target);
}

void afe_set_show_perf(afe_app *a, bool on) {
    a->status.show_perf = on;
    afe_settings_set(a, "show_perf", on ? "1" : "0");
}

/* 常驻系统状态栏：对人默认开着，存了 "0" 才算关（没存过的空值也是开）*/
bool afe_resident_on(const afe_app *a) {
    const char *v = afe_settings_get(a, "statusbar");
    return !(v && strcmp(v, "0") == 0);
}

void afe_set_resident(afe_app *a, bool on) {
    afe_settings_set(a, "statusbar", on ? "1" : "0");
    afe_native_set_resident(on);     /* 当场切换：程序坞图标、状态栏图标、关窗口的行为都跟着变 */
}

/* 动画：默认开；存了 "0" 才全关。系统「减少动效」在 main.c 里叠加 */
bool afe_anim_on(const afe_app *a) {
    const char *v = afe_settings_get(a, "anim");
    return !v || strcmp(v, "0") != 0;
}

void afe_set_anim(afe_app *a, bool on) {
    afe_settings_set(a, "anim", on ? "1" : "0");
    cui_set_reduced_motion(a->ui, !on || afe_native_reduce_motion());
}

void afe_settings_open(afe_app *a) { afe_settings_open_tab(a, AFE_SET_TAB_GENERAL); }

void afe_settings_open_tab(afe_app *a, afe_settings_tab tab) {
    /* 命令框里放当前生效的那一行：它就是设置里的值，没设过就是默认值 */
    snprintf(a->settings.cmd, sizeof a->settings.cmd, "%s", afe_terminal_command(a));
    if (!a->ai && (tab == AFE_SET_TAB_AI || tab == AFE_SET_TAB_AI_MENUS)) tab = AFE_SET_TAB_GENERAL;
    a->settings.tab = tab;
    a->settings.scroll_tab = -1;
    a->dialogs.settings = true;
    afe_terminal_scan(a);            /* 现在装了哪些终端，查完对话框里自动多出来 */
    afe_openwith_refresh(a);         /* 打开方式的规则各用哪个应用、还在不在 */
    afe_ai_settings_open(a);         /* AI 那一栏：把存着的值抄进输入框 */
    if (tab == AFE_SET_TAB_PERMISSIONS) afe_permissions_probe(a);
}

void afe_note(afe_app *a, const char *msg, cui_tone tone) {
    size_t n = strlen(msg);
    if (n < sizeof a->notice.text) {
        memcpy(a->notice.text, msg, n + 1);
    } else {
        /* 太长就截断，但别截在半个字中间：退到最后一个完整的 UTF-8 字符 */
        n = sizeof a->notice.text - 1;
        size_t s = n;                           /* 最后一个字符的开头在 s - 1 */
        while (s > 0 && ((unsigned char)msg[s - 1] & 0xC0) == 0x80) s--;
        if (s > 0) {
            unsigned char lead = (unsigned char)msg[s - 1];
            size_t len = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
            if (s - 1 + len > n) n = s - 1;     /* 这个字没放全，整个去掉 */
        }
        memcpy(a->notice.text, msg, n);
        a->notice.text[n] = 0;
    }
    a->notice.tone = tone;
    a->notice.pending = true;
}

/* ------------------------------------------------------------------ */
/* 根布局                                                              */
/* ------------------------------------------------------------------ */

void afe_ui_frame(cui_ctx *ui, afe_app *a) {
    const double start = afe_diagnostics() ? afe_now_ms() : 0;
    afe_jobs_poll(ui, a);                        /* 先收下跑完的后台任务（缩略图贴图、照片尺寸都在这里兑现）*/
    afe_usage_tick(ui, a);                       /* 夜间窗口、电源、用户活动门限和续跑 */
    afe_global_search_tick(ui, a);               /* 可选全局索引：watcher、空闲门限和查询 */
    afe_index_tick(a);
    afe_thumb_tick(a);                           /* 缩略图：排队的交给后台解码，缓存超了放最久没用的 */
    afe_icons_tick(ui, a);                       /* 图标套餐：目录扫描完成后换上当前明暗的一套纹理 */
    afe_photos_tick(a);                             /* 照片视图：不知道尺寸的图片交给后台扫文件头 */
    afe_menu_run(a);                             /* 系统菜单里选中的动作（它可能还要攒一个动作，排在下面兑现）*/
    afe_input_frame(ui, a);
    afe_transfers_tick(ui, a);
    afe_watch_update(a);                         /* 文件监听：页签集合变了重建监听流 */
    afe_watch_tick(a);                           /* 别的程序动了页签里的东西：重扫一遍 */

    /* 根是一个叠层：界面在上面照常画，拖动进行时最上面再铺一张浮层 */
    cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL) {
      cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = CUI_COLOR_BACKGROUND) {
        afe_ui_toolbar(ui, a);                  /* 标题栏那一行（红黄绿按钮 + 工具栏）*/
        cui_separator(ui);                      /* 标题栏下面的一道线 */
        afe_ui_tabs(ui, a);                      /* 这一步可能新建、关闭、切换标签页 */
        afe_pane *p = afe_active(a);             /* 所以当前页签要在它之后再取，上面任何一步都可能换页签、换目录 */
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_STRETCH) {
            if (!a->sidebar.hidden) {
                afe_ui_sidebar(ui, a);
                afe_ui_sidebar_splitter(ui, a);
                cui_separator(ui);
            }
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL) {
                afe_ui_path_bar(ui, a);
                cui_separator(ui);
                afe_ui_file_area(ui, a, p);
            }
            afe_ai_frame(ui, a);                      /* AI 面板开着的话靠在文件区域右边；没开着什么都不画 */
        }
        afe_ui_status_bar(ui, a);
      }
      afe_drag_overlay(ui, a);
      afe_ui_tab_menu(ui, a);                    /* 标签栏的右键菜单（ui_tabs.c）*/
    }
    afe_ui_dialogs(ui, a);
    afe_quicklook_frame(ui, a);                    /* 快速预览的面板（ui_quicklook.c）*/
    afe_ui_note(ui, a);
    afe_save_tick(a, false);                    /* 这一帧里开着的标签页变了的话，现在存盘 */
    if (start) {
        double elapsed = afe_now_ms() - start;
        if (elapsed >= 50) fprintf(stderr, "afe slow ui_ms=%.1f\n", elapsed);
        afe_diag_frame(elapsed);
    }
}
