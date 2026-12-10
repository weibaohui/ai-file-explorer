/*
 * ui_sidebar.c —— 侧栏：个人收藏（内置的几项 + 收藏了的文件夹）和位置（根目录与挂载卷）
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
        for (int i = 0; i < a->place_count; i++) {
            const afe_place *pl = &a->places[i];
            if (!pl->is_volume) continue;
            if (cui_nav_item(ui, pl->label, .icon = pl->icon, .selected = !strcmp(pl->path, cur)))
                afe_go(a, pl->path, true);
        }
    }
}
