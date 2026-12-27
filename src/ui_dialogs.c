/* 模态对话框。打开期间 afe_input_free 会拦住底下的手动命中。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "ops.h"
#include "platform/native.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 对话框                                                              */
/* ------------------------------------------------------------------ */

/* 新建和重命名共用一个对话框，等待期间锁定请求参数。 */
static void dialog_entry(cui_ctx *ui, afe_app *a, bool *open, const char *title, const char *label,
                         const char *ok_label, const char *description, afe_entry_action action) {
    const char *id = action == AFE_ENTRY_RENAME ? "rename" : action == AFE_ENTRY_FILE ? "newfile" : "newfolder";
    cui_dialog(ui, title, open, .width = 420, .description = description) {
        if (a->dialogs.entry_job) {
            cui_text(ui, "正在处理…");
        } else {
            int flags = cui_input(ui, id, a->dialogs.text, sizeof a->dialogs.text, .label = label, .autofocus = true);
            cui_dialog_footer(ui) {
                if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) *open = false;
                if (cui_button(ui, ok_label, .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED))
                    afe_entry_submit(a, action);
            }
        }
    }
}

/* 前往文件夹：输入一个路径，回车（或点「打开」）在新标签页里打开。
 * 相对路径按当前标签页的文件夹算；一边输入一边把换算出来的绝对路径显示在下面（只是字符串换算，不读盘）*/
static void dialog_goto(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char resolved[AFE_PATH_MAX], preview[AFE_PATH_MAX + 16] = "";
    if (afe_path_resolve(p->dir.path, a->dialogs.goto_text, resolved, sizeof resolved))
        snprintf(preview, sizeof preview, "将打开：%s", resolved);
    cui_dialog(ui, "前往文件夹", &a->dialogs.goto_open, .width = 540) {
        int flags = cui_input(ui, "gotopath", a->dialogs.goto_text, sizeof a->dialogs.goto_text,
                              .placeholder = "/tmp、~/.ssh、../ …", .autofocus = true, .clearable = true,
                              .error = a->dialogs.goto_err[0] ? a->dialogs.goto_err : NULL,
                              .hint = preview[0] ? preview : NULL);
        if (flags & CUI_CHANGED) { afe_job_detach(&a->dialogs.goto_job); a->dialogs.goto_err[0] = 0; }    /* 一改输入，上一次的报错就收起来 */
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.goto_open = false;
            if (cui_button(ui, "打开", .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) afe_goto_submit(a);
        }
    }
}

