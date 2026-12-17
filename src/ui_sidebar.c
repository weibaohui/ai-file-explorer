/*
 * ui_sidebar.c —— 侧栏：个人收藏（内置的几项 + 收藏了的文件夹）和位置（根目录与挂载卷）
 *
 * 挂载卷的行尾常显一个「推出」（⏏，访达同款）：点一下放到后台去卸载并弹出，本地磁盘没有
 * 这个按钮。推出完开在那个卷上的页签挪回本地磁盘，位置列表重读一遍。
 *
 * 把文件夹拖到侧栏上、或在这个文件夹里按 ⌘B，就多一个收藏（见 drag.c、bookmarks.c），排在
 * 内置项后面，下次启动还在；在它上面右键可以取消收藏、进「收藏夹」管理窗口改名字和路径。系统菜单栏的「收藏夹」菜单（menu.c）和
 * 标签页右键菜单里的级联菜单（ui_favorites.c）列的也是这一份。内置的那几项（桌面、文稿、下载…）
 * 可以在设置里挑着显示。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <stdio.h>

#include <string.h>

/* 侧栏宽度：没拖过用原来的 216；拖过的保存在 sidebar_w。给右边的文件区域至少留 360 点，
 * 和 AI 面板拖宽的规则一致。 */
#define SIDEBAR_W_MIN   160.0f
#define SIDEBAR_W_MAX   520.0f
#define SIDEBAR_W_KEY   "sidebar_w"
#define SIDEBAR_DRAG_THRESHOLD 6.0f

/* 右缘把手 6 点、分隔线 1 点：这三百六十点留给文件区域，和 AI 面板的规则一致 */
#define SIDEBAR_FILE_AREA_MIN  360.0f
#define SIDEBAR_EDGE_CHROME    7.0f

static float sidebar_width_max(cui_ctx *ui) {
    return AFE_MAX(SIDEBAR_W_MIN,
                   AFE_MIN(SIDEBAR_W_MAX,
                           cui_viewport_size(ui).x - SIDEBAR_FILE_AREA_MIN - SIDEBAR_EDGE_CHROME));
}

static float sidebar_width(cui_ctx *ui, const afe_app *a) {
    if (a->sidebar.width > 0) return AFE_MIN(AFE_MAX(a->sidebar.width, SIDEBAR_W_MIN), sidebar_width_max(ui));
    return AFE_MIN(AFE_SIDEBAR_W, sidebar_width_max(ui));
}

static bool save_sidebar_width(afe_app *a, float width) {
    char value[24];
    snprintf(value, sizeof value, "%d", (int)width);
    bool ok = afe_settings_set_persistent(a, SIDEBAR_W_KEY, value);
    if (!ok && !afe_settings_get(a, SIDEBAR_W_KEY)[0])
        afe_note(a, "设置存满了，侧栏宽度没有存上", CUI_TONE_WARNING);
    return ok;
}

static void paint_sidebar_split(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_app *a = user;
    cui_vec2 m = cui_mouse_pos(ui);
    bool hovered = a->sidebar.split_drag ||
                   (m.x >= rect.x && m.x < rect.x + rect.w && m.y >= rect.y && m.y < rect.y + rect.h);
    float thickness = 2.0f;
    cui_color color = cui_color_of(ui, hovered ? CUI_COLOR_BORDER_STRONG : CUI_COLOR_BORDER);
    cui_rect line = { rect.x + (rect.w - thickness) * 0.5f, rect.y, thickness, rect.h };
    cui_draw_rect(ui, line, CUI_CORNERS(thickness * 0.5f), color);
}

static void sidebar_splitter(cui_ctx *ui, afe_app *a) {
    cui_push_id(ui, "sidebarsplit");
    cui_canvas_result r = cui_canvas(ui, "handle", CUI_PX(6), CUI_FILL,
                                     paint_sidebar_split, a, 0);
    cui_pop_id(ui);

    a->sidebar.split_hot = r.hovered || r.pressed;
    if (a->sidebar.split_hot && !a->sidebar.split_drag) cui_set_cursor(ui, CUI_CURSOR_RESIZE_EW);
    if (a->sidebar.split_hot && cui_mouse_clicked(ui, CUI_MOUSE_LEFT)) {
        double now = cui_time(ui);
        bool dbl = a->sidebar.split_click_t > 0 && now - a->sidebar.split_click_t <= 0.4;
        a->sidebar.split_click_t = dbl ? 0 : now;
        if (dbl) {
            if (save_sidebar_width(a, AFE_SIDEBAR_W)) a->sidebar.width = AFE_SIDEBAR_W;
        } else {
            a->sidebar.split_drag = true;
            a->sidebar.split_w0 = sidebar_width(ui, a);
            a->sidebar.split_mx0 = cui_mouse_pos(ui).x;
        }
    }
    if (a->sidebar.split_drag) {
        cui_vec2 m = cui_mouse_pos(ui);
        if (a->sidebar.split_click_t > 0 &&
            (m.x - a->sidebar.split_mx0) * (m.x - a->sidebar.split_mx0) >=
            SIDEBAR_DRAG_THRESHOLD * SIDEBAR_DRAG_THRESHOLD)
            a->sidebar.split_click_t = 0;
        float width = a->sidebar.split_w0 + m.x - a->sidebar.split_mx0;
        a->sidebar.width = AFE_MIN(AFE_MAX(width, SIDEBAR_W_MIN), sidebar_width_max(ui));
        if (!cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
            a->sidebar.split_drag = false;
            float width = a->sidebar.width;
            if (!save_sidebar_width(a, width)) a->sidebar.width = a->sidebar.split_w0;
        }
    }
}

