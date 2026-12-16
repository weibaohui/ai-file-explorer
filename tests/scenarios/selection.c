#include "internal.h"

bool selftest_selection(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    bool in_dst = paths->in_dst;
    bool in_src = paths->in_src;
    cui_rect r = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){0, 0, 0, 0};
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;

    if (!strncmp(what, "modclick", 8)) {
        /* 按着修饰键点选（afe_click_item）。视图里的第 1 到 5 行依次是 a.txt、b.txt、link、script.sh、报告.pdf。
         *   modclickcmd / modclickshift     ⌘ 点加选、⇧ 点连选：鼠标输入直接交给 CUI。先普通点一下 a.txt，
         *                                    再按着修饰键点 link、报告.pdf（连选的是往回收：点 b.txt）
         *   modclickctrl (grid)             ⌃ 点加选：鼠标事件排进应用的事件队列，走真的系统派发（本地监视器
         *                                    截下来再交给界面；窗口不用显示）。先普通点一下 a.txt，⌃ 点 link、
         *                                    报告.pdf，再 ⌃ 点 link（去掉）
         *   modclickctrlright               同上，但事件来的时候已经是右键的样子；界面这边一直不知道 ⌃ 按着
         *                                    （比如 ⌃ 是在别的程序里按下的），修饰键是监视器从事件上带过来的
         *   modclicktoggle                  ⌘ 点刚加上，很快又点一下：是把它去掉，不是双击打开
         *   modclickblank                   选着一项，⌃ 点空白处：选择留着，不弹菜单
         *   modclickoutside                 文件区域外面（状态栏上）的 ⌃ 点不归监视器管：两种样子都原样放行，
         *                                    选择没变，什么也没弹（这一个窗口要显示出来，见下面）
         * menuseen：这中间右键菜单开过没有 */
        static bool armed = false;
        bool ctrl = strstr(what, "ctrl") != NULL, shift = strstr(what, "shift") != NULL;
        bool grid = strstr(what, "grid") != NULL, twice = !strcmp(what, "modclicktoggle");
        bool right = !strcmp(what, "modclickctrlright"), blank = !strcmp(what, "modclickblank");
        bool outside = !strcmp(what, "modclickoutside");
        int kind = right ? 2 : ctrl ? 1 : 0;
        int mod = ctrl ? CUI_MOD_CTRL : shift ? CUI_MOD_SHIFT : CUI_MOD_PRIMARY;
        if (in_src && frame == 5) {
            armed = true;
            a->test.menu_seen = false;
            a->test.dump_after = 260;
            if (grid) afe_set_view(a, AFE_VIEW_GRID);
        }
        /* 排进队列的 ⌃ 点，本地监视器在窗口没显示出来的时候也截得到，这些场景不用显示窗口。只有「状态栏上」
         * 那一个要让事件真的走到视图，窗口才显示出来（全透明）。可窗口一显示，视图就开始收真鼠标的移动
         * （NSTrackingArea）：用户正好在这块动鼠标的话，合成的鼠标位置会被冲掉、点击丢失，时好时坏。
         * 所以只给它显示，而且等它前面那下合成的点选做完了（第 42 帧）再显示 */
        if (in_src && outside && frame == 60) afe_native_test_show_transparent();
        if (armed && in_src) {
            if (frame >= 36 && frame <= 258 && afe_menu_open(ui, a)) a->test.menu_seen = true;
            if (twice) {
                if (frame == 38) cui_input_key(ui, CUI_KEY_NONE, false, mod);      /* ⌘ 按着 */
                selftest_click_item(ui, a, frame, 40, 1, false, 0);                /* 加上 */
                selftest_click_item(ui, a, frame, 46, 1, false, 0);                /* 很快又点一下：去掉 */
                selftest_click_item(ui, a, frame, 52, 1, false, 0);                /* 再点：又加上 */
                if (frame == 56) cui_input_key(ui, CUI_KEY_NONE, false, 0);
            } else if (blank) {
                selftest_click_item(ui, a, frame, 40, 1, false, 0);                /* 先普通点一下 */
                if (frame == 98) cui_input_key(ui, CUI_KEY_NONE, false, CUI_MOD_CTRL);
                if (frame == 101 || frame == 103) {
                    cui_vec2 m = selftest_blank_point(ui, a, 0);                   /* 内容下面的空白处 */
                    afe_native_test_ctrl_click(m.x, m.y, frame == 101, false);
                }
            } else if (outside) {
                /* 状态栏在文件区域下面：点它的文字，两种样式的 ⌃ 点各来一下 */
                selftest_click_item(ui, a, frame, 40, 1, false, 0);                /* 先普通点一下 */
                if (frame == 98) cui_input_key(ui, CUI_KEY_NONE, false, CUI_MOD_CTRL);
                if (frame == 101 || frame == 103 || frame == 161 || frame == 163) {
                    cui_rect r = a->test.list;
                    afe_native_test_ctrl_click(r.x + r.w * 0.5f, r.y + r.h + 12.0f, (frame & 3) == 1, frame >= 160);
                }
            } else if (right) {
                selftest_click_item(ui, a, frame, 100, 3, false, kind);            /* 什么都没选的时候 ⌃ 点 link */
                selftest_click_item(ui, a, frame, 160, 5, false, kind);
                selftest_click_item(ui, a, frame, 220, 3, false, kind);            /* 再点一下 link：去掉 */
            } else {
                selftest_click_item(ui, a, frame, 40, 1, grid, 0);                 /* 先普通点一下 */
                if (frame == 98) cui_input_key(ui, CUI_KEY_NONE, false, mod);      /* 修饰键按着 */
                selftest_click_item(ui, a, frame, 100, 3, grid, kind);
                selftest_click_item(ui, a, frame, 160, shift ? 2 : 5, grid, kind);
                if (ctrl) selftest_click_item(ui, a, frame, 220, 3, grid, kind);   /* 再点一下 link：去掉 */
                if (frame == 164 && !ctrl) cui_input_key(ui, CUI_KEY_NONE, false, 0);
            }
            if (frame == 258) cui_input_key(ui, CUI_KEY_NONE, false, 0);
        }
    } else if (!strncmp(what, "blank", 5)) {
        /* 空白处的右键菜单（文件区域里没有行、没有格子的地方）：右键 → 菜单里点一项 → 看结果。
         * 会往磁盘上写东西的场景和别的场景一样，只在沙盒里动手（in_src）*/
        static bool armed = false;
        bool grid = !strcmp(what, "blankgrid") || !strcmp(what, "blankgridopen");   /* 一开始就在图标视图里右键 */
        bool later_grid = !strcmp(what, "blankview") || !strcmp(what, "blankviewesc");   /* 菜单开着的时候换成图标视图 */
        bool edge = !strcmp(what, "blankedge");
        bool paste = !strcmp(what, "blankpaste") || !strcmp(what, "blanknopaste");
        bool dialog = !strcmp(what, "blanknew") || !strcmp(what, "blankempty") || !strcmp(what, "blankgrid");
        bool file = !strcmp(what, "blankfile");
        if (in_src && frame == 5) {
            armed = true;
            a->test.dump_after = dialog || file || paste ? 400 : 220;
            if (grid) afe_set_view(a, AFE_VIEW_GRID);
            if (!strcmp(what, "blanksel")) afe_select_all(a);
            if (!strcmp(what, "blankpaste")) { afe_select_all(a); afe_clip_copy(a, false); }
        }
        if (armed && in_src && !strcmp(what, "blankpaste") && frame == 8) afe_go(a, arg, true);
        bool here = armed && (in_src || (paste && in_dst));         /* 此刻在沙盒里，可以动手 */
        if (!strcmp(what, "blankclear")) {                          /* 没有菜单的时候，左键点空白处照旧取消选择 */
            if (frame == 5) a->test.dump_after = 60;
            if (frame == 10) cui_input_mouse_move(ui, cx, cy);
            if (frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 12) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            if (frame == 20) { cui_vec2 m = selftest_blank_point(ui, a, 0); cui_input_mouse_move(ui, m.x, m.y); }
            if (frame == 21) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 22) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        } else {
            selftest_blank_right_click(ui, a, frame, 100, edge ? 2 : grid ? 1 : 0);
            /* 菜单项上一帧的矩形：第 200 帧挪过去，202 帧松开左键 */
            if (here && dialog) selftest_click_rect(ui, a->test.menu[0], frame, 200);   /* 新建文件夹 */
            if (here && !strcmp(what, "blankfile")) selftest_click_rect(ui, a->test.menu[1], frame, 200);
            if (here && paste) selftest_click_rect(ui, a->test.menu[2], frame, 200);
            /* 对话框是第 202 帧打开的，等它淡入（100 帧左右）再回车 */
            if (here && (dialog || !strcmp(what, "blankfile")) && (frame == 320 || frame == 321))
                cui_input_key(ui, CUI_KEY_ENTER, frame == 320, 0);
        }
        if (!strcmp(what, "blankkeys")) {                           /* 键盘：菜单弹在鼠标旁边，哪一项都没高亮；
                                                                * ↓ 高亮第一项，回车选中「新建文件夹」，再回车建出来 */
            if (frame == 150 || frame == 151) cui_input_key(ui, CUI_KEY_DOWN, frame == 150, 0);
            if (frame == 160 || frame == 161) cui_input_key(ui, CUI_KEY_ENTER, frame == 160, 0);
            if (frame == 280 || frame == 281) cui_input_key(ui, CUI_KEY_ENTER, frame == 280, 0);
        }
        if (!strcmp(what, "blanksel") && (frame == 150 || frame == 151))   /* 选了一片，右键空白处，按 Esc 关菜单：选择不该丢 */
            cui_input_key(ui, CUI_KEY_ESCAPE, frame == 150, 0);
        if (later_grid && frame == 150) afe_set_view(a, AFE_VIEW_GRID);   /* 菜单开着换视图：菜单还得有人画，Esc 还能关 */
        if (!strcmp(what, "blankviewesc")) {
            if (frame == 5) a->test.dump_after = 260;
            if (frame == 200 || frame == 201) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 200, 0);
        }
    } else if (!strncmp(what, "gridkeys", 8)) {
        /* 图标/缩略图视图的方向键按行列移动。默认 1280 宽的文件区正好 7 列：
         *   选第 1 项 → ↓ 落到第 8 项（下一行同列，+7）→ ↑ 回到第 1 项 → → 右移一格（+1）
         *   → 第一行最后一格按 → 不动 → 选第 1 项按 Shift+↓：连选到第 8 项 */
        static int phase = 0;
        bool thumb = !strcmp(what, "gridkeysthumb");
        afe_pane *p = afe_active(a);
        if (frame == 5) {
            phase = 0;
            a->test.dump_after = 1000;
            afe_set_view(a, thumb ? AFE_VIEW_THUMB : AFE_VIEW_GRID);
        }
        if (!in_src || frame < 8 || p->loading || p->dir.view_count < 16 || a->filearea.w <= 0) return true;
        switch (phase) {
        case 0:
            a->test.gridkeys[0] = p->grid_cols;
            afe_select_only(a, p->dir.view[0]);
            phase = 1;
            break;
        case 1:
            cui_input_key(ui, CUI_KEY_DOWN, true, 0);
            phase = 2;
            break;
        case 2:
            cui_input_key(ui, CUI_KEY_DOWN, false, 0);
            phase = 3;
            break;
        case 3:
            a->test.gridkeys[1] = afe_view_row_of_item(&p->dir, p->sel.cursor);
            cui_input_key(ui, CUI_KEY_UP, true, 0);
            phase = 4;
            break;
        case 4:
            cui_input_key(ui, CUI_KEY_UP, false, 0);
            phase = 5;
            break;
        case 5:
            a->test.gridkeys[2] = afe_view_row_of_item(&p->dir, p->sel.cursor);
            cui_input_key(ui, CUI_KEY_RIGHT, true, 0);
            phase = 6;
            break;
        case 6:
            cui_input_key(ui, CUI_KEY_RIGHT, false, 0);
            phase = 7;
            break;
        case 7:
            a->test.gridkeys[3] = afe_view_row_of_item(&p->dir, p->sel.cursor);
            afe_select_only(a, p->dir.view[6]);              /* 7 列时第一行最后一格 */
            phase = 8;
            break;
        case 8:
            cui_input_key(ui, CUI_KEY_RIGHT, true, 0);
            phase = 9;
            break;
        case 9:
            cui_input_key(ui, CUI_KEY_RIGHT, false, 0);
            phase = 10;
            break;
        case 10:
            a->test.gridkeys[4] = afe_view_row_of_item(&p->dir, p->sel.cursor);
            afe_select_only(a, p->dir.view[0]);
            phase = 11;
            break;
        case 11:
            cui_input_key(ui, CUI_KEY_DOWN, true, CUI_MOD_SHIFT);
            phase = 12;
            break;
        case 12:
            cui_input_key(ui, CUI_KEY_DOWN, false, CUI_MOD_SHIFT);
            phase = 13;
            break;
        case 13:
            cui_input_key(ui, CUI_KEY_NONE, false, 0);       /* 松开 Shift */
            phase = 14;
            break;
        case 14:
            a->test.gridkeys[5] = p->sel.count;
            a->test.gridkeys[6] = afe_view_row_of_item(&p->dir, p->sel.cursor);
            afe_clear_selection(a);
            phase = 15;
            break;
        case 15:
            cui_input_key(ui, CUI_KEY_RIGHT, true, CUI_MOD_SHIFT);
            phase = 16;
            break;
        case 16:
            cui_input_key(ui, CUI_KEY_RIGHT, false, CUI_MOD_SHIFT);
            phase = 17;
            break;
        case 17:
            cui_input_key(ui, CUI_KEY_RIGHT, true, CUI_MOD_SHIFT);
            phase = 18;
            break;
        case 18:
            cui_input_key(ui, CUI_KEY_RIGHT, false, CUI_MOD_SHIFT);
            phase = 19;
            break;
        case 19:
            cui_input_key(ui, CUI_KEY_NONE, false, 0);       /* 松开 Shift */
            phase = 20;
            break;
        case 20:
            a->test.gridkeys[7] = p->sel.count;
            a->test.gridkeys[8] = afe_view_row_of_item(&p->dir, p->sel.cursor);
            afe_select_only(a, p->dir.view[0]);
            afe_select_range(a, p->dir.view[7]);
            a->test.dump_after = (int)frame;
            phase = 21;
            break;
        default: break;
        }
    } else return false;
    return true;
}
