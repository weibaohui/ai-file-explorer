#include "internal.h"

bool selftest_interaction(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    bool in_src = paths->in_src;
    if (!strcmp(what, "residentclose")) {  /* 常驻：⌘W 关最后一张只是把窗口收起来，程序还在（转储打得出来就是还活着）*/
        if (frame == 5) a->test.dump_after = 150;
        if (frame == 60) a->test.key[0] = afe_native_test_key("w", 1);
        if (frame == 62) cui_input_key(ui, CUI_KEY_NONE, false, 0);
    } else if (!strcmp(what, "residentset")) {    /* 设置里的「常驻系统状态栏」：勾选框画出来了（dbg_resident 有矩形）。
                                                   * 切换走真的 afe_set_resident（和勾选框同一个入口）：存盘 + 当场换
                                                   * 激活策略。设置框按时间淡入，先等它稳；点选框的坐标是滚动区
                                                   * 内容系的，合成鼠标点击对不上面板，所以不走点击 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 150; }
        if (frame == 100) afe_set_resident(a, !afe_resident_on(a));   /* 沙盒里种的是关：这一下开起来 */
    } else if (!strcmp(what, "cmdh")) {           /* 常驻 + ⌘H（系统菜单「隐藏」，和菜单项同一条 sendAction 入路）：
                                                   * AppKit 直接把应用藏掉，不走我们收窗口的路——DidHide
                                                   * 观察者补同步，身份换成 accessory。先用测试钩子照状态栏
                                                   * 「打开」的真实步骤把窗口开起来（自测接管的 show_main_window
                                                   * 只记账不真显示；随即全透明，不在屏幕上闪）*/
        if (frame == 5) a->test.dump_after = 150;
        if (frame == 50) { afe_native_test_status_show(); afe_native_test_show_transparent(); }
        if (frame == 80) afe_native_test_hide_app();
    } else if (!strcmp(what, "cmdhshow")) {       /* ⌘H 藏了以后再显示出来（unhide:，和别的应用的
                                                   * 「显示全部」同一个动作）：DidUnhide 观察者把身份换回 Regular */
        if (frame == 5) a->test.dump_after = 150;
        if (frame == 50) { afe_native_test_status_show(); afe_native_test_show_transparent(); }
        if (frame == 80) afe_native_test_hide_app();
        if (frame == 100) { a->test.cmdh_mid[0] = afe_native_activation_policy();
                            a->test.cmdh_mid[1] = afe_native_window_visible(); }   /* 藏住没有，unhide 前记下来 */
        if (frame == 110) afe_native_test_unhide_app();
    } else if (!strcmp(what, "defapp")) {         /* 设置里「打开文件夹」的默认处理人：走和按钮同一个入口，
                                                   * 自测那头只记账不真的改系统（原生层记下要设成谁，查询按记录回答）。
                                                   * 设置框按时间淡入，先等它稳；截图里应该有那一行和按钮 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 150; }
        if (frame == 100) afe_native_set_default_folder_app(true);    /* 设成自己 */
        if (frame == 120) afe_native_set_default_folder_app(false);   /* 再恢复访达 */
    } else if (!strcmp(what, "sysopen")) {        /* 系统送来的路径（设了默认处理人之后 LaunchServices 用 odoc
                                                   * Apple Event 送进来的那条路）：文件夹开新标签页，文件开
                                                   * 它所在的文件夹并选中它；窗口收着的话先把窗口调出来 */
        if (frame == 5) a->test.dump_after = 170;
        if (frame == 100) {
            char folder[AFE_PATH_MAX], file[AFE_PATH_MAX];
            snprintf(folder, sizeof folder, "%s/sub", paths->in);
            snprintf(file, sizeof file, "%s/a.txt", paths->in);
            const char *list[2] = { folder, file };   /* 一个文件夹（$SRC/sub）、一个文件（$SRC/a.txt：开 $SRC 并选中它）*/
            afe_open_paths_from_system(a, list, 2);
        }
    } else if (!strcmp(what, "titlehit")) {       /* 没有标题栏：按在标题栏那一行的空白处拖窗口，按在控件上不拖 */
        if (frame == 5) a->test.dump_after = 120;
        if (frame == 60) selftest_title_hits(a);
    } else if (!strcmp(what, "titledialog")) {    /* 对话框开着：那一行哪儿都不拖 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 120; }
        if (frame == 60) selftest_title_hits(a);
    } else if (!strncmp(what, "marquee", 7)) {
        /* 框选：在文件区域的空白处按下左键、拖出一个矩形，碰到的项目被选中。
         * 鼠标的动作分帧：挪到起点、按下、挪到终点、隔一会儿松开。起点是内容下面的空白，
         * 终点是某一行（图标视图是某个格子）的中间 */
        afe_pane *mp = afe_active(a);
        bool add = !strcmp(what, "marqueeadd"), esc = !strcmp(what, "marqueeesc");
        bool grid = !strncmp(what, "marqueegrid", 11), scroll = !strncmp(what, "marqueescroll", 13);
        bool thumb = !strcmp(what, "marqueethumb");
        bool photo = !strncmp(what, "marqueephoto", 12);
        if (!strcmp(what, "marqueephotoscroll")) scroll = true;
        bool hold = strstr(what, "hold") != NULL;                 /* 一直按着不松：截图里看那个矩形 */
        if (frame == 5) {
            a->test.dump_after = scroll ? 720 : 220;
            if (grid) afe_set_view(a, AFE_VIEW_GRID);
            if (thumb) afe_set_view(a, AFE_VIEW_THUMB);
            if (photo) afe_set_view(a, AFE_VIEW_PHOTOS);
            if (add) afe_select_only(a, mp->dir.view[0]);          /* 原来选着第一行：加选以后它还得在 */
            if (esc) afe_select_only(a, mp->dir.view[1]);          /* 取消框选以后还原成它 */
            /* marqueescrollinstant：系统设了"减少动效"，滚动是一步到位的，自动滚动也得跟得上 */
            if (!strcmp(what, "marqueescrollinstant")) cui_set_reduced_motion(ui, true);
        }
        if (add && (frame == 10 || frame == 142))                  /* 按着 ⌘ 框选 */
            cui_input_key(ui, CUI_KEY_NONE, false, frame == 10 ? CUI_MOD_PRIMARY : 0);
        cui_rect area = a->test.list, row0 = a->test.row_count > 0 ? a->test.row[0] : area;
        cui_vec2 from = { area.x + area.w * 0.8f, area.y + area.h - 24.0f };
        cui_vec2 to = { area.x + area.w * 0.5f, row0.y + 3 * AFE_ROW_H + AFE_ROW_H * 0.5f };
        uint64_t up = 140;
        if (grid) {                                                /* 终点：第一排的第三个格子 */
            from = (cui_vec2){ area.x + area.w - 40.0f, area.y + AFE_VIEW_MARGIN + AFE_GRID_ROW_H + AFE_GRID_CELL_H * 0.5f };
            to = (cui_vec2){ area.x + AFE_VIEW_MARGIN + 2 * (AFE_GRID_CELL_W + AFE_GRID_GAP) + AFE_GRID_CELL_W * 0.5f,
                             area.y + AFE_VIEW_MARGIN + AFE_GRID_CELL_H * 0.5f };
        }
        if (thumb) {                                               /* 终点：拖过第一、第二两排 */
            cui_rect cell = a->test.thumb;
            float pitch = cell.w > 0 ? cell.w + AFE_GRID_GAP : AFE_GRID_CELL_W + AFE_GRID_GAP;
            float y = cell.h > 0 ? cell.y + cell.h * 0.5f
                                 : area.y + AFE_VIEW_MARGIN + (AFE_GRID_CELL_H + AFE_GRID_GAP) + AFE_GRID_CELL_H * 0.5f;
            from = (cui_vec2){ area.x + area.w - 3.0f, y };
            if (cell.w > 0 && cell.h > 0) {
                y = cell.y + cell.h + AFE_GRID_GAP + cell.h * 0.5f;
                to = (cui_vec2){ cell.x - cell.w * 0.5f, cell.y + 2 * cell.h + AFE_GRID_GAP + 10.0f };
            } else {
                y = area.y + AFE_VIEW_MARGIN + (AFE_GRID_CELL_H + AFE_GRID_GAP) + AFE_GRID_CELL_H * 0.5f;
                to = (cui_vec2){ area.x + AFE_VIEW_MARGIN + pitch, y };
            }
        }
        if (photo) {
            cui_rect cell = a->test.photo;
            from = (cui_vec2){ area.x + 3, cell.y + cell.h * 0.5f };
            to = (cui_vec2){ cell.x + cell.w * 0.5f, cell.y + cell.h * 1.5f + 26 };
        }
        if (scroll) {                                              /* 大目录：从左边的留白按下去，拖到文件区域下面，列表自己往下滚 */
            from = (cui_vec2){ area.x + 3.0f, area.y + area.h - 60.0f };
            if (photo) from.y = area.y + 60.0f;
            to = (cui_vec2){ area.x + (photo ? 80.0f : 3.0f), area.y + area.h + 150.0f };
            up = 700;
        }
        if (frame == 100) cui_input_mouse_move(ui, from.x, from.y);
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_move(ui, to.x, to.y);
        if (frame == 120 && !strcmp(what, "marqueephotoshrink"))
            cui_input_mouse_move(ui, to.x, from.y + 10);
        if (esc && (frame == 130 || frame == 131)) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 130, 0);   /* 拖到一半按 Esc：取消 */
        /* 滚出去十行了就松手（滚不了那么快的话到第 700 帧也松）*/
        bool done = scroll && frame > 110 && frame < 700 && mp->vis_first >= 10;   /* 已经滚出去了 */
        if (!hold && (frame == up || done)) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (done) a->test.dump_after = (int)frame + 30;                /* 不用等到第 720 帧 */
    } else if (!strcmp(what, "keyrename") || !strcmp(what, "keyrenamefolder") || !strcmp(what, "keyopen")) {
        /* Return 重命名、⌘↓ 打开：Finder 的键盘习惯 */
        afe_pane *kp = afe_active(a);
        bool rename = strcmp(what, "keyopen") != 0;
        bool folder = !strcmp(what, "keyrenamefolder");
        if (in_src && frame == 5) {
            a->test.dump_after = 160;
            afe_select_only(a, kp->dir.view[rename && !folder ? 2 : 0]);
        }
        if (in_src && (frame == 100 || frame == 101)) {
            cui_input_key(ui, rename ? CUI_KEY_ENTER : CUI_KEY_DOWN, frame == 100,
                          rename ? 0 : CUI_MOD_PRIMARY);
        }
    } else if (!strcmp(what, "reveal60")) {
        /* 选中 60 项「在访达中显示」：一条 open -R 命令正好 62 个参数（命令 + -R + 60 个路径），
         * 参数表要放得下末尾的 NULL，不能越界 */
        if (in_src && frame == 5) a->test.dump_after = 120;
        if (in_src && frame == 60) { afe_select_all(a); afe_reveal(a); }
    } else if (!strncmp(what, "multi", 5) || !strcmp(what, "menurename")) {
        /* 多选以后右键：菜单里的动作作用在全部选中项上。menurename 是对照组：只选一项时「重命名」点得出来 */
        afe_pane *mp = afe_active(a);
        bool del = !strcmp(what, "multidel"), single = !strcmp(what, "menurename");
        bool open = !strcmp(what, "multiopen"), reveal = !strcmp(what, "multireveal");
        int first = open ? 0 : 3;                 /* 从视图里的第几项开始选（前两行是 f1、f2 两个文件夹，第三行是 a.txt）*/
        int item = open ? 0 : reveal ? 1 : del ? 3 : 2;      /* 点菜单里的第几项 */
        if (in_src && frame == 5) {
            a->test.dump_after = del || single ? 460 : 400;
            afe_select_only(a, mp->dir.view[first]);
            if (!single) afe_select_range(a, mp->dir.view[first + 1]);
        }
        if (in_src && del) {                      /* 删的那三项用框选选出来：最后三行 */
            cui_rect area = a->test.list, row0 = a->test.row_count > 0 ? a->test.row[0] : area;
            float y = row0.y + 8 * AFE_ROW_H + AFE_ROW_H * 0.5f;
            if (frame == 100) cui_input_mouse_move(ui, area.x + area.w * 0.8f, area.y + area.h - 24.0f);
            if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 102) cui_input_mouse_move(ui, area.x + area.w * 0.5f, y);
            if (frame == 140) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        }
        /* 第 200 帧在选中的某一行上右键，第 300 帧点菜单里的那一项 */
        cui_rect row = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){ 0, 0, 0, 0 };
        row.y += (float)(del ? 9 : first) * AFE_ROW_H;
        selftest_ctx_click(ui, a, frame, 200, row, item);
        if (del) selftest_click_rect(ui, a->test.del_btn, frame, 420);   /* 确认框是第 302 帧出来的，等它淡入再点「删除」 */
    } else return false;
    return true;
}
