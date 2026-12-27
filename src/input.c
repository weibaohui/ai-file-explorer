/* 输入门控、延迟动作和快捷键。每帧在菜单动作之后、布局之前处理。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "ai/ai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 命中测试与输入门控                                                  */
/* ------------------------------------------------------------------ */

bool afe_any_dialog(const afe_app *a) {
    return a->dialogs.new_folder || a->dialogs.new_file || a->dialogs.rename || a->dialogs.delete ||
           a->dialogs.ql_delete || a->dialogs.conflict || a->dialogs.rename_conflict ||
           a->dialogs.shortcuts || a->dialogs.about ||
           a->dialogs.settings ||
           a->dialogs.goto_open || a->dialogs.disk_auth_open ||
           a->ql.open || a->dialogs.props || a->dialogs.usage || a->bookmarks.manager.open ||
           a->tasks.open || a->globalsearch.open || a->appclean.open;
}

bool afe_input_free(cui_ctx *ui, afe_app *a) {
    if (afe_any_dialog(a) || a->filter.open || afe_ai_filter_open(a)) return false;
    /* 右键菜单打开期间（及其后两帧的淡出）不响应底下的手动命中 */
    return cui_frame_count(ui) > a->menu.open_frame + 2;
}

/* 有右键菜单正显示着（包括收起时的淡出）。各处右键菜单只要这一帧还画着，就把
 * menu.open_frame 记成当前帧，所以"上一帧还画着"就等于"现在还开着" */
bool afe_menu_open(cui_ctx *ui, const afe_app *a) { return cui_frame_count(ui) <= a->menu.open_frame + 1; }

afe_hit afe_hit_rect(cui_ctx *ui, const char *id) {
    afe_hit h = {false, false, false};
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, id));
    if (r.w <= 0 || r.h <= 0) return h;
    cui_vec2 mp = cui_mouse_pos(ui);
    h.hovered = mp.x >= r.x && mp.x < r.x + r.w && mp.y >= r.y && mp.y < r.y + r.h;
    if (h.hovered) {
        h.clicked = cui_mouse_clicked(ui, CUI_MOUSE_LEFT);
        h.right_clicked = cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);
    }
    return h;
}

/* ------------------------------------------------------------------ */
/* 延迟动作                                                            */
/* ------------------------------------------------------------------ */

void afe_defer_open_item(afe_app *a, int item) {
    a->pending.kind = AFE_PEND_OPEN_ITEM;
    a->pending.item = item;
}

void afe_defer_go(afe_app *a, const char *path) {
    a->pending.kind = AFE_PEND_GO;
    snprintf(a->pending.path, sizeof a->pending.path, "%s", path ? path : "/");
}

void afe_defer_sort(afe_app *a, afe_sort_key key) {
    a->pending.kind = AFE_PEND_SORT;
    a->pending.key = key;
}

void afe_defer_ai_settings(afe_app *a) { a->pending.kind = AFE_PEND_AI_SETTINGS; }
void afe_defer_reload(afe_app *a) { a->pending.kind = AFE_PEND_RELOAD; }
void afe_defer_open_selected(afe_app *a) { a->pending.kind = AFE_PEND_OPEN_SELECTED; }
void afe_defer_rename(afe_app *a) { a->pending.kind = AFE_PEND_RENAME; }

void afe_defer_remove_bookmark(afe_app *a, int index) {
    a->pending.kind = AFE_PEND_REMOVE_BOOKMARK;
    a->pending.item = index;
}

void afe_defer_bmgr(afe_app *a, int index) {
    a->pending.kind = AFE_PEND_BMGR;
    a->pending.item = index;
}

void afe_defer_bookmark_toggle(afe_app *a, const char *path) {
    a->pending.kind = AFE_PEND_BOOKMARK_TOGGLE;
    snprintf(a->pending.path, sizeof a->pending.path, "%s", path ? path : "/");
}

void afe_defer_tab_go(afe_app *a, int tab, const char *path) {
    a->pending.kind = AFE_PEND_TAB_GO;
    a->pending.item = tab;
    snprintf(a->pending.path, sizeof a->pending.path, "%s", path ? path : "/");
}