static size_t utf8_prefix_bytes(const char *s, size_t max) {
    size_t n = strlen(s);
    if (n <= max) return n;
    n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

static bool disk_auth_eacces(const afe_app *a) {
    return a->dialogs.disk_auth_error == EACCES;
}

static const char *disk_auth_title(const afe_app *a) {
    return disk_auth_eacces(a) ? "文件权限不足" : "磁盘文件访问授权";
}

static const char *disk_auth_status(const afe_app *a) {
    bool eacces = disk_auth_eacces(a);
    switch (a->dialogs.disk_auth) {
    case AFE_DISK_AUTH_TRYING: return eacces ? "检查中" : "授权中";
    case AFE_DISK_AUTH_GRANTED: return eacces ? "访问成功" : "授权成功";
    case AFE_DISK_AUTH_DENIED: return eacces ? "仍无权限" : "未授权";
    case AFE_DISK_AUTH_REQUIRED: return eacces ? "需要权限" : "需要授权";
    }
    return eacces ? "需要权限" : "需要授权";
}

static void disk_auth_normalize(const char *path, char *out, size_t cap) {
    afe_path_normalize(path, out, cap);
}

void afe_disk_access_request(afe_app *a, const char *path, int error, afe_disk_auth_kind kind) {
    afe_disk_access_request_app(a, path, error, kind, NULL);
}

void afe_disk_access_request_app(afe_app *a, const char *path, int error, afe_disk_auth_kind kind,
                                 const char *app) {
    if (!path || !*path || (error != EACCES && error != EPERM)) return;
    char norm[AFE_PATH_MAX];
    disk_auth_normalize(path, norm, sizeof norm);
    if (!a->dialogs.disk_auth_path[0] || strcmp(a->dialogs.disk_auth_path, norm) != 0) {
        snprintf(a->dialogs.disk_auth_path, sizeof a->dialogs.disk_auth_path, "%s", norm);
        a->dialogs.disk_auth_attempts = 0;
        a->dialogs.disk_auth_kind = kind;
    } else if (kind != AFE_DISK_AUTH_UNKNOWN) a->dialogs.disk_auth_kind = kind;
    a->dialogs.disk_auth = a->dialogs.disk_auth_attempts > 0
                           ? AFE_DISK_AUTH_DENIED : AFE_DISK_AUTH_REQUIRED;
    a->dialogs.disk_auth_error = error;
    snprintf(a->dialogs.disk_auth_app, sizeof a->dialogs.disk_auth_app, "%s", app ? app : "");
    a->dialogs.disk_auth_after_load[0] = 0;
    a->dialogs.disk_auth_open = true;
    if (a->dialogs.disk_auth_kind == AFE_DISK_AUTH_DIR) a->dialogs.goto_open = false;
}

void afe_disk_access_retry(afe_app *a) {
    afe_disk_auth_kind kind = a->dialogs.disk_auth_kind;
    const char *path = a->dialogs.disk_auth_path;
    if (!path[0] || a->dialogs.disk_auth == AFE_DISK_AUTH_TRYING) return;
    a->dialogs.disk_auth_attempts++;
    a->dialogs.disk_auth = AFE_DISK_AUTH_TRYING;
    a->dialogs.disk_auth_after_load[0] = 0;
    bool accessible = afe_native_request_file_access(path);
    if (kind == AFE_DISK_AUTH_DIR) {
        a->dialogs.goto_open = false;
        if (!afe_go(a, path, true)) afe_disk_access_failed(a, path, 0);
        return;
    }
    if (kind == AFE_DISK_AUTH_FILE) {
        if (accessible) {
            const char *app = a->dialogs.disk_auth_app[0] ? a->dialogs.disk_auth_app : NULL;
            char ext[40];
            if (!app && afe_open_ext(afe_path_last(path), ext, sizeof ext)) app = afe_open_rule(a, ext);
            const char *paths[] = {path};
            afe_open_with(a, app, paths, 1);
            a->dialogs.disk_auth = AFE_DISK_AUTH_GRANTED;
        } else {
            a->dialogs.disk_auth = AFE_DISK_AUTH_DENIED;
        }
        return;
    }
    snprintf(a->dialogs.goto_text, sizeof a->dialogs.goto_text, "%s", path);
    a->dialogs.goto_open = true;
    afe_goto_submit(a);
    if (!a->dialogs.goto_job) afe_disk_access_failed(a, path, 0);
}

void afe_disk_access_granted(afe_app *a, const char *path) {
    if (!path || !*path || !a->dialogs.disk_auth_path[0]) return;
    char norm[AFE_PATH_MAX];
    disk_auth_normalize(path, norm, sizeof norm);
    if (strcmp(a->dialogs.disk_auth_path, norm) != 0) return;
    a->dialogs.disk_auth = AFE_DISK_AUTH_GRANTED;
    a->dialogs.disk_auth_after_load[0] = 0;
}

void afe_disk_access_failed(afe_app *a, const char *path, int error) {
    if (!path || !*path || !a->dialogs.disk_auth_path[0]) return;
    char norm[AFE_PATH_MAX];
    disk_auth_normalize(path, norm, sizeof norm);
    if (strcmp(a->dialogs.disk_auth_path, norm) != 0) return;
    if (error && a->dialogs.disk_auth_error != EACCES && a->dialogs.disk_auth_error != EPERM)
        a->dialogs.disk_auth_error = error;
    a->dialogs.disk_auth = AFE_DISK_AUTH_DENIED;
    a->dialogs.disk_auth_after_load[0] = 0;
}

int afe_disk_access_probe(const char *path) {
    return path && *path ? afe_native_path_access_error(path) : 0;
}

bool afe_disk_access_check_file(afe_app *a, const char *path, const char *app) {
    int error = afe_disk_access_probe(path);
    if (error != EACCES && error != EPERM) return false;
    afe_disk_access_request_app(a, path, error, AFE_DISK_AUTH_FILE, app);
    return true;
}

static const char *const disk_auth_scope_current = "当前目录/文件授权只影响此路径";
static const char *const disk_auth_scope_whole = "整体磁盘访问授权在系统设置里，影响所有受保护位置";

static void dialog_disk_auth(cui_ctx *ui, afe_app *a) {
    if (!a->dialogs.disk_auth_open) return;
    if (a->test.enabled) {
        a->test.disk_auth_copy = (cui_rect){ 0, 0, 0, 0 };
        a->test.disk_auth_settings = (cui_rect){ 0, 0, 0, 0 };
        a->test.disk_auth_retry = (cui_rect){ 0, 0, 0, 0 };
    }
    char display[256];
    size_t shown = utf8_prefix_bytes(a->dialogs.disk_auth_path, 220);
    bool truncated = strlen(a->dialogs.disk_auth_path) != shown;
    snprintf(display, sizeof display, "%.*s%s", (int)shown, a->dialogs.disk_auth_path,
             truncated ? "…" : "");
    if (a->test.enabled) snprintf(a->test.disk_auth_display, sizeof a->test.disk_auth_display, "%s", display);
    cui_dialog(ui, disk_auth_title(a), &a->dialogs.disk_auth_open, .width = 560,
               .persistent = a->dialogs.disk_auth != AFE_DISK_AUTH_GRANTED) {
        cui_label(ui, "目标路径");
        cui_text(ui, display, .nowrap = true);
        cui_secondary(ui, disk_auth_status(a));
        cui_secondary(ui, disk_auth_scope_current);
        cui_secondary(ui, disk_auth_scope_whole);
        if (a->test.enabled)
            snprintf(a->test.disk_auth_scope, sizeof a->test.disk_auth_scope,
                     "%s|%s", disk_auth_scope_current, disk_auth_scope_whole);
        cui_row(ui, .gap = 8) {
            if (cui_button(ui, "复制路径", .icon = CUI_ICON_COPY)) {
                if (!afe_native_clipboard_set(a->dialogs.disk_auth_path))
                    afe_note(a, "复制不进剪贴板", CUI_TONE_WARNING);
            }
            if (a->test.enabled) a->test.disk_auth_copy = cui_get_rect(ui, cui_make_id(ui, "复制路径"));
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "关闭", .variant = CUI_BUTTON_GHOST)) a->dialogs.disk_auth_open = false;
            if (a->test.enabled) a->test.disk_auth_settings = cui_get_rect(ui, cui_make_id(ui, "打开磁盘访问设置"));
            if (cui_button(ui, "打开磁盘访问设置", .variant = CUI_BUTTON_SECONDARY) &&
                !afe_native_open_disk_access())
                afe_note(a, "无法打开系统设置", CUI_TONE_WARNING);
            if (a->test.enabled) a->test.disk_auth_retry = cui_get_rect(ui, cui_make_id(ui, "重试"));
            if (cui_button(ui, "重试", .variant = CUI_BUTTON_PRIMARY,
                           .loading = a->dialogs.disk_auth == AFE_DISK_AUTH_TRYING))
                afe_disk_access_retry(a);
        }
    }
}

