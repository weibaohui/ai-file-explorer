/*
 * ui_sidebar.c —— 侧栏：个人收藏（内置的几项 + 收藏了的文件夹）和位置（根目录与挂载卷）
 *
 * 挂载卷的行上悬停会出现「推出」（⏏，访达同款）：点一下放到后台去卸载并弹出，本地磁盘没有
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

#include "afe.h"

#include <string.h>

/* 「推出」的图标，照访达的样子画：一个尖朝上的实心三角形，底下一条圆角横杠（⏏）。
 * 行悬停时才出现（贴行用的悬停由外面递进来），指到按钮本身时颜色再亮一档 */
static void paint_eject(cui_ctx *ui, cui_rect r, void *user) {
    bool nav_hover = user && *(const bool *)user;
    bool self_hover = false;
    {
        cui_vec2 m = cui_mouse_pos(ui);
        self_hover = m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
    }
    if (!nav_hover && !self_hover) return;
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

    cui_scroll(ui, .id = "sidebar", .width = CUI_PX(AFE_SIDEBAR_W), .height = CUI_FILL,
               .pad = 10, .gap = 2) {
        /* 内置的几项可能被设置关掉了几个、甚至全部：一项都没有又没有书签时，连标题也不显示 */
        bool any = a->bookmark_count > 0;
        for (int i = 0; i < a->place_count; i++) if (!a->places[i].is_volume) { any = true; break; }
        if (any) cui_nav_section(ui, "个人收藏");
        for (int i = 0; i < a->place_count; i++) {
            const afe_place *pl = &a->places[i];
            if (pl->is_volume) continue;
            if (cui_nav_item(ui, pl->label, .icon = pl->icon, .selected = !strcmp(pl->path, cur)))
                afe_go(a, pl->path, true);
        }

        /* 收藏了的文件夹。不同的文件夹可能同名，所以每个各占一个 id 作用域 */
        for (int i = 0; i < a->bookmark_count; i++) {
            const afe_bookmark *b = &a->bookmarks[i];
            cui_push_id_int(ui, i);
            if (cui_nav_item(ui, afe_path_last(b->path), .icon = afe_bookmark_icon(b->path),
                             .selected = !strcmp(b->path, cur)))
                afe_go(a, b->path, true);
            if (a->selftest && i < 8) a->bmgr.dbg_side[i] = cui_get_rect(ui, cui_last_id(ui));
            if (cui_context_menu_begin(ui, "bm")) {
                if (cui_menu_item(ui, "打开", .icon = CUI_ICON_FOLDER)) afe_go(a, b->path, true);
                if (cui_menu_item(ui, "在访达中显示", .icon = CUI_ICON_SEARCH)) afe_reveal_path(a, b->path);
                if (cui_menu_item(ui, "拷贝路径", .icon = CUI_ICON_LINK, .shortcut = K_OPT K_CMD "C")) {
                    cui_set_clipboard_text(ui, b->path);
                    afe_note(a, "路径已拷贝", CUI_TONE_SUCCESS);
                }
                cui_menu_separator(ui);
                /* 正在挨个画收藏，取消要留到下一帧开头再做 */
                if (cui_menu_item(ui, "取消收藏", .icon = CUI_ICON_X, .danger = true))
                    afe_defer_remove_bookmark(a, i);
                if (cui_menu_item(ui, "管理收藏夹…", .icon = CUI_ICON_SETTINGS)) afe_defer_bmgr(a, i);
                if (a->selftest) a->bmgr.dbg_side_menu = cui_get_rect(ui, cui_make_id(ui, "管理收藏夹…"));
                cui_context_menu_end(ui);
                a->menu_open_frame = cui_frame_count(ui);
            }
            cui_pop_id(ui);
        }

        cui_gap(ui, 10);
        cui_nav_section(ui, "位置");
        a->dbg_eject_n = 0;
        for (int i = 0; i < a->place_count; i++) {
            const afe_place *pl = &a->places[i];
            if (!pl->is_volume) continue;
            bool local = !strcmp(pl->path, "/");        /* 本地磁盘：推不得，也不给按钮 */
            cui_push_id_int(ui, i);
            cui_row(ui, .width = CUI_FILL, .gap = 2) {
                if (cui_nav_item(ui, pl->label, .icon = pl->icon, .selected = !strcmp(pl->path, cur)))
                    afe_go(a, pl->path, true);
                bool nav_hover = cui_last_hovered(ui);
                if (local) { cui_pop_id(ui); continue; }
                /* 悬停才出现的「推出」。导航项把行宽占满，按钮画在它右边；点一下在后台推出 */
                struct { bool nav_hover; } hot = { nav_hover };
                cui_canvas_result c = cui_canvas(ui, "推出", CUI_PX(22), CUI_PX(22), paint_eject, &hot, sizeof hot);
                if (c.clicked) afe_volume_eject(a, pl->path);
                a->dbg_eject_n++;
                if (a->selftest && a->dbg_eject_find && !strcmp(pl->label, a->dbg_eject_find)) a->dbg_eject = c.rect;
            }
            cui_pop_id(ui);
        }
    }
}
