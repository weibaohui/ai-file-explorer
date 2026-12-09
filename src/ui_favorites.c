/*
 * ui_favorites.c —— 收藏夹的列表
 *
 * 两处在用，画的是同一份收藏（afe_app.bookmarks）：
 *   - 菜单栏的「收藏夹」菜单：收藏 / 取消收藏当前文件夹，下面是收藏了的文件夹，点一个就过去；
 *   - 标签页右键菜单里的「跳转到收藏的文件夹 ›」：鼠标停在这一项上，右边展开一份列表，
 *     点一个，这个标签页就过去。
 *
 * CUI 没有现成的级联菜单，这里是拿弹出层拼的（afe_ui_tab_jump），有几处要绕：
 *   - 弹出层记的是"上一个登记过的控件"当锚点，菜单项不登记。所以在那一项前面放一个和它
 *     同名的零尺寸画布：编号一样，锚点就是它；矩形最后被菜单项自己的盖掉，位置正好是那一项。
 *   - 鼠标停在别的菜单项上就收起：CUI 只在别处按下鼠标时才关弹出层，悬停得自己判断
 *     （afe_ui_tab_menu 数帧数）。
 *   - 菜单项被点中时 CUI 会收起全部菜单。点「跳转到」这一项本身不该收起（同访达），
 *     所以认出"在它上面松开左键"的那一帧，给它换个编号，这一下就落空了。
 *   - 弹出层不带键盘上下键：CUI 只给下拉菜单配，这里的列表只能用鼠标点。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <string.h>

#define FAV_ROW_H  32.0f     /* CUI 的菜单项这么高 */
#define FAV_ROWS   10        /* 列表最多露这么多行，再多了在里面滚动 */
#define JUMP_LABEL "跳转到收藏的文件夹"

static bool in_rect(cui_rect r, cui_vec2 m) {
    return r.w > 0 && r.h > 0 && m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
}

/* 第 from 到 to 个收藏各画一行。first / last（可以是 NULL）：这一帧第一行、最后一行的矩形 */
static int favorite_range(cui_ctx *ui, afe_app *a, const char *current, int from, int to,
                          cui_rect *first, cui_rect *last) {
    int pick = -1;
    for (int i = from; i < to; i++) {
        char label[AFE_NAME_MAX + 96];
        afe_bookmark_label(a, i, label, sizeof label);
        bool same = current && !strcmp(current, a->bookmarks[i].path);
        cui_push_id_int(ui, i);
        if (cui_menu_item(ui, label, .icon = afe_bookmark_icon(a->bookmarks[i].path), .checked = same)) pick = i;
        if (first || last) {
            cui_rect r = cui_get_rect(ui, cui_make_id(ui, label));
            if (first && i == from) *first = r;
            if (last) *last = r;
        }
        cui_pop_id(ui);
    }
    return pick;
}

int afe_ui_favorite_rows(cui_ctx *ui, afe_app *a, const char *current, cui_rect *first, cui_rect *last) {
    if (first) *first = (cui_rect){0, 0, 0, 0};
    if (last) *last = (cui_rect){0, 0, 0, 0};
    if (a->bookmark_count <= 0) {
        cui_menu_label(ui, "还没有收藏的文件夹");
        return -1;
    }
    if (a->bookmark_count <= FAV_ROWS) return favorite_range(ui, a, current, 0, a->bookmark_count, first, last);
    /* 多了就在里面滚动：弹出层最高只有 420 像素，不包一层的话底下的够不着 */
    int pick = -1;
    cui_scroll(ui, .id = "favlist", .width = CUI_FILL, .height = CUI_PX(FAV_ROWS * FAV_ROW_H), .pad = 0) {
        pick = favorite_range(ui, a, current, 0, a->bookmark_count, first, last);
    }
    return pick;
}

