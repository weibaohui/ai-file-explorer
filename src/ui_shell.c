/*
 * ui_shell.c —— 窗口外壳：标题栏（工具栏）、页签、路径栏、状态栏、提示条
 *（菜单在屏幕顶部的系统菜单栏里，见 menu.c）
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"
#include "ai/ai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 标题栏：红黄绿按钮 + 工具栏 + 过滤框                                */
/* ------------------------------------------------------------------ */

#define AFE_TITLE_H   48.0f    /* 这一行的高度。原来是系统的标题栏 28 + 工具栏 60 */
#define AFE_LIGHT_GAP 16.0f    /* 工具栏离红黄绿按钮多远 */
#define AFE_TITLE_BG  CUI_COLOR_SURFACE_MUTED   /* 这一行的底色 */

/* 工具栏里的分组线：不画外框，让图标按钮和右侧那排控件保持同一层级 */
static void toolbar_separator(cui_ctx *ui) {
    cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(20), .bg = CUI_COLOR_BORDER);
}

/* (x, y) 是不是标题栏那一行的空白处：在整行之内，又不在工具栏、过滤框、设置按钮上。
 * 窗口没有标题栏（native_mac.m），按在这里的那一下鼠标交给系统拖窗口，不送给界面。
 * 有对话框或右键菜单开着的时候照旧送给界面：那一下是去关它们的 */
bool afe_title_blank(const afe_app *a, float x, float y) {
    cui_rect r = a->title.row;
    if (r.w <= 0 || r.h <= 0) return false;
    if (x < r.x || x >= r.x + r.w || y < r.y || y >= r.y + r.h) return false;
    if (a->filter.open || afe_ai_filter_open(a) || afe_any_dialog(a) || (a->ui && afe_menu_open(a->ui, a))) return false;
    cui_rect in[] = { a->title.tools, a->title.search, a->title.filter, a->title.gear, afe_ai_button_rect(a),
                      afe_ai_filter_button_rect(a) };
    for (size_t i = 0; i < sizeof in / sizeof in[0]; i++)
        if (in[i].w > 0 && in[i].h > 0 && x >= in[i].x && x < in[i].x + in[i].w && y >= in[i].y && y < in[i].y + in[i].h)
            return false;
    return true;
}

/* (x, y) 是不是落在文件区域里（列表或图标视图那一块，连着下面的空白）。native_mac.m 只把这一片里的
 * ⌃ 点接成加选，侧栏、标签页这些地方的照旧。有对话框或菜单开着的时候也不算：那一下另有去处 */
