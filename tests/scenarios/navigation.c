#include "internal.h"

bool selftest_navigation(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    const char *in = paths->in;
    bool in_src = paths->in_src;
    /* 前往文件夹。只读目录、不动文件：输入的路径都指到沙盒里（in 是起始文件夹，arg 是第二个）。
     * 每个场景打开对话框、打字、回车，看开出来的标签页对不对 */
    if (!strcmp(what, "gotoabs") || !strcmp(what, "gotospace") || !strcmp(what, "gotoquote") ||
             !strcmp(what, "gotorel") || !strcmp(what, "gotorelname") || !strcmp(what, "gototilde") ||
             !strcmp(what, "gotodot") || !strcmp(what, "gotobad") || !strcmp(what, "gotoempty") || !strcmp(what, "gotofile") ||
             !strcmp(what, "gotohidden") || !strcmp(what, "gotofull") || !strcmp(what, "gotokey")) {
        static char text[AFE_PATH_MAX + 16];
        static bool armed = false;
        if (in_src && frame == 5) armed = true;      /* 开满标签页之后当前目录就不是起始文件夹了，先把许可记下来 */
        if (in_src && frame == 5) {
            if (!strcmp(what, "gotoabs"))            snprintf(text, sizeof text, "%s/", arg);
            else if (!strcmp(what, "gotospace"))      snprintf(text, sizeof text, "  %s  ", arg);
            else if (!strcmp(what, "gotoquote"))      snprintf(text, sizeof text, "\"%s\"", arg);
            else if (!strcmp(what, "gotorel"))        snprintf(text, sizeof text, "./sub/../sub/");
            else if (!strcmp(what, "gotorelname"))    snprintf(text, sizeof text, "sub");
            else if (!strcmp(what, "gotodot"))         snprintf(text, sizeof text, "./.hid");
            else if (!strcmp(what, "gototilde"))      snprintf(text, sizeof text, "~");
            else if (!strcmp(what, "gotobad"))        snprintf(text, sizeof text, "/no/such/dir/");
            else if (!strcmp(what, "gotofile"))       snprintf(text, sizeof text, "%s/a.txt", in);
            else if (!strcmp(what, "gotohidden"))     snprintf(text, sizeof text, "%s/.hid/.secret", in);
            else if (!strcmp(what, "gotofull"))       snprintf(text, sizeof text, "%s", arg);
            else                                     text[0] = 0;
        }
        if (in_src && frame == 5 && !strcmp(what, "gotofull"))
            for (int i = 0; i < AFE_MAX_TABS - 1; i++) afe_tab_insert(a, arg, -1);   /* 把标签页开满 */
        if (frame == 5 && !strcmp(what, "gotokey")) { /* 用 ⌘⇧G 打开，不走函数 */
            cui_input_key(ui, CUI_KEY_G, true, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
            a->test.dump_after = 220;
            snprintf(text, sizeof text, "%s", arg);
        }
        if (frame == 6 && !strcmp(what, "gotokey")) cui_input_key(ui, CUI_KEY_G, false, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
        if (frame == 7 && !strcmp(what, "gotokey")) cui_input_key(ui, CUI_KEY_NONE, false, 0);   /* 松开 ⌘⇧，不然打进去的字被当成快捷键 */
        if (!strcmp(what, "gotokey")) {
            if (frame == 100) cui_input_text(ui, text);
            if (frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
            if (frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
        } else {
            selftest_goto(ui, a, frame, armed ? text : "");
        }
    } else if (!strcmp(what, "gotodotdot")) {     /* 在起始文件夹的 sub 里输入 ..：开的是上一级 */
        static bool armed = false;
        if (in_src && frame == 5) {                /* 进了 sub 以后当前目录就不是起始文件夹了，先把许可记下来 */
            armed = true;
            a->test.dump_after = 220;
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_go(a, sub, true);
        }
        if (armed && frame == 8) afe_goto_open(a);
        if (armed && frame == 100) cui_input_text(ui, "..");
        if (armed && frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
        if (armed && frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
    } else if (!strcmp(what, "gotolook")) {       /* 对话框刚打开、还没输入的样子（截图）*/
        if (frame == 5) afe_goto_open(a);
    } else if (!strcmp(what, "gomenu")) {         /* 系统菜单「前往」里的「前往文件夹…」*/
        if (frame == 5) a->test.dump_after = 200;
        if (frame == 100) afe_native_menu_click("前往", "前往文件夹…");
    } else if (!strcmp(what, "nmenu")) {          /* 系统菜单栏里的内容（什么都没选、什么都没拷贝）*/
        if (frame == 5) a->test.dump_after = 120;
    } else if (!strcmp(what, "nmenustate")) {     /* 全选、拷贝以后：编辑里的几项能点了 */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); a->test.dump_after = 120; }
    } else if (!strcmp(what, "nmenudialog")) {    /* 设置框开着：应用自己的菜单项都灰了 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 120; }
    } else if (!strcmp(what, "nmenuact")) {       /* 在系统菜单里选两项：新建标签页、换成图标视图 */
        if (frame == 5) a->test.dump_after = 200;
        if (frame == 60) afe_native_menu_click("文件", "新建标签页");
        if (frame == 90) afe_native_menu_click("显示", "图标视图");
    } else if (!strcmp(what, "nkey")) {           /* ⌘W 归系统菜单，⌘T 归 CUI 的窗口视图：各只处理一次 */
        if (in_src && frame == 5) { afe_tab_insert(a, arg, 1); a->test.dump_after = 200; }   /* [起始文件夹, 第二个*] */
        if (frame == 60) a->test.key[0] = afe_native_test_key("w", 1);                    /* 关掉开着的第二个 */
        if (frame == 62) cui_input_key(ui, CUI_KEY_NONE, false, 0);                       /* 松开 ⌘ */
        if (frame == 120) a->test.key[1] = afe_native_test_key("t", 1);                   /* 新开一张，在最后 */
        if (frame == 122) cui_input_key(ui, CUI_KEY_NONE, false, 0);
    } else if (!strcmp(what, "nkeyclose")) {      /* 只剩一张标签页时按 ⌘W：关窗口（程序退出，截不到图）*/
        if (frame == 60) a->test.key[0] = afe_native_test_key("w", 1);
    } else return false;
    return true;
}