void afe_ui_favorites_menu(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    int cur = afe_bookmark_index(a, p->dir.path);
    /* 内置的那几项（桌面、下载……）本来就在侧栏里，没法收藏，灰掉 */
    bool builtin = cur < 0 && afe_sidebar_has(a, p->dir.path);
    const char *toggle = cur >= 0 ? "取消收藏当前文件夹" : "收藏当前文件夹";
    if (cui_menu_item(ui, toggle, .icon = CUI_ICON_STAR, .shortcut = K_CMD "B", .disabled = builtin))
        afe_defer_bookmark_toggle(a, p->dir.path);
    if (a->selftest) a->dbg_fav[4] = cui_get_rect(ui, cui_make_id(ui, toggle));
    cui_menu_separator(ui);
    cui_rect first;
    int pick = afe_ui_favorite_rows(ui, a, p->dir.path, &first, NULL);
    if (a->selftest) a->dbg_fav[2] = first;
    if (pick >= 0) afe_defer_go(a, a->bookmarks[pick].path);
}

void afe_ui_tab_jump(cui_ctx *ui, afe_app *a, int tab) {
    cui_vec2 m = cui_mouse_pos(ui);
    cui_rect row = cui_get_rect(ui, cui_make_id(ui, JUMP_LABEL));    /* 这一帧它还没画：先拿到的是上一帧的 */

    /* 鼠标挪到右键菜单的别的项上满两帧了：收起 */
    if (a->tab_jump && a->tab_jump_wait >= 2) a->tab_jump = false;
    if (in_rect(row, m)) { a->tab_jump = true; a->tab_jump_wait = 0; }

    /* 在这一项上面松开左键：换个编号，让它这一下点不着 */
    bool down = cui_mouse_down(ui, CUI_MOUSE_LEFT);
    bool swallow = !down && a->fav_btn && in_rect(row, m);
    a->fav_btn = down;
    if (swallow) cui_push_id_int(ui, 1);
    cui_canvas(ui, JUMP_LABEL, CUI_PX(0), CUI_PX(0), NULL, NULL, 0);    /* 级联菜单的锚点，见文件头 */
    (void)cui_menu_item(ui, JUMP_LABEL, .icon = CUI_ICON_BOOKMARK, .shortcut = "›");
    if (swallow) cui_pop_id(ui);
    if (a->selftest) a->dbg_fav[0] = row;

    /* 级联菜单本身：弹出层的开和关都跟着 a->tab_jump。
     * 宽度不用指定：CUI 会保证它至少有锚点（也就是这一项）那么宽 */
    if (a->tab_jump && !cui_popover_is_open(ui, "tabjump")) cui_popover_open(ui, "tabjump");
    if (!a->tab_jump && cui_popover_is_open(ui, "tabjump")) cui_popover_close(ui, "tabjump");
    if (a->selftest) a->dbg_fav[1] = a->dbg_fav[3] = (cui_rect){0, 0, 0, 0};
    /* 刚打开和正在收起的那几帧弹出层是有的、还没画满：照常把内容画出来，淡入淡出才连得上 */
    if (!cui_popover_is_open(ui, "tabjump") ||
        !cui_popover_begin(ui, "tabjump", &(cui_popover_opts){ .placement = CUI_PLACE_RIGHT_START, .pad = 6, .gap = 0 }))
        return;

    cui_rect first, last;
    int pick = afe_ui_favorite_rows(ui, a, NULL, &first, &last);
    if (tab >= 0 && tab < a->tab_count) {
        /* 这个标签页的文件夹还没收藏：底下顺手给一个收藏它的入口（已经收藏或在侧栏里有的就不列）*/
        const char *here = a->tabs[tab].dir.path;
        if (afe_bookmark_index(a, here) < 0 && !afe_sidebar_has(a, here)) {
            cui_menu_separator(ui);
            /* ⌘B 管的是开着的那个标签页：右键点的正好是它时才提示这个快捷键 */
            if (cui_menu_item(ui, "收藏这个文件夹", .icon = CUI_ICON_STAR,
                              .shortcut = tab == a->tab_active ? K_CMD "B" : NULL))
                afe_defer_bookmark_toggle(a, here);
            if (a->selftest) last = cui_get_rect(ui, cui_make_id(ui, "收藏这个文件夹"));
        }
    }
    cui_popover_end(ui);

    if (pick >= 0) {
        a->tab_jump = false;
        afe_defer_tab_go(a, tab, a->bookmarks[pick].path);
    }
    if (a->selftest) {
        a->dbg_fav[1] = first;
        a->dbg_fav[3] = last;       /* 有「收藏这个文件夹」时是它，没有时是最后一项 */
    }
}
