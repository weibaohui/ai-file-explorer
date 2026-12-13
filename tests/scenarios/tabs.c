#include "internal.h"

bool selftest_tabs(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    const char *in = paths->in;
    /* 标签页。只读目录、不动文件：in 是起始文件夹（第一个标签页），arg 是第二个 */
    if (!strcmp(what, "tablook")) {         /* 三个标签页：锁定的、带颜色的（截图）*/
        if (frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            afe_tab_insert(a, arg, 2);
            afe_tab_insert(a, sub, 1);           /* 现在开着的是它 */
            a->browser.tabs[0].locked = true;            /* 直接改，不要提示条 */
            a->browser.tabs[0].color = 4;
            a->browser.tabs[1].color = 1;
            a->browser.tabs[2].color = 6;
        }
    } else if (!strcmp(what, "tabmenu")) {       /* 右键点第一个标签页，再点菜单里的"关闭其他标签页" */
        if (frame == 5 || frame == 6) afe_new_tab(a);
        if (frame == 5) a->test.dump_after = 230;
        if (frame == 100) {
            cui_rect r = a->tabbar.rects[0];
            cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 200) {
            cui_rect r = a->test.row[3];          /* 菜单项"关闭其他标签页"上一帧的矩形 */
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 201) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 202) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "tablock")) {       /* 锁定的标签页里打开文件夹：另开一个标签页 */
        if (frame == 5) a->browser.tabs[0].locked = true;
        if (frame == 8) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            afe_go(a, sub, true);
        }
        if (frame == 14) afe_up(a);              /* 新开的那个没锁：它自己回上一级，不再多开 */
        if (frame == 20) a->browser.tabs[0].locked = false;
        if (frame == 24) afe_switch_tab(a, 0);
        if (frame == 28) {                       /* 解除锁定以后，它自己进去 */
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            afe_go(a, sub, true);
        }
    } else if (!strcmp(what, "tabclose")) {      /* 成批关闭：锁定的不动 */
        if (frame == 5) {
            char sub[AFE_PATH_MAX], home[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            const char *h = getenv("HOME");
            snprintf(home, sizeof home, "%s", h ? h : "/");
            afe_tab_insert(a, arg, 1);           /* [SRC, DST*] */
            a->browser.tabs[1].locked = true;
            afe_tab_insert(a, home, 2);          /* [SRC, DST(锁), home*] */
            afe_tab_insert(a, sub, 3);           /* [SRC, DST(锁), home, sub*] */
        }
        if (frame == 10) afe_close_tabs(a, 2, AFE_CLOSE_LEFT);    /* home 左边的 SRC 关了，锁定的 DST 留着 */
        if (frame == 14) afe_close_tabs(a, 1, AFE_CLOSE_RIGHT);   /* home 右边的 sub 关了 */
        if (frame == 18) afe_close_tabs(a, 0, AFE_CLOSE_OTHERS);  /* 只剩锁定的 DST */
        if (frame == 22) afe_close_tabs(a, 0, AFE_CLOSE_LEFT);    /* 左边什么都没有 */
    } else if (!strcmp(what, "tabdup")) {        /* 复制标签页；挪动标签页时开着的跟着走 */
        if (frame == 5) afe_tab_insert(a, arg, 1);          /* [SRC, DST*] */
        if (frame == 8) afe_duplicate_tab(a, 0);            /* [SRC, SRC*, DST]：复制出来的开在它右边 */
        if (frame == 14) afe_move_tab(a, 1, 2);             /* [SRC, DST, SRC*]：拖的就是开着的那页 */
        if (frame == 20) {                                  /* [SRC*, SRC, DST]：挪别的标签页，开着的只是被挤到旁边 */
            afe_switch_tab(a, 0);
            afe_move_tab(a, 2, 0);
        }
    } else if (!strcmp(what, "tabcolor")) {      /* 给标签页选颜色，走真的路径：右键 → 「颜色…」→ 点色块。两个标签页各来一次 */
        if (frame == 5) { afe_tab_insert(a, arg, 1); a->test.dump_after = 660; }   /* [SRC, DST*] */
        selftest_tab_color_open(ui, a, frame, 100, 0);
        selftest_tab_swatch(ui, a, frame, 300, 5);
        selftest_tab_color_open(ui, a, frame, 400, 1);
        selftest_tab_swatch(ui, a, frame, 600, 2);
    } else if (!strcmp(what, "tabpick")) {       /* 选择框开着的样子（截图）*/
        if (frame == 5) { afe_set_tab_color(a, 0, 3); a->test.dump_after = 270; }
        selftest_tab_color_open(ui, a, frame, 100, 0);
    } else if (!strcmp(what, "tabcoloresc")) {   /* 选择框开着的时候按 Esc：收起来，颜色不动 */
        if (frame == 5) { afe_set_tab_color(a, 0, 4); a->test.dump_after = 320; }
        selftest_tab_color_open(ui, a, frame, 100, 0);
        if (frame == 260 || frame == 261) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 260, 0);
    } else if (!strcmp(what, "tabcolornone")) {  /* 点第一块（无颜色）：把原来涂的颜色擦掉 */
        if (frame == 5) { afe_set_tab_color(a, 0, 4); a->test.dump_after = 360; }
        selftest_tab_color_open(ui, a, frame, 100, 0);
        selftest_tab_swatch(ui, a, frame, 300, 0);
    } else if (!strcmp(what, "tabcolormove")) {  /* 挑到一半前面插进来一个标签页：颜色还涂在原来那个标签页上 */
        if (frame == 5) { afe_tab_insert(a, arg, 1); a->test.dump_after = 460; }   /* [SRC, DST*]：给第二个挑 */
        selftest_tab_color_open(ui, a, frame, 100, 1);
        if (frame == 300) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", a->browser.tabs[0].dir.path);
            afe_tab_insert(a, sub, 0);                      /* [sub*, SRC, DST]：它挪到了第三个 */
        }
        selftest_tab_swatch(ui, a, frame, 400, 2);
    } else if (!strcmp(what, "tabcolorclose")) { /* 挑到一半那个标签页关掉了：选择框收起来，谁也不涂 */
        if (frame == 5) { afe_tab_insert(a, arg, 1); a->test.dump_after = 360; }   /* [SRC, DST*] */
        selftest_tab_color_open(ui, a, frame, 100, 1);
        if (frame == 300) afe_close_tab(a, 1);
    } else if (!strcmp(what, "tabdrop") || !strcmp(what, "tabdropend") || !strcmp(what, "tabdropfile")) {
        /* 把列表第一行（sub 文件夹，tabdropfile 是 a.txt）拖到标签栏上 */
        bool onto_tab = !strcmp(what, "tabdrop"), file = !strcmp(what, "tabdropfile");
        if (frame == 5) { afe_new_tab(a); a->test.dump_after = 230; }   /* [SRC, home*] */
        if (frame == 6) afe_switch_tab(a, 0);
        if (frame == 100) {
            cui_rect r = a->test.row[file];     /* 第一行是 sub，第二行是 a.txt */
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) {
            if (onto_tab) {
                cui_rect r = a->tabbar.rects[0];    /* 压在第一个标签页上：开在它右边 */
                cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
            } else {                             /* 标签栏右边的空白处：开在最后 */
                cui_rect s = a->tabbar.strip;
                cui_input_mouse_move(ui, s.x + s.w - 60, s.y - 16);
            }
        }
        if (frame == 106) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "tabfinderdrop")) { /* 访达拖一个文件夹进来，落在第一个标签页上 */
        if (frame == 5) { afe_new_tab(a); a->test.dump_after = 230; }   /* [SRC, home*] */
        if (frame == 60) {
            static char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);   /* in 是起始文件夹（第一个标签页）；现在开着的是后加的那个 */
            const char *paths[1] = { sub };
            cui_rect r = a->tabbar.rects[0];
            cui_input_file_drop(ui, paths, 1, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
        }
    } else if (!strcmp(what, "tabdropmid")) {    /* 拖着文件夹悬在标签栏上（截图浮层）*/
        if (frame == 5) afe_new_tab(a);
        if (frame == 6) afe_switch_tab(a, 0);
        if (frame == 100) {
            cui_rect r = a->test.row[0];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) {
            cui_rect r = a->tabbar.rects[0];
            cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
        }
    } else return false;
    return true;
}