bool afe_in_file_area(const afe_app *a, float x, float y) {
    cui_rect r = a->filearea;
    if (r.w <= 0 || r.h <= 0) return false;
    if (a->filter.open || afe_ai_filter_open(a) || afe_any_dialog(a) || (a->ui && afe_menu_open(a->ui, a))) return false;
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

void afe_ui_toolbar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);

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
        /* 不用 CUI 的 grouped toolbar：它会在 48 点标题栏里叠出外胶囊和内胶囊，几乎顶满行高；
         * 这里直接用普通图标按钮，靠竖线分组，和右侧的 AI、筛选、设置保持同高同层级。 */
        cui_row(ui, .id = "tools", .gap = 2, .align = CUI_ALIGN_CENTER) {
            if (cui_icon_button(ui, CUI_ICON_PANEL_LEFT,
                                .tooltip = a->sidebar.hidden ? "展开侧栏" : "收起侧栏",
                                .selected = a->sidebar.hidden)) {
                a->sidebar.hidden = !a->sidebar.hidden;
                afe_settings_set(a, "sidebar_hidden", a->sidebar.hidden ? "1" : "");
            }
            if (a->test.enabled) a->test.sidebar_toggle = cui_get_rect(ui, cui_last_id(ui));
            toolbar_separator(ui);
            if (cui_icon_button(ui, CUI_ICON_ARROW_LEFT, .tooltip = "后退",
                                .shortcut = K_CMD "[", .disabled = !afe_hist_can_back(p))) afe_back(a);
            if (cui_icon_button(ui, CUI_ICON_ARROW_RIGHT, .tooltip = "前进",
                                .shortcut = K_CMD "]", .disabled = !afe_hist_can_forward(p))) afe_forward(a);
            if (cui_icon_button(ui, CUI_ICON_ARROW_UP, .tooltip = "上一级",
                                .shortcut = K_CMD "↑")) afe_up(a);
            toolbar_separator(ui);
            if (cui_icon_button(ui, CUI_ICON_EYE, .tooltip = "显示隐藏文件",
                                .shortcut = K_S K_CMD ".", .selected = p->show_hidden)) {
                p->show_hidden = !p->show_hidden;
                afe_refresh_view(a);
            }
            if (cui_icon_button(ui, CUI_ICON_REFRESH_CW, .tooltip = "刷新",
                                .shortcut = K_CMD "R")) afe_reload(a);
        }
        cui_spacer(ui);
        afe_ai_toolbar(ui, a);                   /* AI 面板的开关（不带 AI 的构建里什么都不画）*/
        /* 窄窗口里搜索框让一让：右边这一串（AI、搜索、AI 筛选、漏斗、设置）要能放进最窄的 760 宽窗口。 */
        float search_w = 220.0f;
        if (a->title.row.w > 0) {
            search_w = a->title.row.w - 700.0f;
            if (search_w < 120.0f) search_w = 120.0f;
            if (search_w > 220.0f) search_w = 220.0f;
        }
        int flags = cui_search(ui, "search", p->query, sizeof p->query,
                               .placeholder = "搜索文件名", .width = CUI_PX(search_w),
                               .clearable = true, .autofocus = a->focus_search);
        if (flags & CUI_CHANGED) afe_set_query(a, p->query);
        if (flags & CUI_FOCUSED) a->focus_search = false;
        afe_ai_filter_toolbar(ui, a, p);         /* ✦ 一句话筛选（不带 AI 的构建里什么都不画）*/
        afe_ui_filter(ui, a, p);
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
        if (j->kind == AFE_JOB_LOAD && afe_job_cancelled(j)) continue;
        if (j->kind == AFE_JOB_INDEX || j->kind == AFE_JOB_LAUNCH || j->kind == AFE_JOB_QUICKLOOK || j->kind == AFE_JOB_PROPS) continue;   /* 启动终端、读预览、读属性这类一闪而过的事，不用画 */
        if (j->kind == AFE_JOB_AI) continue;                   /* AI 的进度画在它自己的面板里 */
        if (j->kind == AFE_JOB_USAGE) continue;                /* 空间分析的进度画在它自己的面板里 */
        if (j->kind == AFE_JOB_DUPE) continue;                 /* 找重复的扫描也一样：进度和取消都在清理面板里 */
        if (j->kind == AFE_JOB_LOAD) {
            cui_status_bar_text(ui, j->title, .icon = CUI_ICON_FOLDER);
            continue;
        }
        if (++shown > 2) continue;                    /* 同时跑很多个时只画前两个 */
        if (j->kind == AFE_JOB_SCAN) {                /* 只读扫描没有字节进度：只报标题，别套“统计大小” */
            cui_status_bar_text(ui, j->title, .icon = CUI_ICON_ACTIVITY);
            continue;
        }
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
    int active = afe_tasks_active_count(a), paused = afe_tasks_paused_count(a);
    if (active > 2 || paused > 0) {
        char label[64];
        snprintf(label, sizeof label, "%d 个任务", active);
        if (cui_status_bar_item(ui, label, .icon = CUI_ICON_ACTIVITY,
                                .tooltip = "打开任务管理器（" K_OPT K_CMD "T）"))
            afe_tasks_open(a);
    }
}

