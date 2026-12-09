/*
 * ui_shell.c —— 窗口外壳：菜单栏、工具栏、页签、路径栏、状态栏、提示条
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 菜单栏                                                              */
/* ------------------------------------------------------------------ */

static bool clip_has_items(const afe_app *a) { return a->clip.valid && a->clip.count > 0; }

void afe_ui_menu_bar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    bool none = p->sel.count == 0;
    cui_menu_bar(ui, "menubar") {
        cui_menu_bar_menu(ui, "文件") {
            if (cui_menu_item(ui, "新建标签页", .icon = CUI_ICON_PLUS, .shortcut = K_CMD "T")) afe_new_tab(a);
            if (cui_menu_item(ui, "新建文件夹", .icon = CUI_ICON_FOLDER, .shortcut = K_S K_CMD "N")) afe_new_folder(a);
            if (cui_menu_item(ui, "新建文件", .icon = CUI_ICON_FILE, .shortcut = K_OPT K_CMD "N")) afe_new_file(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "打开", .icon = CUI_ICON_EXTERNAL_LINK, .shortcut = K_CMD "↓")) afe_open_item(a, p->sel.cursor);
            if (cui_menu_item(ui, "快速预览", .icon = CUI_ICON_EYE, .shortcut = K_CMD "Y", .disabled = none)) afe_quicklook_toggle(a);
            if (cui_menu_item(ui, "在访达中显示", .icon = CUI_ICON_SEARCH)) afe_reveal(a);
            if (cui_menu_item(ui, "在终端中打开", .icon = CUI_ICON_TERMINAL)) afe_terminal(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "重命名", .icon = CUI_ICON_PENCIL, .shortcut = "F2", .disabled = p->sel.count != 1)) afe_rename(a);
            if (cui_menu_item(ui, "移到废纸篓", .icon = CUI_ICON_TRASH_2, .shortcut = K_CMD "⌫", .danger = true, .disabled = none)) afe_trash(a);
            if (cui_menu_item(ui, "彻底删除…", .icon = CUI_ICON_CIRCLE_X, .shortcut = K_OPT K_CMD "⌫", .danger = true, .disabled = none)) afe_delete(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "设置…", .icon = CUI_ICON_SETTINGS, .shortcut = K_CMD ",")) afe_settings_open(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "关闭标签页", .icon = CUI_ICON_X, .shortcut = K_CMD "W")) afe_close_tab(a, a->tab_active);
            if (cui_menu_item(ui, "退出", .icon = CUI_ICON_LOG_OUT, .shortcut = K_CMD "Q")) cui_app_quit(NULL);
        }
        cui_menu_bar_menu(ui, "编辑") {
            if (cui_menu_item(ui, "拷贝", .icon = CUI_ICON_COPY, .shortcut = K_CMD "C", .disabled = none)) afe_clip_copy(a, false);
            if (cui_menu_item(ui, "剪切", .icon = CUI_ICON_SCISSORS, .shortcut = K_CMD "X", .disabled = none)) afe_clip_copy(a, true);
            if (cui_menu_item(ui, "粘贴", .icon = CUI_ICON_CLIPBOARD, .shortcut = K_CMD "V", .disabled = !clip_has_items(a))) afe_paste(a);
            if (cui_menu_item(ui, "制作副本", .icon = CUI_ICON_LAYERS, .shortcut = K_CMD "D", .disabled = none)) afe_duplicate(a);
            if (cui_menu_item(ui, "拷贝路径", .icon = CUI_ICON_LINK, .shortcut = K_OPT K_CMD "C")) afe_copy_path(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "全选", .icon = CUI_ICON_LIST_CHECKS, .shortcut = K_CMD "A")) afe_select_all(a);
            if (cui_menu_item(ui, "取消选择", .icon = CUI_ICON_X, .shortcut = "Esc")) afe_clear_selection(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "过滤当前文件夹", .icon = CUI_ICON_FILTER, .shortcut = K_CMD "F")) a->focus_search = true;
        }
        cui_menu_bar_menu(ui, "显示") {
            if (cui_menu_item(ui, "列表视图", .icon = CUI_ICON_LIST, .shortcut = K_CMD "1", .checked = p->view == AFE_VIEW_LIST)) afe_set_view(a, AFE_VIEW_LIST);
            if (cui_menu_item(ui, "图标视图", .icon = CUI_ICON_GRID_3X3, .shortcut = K_CMD "2", .checked = p->view == AFE_VIEW_GRID)) afe_set_view(a, AFE_VIEW_GRID);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "显示隐藏文件", .icon = CUI_ICON_EYE, .shortcut = K_S K_CMD ".", .checked = p->show_hidden)) afe_toggle_hidden(a);
            if (cui_menu_item(ui, "显示性能信息", .icon = CUI_ICON_ACTIVITY, .shortcut = K_CMD "I", .checked = a->show_perf)) afe_set_show_perf(a, !a->show_perf);
        }
        cui_menu_bar_menu(ui, "前往") {
            if (cui_menu_item(ui, "后退", .icon = CUI_ICON_ARROW_LEFT, .shortcut = K_CMD "[", .disabled = !afe_hist_can_back(p))) afe_back(a);
            if (cui_menu_item(ui, "前进", .icon = CUI_ICON_ARROW_RIGHT, .shortcut = K_CMD "]", .disabled = !afe_hist_can_forward(p))) afe_forward(a);
            if (cui_menu_item(ui, "上一级", .icon = CUI_ICON_ARROW_UP, .shortcut = K_CMD "↑")) afe_up(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "前往文件夹…", .icon = CUI_ICON_FOLDER_OPEN, .shortcut = K_S K_CMD "G")) afe_goto_open(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "个人", .icon = CUI_ICON_HOUSE)) afe_go(a, getenv("HOME"), true);
            if (cui_menu_item(ui, "桌面", .icon = CUI_ICON_MONITOR)) {
                char desktop[AFE_PATH_MAX];
                const char *home = getenv("HOME");
                snprintf(desktop, sizeof desktop, "%s/Desktop", home ? home : "");
                afe_go(a, desktop, true);
            }
            if (cui_menu_item(ui, "根目录", .icon = CUI_ICON_SERVER)) afe_go(a, "/", true);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "刷新", .icon = CUI_ICON_REFRESH_CW, .shortcut = K_CMD "R")) afe_reload(a);
        }
        cui_menu_bar_menu(ui, "收藏夹") { afe_ui_favorites_menu(ui, a); }   /* 收藏 / 取消收藏当前文件夹，下面是收藏了的文件夹 */
        cui_menu_bar_menu(ui, "帮助") {
            if (cui_menu_item(ui, "快捷键", .icon = CUI_ICON_KEYBOARD)) a->dlg_shortcuts = true;
            if (cui_menu_item(ui, "关于", .icon = CUI_ICON_INFO)) a->dlg_about = true;
        }
    }
}

