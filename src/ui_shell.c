/*
 * ui_shell.c —— 窗口外壳：标题栏（工具栏）、页签、路径栏、状态栏、提示条
 *（菜单在屏幕顶部的系统菜单栏里，见 menu.c）
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "ai/ai.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 标题栏：红黄绿按钮 + 工具栏 + 过滤框                                */
/* ------------------------------------------------------------------ */

#define AFE_TITLE_H   48.0f    /* 这一行的高度。原来是系统的标题栏 28 + 工具栏 60 */
#define AFE_LIGHT_GAP 16.0f    /* 工具栏离红黄绿按钮多远 */
#define AFE_TITLE_BG  CUI_COLOR_SURFACE_MUTED   /* 这一行的底色 */

/* (x, y) 是不是标题栏那一行的空白处：在整行之内，又不在工具栏、过滤框、设置按钮上。
 * 窗口没有标题栏（native_mac.m），按在这里的那一下鼠标交给系统拖窗口，不送给界面。
 * 有对话框或右键菜单开着的时候照旧送给界面：那一下是去关它们的 */
bool afe_title_blank(const afe_app *a, float x, float y) {
    cui_rect r = a->title.row;
    if (r.w <= 0 || r.h <= 0) return false;
    if (x < r.x || x >= r.x + r.w || y < r.y || y >= r.y + r.h) return false;
    if (afe_any_dialog(a) || (a->ui && afe_menu_open(a->ui, a))) return false;
    cui_rect in[4] = { a->title.tools, a->title.search, a->title.gear, afe_ai_button_rect(a) };
    for (int i = 0; i < 4; i++)
        if (in[i].w > 0 && in[i].h > 0 && x >= in[i].x && x < in[i].x + in[i].w && y >= in[i].y && y < in[i].y + in[i].h)
            return false;
    return true;
}

/* (x, y) 是不是落在文件区域里（列表或图标视图那一块，连着下面的空白）。native_mac.m 只把这一片里的
 * ⌃ 点接成加选，侧栏、标签页这些地方的照旧。有对话框或菜单开着的时候也不算：那一下另有去处 */
