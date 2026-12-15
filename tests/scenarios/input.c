#include "internal.h"

/* 自测：在标题栏那一行上的几个地方各按一下鼠标，记下哪些算空白处（该拖窗口的）。
 * 从低位到高位：红黄绿按钮底下、工具栏上、过滤框上、设置按钮上、过滤框和漏斗按钮之间
 * （带 AI 的构建里这儿是「AI 筛选」按钮：控件，不该拖）、这一行的最右边、这一行的下面（标签栏）、
 * 最左边、红黄绿按钮组中央、漏斗按钮上 */
void selftest_title_hits(afe_app *a) {
    cui_rect r = a->title.row, tools = a->title.tools, s = a->title.search, f = a->title.filter, g = a->title.gear;
    cui_rect lights;
    bool has_lights = afe_native_lights(&lights);
    float mid = r.y + r.h * 0.5f;
    float edge = r.x + r.w - 4;
    a->test.title = (afe_native_test_blank(34, r.y + r.h - 4) ? 1 : 0) |
                   (afe_native_test_blank(tools.x + tools.w * 0.5f, tools.y + tools.h * 0.5f) ? 2 : 0) |
                   (afe_native_test_blank(s.x + s.w * 0.5f, s.y + s.h * 0.5f) ? 4 : 0) |
                   (afe_native_test_blank(g.x + g.w * 0.5f, g.y + g.h * 0.5f) ? 8 : 0) |
                   (afe_native_test_blank((s.x + s.w + f.x) * 0.5f, mid) ? 16 : 0) |
                   (afe_native_test_blank(edge, mid) ? 32 : 0) |
                   (afe_native_test_blank(edge, r.y + r.h + 4) ? 64 : 0) |
                   (afe_native_test_blank(2, mid) ? 128 : 0) |
                   (has_lights && afe_native_test_blank(lights.x + lights.w * 0.5f,
                                                       lights.y + lights.h * 0.5f) ? 256 : 0) |
                   (afe_native_test_blank(f.x + f.w * 0.5f, mid) ? 512 : 0);
}

/* 自测：右键点第 tab 个标签页，等菜单出来（第 200 帧），把鼠标挪到「跳转到收藏的文件夹」上，级联菜单就展开了 */
void selftest_tab_jump(cui_ctx *ui, afe_app *a, uint64_t frame, int tab) {
    if (frame == 100) {
        cui_rect r = a->tabbar.rects[tab];
        cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
    }
    if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
    if (frame == 200) {
        cui_rect r = a->test.fav[0];
        cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    }
}

/* 自测：第 at 帧把鼠标挪到一个上一帧的矩形中间，下一帧按下左键，再下一帧松开 */
void selftest_click_rect(cui_ctx *ui, cui_rect r, uint64_t frame, uint64_t at) {
    if (frame == at) cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
}

/* 自测：第 at 帧在视图里第 row 项上按一下左键（列表的一行，或者图标视图的格子——它的矩形按位置查）。
 *   kind 0  鼠标输入直接交给 CUI
 *   kind 1  带着 ⌃ 的鼠标事件排进应用的事件队列，走真的系统派发：native_mac.m 的监视器得把它接成普通的左键
 *   kind 2  同上，只是事件来的时候已经是右键的样子（⌃ 点到程序手里可能就是这样）。
 * 排进去的事件这一帧结束后才派发，界面下一帧才收到按下，所以松开要晚两帧再排 */
void selftest_click_item(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int row, bool grid, int kind) {
    cui_rect r;
    if (grid) {
        cui_push_id_int(ui, row);
        r = cui_get_rect(ui, cui_make_id(ui, "cell"));
        cui_pop_id(ui);
    } else {
        r = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){ 0, 0, 0, 0 };
        r.y += (float)row * AFE_ROW_H;
    }
    if (kind == 0) { selftest_click_rect(ui, r, frame, at); return; }
    float x = r.x + r.w * 0.5f, y = r.y + r.h * 0.5f;
    if (frame == at + 1) afe_native_test_ctrl_click(x, y, true, kind == 2);
    if (frame == at + 3) afe_native_test_ctrl_click(x, y, false, kind == 2);
}