/* ------------------------------------------------------------------ */
/* 工具栏 + 过滤框                                                     */
/* ------------------------------------------------------------------ */

void afe_ui_toolbar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    static const char *const view_icons[] = {CUI_ICON_LIST, CUI_ICON_GRID_3X3};
    static const char *const view_labels[] = {"列表", "图标"};

    cui_row(ui, .width = CUI_FILL, .pad_x = 10, .pad_y = 6, .gap = 10, .align = CUI_ALIGN_CENTER) {
        cui_toolbar(ui, "tools", .style = CUI_TOOLBAR_GROUPED) {
            cui_toolbar_group(ui) {
                if (cui_toolbar_button(ui, CUI_ICON_ARROW_LEFT, .tooltip = "后退", .shortcut = K_CMD "[",
                                       .disabled = !afe_hist_can_back(p))) afe_back(a);
                if (cui_toolbar_button(ui, CUI_ICON_ARROW_RIGHT, .tooltip = "前进", .shortcut = K_CMD "]",
                                       .disabled = !afe_hist_can_forward(p))) afe_forward(a);
                if (cui_toolbar_button(ui, CUI_ICON_ARROW_UP, .tooltip = "上一级", .shortcut = K_CMD "↑")) afe_up(a);
            }
            cui_toolbar_group(ui) {
                int idx = (int)p->view;
                if (cui_toolbar_radio(ui, "view", view_icons, 2, &idx, .labels = view_labels))
                    afe_set_view(a, (afe_view_mode)idx);
            }
            cui_toolbar_group(ui) {
                /* toggle 自己翻转布尔值，这里只重建视图，别再翻一次 */
                if (cui_toolbar_button(ui, CUI_ICON_EYE, .tooltip = "显示隐藏文件", .shortcut = K_S K_CMD ".",
                                       .toggle = &p->show_hidden)) afe_refresh_view(a);
                if (cui_toolbar_button(ui, CUI_ICON_REFRESH_CW, .tooltip = "刷新", .shortcut = K_CMD "R")) afe_reload(a);
            }
        }
        cui_spacer(ui);
        int flags = cui_search(ui, "search", p->query, sizeof p->query,
                               .placeholder = "过滤当前文件夹", .width = CUI_PX(220),
                               .clearable = true, .autofocus = a->focus_search);
        if (flags & CUI_CHANGED) afe_set_query(a, p->query);
        if (flags & CUI_FOCUSED) a->focus_search = false;
        if (cui_icon_button(ui, CUI_ICON_SETTINGS, .tooltip = "设置", .shortcut = K_CMD ",")) afe_settings_open(a);
    }
}

/* ------------------------------------------------------------------ */
/* 路径栏                                                              */
/* ------------------------------------------------------------------ */