static void dialog_delete(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char desc[256];
    snprintf(desc, sizeof desc, "将永久删除 %d 个项目。不经过废纸篓，删了就找不回来。", p->sel.count);
    cui_dialog(ui, "彻底删除", &a->dialogs.delete, .width = 440, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.delete = false;
            if (a->test.enabled) a->test.del_btn = cui_get_rect(ui, cui_make_id(ui, "删除"));
            if (cui_button(ui, "删除", .variant = CUI_BUTTON_DANGER)) afe_delete_confirm(a);
        }
    }
}

/* 快速预览面板还开着时的那个确认框：删的是正在预览的这一项（面板不会关，确认完接着预览挨着的那一项）。
 * 按键都在 afe_quicklook_keys 里被拦下归对话框，面板里的快捷键先不响应 */
static void dialog_ql_delete(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    char desc[AFE_PATH_MAX + 128];
    snprintf(desc, sizeof desc, "将把正在预览的「%s」永久删除。不经过废纸篓，删了就找不回来。", afe_ql_name(q));
    cui_dialog(ui, "彻底删除", &a->dialogs.ql_delete, .width = 440, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.ql_delete = false;
            if (a->test.enabled) a->test.del_btn = cui_get_rect(ui, cui_make_id(ui, "删除"));
            if (cui_button(ui, "删除", .variant = CUI_BUTTON_DANGER)) afe_quicklook_delete_confirm(a);
        }
    }
}