void afe_defer_tab_open(afe_app *a, const char *path, const char *select_name) {
    a->pending.kind = AFE_PEND_TAB_OPEN;
    snprintf(a->pending.path, sizeof a->pending.path, "%s", path ? path : "/");
    snprintf(a->pending.name, sizeof a->pending.name, "%s", select_name ? select_name : "");
}

void afe_defer_column_activate(afe_app *a, int column, int item) {
    a->pending.kind = AFE_PEND_COLUMN_ACTIVATE;
    a->pending.column = column;
    a->pending.item = item;
}

/* 在一帧开头执行：此时还没有任何控件在遍历目录数据 */
static void drain_pending(afe_app *a) {
    switch (a->pending.kind) {
    case AFE_PEND_OPEN_ITEM: afe_open_item(a, a->pending.item); break;
    case AFE_PEND_OPEN_SELECTED: afe_open_selected(a); break;
    case AFE_PEND_GO:        afe_go(a, a->pending.path, true); break;
    case AFE_PEND_SORT:      afe_sort_click(a, a->pending.key); break;
    case AFE_PEND_RELOAD:    afe_reload(a); break;
    case AFE_PEND_REMOVE_BOOKMARK: afe_bookmarks_remove(a, a->pending.item); break;
    case AFE_PEND_BOOKMARK_TOGGLE: afe_bookmark_toggle(a, a->pending.path); break;
    case AFE_PEND_TAB_GO:
        afe_switch_tab(a, a->pending.item);         /* 标签页右键菜单里选的「跳转到」：先切到那个标签页再去 */
        afe_go(a, a->pending.path, true);
        break;
    case AFE_PEND_TAB_OPEN:  afe_tab_open(a, a->pending.path, a->pending.name); break;
    case AFE_PEND_OPENWITH_SETTINGS:                 /* 右键菜单的「其他应用…」：打开设置框，切到「打开方式」，扩展名先填好 */
        afe_settings_open_tab(a, AFE_SET_TAB_OPENWITH);
        snprintf(a->ow.ext, sizeof a->ow.ext, "%s", a->pending.name);
        a->ow.sel = -1;
        a->ow.last_count = -1;
        break;
    case AFE_PEND_AI_SETTINGS:                      /* 右键菜单里的「AI 设置…」：打开设置框，切到 AI 那一栏 */
        afe_settings_open_tab(a, AFE_SET_TAB_AI);
        break;
    case AFE_PEND_BMGR:                             /* 侧栏、级联菜单里的「管理收藏夹…」：打开管理窗口，先选中那一项 */
        afe_bmgr_open(a, a->pending.item);
        break;
    case AFE_PEND_COLUMN_ACTIVATE:
        afe_columns_activate(a, a->pending.column, a->pending.item);
        break;
    case AFE_PEND_RENAME:    afe_rename(a); break;
    default: break;
    }
    a->pending.kind = AFE_PEND_NONE;
}

/* ------------------------------------------------------------------ */
/* 快捷键                                                              */
/* ------------------------------------------------------------------ */