bool afe_in_file_area(const afe_app *a, float x, float y) {
    cui_rect r = a->filearea;
    if (r.w <= 0 || r.h <= 0) return false;
    if (afe_any_dialog(a) || (a->ui && afe_menu_open(a->ui, a))) return false;
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

void afe_ui_toolbar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    static const char *const view_icons[] = {CUI_ICON_LIST, CUI_ICON_GRID_3X3, CUI_ICON_IMAGE, CUI_ICON_LAYOUT_DASHBOARD};
    static const char *const view_labels[] = {"列表", "图标", "缩略图", "照片"};

    /* 红黄绿按钮占着左上角，工具栏排在它们右边（全屏的时候没有这几个按钮）*/
    cui_rect lights;
    float left = 10.0f;
    if (afe_native_lights(&lights) && lights.w > 0) left = lights.x + lights.w + AFE_LIGHT_GAP;

    /* 这一行和里面三个控件上一帧的矩形：鼠标在空白处按下时要用（afe_title_blank）*/
    a->title.row = cui_get_rect(ui, cui_make_id(ui, "title"));
    a->title.tools = cui_get_rect(ui, cui_make_id(ui, "tools"));        /* 容器带不带编号，都不改变里面的编号 */
    a->title.search = cui_get_rect(ui, cui_make_id(ui, "search"));
    a->title.gear = cui_get_rect(ui, cui_make_id(ui, "gear"));

    cui_row(ui, .id = "title", .width = CUI_FILL, .height = CUI_PX(AFE_TITLE_H), .pad_left = left, .pad_right = 10,
            .gap = 10, .align = CUI_ALIGN_CENTER, .bg = AFE_TITLE_BG) {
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
                if (cui_toolbar_radio(ui, "view", view_icons, 4, &idx, .labels = view_labels))
                    afe_set_view(a, (afe_view_mode)idx);
                /* 缩略图模式才有的大小滑块（同 Windows 资源管理器的比例滑块）：一改马上生效，
                 * 停下来才存盘——连着拖每帧都写文件就太费了 */
                if (p->view == AFE_VIEW_THUMB) {
                    float v = a->thumb_size;
                    if (cui_slider(ui, "缩略图大小", &v, AFE_THUMB_MIN, AFE_THUMB_MAX, .width = CUI_PX(120))) {
                        a->thumb_size = v;                /* 连着拖的时候每帧生效（视图直接读它）*/
                        a->thumb_dirty = true;
                    } else if (a->thumb_dirty) {          /* 停下来的头一帧：存盘 */
                        afe_settings_save_thumb_size(a, a->thumb_size);
                        a->thumb_dirty = false;
                    }
                }
                if (p->view == AFE_VIEW_PHOTOS) {
                    float v = a->photo_size;
                    if (cui_slider(ui, "行高", &v, AFE_PHOTO_MIN, AFE_PHOTO_MAX, .width = CUI_PX(120))) {
                        a->photo_size = v;
                        a->photo_dirty = true;
                    } else if (a->photo_dirty) {
                        afe_settings_save_photo_size(a, a->photo_size);
                        a->photo_dirty = false;
                    }
                }
            }
            cui_toolbar_group(ui) {
                /* toggle 自己翻转布尔值，这里只重建视图，别再翻一次 */
                if (cui_toolbar_button(ui, CUI_ICON_EYE, .tooltip = "显示隐藏文件", .shortcut = K_S K_CMD ".",
                                       .toggle = &p->show_hidden)) afe_refresh_view(a);
                if (cui_toolbar_button(ui, CUI_ICON_REFRESH_CW, .tooltip = "刷新", .shortcut = K_CMD "R")) afe_reload(a);
            }
        }
        cui_spacer(ui);
        afe_ai_toolbar(ui, a);                   /* AI 面板的开关（不带 AI 的构建里什么都不画）*/
        int flags = cui_search(ui, "search", p->query, sizeof p->query,
                               .placeholder = "过滤当前文件夹", .width = CUI_PX(220),
                               .clearable = true, .autofocus = a->focus_search);
        if (flags & CUI_CHANGED) afe_set_query(a, p->query);
        if (flags & CUI_FOCUSED) a->focus_search = false;
        cui_box(ui, .id = "gear", .dir = CUI_STACK) {      /* 套一层：拖窗口的判断和自测都要知道它占哪儿 */
            if (cui_icon_button(ui, CUI_ICON_SETTINGS, .tooltip = "设置", .shortcut = K_CMD ",")) afe_settings_open(a);
        }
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
        if (j->kind == AFE_JOB_LAUNCH || j->kind == AFE_JOB_QUICKLOOK || j->kind == AFE_JOB_PROPS) continue;   /* 启动终端、读预览、读属性这类一闪而过的事，不用画 */
        if (j->kind == AFE_JOB_AI) continue;                   /* AI 的进度画在它自己的面板里 */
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

        afe_ui_status(ui, a);                      /* 右下角只放一个：内存占用量，点它看「运行状态」（CPU 占用、读盘耗时、帧耗时、可用空间）*/
    }
}

/* ------------------------------------------------------------------ */
/* 提示条                                                              */
/* ------------------------------------------------------------------ */

bool afe_ui_directory_error(cui_ctx *ui, afe_app *a, int error) {
#ifdef __APPLE__
    if (error == EPERM) {
        cui_empty_state(ui, "系统拒绝访问这个文件夹", .icon = CUI_ICON_TRIANGLE_ALERT,
                        .description = "可在系统设置中检查此目录的访问权限。");
        bool retry = false;
        cui_row(ui, .gap = 8) {
            retry = cui_button(ui, "重试");
            if (cui_button(ui, "打开权限设置…", .variant = CUI_BUTTON_PRIMARY) &&
                !afe_native_open_disk_access())
                afe_note(a, "请在系统设置的「隐私与安全性」中检查文件访问权限", CUI_TONE_WARNING);
        }
        return retry;
    }
#else
    (void)a;
#endif
    return cui_empty_state(ui, "这个文件夹打不开", .icon = CUI_ICON_TRIANGLE_ALERT,
                           .description = strerror(error), .action = "重试");
}

void afe_ui_note(cui_ctx *ui, afe_app *a) {
    if (!a->note_pending) return;
    a->note_pending = false;
    cui_toast(ui, a->note, .tone = a->note_tone, .duration = 3.5f);
}