/* 粘贴时撞了名字：列出前几个同名的，让用户选跳过、保留两者还是替换 */
static void dialog_conflict(cui_ctx *ui, afe_app *a) {
    const afe_conflicts *c = afe_paste_conflicts(a);
    if (!c) { a->dialogs.conflict = false; return; }
    char desc[AFE_PATH_MAX + 96];
    snprintf(desc, sizeof desc, "目标文件夹 %s 中已有 %d 个同名项目。", c->destination, c->count);
    /* persistent + no_close_button：只能从四个按钮里选一个走，否则 transfers.pending 会悬在那里 */
    cui_dialog(ui, c->move ? "移动时遇到同名项目" : "粘贴时遇到同名项目", &a->dialogs.conflict,
               .width = 460, .description = desc, .persistent = true, .no_close_button = true) {
        cui_column(ui, .width = CUI_FILL, .gap = 6) {
            for (int i = 0; i < c->shown; i++) {
                cui_row(ui, .width = CUI_FILL, .gap = 8) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 14, CUI_COLOR_WARNING);
                    cui_text(ui, c->examples[i], .size = 13, .nowrap = true);
                }
            }
            if (c->count > c->shown)
                cui_text(ui, "……", .size = 13, .color = CUI_COLOR_TEXT_MUTED);
            cui_text(ui, "所选的处理方式会用到所有同名的项目上。替换会先把旧的那份移到废纸篓。",
                     .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) afe_paste_resolve(a, AFE_CONFLICT_ASK);
            if (cui_button(ui, "跳过", .variant = CUI_BUTTON_SECONDARY)) afe_paste_resolve(a, AFE_CONFLICT_SKIP);
            if (cui_button(ui, "保留两者", .variant = CUI_BUTTON_SECONDARY)) afe_paste_resolve(a, AFE_CONFLICT_KEEP_BOTH);
            if (cui_button(ui, "替换", .variant = CUI_BUTTON_DANGER)) afe_paste_resolve(a, AFE_CONFLICT_REPLACE);
        }
    }
}

/* 手工重命名的同名/目标问题。取消后回到原来的输入框 */
static void dialog_rename_conflict(cui_ctx *ui, afe_app *a) {
    afe_check_kind kind = a->dialogs.rename_check.kind;
    bool replaceable = a->dialogs.rename_check.replaceable;
    char name[AFE_NAME_MAX + 96];
    snprintf(name, sizeof name, "%s", a->dialogs.text);
    char desc[AFE_NAME_MAX + 256];
    snprintf(desc, sizeof desc, "%s\n%s", afe_check_text(kind), name);
    bool busy = a->dialogs.entry_job != NULL;
    cui_dialog(ui, "重命名", &a->dialogs.rename_conflict,
               .width = 460, .description = desc, .persistent = true, .no_close_button = true) {
        if (busy) cui_text(ui, "正在处理…");
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST, .disabled = busy))
                afe_entry_rename_resolve(a, AFE_CONFLICT_ASK);
            if (cui_button(ui, "跳过", .variant = CUI_BUTTON_SECONDARY, .disabled = busy))
                afe_entry_rename_resolve(a, AFE_CONFLICT_SKIP);
            if (cui_button(ui, "保留两者", .variant = CUI_BUTTON_SECONDARY, .disabled = busy || !replaceable))
                afe_entry_rename_resolve(a, AFE_CONFLICT_KEEP_BOTH);
            if (cui_button(ui, "替换", .variant = CUI_BUTTON_DANGER, .disabled = busy || !replaceable))
                afe_entry_rename_resolve(a, AFE_CONFLICT_REPLACE);
        }
    }
}

static void shortcut_row(cui_ctx *ui, const char *keys, const char *what) {
    cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 12) {
        cui_box(ui, .width = CUI_PX(168)) { cui_kbd(ui, keys); }
        cui_text(ui, what, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
    }
}