static void afe_handle_shortcuts(cui_ctx *ui, afe_app *a) {
    /* 快速预览的面板开着：按键都归它（空格关掉、方向键换项目……），别的快捷键先不响应 */
    if (a->ql.open) { afe_quicklook_keys(ui, a); return; }
    if (afe_any_dialog(a) || a->filter.open) return;
    /* 拖动进行中不响应别的快捷键：Esc 是取消拖动（同访达），不是取消选择 */
    if (afe_dragging(a)) {
        if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) afe_drag_cancel(a);
        return;
    }
    /* 左键在文件区域按着（框选）：Esc 是取消框选、还原成按下时的选择，别的快捷键先不响应 */
    if (a->mq.pending || a->mq.active) {
        if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) afe_marquee_cancel(a);
        return;
    }
    if (cui_wants_keyboard(ui)) return;             /* 正在输入框里打字 */
    /* 右键菜单正显示着（或正在收起）：按键归菜单——Esc 关菜单、↑↓ 换高亮、回车选中之，
     * 别再作用到列表上（不然按 Esc 关菜单会顺带取消选择，回车会重命名光标处的项目） */
    if (afe_menu_open(ui, a)) return;
    afe_pane *p = afe_active(a);
    int mods = cui_key_mods(ui);
    bool shift = (mods & CUI_MOD_SHIFT) != 0;

    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_Y))           { afe_quicklook_toggle(a); return; }

    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_UP))          { afe_up(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_DOWN))        { afe_open_item(a, p->sel.cursor); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_O))           { afe_open_item(a, p->sel.cursor); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_LEFT) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_LEFT)) { afe_back(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_RIGHT) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_RIGHT)) { afe_forward(a); return; }
    if (cui_shortcut(ui, CUI_MOD_ALT, CUI_KEY_LEFT))            { afe_back(a); return; }
    if (cui_shortcut(ui, CUI_MOD_ALT, CUI_KEY_RIGHT))           { afe_forward(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_PERIOD)) { afe_toggle_hidden(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_R) || cui_key_pressed(ui, CUI_KEY_F5)) { afe_reload(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_1))           { afe_set_view(a, AFE_VIEW_LIST); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_2))           { afe_set_view(a, AFE_VIEW_GRID); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_3))           { afe_set_view(a, AFE_VIEW_THUMB); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_4))           { afe_set_view(a, AFE_VIEW_PHOTOS); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_5))           { afe_set_view(a, AFE_VIEW_COLUMNS); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_A))           { afe_select_all(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_T)) { afe_tasks_toggle(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_T))           { afe_new_tab(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_W))           { afe_close_tab(a, a->browser.active); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_N) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_N))           { afe_new_folder(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_N)) { afe_new_file(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_C)) { afe_copy_path(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_C))           { afe_clip_copy(a, false); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_X))           { afe_clip_copy(a, true); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_V))           { afe_paste(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_D))           { afe_duplicate(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_B))           { afe_bookmark_toggle(a, p->dir.path); return; }   /* 收藏 / 取消收藏当前文件夹 */
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_G)) { afe_goto_open(a); return; }   /* 前往文件夹（同访达）*/
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_I))           { afe_set_show_perf(a, !a->status.show_perf); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_COMMA))       { afe_settings_open(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_F))           { a->focus_search = true; return; }
    if (cui_key_pressed(ui, CUI_KEY_F2))                        { afe_rename(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_BACKSPACE) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_DELETE)) { afe_delete(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_BACKSPACE) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_DELETE))      { afe_trash(a); return; }

    /* 键盘导航：图标/缩略图按行列移动，别的视图照旧按序号 */
    if (cui_key_pressed(ui, CUI_KEY_DOWN))       { afe_move_cursor_spatial(a, 0, 1, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_UP))         { afe_move_cursor_spatial(a, 0, -1, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_LEFT))       { afe_move_cursor_spatial(a, -1, 0, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_RIGHT))      { afe_move_cursor_spatial(a, 1, 0, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_PAGE_DOWN))  { afe_move_cursor(a, p->page_rows > 0 ? p->page_rows : 10, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_PAGE_UP))    { afe_move_cursor(a, -(p->page_rows > 0 ? p->page_rows : 10), shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_HOME))       { afe_move_cursor(a, -1000000, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_END))        { afe_move_cursor(a, 1000000, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_ENTER)) {
        if (p->sel.count == 1 && p->sel.cursor >= 0) afe_defer_rename(a);
        return;
    }
    if (cui_key_pressed(ui, CUI_KEY_BACKSPACE))  { afe_up(a); return; }
    if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        /* 「运行状态」小窗开着的时候 Esc 归它：CUI 画小窗的时候把它收起来，这里不取消选择 */
        if (a->status.open) return;
        afe_clear_selection(a);
        p->ctx_row = -1;
        return;
    }
    if (cui_key_pressed(ui, CUI_KEY_SPACE)) {                /* 空格：快速预览。⌥空格才是选中 / 取消选中 */
        if (mods & CUI_MOD_ALT) afe_select_toggle(a, p->sel.cursor);
        else afe_quicklook_toggle(a);
        return;
    }
}


void afe_input_frame(cui_ctx *ui, afe_app *a) {
    afe_usage_input(ui, a);
    afe_global_search_input(ui, a);
    drain_pending(a);
    afe_drag_frame(ui, a);
    afe_handle_shortcuts(ui, a);
}
