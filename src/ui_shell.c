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
    cui_rect in[] = { a->title.tools, a->title.search, a->title.filter, a->title.gear, a->title.global,
                      afe_ai_button_rect(a), afe_ai_filter_button_rect(a) };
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
        if (cui_icon_button(ui, CUI_ICON_SEARCH, .tooltip = "全局搜索", .shortcut = K_OPT K_CMD "F"))
            afe_global_search_open(a);
        a->title.global = cui_get_rect(ui, cui_last_id(ui));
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

/* 分隔箭头菜单里列的同级文件夹：菜单点开的那一帧把父目录读好、过滤排序好，存在这儿按帧复用
 * （列表上百项时每帧重读一遍就浪费了；读一次没读成的也不再重试，别在界面线程上反复耗）。
 * 菜单一关就作废：下次点开重读一遍，别人在外面动了文件夹也看得见。
 * 排序、降序、隐藏开关也是缓存键的一部分：跟着页签现在的设置走 */
static struct {
    afe_dir dir;                 /* 父目录的全部条目；view 是按页签的排序过滤好的下标 */
    char path[AFE_PATH_MAX];     /* dir 读的是哪个文件夹 */
    afe_sort_key sort;
    bool desc, hidden;
    bool fresh;                  /* dir 对下面这组键来说是新的：键没变就不重读 */
    bool ok, err, slow;          /* 读成功了 / 读不了 / 太大没读完（后两者菜单给空态） */
} sib;

/* 第 seg 段后面的分隔箭头点开了：菜单列出段 seg 底下的直接子文件夹——就是排在它后面那一段
 * 可以换去的地方，现在所在的那个（段 seg+1）打勾。只列文件夹；点一项，这个页签就过去
 * （走正常导航，历史可后退） */
static void path_bar_siblings(cui_ctx *ui, afe_app *a, afe_pane *p, const char (*segs)[96], int n, int seg) {
    char parent[AFE_PATH_MAX];
    afe_path_prefix(p->dir.path, seg + 1, parent, sizeof parent);

    if (!sib.fresh || strcmp(sib.path, parent) || sib.sort != p->sort ||
        sib.desc != p->sort_desc || sib.hidden != p->show_hidden) {
        afe_dir_free(&sib.dir);
        memset(&sib.dir, 0, sizeof sib.dir);
        snprintf(sib.path, sizeof sib.path, "%s", parent);
        sib.sort = p->sort;
        sib.desc = p->sort_desc;
        sib.hidden = p->show_hidden;
        sib.ok = sib.err = sib.slow = false;
        /* 给个时间预算：特别大的文件夹读不完就算了（也不重试），不在界面线程上耗着 */
        afe_load_status st = afe_dir_load(&sib.dir, parent, 120.0);
        if (st == AFE_LOAD_ERROR) sib.err = true;
        else if (st == AFE_LOAD_SLOW) sib.slow = true;
        else {
            afe_dir_rebuild_view(&sib.dir, p->sort, p->sort_desc, "", p->show_hidden, NULL);
            sib.ok = true;
        }
        sib.fresh = true;
    }

    int drawn = 0;
    if (sib.ok) {
        for (int v = 0; v < sib.dir.view_count; v++) {
            int i = sib.dir.view[v];
            if (!sib.dir.items[i].is_dir) continue;
            const char *name = afe_entry_name(&sib.dir, i);
            bool here = seg + 1 < n && !strcmp(name, segs[seg + 1]);
            cui_push_id_int(ui, i);
            if (cui_menu_item(ui, name, .icon = CUI_ICON_FOLDER, .checked = here)) {
                char target[AFE_PATH_MAX];
                afe_path_join(target, sizeof target, parent, name);
                afe_defer_go(a, target);
            }
            if (a->test.enabled) {
                cui_rect r = cui_get_rect(ui, cui_make_id(ui, name));
                if (drawn < (int)(sizeof a->test.pathitem / sizeof a->test.pathitem[0]))
                    a->test.pathitem[drawn] = r;
                a->test.pathitem_last = r;
                if (here) a->test.pathitem_checked = drawn;
            }
            cui_pop_id(ui);
            drawn++;
        }
    }
    if (a->test.enabled) a->test.pathitem_n = drawn;
    if (!drawn) {                       /* 空态：一句话说清为什么没有 */
        if (sib.err) cui_menu_label(ui, "读不了这个文件夹");
        else if (sib.slow) cui_menu_label(ui, "文件夹太大，没有列出来");
        else cui_menu_label(ui, "没有子文件夹");
    }
}

void afe_ui_path_bar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char segs[32][96];
    const char *ptrs[32];
    int n = afe_path_segments(p->dir.path, segs, 32);
    for (int i = 0; i < n; i++) ptrs[i] = segs[i];

    if (a->test.enabled) {      /* 矩形说的是「上一帧画没画」，每帧开头清掉，场景代码下一帧才用 */
        memset(a->test.pathsep, 0, sizeof a->test.pathsep);
        memset(a->test.pathitem, 0, sizeof a->test.pathitem);
        a->test.pathitem_last = (cui_rect){ 0, 0, 0, 0 };
        a->test.pathmenu_panel = (cui_rect){ 0, 0, 0, 0 };
        a->test.pathsep_n = a->test.pathitem_n = 0;
        a->test.pathitem_checked = -1;
        a->test.pathmenu_open = false;
    }

    cui_row(ui, .width = CUI_FILL, .pad_x = 10, .pad_y = 6) {
        cui_path_bar_result r = cui_path_bar(ui, "path", ptrs, n,
                                             .icon = CUI_ICON_FOLDER, .menus = true,
                                             .placeholder = "输入路径后回车");
        if (a->test.enabled)    /* 段 k 后面那枚分隔箭头（CUI 就是按这个编号建的，见 cui__pb_item_id） */
            for (int k = 0; k + 1 < n && k < (int)(sizeof a->test.pathsep / sizeof a->test.pathsep[0]); k++) {
                cui_push_id(ui, "path");
                cui_push_id_int(ui, k);
                a->test.pathsep[k] = cui_get_rect(ui, cui_make_id(ui, "sep"));
                cui_pop_id(ui);
                cui_pop_id(ui);
                a->test.pathsep_n = k + 1;
            }
        if (r.clicked >= 0 && r.clicked < n - 1) {
            char target[AFE_PATH_MAX];
            afe_path_prefix(p->dir.path, r.clicked + 1, target, sizeof target);
            afe_go(a, target, true);
        } else if (r.submitted) {
            afe_go(a, r.submitted, true);
        }

        int seg;
        if (cui_path_bar_menu_begin(ui, "path", &seg)) {
            if (a->test.enabled) a->test.pathmenu_open = true;
            path_bar_siblings(ui, a, p, segs, n, seg);
            cui_path_bar_menu_end(ui);
            if (a->test.enabled)    /* 面板 id 是 CUI 的 cui_path_bar_menu_begin 建的：cui_make_id("path") ^ 0x5E9A0u */
                a->test.pathmenu_panel = cui_get_rect(ui, cui_make_id(ui, "path") ^ 0x5E9A0u);
        } else {
            sib.fresh = false;          /* 菜单关了：下次点开重读一遍，里面可能多了少了东西 */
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
        if (j->kind == AFE_JOB_APPSCAN) continue;              /* 应用清理的进度画在它自己的对话框里 */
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