/* 自测：走真的路径给第 tab 个标签页选颜色——第 at 帧右键点它，菜单出来以后（at + 100 帧）点「颜色…」。
 * 选择框这就贴着色条弹出来了，要去点色块用 selftest_tab_swatch */
void selftest_tab_color_open(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int tab) {
    if (frame == at) {
        cui_rect r = a->tabbar.rects[tab];
        cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    }
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
    selftest_click_rect(ui, a->test.tabcolor_item, frame, at + 100);
}

/* 自测：第 at 帧把鼠标挪到选择框里第 swatch 块色块上（0 是"无颜色"），下一帧按下左键，再下一帧松开。
 * 色块的排法见 ui_tabs.c 的 paint_swatches */
void selftest_tab_swatch(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int swatch) {
    cui_rect r = a->test.row[3];                    /* 选择框里那一排色块上一帧的矩形 */
    r.x += 3 + (float)swatch * 30;
    r.y += 3;
    r.w = r.h = 22;
    selftest_click_rect(ui, r, frame, at);
}

/* 自测：第 at 帧在矩形 on 的中间按右键，菜单弹出来以后（at + 100 帧）点菜单里的第 item 项。
 * 菜单项的矩形是上一帧的（afe_ui_item_menu 记在 dbg_ctx 里） */
void selftest_ctx_click(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, cui_rect on, int item) {
    if (frame == at) cui_input_mouse_move(ui, on.x + on.w * 0.5f, on.y + on.h * 0.5f);
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
    selftest_click_rect(ui, a->test.ctx[item], frame, at + 100);
}

/* 自测：文件区域里一块空白处的坐标。where：
 *   0 内容下面的空白（窗口够高时）
 *   1 图标视图里某一排格子右边的空当（从最后一排往上，找露在外面的那一排）
 *   2 文件区域的最下面（贴着状态栏） */
cui_vec2 selftest_blank_point(cui_ctx *ui, afe_app *a, int where) {
    cui_rect r = a->test.list;                    /* 文件区域上一帧的矩形 */
    cui_vec2 m = { r.x + r.w * 0.5f, r.y + r.h - 12.0f };
    afe_pane *p = afe_active(a);
    if (where == 1 && p->grid_cols > 0) {
        /* 小窗口里最后一排可能在可视区下面，所以从最后一排往上找：这一排要露在外面，右边也要真的有空当 */
        int cols = p->grid_cols;
        int rows = (p->dir.view_count + cols - 1) / cols;
        float right = r.x + r.w, y = r.y + AFE_VIEW_MARGIN + AFE_GRID_CELL_H * 0.5f;
        for (int row = rows - 1; row >= 0; row--) {
            int last = p->dir.view_count - row * cols;               /* 这一排有几个格子 */
            if (last > cols) last = cols;
            right = r.x + AFE_VIEW_MARGIN + (float)last * (AFE_GRID_CELL_W + AFE_GRID_GAP) - AFE_GRID_GAP;   /* 最右边那个格子的右边缘 */
            y = r.y + AFE_VIEW_MARGIN + (float)row * AFE_GRID_ROW_H + AFE_GRID_CELL_H * 0.5f;
            if (y < r.y + r.h - 4.0f && right < r.x + r.w - 14.0f) break;
        }
        if (right >= r.x + r.w - 14.0f) { right = r.x + r.w; y = r.y + 20.0f; }   /* 每一排都排到了边：点右边的留白 */
        m.x = (right + r.x + r.w - 10.0f) * 0.5f;                    /* 格子和右边的留白之间 */
        m.y = y;
    } else if (where == 2) {
        m.y = r.y + r.h - 4.0f;
    }
    return m;
}

/* 自测：第 at 帧把鼠标挪到一块空白处，下一帧按下右键，再下一帧松开 */
void selftest_blank_right_click(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int where) {
    if (frame == at) {
        cui_vec2 m = selftest_blank_point(ui, a, where);
        cui_input_mouse_move(ui, m.x, m.y);
    }
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
}

/* 自测：打开「前往文件夹」，等对话框淡入完（第 100 帧）把 text 打进去，第 130 帧回车 */
void selftest_goto(cui_ctx *ui, afe_app *a, uint64_t frame, const char *text) {
    if (frame == 5) { afe_goto_open(a); a->test.dump_after = 220; }
    if (frame == 100) cui_input_text(ui, text);
    if (frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
    if (frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
}