static void status_view_size(cui_ctx *ui, afe_app *a, afe_view_mode view) {
    if (view != AFE_VIEW_THUMB && cui_popover_is_open(ui, "thumb-size")) cui_popover_close(ui, "thumb-size");
    if (view != AFE_VIEW_PHOTOS && cui_popover_is_open(ui, "photo-size")) cui_popover_close(ui, "photo-size");
    bool thumb = view == AFE_VIEW_THUMB;
    bool changing = false;
    if (thumb || view == AFE_VIEW_PHOTOS) {
        const char *id = thumb ? "thumb-size" : "photo-size";
        const char *label = thumb ? "缩略图大小" : "照片行高";
        float *size = thumb ? &a->images.thumb_size : &a->images.photo_size;
        bool *dirty = thumb ? &a->images.thumb_dirty : &a->images.photo_dirty;
        char text[24];
        snprintf(text, sizeof text, "%.0f pt###view-size", *size);
        if (cui_status_bar_item(ui, text, .tooltip = label)) cui_popover_toggle(ui, id);
        if (a->test.enabled) a->test.view_size = cui_get_rect(ui, cui_make_id(ui, text));
        cui_popover(ui, id, .placement = CUI_PLACE_TOP_END, .width = 210) {
            if (cui_slider(ui, label, size, thumb ? AFE_THUMB_MIN : AFE_PHOTO_MIN,
                           thumb ? AFE_THUMB_MAX : AFE_PHOTO_MAX, .width = CUI_FILL)) {
                *dirty = changing = true;
            }
            if (a->test.enabled) a->test.view_slider = cui_get_rect(ui, cui_last_id(ui));
        }
    }
    if (changing) return;
    if (a->images.thumb_dirty) {
        afe_settings_save_thumb_size(a, a->images.thumb_size);
        a->images.thumb_dirty = false;
    }
    if (a->images.photo_dirty) {
        afe_settings_save_photo_size(a, a->images.photo_size);
        a->images.photo_dirty = false;
    }
}

static void status_views(cui_ctx *ui, afe_app *a, afe_pane *p) {
    static const char *const icons[] = {CUI_ICON_LIST, CUI_ICON_GRID_3X3, CUI_ICON_IMAGE, CUI_ICON_LAYOUT_DASHBOARD,
                                       CUI_ICON_PANEL_LEFT};
    static const char *const labels[] = {"列表", "图标", "缩略图", "照片", "多栏"};
    static const char *const keys[] = {K_CMD "1", K_CMD "2", K_CMD "3", K_CMD "4", K_CMD "5"};
    cui_row(ui, .align = CUI_ALIGN_CENTER, .gap = 2) {
        for (int i = 0; i < AFE_VIEW_COUNT; i++) {
            bool selected = p->view == (afe_view_mode)i;
            if (cui_icon_button(ui, icons[i], .tooltip = labels[i], .shortcut = keys[i], .size = CUI_SIZE_SM,
                                .variant = CUI_BUTTON_GHOST, .selected = selected,
                                .color = selected ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_SECONDARY))
                afe_set_view(a, (afe_view_mode)i);
            if (a->test.enabled) a->test.view_mode[i] = cui_get_rect(ui, cui_last_id(ui));
        }
    }
}

void afe_ui_status_bar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char buf[256];

    cui_status_bar(ui, "status") {
        if (p->loading)
            snprintf(buf, sizeof buf, "正在读取 %s…", p->columns_pending ? p->column_target : p->dir.path);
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

        afe_ui_status(ui, a);
        status_view_size(ui, a, p->view);
        status_views(ui, a, p);
    }
}

/* ------------------------------------------------------------------ */
/* 提示条                                                              */
/* ------------------------------------------------------------------ */

void afe_ui_note(cui_ctx *ui, afe_app *a) {
    if (!a->notice.pending) return;
    a->notice.pending = false;
    cui_toast(ui, a->notice.text, .tone = a->notice.tone, .duration = 3.5f);
}