static void dialog_shortcuts(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "快捷键", &a->dialogs.shortcuts, .width = 560) {
        /* 和设置框一样，正文放在能滚动的区域里：对话框最高只有窗口减 48，窗口矮的时候下半截会被截掉 */
        cui_scroll(ui, .id = "keys", .width = CUI_FILL, .height = CUI_FILL, .pad = 0, .fade_edges = true) {
            cui_column(ui, .width = CUI_FILL, .gap = 8) {
                shortcut_row(ui, K_CMD "↑ / " K_CMD "↓ / " K_CMD "O", "上一级 / 打开");
                shortcut_row(ui, K_CMD "[ / " K_CMD "]", "后退 / 前进");
                shortcut_row(ui, "↑ ↓ Home End", "移动光标（加 " K_S " 连选）");
                shortcut_row(ui, "PgUp PgDn", "翻页");
                shortcut_row(ui, K_CMD "点 / " K_CTRL "点", "加选一项（再点一下把它去掉）");
                shortcut_row(ui, K_S "点", "从原来选的那一项连选到点的这一项");
                shortcut_row(ui, "Return", "重命名");
                shortcut_row(ui, "空格 / " K_CMD "Y", "快速预览（面板开着时方向键换项目）");
                shortcut_row(ui, "Delete", "快速预览的面板里：正在看的这一项移到废纸篓");
                shortcut_row(ui, K_OPT K_CMD "⌫", "快速预览的面板里：正在看的这一项彻底删除（弹确认框）");
                shortcut_row(ui, K_OPT "空格", "选中 / 取消选中光标所在的项目");
                shortcut_row(ui, K_CMD "A / Esc", "全选 / 取消选择");
                shortcut_row(ui, K_CMD "1 / " K_CMD "2 / " K_CMD "3 / " K_CMD "4 / " K_CMD "5",
                             "列表 / 图标 / 缩略图 / 照片 / 多栏视图");
                shortcut_row(ui, K_S K_CMD ".", "显示或隐藏隐藏文件");
                shortcut_row(ui, K_CMD "F", "搜索文件名");
                shortcut_row(ui, K_CMD "R / F5", "重新读取目录");
                shortcut_row(ui, K_CMD "T / " K_CMD "W", "新建标签页 / 关闭标签页");
                shortcut_row(ui, K_S K_CMD "N / " K_OPT K_CMD "N", "新建文件夹 / 新建文件");
                shortcut_row(ui, K_CMD "C / " K_CMD "X / " K_CMD "V", "拷贝 / 剪切 / 粘贴");
                shortcut_row(ui, K_CMD "D", "制作副本");
                shortcut_row(ui, K_CMD "B", "收藏 / 取消收藏当前文件夹");
                shortcut_row(ui, K_OPT K_CMD "B", "管理收藏夹");
                shortcut_row(ui, K_S K_CMD "G", "前往文件夹：输入一个路径，在新标签页里打开");
                shortcut_row(ui, K_OPT K_CMD "C", "拷贝路径");
                shortcut_row(ui, "F2", "重命名（兼容别名）");
                shortcut_row(ui, K_CMD "⌫ / " K_OPT K_CMD "⌫", "移到废纸篓 / 彻底删除");
                shortcut_row(ui, K_CMD "I", "显示或隐藏内存占用");
                shortcut_row(ui, K_OPT K_CMD "T", "任务管理器：查看、暂停或停止后台任务");
                shortcut_row(ui, K_CMD ",", "设置（比如用哪个终端）");
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.shortcuts = false;
        }
    }
}

static void dialog_about(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "关于 FileExplorer", &a->dialogs.about, .width = 460) {
        cui_column(ui, .width = CUI_FILL, .gap = 10) {
            cui_text(ui, "用 C 写的 macOS 文件管理器，界面由 CUI 驱动。",
                     .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            char version[96];
            snprintf(version, sizeof version, "版本 %s", afe_native_app_version());
            cui_text(ui, version, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.about = false;
        }
    }
}

void afe_ui_dialogs(cui_ctx *ui, afe_app *a) {
    if (a->dialogs.new_folder) dialog_entry(ui, a, &a->dialogs.new_folder, "新建文件夹", "名称", "创建",
                                            "在当前文件夹里创建一个新文件夹", AFE_ENTRY_FOLDER);
    if (a->dialogs.new_file)   dialog_entry(ui, a, &a->dialogs.new_file, "新建文件", "名称（含扩展名）", "创建",
                                            "在当前文件夹里创建一个空的文件", AFE_ENTRY_FILE);
    if (a->dialogs.rename)     dialog_entry(ui, a, &a->dialogs.rename, "重命名", "新名称", "确定", NULL, AFE_ENTRY_RENAME);
    if (a->dialogs.rename_conflict) dialog_rename_conflict(ui, a);
    if (a->dialogs.goto_open)       dialog_goto(ui, a);
    dialog_disk_auth(ui, a);
    if (a->dialogs.delete)     dialog_delete(ui, a);
    if (a->dialogs.ql_delete)  dialog_ql_delete(ui, a);
    if (a->dialogs.conflict)   dialog_conflict(ui, a);
    if (a->dialogs.shortcuts)  dialog_shortcuts(ui, a);
    if (a->dialogs.about)      dialog_about(ui, a);
    if (a->dialogs.props)      afe_ui_props_dialog(ui, a);    /* ui_props.c */
    if (a->tasks.open)          afe_ui_tasks_dialog(ui, a);    /* ui_tasks.c */
    if (a->dialogs.usage)      afe_ui_usage_dialog(ui, a);    /* ui_usage.c */
    if (a->appclean.open)      afe_ui_appclean_dialog(ui, a);  /* ui_appclean.c */
    afe_ui_global_search_dialog(ui, a);                        /* ui_global_search.c */
    afe_ui_bookmarks(ui, a);            /* 「收藏夹」管理窗口（ui_bookmarks.c；没开就什么都不画）*/
    afe_ui_settings_dialog(ui, a);        /* ui_settings.c */
    afe_props_frame(ui, a);               /* 属性面板已经关了的话，它的后台任务这一帧就收掉 */
}