void afe_ui_sidebar_splitter(cui_ctx *ui, afe_app *a) {
    sidebar_splitter(ui, a);
    if (a->sidebar.split_drag && a->sidebar.split_click_t > 0) a->sidebar.split_click_t = 0;
}

float afe_ui_sidebar_width(cui_ctx *ui, const afe_app *a) {
    return sidebar_width(ui, a);
}

/* 「推出」的图标，照访达的样子画：一个尖朝上的实心三角形，底下一条圆角横杠（⏏）。常显；
 * 指到按钮本身时颜色再亮一档 */
static void paint_eject(cui_ctx *ui, cui_rect r, void *user) {
    (void)user;
    cui_vec2 m = cui_mouse_pos(ui);
    bool self_hover = m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
    cui_color c = cui_color_of(ui, self_hover ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY);
    float cx = r.x + r.w * 0.5f;
    float apex = r.y + r.h * 0.16f, base = r.y + r.h * 0.50f;   /* 三角形：尖朝上 */
    float half = r.w * 0.26f;
    cui_vec2 tri[3] = { { cx, apex }, { cx - half, base }, { cx + half, base } };
    cui_draw_polygon(ui, tri, 3, c);
    float bar_y = r.y + r.h * 0.62f, bar_h = r.h * 0.16f;       /* 底下那条圆角横杠 */
    cui_draw_rect(ui, (cui_rect){ cx - half, bar_y, half * 2, bar_h }, CUI_CORNERS(bar_h * 0.5f), c);
}

void afe_ui_sidebar(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    const char *cur = p->dir.path;

    cui_scroll(ui, .id = "sidebar", .width = CUI_PX(afe_ui_sidebar_width(ui, a)), .height = CUI_FILL,
               .pad = 10, .gap = 2) {
        /* 内置的几项可能被设置关掉了几个、甚至全部：一项都没有又没有书签时，连标题也不显示 */
        bool any = a->bookmarks.count > 0;
        for (int i = 0; i < a->sidebar.place_count; i++) if (!a->sidebar.places[i].is_volume) { any = true; break; }
        if (any) cui_nav_section(ui, "个人收藏");
        for (int i = 0; i < a->sidebar.place_count; i++) {
            const afe_place *pl = &a->sidebar.places[i];
            if (pl->is_volume) continue;
            if (cui_nav_item(ui, pl->label, .icon = pl->icon, .selected = !strcmp(pl->path, cur)))
                afe_go(a, pl->path, true);
        }

        /* 收藏了的文件夹。不同的文件夹可能同名，所以每个各占一个 id 作用域 */
        for (int i = 0; i < a->bookmarks.count; i++) {
            const afe_bookmark *b = &a->bookmarks.items[i];
            cui_push_id_int(ui, i);
            if (cui_nav_item(ui, afe_path_last(b->path), .icon = afe_bookmark_icon(b->path),
                             .selected = !strcmp(b->path, cur)))
                afe_go(a, b->path, true);
            if (a->test.enabled && i < 8) a->bookmarks.manager.dbg_side[i] = cui_get_rect(ui, cui_last_id(ui));
            if (cui_context_menu_begin(ui, "bm")) {
                if (cui_menu_item(ui, "打开", .icon = CUI_ICON_FOLDER)) afe_go(a, b->path, true);
                if (cui_menu_item(ui, "在访达中显示", .icon = CUI_ICON_EXTERNAL_LINK)) afe_reveal_path(a, b->path);
                if (cui_menu_item(ui, "拷贝路径", .icon = CUI_ICON_LINK, .shortcut = K_OPT K_CMD "C")) {
                    cui_set_clipboard_text(ui, b->path);
                    afe_note(a, "路径已拷贝", CUI_TONE_SUCCESS);
                }
                cui_menu_separator(ui);
                /* 正在挨个画收藏，取消要留到下一帧开头再做 */
                if (cui_menu_item(ui, "取消收藏", .icon = CUI_ICON_X, .danger = true))
                    afe_defer_remove_bookmark(a, i);
                if (cui_menu_item(ui, "管理收藏夹…", .icon = CUI_ICON_SETTINGS)) afe_defer_bmgr(a, i);
                if (a->test.enabled) a->bookmarks.manager.dbg_side_menu = cui_get_rect(ui, cui_make_id(ui, "管理收藏夹…"));
                cui_context_menu_end(ui);
                a->menu.open_frame = cui_frame_count(ui);
            }
            cui_pop_id(ui);
        }

        cui_gap(ui, 10);
        cui_nav_section(ui, "位置");
        a->test.eject_n = 0;
        for (int i = 0; i < a->sidebar.place_count; i++) {
            const afe_place *pl = &a->sidebar.places[i];
            if (!pl->is_volume) continue;
            bool local = !strcmp(pl->path, "/");        /* 本地磁盘：推不得，也不给按钮 */
            cui_push_id_int(ui, i);
            cui_row(ui, .width = CUI_FILL, .gap = 2) {
                if (cui_nav_item(ui, pl->label, .icon = pl->icon, .selected = !strcmp(pl->path, cur)))
                    afe_go(a, pl->path, true);
                if (local) { cui_pop_id(ui); continue; }
                /* 常显的「推出」。导航项把行宽占满，按钮画在它右边；点一下在后台推出 */
                cui_canvas_result c = cui_canvas(ui, "推出", CUI_PX(22), CUI_PX(22), paint_eject, NULL, 0);
                if (c.clicked) { fprintf(stderr, "EJECT-CLICK: %s (n=%d)\n", pl->path, a->test.eject_n); afe_volume_eject(a, pl->path); }
                a->test.eject_n++;
                if (a->test.enabled && a->test.eject_find && !strcmp(pl->label, a->test.eject_find)) a->test.eject = c.rect;
            }
            cui_pop_id(ui);
        }
    }
}
