/*
 * ui_shell.c —— 窗口外壳：工具栏、页签、路径栏、状态栏、提示条
 *（菜单在屏幕顶部的系统菜单栏里，见 menu.c）
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