void afe_ui_path_bar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char segs[32][96];
    const char *ptrs[32];
    int n = afe_path_segments(p->dir.path, segs, 32);
    for (int i = 0; i < n; i++) ptrs[i] = segs[i];

    cui_row(ui, .width = CUI_FILL, .pad_x = 10, .pad_y = 6) {
        cui_path_bar_result r = cui_path_bar(ui, "path", ptrs, n,
                                             .icon = CUI_ICON_FOLDER,
                                             .placeholder = "输入路径后回车");
        if (r.clicked >= 0 && r.clicked < n - 1) {
            char target[AFE_PATH_MAX];
            afe_path_prefix(p->dir.path, r.clicked + 1, target, sizeof target);
            afe_go(a, target, true);
        } else if (r.submitted) {
            afe_go(a, r.submitted, true);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 状态栏                                                              */
/* ------------------------------------------------------------------ */

/* 后台任务：读目录只给一句提示（不转圈），拷贝和删除给进度条和取消按钮 */
static void status_jobs(cui_ctx *ui, afe_app *a) {
    int shown = 0;
    for (afe_job *j = a->jobs; j; j = j->app_next) {
        if (j->kind == AFE_JOB_LAUNCH || j->kind == AFE_JOB_QUICKLOOK) continue;   /* 启动终端、读预览这类一闪而过的事，不用画 */
        if (j->kind == AFE_JOB_LOAD) {
            cui_status_bar_text(ui, j->title, .icon = CUI_ICON_FOLDER);
            continue;
        }
        if (++shown > 2) continue;                    /* 同时跑很多个时只画前两个 */
        uint64_t done_b = 0, total_b = 0;
        int done_i = 0, total_i = 0;
        bool measured = false;
        afe_job_read(j, &done_b, &total_b, &done_i, &total_i, &measured);

        char label[224], size[96] = "";
        float value = 0;
        if (!measured) {
            snprintf(label, sizeof label, "%s · 正在统计大小…", j->title);
        } else {
            /* 同一块卷上的移动只是改名，没有字节可数，就按项目数算 */
            if (total_b > 0) {
                value = (float)done_b / (float)total_b;
                char a1[32], a2[32];
                afe_fmt_size(done_b, a1, sizeof a1);
                afe_fmt_size(total_b, a2, sizeof a2);
                snprintf(size, sizeof size, " · %s / %s", a1, a2);
            } else if (total_i > 0) {
                value = (float)done_i / (float)total_i;
            }
            if (value > 1) value = 1;
            snprintf(label, sizeof label, "%s · %d / %d 个文件%s", j->title, done_i, total_i, size);
        }
        cui_status_bar_progress(ui, value, .label = label, .indeterminate = !measured);
        if (cui_status_bar_item(ui, "取消", .icon = CUI_ICON_X,
                                .tooltip = "取消这个任务（已经做完的部分会保留）"))
            afe_job_cancel(j);
    }
}

void afe_ui_status_bar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char buf[256];

    cui_status_bar(ui, "status") {
        if (p->loading)
            snprintf(buf, sizeof buf, "正在读取 %s…", p->dir.path);
        else if (p->dir.view_count == p->dir.count)
            snprintf(buf, sizeof buf, "%d 项（%d 个文件夹，%d 个文件）",
                     p->dir.count, p->dir.n_dirs, p->dir.n_files);
        else
            snprintf(buf, sizeof buf, "显示 %d / 共 %d 项", p->dir.view_count, p->dir.count);
        cui_status_bar_text(ui, buf, .icon = CUI_ICON_FOLDER);

        if (p->sel.count > 0) {
            char size[64];
            afe_fmt_size(p->sel.bytes, size, sizeof size);
            snprintf(buf, sizeof buf, "已选 %d 项 · %s", p->sel.count, size);
            cui_status_bar_text(ui, buf, .icon = CUI_ICON_CHECK);
        }

        status_jobs(ui, a);
        cui_status_bar_spacer(ui);

        if (a->show_perf) {
            snprintf(buf, sizeof buf, "读盘 %.1f ms · 帧 %.2f ms（峰值 %.2f）· 累计 %llu 帧",
                     p->dir.load_ms, a->frame_ms_avg, a->frame_ms_max,
                     (unsigned long long)a->frames);
            cui_status_bar_text(ui, buf, .icon = CUI_ICON_ACTIVITY,
                                .tooltip = "空闲时事件循环直接睡眠，不产生帧");
        }
        if (p->dir.have_space) {
            char freeb[64];
            afe_fmt_size(p->dir.free_bytes, freeb, sizeof freeb);
            snprintf(buf, sizeof buf, "可用 %s", freeb);
            cui_status_bar_text(ui, buf, .icon = CUI_ICON_SERVER);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 提示条                                                              */
/* ------------------------------------------------------------------ */

void afe_ui_note(cui_ctx *ui, afe_app *a) {
    if (!a->note_pending) return;
    a->note_pending = false;
    cui_toast(ui, a->note, .tone = a->note_tone, .duration = 3.5f);
}
