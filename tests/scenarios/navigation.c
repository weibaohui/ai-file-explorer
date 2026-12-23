#include "internal.h"

#include <errno.h>

static int find_item(const afe_pane *p, const char *name) {
    for (int i = 0; i < p->dir.count; i++)
        if (!strcmp(afe_entry_name(&p->dir, i), name)) return i;
    return -1;
}

bool selftest_navigation(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    const char *in = paths->in;
    bool in_src = paths->in_src;
    /* 前往文件夹。只读目录、不动文件：输入的路径都指到沙盒里（in 是起始文件夹，arg 是第二个）。
     * 每个场景打开对话框、打字、回车，看开出来的标签页对不对 */
    if (!strcmp(what, "gotoabs") || !strcmp(what, "gotospace") || !strcmp(what, "gotoquote") ||
             !strcmp(what, "gotorel") || !strcmp(what, "gotorelname") || !strcmp(what, "gototilde") ||
             !strcmp(what, "gotodot") || !strcmp(what, "gotobad") || !strcmp(what, "gotoempty") || !strcmp(what, "gotofile") ||
             !strcmp(what, "gotohidden") || !strcmp(what, "gotofull") || !strcmp(what, "gotokey") ||
             !strcmp(what, "authdeny") || !strcmp(what, "authdenied") ||
             !strcmp(what, "authretry")) {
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
            else if (!strcmp(what, "authdeny"))       snprintf(text, sizeof text, "%s/auth", in);
            else if (!strcmp(what, "authdenied"))     snprintf(text, sizeof text, "%s/auth", in);
            else if (!strcmp(what, "authretry"))      snprintf(text, sizeof text, "%s/auth", in);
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
        if (in_src && frame == 5 && (!strcmp(what, "authretry") || !strcmp(what, "authdenied")))
            a->test.dump_after = 1000000000;
        static bool auth_armed = false;
        static bool auth_scheduled = false;
        if (frame == 5) auth_scheduled = false;
        if (!strcmp(what, "authretry")) {
            if (frame == 5) auth_armed = false;
            if (!auth_armed && a->dialogs.disk_auth_open) {
                auth_armed = true;
                char path[AFE_PATH_MAX];
                snprintf(path, sizeof path, "%s/auth", in);
                chmod(path, 0755);
                afe_disk_access_retry(a);
            }
        }
        if (!strcmp(what, "authdenied")) {
            if (frame == 5) { auth_armed = false; a->test.dump_after = 1000000000; }
            if (!auth_armed && a->dialogs.disk_auth_open) {
                auth_armed = true;
                afe_disk_access_retry(a);
            }
            if (a->dialogs.disk_auth == AFE_DISK_AUTH_DENIED && !auth_scheduled) {
                auth_scheduled = true;
                a->test.dump_after = (int)frame + 40;
            }
        }
        if (!strcmp(what, "authretry") && a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !auth_scheduled) {
            auth_scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authsettings")) {
        /* EPERM（TCC）分支：直接注入一次 EPERM，再用真的点击走「打开磁盘访问设置」和重试 */
        static int stage = 0;
        static uint64_t click_at = 0;
        static char target[AFE_PATH_MAX];
        if (in_src && frame == 5) {
            stage = 0;
            click_at = 0;
            snprintf(target, sizeof target, "%s/auth", in);
            afe_disk_access_request(a, target, EPERM, AFE_DISK_AUTH_DIR);
            a->test.dump_after = 1000000000;
        }
        if (frame > 5) {
            if (stage == 0 && a->test.disk_auth_settings.w > 0) {
                stage = 1;
                click_at = frame + 2;
            }
            if (stage == 1) {
                selftest_click_rect(ui, a->test.disk_auth_settings, frame, click_at);
                if (a->test.disk_settings_calls > 0) {
                    chmod(target, 0755);
                    stage = 2;
                    click_at = frame + 2;
                }
            } else if (stage == 2) {
                selftest_click_rect(ui, a->test.disk_auth_retry, frame, click_at);
                if (a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED) {
                    stage = 3;
                    a->test.dump_after = (int)frame + 40;
                }
            }
        }
    } else if (!strcmp(what, "authfile")) {
        if (in_src && frame == 5) {
            afe_pane *p = afe_active(a);
            int idx = find_item(p, "authfile");
            a->test.dump_after = 200;
            if (idx >= 0) afe_open_item(a, idx);
        }
    } else if (!strcmp(what, "authfileretry")) {
        static bool opened = false, retried = false, scheduled = false;
        if (in_src && frame == 5) {
            opened = retried = scheduled = false;
            afe_pane *p = afe_active(a);
            int idx = find_item(p, "authfile");
            a->test.dump_after = 1000000000;
            if (idx >= 0) { opened = true; afe_open_item(a, idx); }
        }
        if (opened && !retried && frame > 5 && a->dialogs.disk_auth_open) {
            retried = true;
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/authfile", in);
            chmod(path, 0644);
            afe_disk_access_retry(a);
        }
        if (a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authmulti") || !strcmp(what, "authow")) {
        if (in_src && frame == 5) {
            afe_pane *p = afe_active(a);
            int i1 = find_item(p, "auth1.txt");
            int i2 = find_item(p, "b.txt");
            a->test.dump_after = 220;
            if (i1 >= 0 && i2 >= 0) {
                afe_clear_selection(a);
                afe_select_only(a, i1);
                afe_select_toggle(a, i2);
                if (!strcmp(what, "authmulti")) afe_open_selected(a);
                else afe_open_with_targets(a, p, i1, NULL, "txt");
            }
        }
    } else if (!strcmp(what, "authnormalize")) {
        static bool requested = false, retried = false, scheduled = false;
        if (in_src && frame == 5) {
            requested = retried = scheduled = false;
            a->test.dump_after = 1000000000;
            char p1[AFE_PATH_MAX], raw[AFE_PATH_MAX];
            snprintf(p1, sizeof p1, "%s/auth", in);
            snprintf(raw, sizeof raw, "%s/auth2/../auth2/", in);
            afe_disk_access_request(a, p1, EACCES, AFE_DISK_AUTH_DIR);
            const char *list[] = { raw };
            afe_open_paths_from_system(a, list, 1);
            requested = true;
        }
        if (requested && !retried && frame > 5 && a->dialogs.disk_auth_open) {
            retried = true;
            char p2[AFE_PATH_MAX];
            snprintf(p2, sizeof p2, "%s/auth2", in);
            chmod(p2, 0755);
            afe_disk_access_retry(a);
        }
        if (a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authgone")) {
        static bool armed = false, retried = false, scheduled = false;
        static char target[AFE_PATH_MAX];
        if (frame == 5) {
            armed = retried = scheduled = false;
            snprintf(target, sizeof target, "%s/authgone", arg);
        }
        selftest_goto(ui, a, frame, target);
        if (frame == 5) a->test.dump_after = 1000000000;
        if (a->dialogs.disk_auth_open && !armed) {
            armed = true;
            chmod(target, 0755);
            rmdir(target);
            retried = true;
            afe_disk_access_retry(a);
        }
        if (retried && a->dialogs.disk_auth == AFE_DISK_AUTH_DENIED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authregrant")) {
        if (in_src && frame == 5) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/auth", in);
            afe_disk_access_request(a, path, EACCES, AFE_DISK_AUTH_DIR);
            afe_disk_access_granted(a, path);
            afe_disk_access_request(a, path, EACCES, AFE_DISK_AUTH_DIR);
            a->test.dump_after = 40;
        }
    } else if (!strcmp(what, "authlink")) {
        static bool armed = false, scheduled = false;
        static char target[AFE_PATH_MAX], auth[AFE_PATH_MAX];
        if (frame == 5) {
            armed = scheduled = false;
            snprintf(target, sizeof target, "%s/linkdir", in);
            snprintf(auth, sizeof auth, "%s/auth", in);
        }
        selftest_goto(ui, a, frame, target);
        if (frame == 5) a->test.dump_after = 1000000000;
        if (a->dialogs.disk_auth_open && !armed) {
            armed = true;
            chmod(auth, 0755);
            afe_disk_access_retry(a);
        }
        if (armed && a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authsyslink")) {
        static bool armed = false, scheduled = false;
        static char target[AFE_PATH_MAX], auth[AFE_PATH_MAX];
        if (in_src && frame == 5) {
            armed = scheduled = false;
            snprintf(target, sizeof target, "%s/linkdir", in);
            snprintf(auth, sizeof auth, "%s/auth", in);
            const char *list[] = { target };
            afe_open_paths_from_system(a, list, 1);
            a->test.dump_after = 1000000000;
        }
        if (a->dialogs.disk_auth_open && !armed) {
            armed = true;
            chmod(auth, 0755);
            afe_disk_access_retry(a);
        }
        if (armed && a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authlinknofail")) {
        static bool armed = false, scheduled = false;
        static char target[AFE_PATH_MAX], auth[AFE_PATH_MAX];
        if (frame == 5) {
            armed = scheduled = false;
            snprintf(target, sizeof target, "%s/linkdir", in);
            snprintf(auth, sizeof auth, "%s/auth", in);
        }
        selftest_goto(ui, a, frame, target);
        if (frame == 5) a->test.dump_after = 1000000000;
        if (a->dialogs.disk_auth_open && !armed) {
            armed = true;
            chmod(auth, 0755);
            a->test.fail_load_jobs = 1;
            afe_disk_access_retry(a);
        }
        if (armed && a->dialogs.disk_auth == AFE_DISK_AUTH_DENIED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authfilelink")) {
        static bool armed = false, scheduled = false;
        static char target[AFE_PATH_MAX], auth[AFE_PATH_MAX];
        if (frame == 5) {
            armed = scheduled = false;
            snprintf(target, sizeof target, "%s/linkfile", in);
            snprintf(auth, sizeof auth, "%s/auth", in);
        }
        selftest_goto(ui, a, frame, target);
        if (frame == 5) a->test.dump_after = 1000000000;
        if (a->dialogs.disk_auth_open && !armed) {
            armed = true;
            chmod(auth, 0755);
            afe_disk_access_retry(a);
        }
        if (armed && a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 60;
        }
    } else if (!strcmp(what, "authcapacity")) {
        if (in_src && frame == 5) {
            char target[AFE_PATH_MAX];
            snprintf(target, sizeof target, "%s/auth", in);
            afe_disk_access_request(a, target, EACCES, AFE_DISK_AUTH_DIR);
            for (int i = 0; i < AFE_MAX_TABS - 1; i++) afe_tab_insert(a, in, -1);
            const char *list[] = { target };
            afe_open_paths_from_system(a, list, 1);
            a->test.dump_after = 260;
        }
    } else if (!strcmp(what, "authcapacitygoto")) {
        static char target[AFE_PATH_MAX];
        if (in_src && frame == 5) {
            snprintf(target, sizeof target, "%s/auth", in);
            afe_disk_access_request(a, target, EACCES, AFE_DISK_AUTH_DIR);
            for (int i = 0; i < AFE_MAX_TABS - 1; i++) afe_tab_insert(a, in, -1);
        }
        selftest_goto(ui, a, frame, target);
        if (frame == 5) a->test.dump_after = 400;
    } else if (!strcmp(what, "authnofail")) {
        if (in_src && frame == 5) {
            char target[AFE_PATH_MAX], auth[AFE_PATH_MAX];
            snprintf(target, sizeof target, "%s/auth", in);
            snprintf(auth, sizeof auth, "%s/auth", in);
            afe_disk_access_request(a, target, EACCES, AFE_DISK_AUTH_DIR);
            chmod(auth, 0755);
            a->test.fail_load_jobs = 1;
            afe_disk_access_retry(a);
            a->test.dump_after = 100;
        }
    } else if (!strcmp(what, "authlocknofail")) {
        if (in_src && frame == 5) {
            char target[AFE_PATH_MAX], auth[AFE_PATH_MAX];
            snprintf(target, sizeof target, "%s/auth", in);
            snprintf(auth, sizeof auth, "%s/auth", in);
            afe_disk_access_request(a, target, EACCES, AFE_DISK_AUTH_DIR);
            afe_active(a)->locked = true;
            chmod(auth, 0755);
            a->test.fail_load_jobs = 1;
            afe_disk_access_retry(a);
            a->test.dump_after = 100;
        }
    } else if (!strcmp(what, "authowretry")) {
        static bool opened = false, retried = false, scheduled = false;
        if (in_src && frame == 5) {
            opened = retried = scheduled = false;
            afe_pane *p = afe_active(a);
            int i1 = find_item(p, "auth1.txt");
            int i2 = find_item(p, "b.txt");
            a->test.dump_after = 1000000000;
            if (i1 >= 0 && i2 >= 0) {
                afe_clear_selection(a);
                afe_select_only(a, i1);
                afe_select_toggle(a, i2);
                afe_open_with_targets(a, p, i1, "TestEditor", "txt");
                opened = true;
            }
        }
        if (opened && !retried && frame > 5 && a->dialogs.disk_auth_open) {
            retried = true;
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/auth1.txt", in);
            chmod(path, 0644);
            afe_disk_access_retry(a);
        }
        if (opened && a->dialogs.disk_auth == AFE_DISK_AUTH_GRANTED && !scheduled) {
            scheduled = true;
            a->test.dump_after = (int)frame + 40;
        }
    } else if (!strcmp(what, "authlong")) {
        static char target[AFE_PATH_MAX];
        static int stage = 0;
        static uint64_t click_at = 0;
        if (in_src && frame == 5) {
            snprintf(target, sizeof target, "%s/", in);
            size_t n = strlen(target);
            for (int i = 0; i < 230; i++) target[n + i] = 'a';
            target[n + 230] = 0;
            stage = 0;
            click_at = 0;
            a->test.dump_after = 1000000000;
            afe_disk_access_request(a, target, EACCES, AFE_DISK_AUTH_DIR);
        }
        if (frame > 5) {
            if (stage == 0 && a->test.disk_auth_copy.w > 0) {
                stage = 1;
                click_at = frame + 2;
            }
            if (stage == 1) {
                selftest_click_rect(ui, a->test.disk_auth_copy, frame, click_at);
                if (frame >= click_at + 4) {
                    stage = 2;
                    a->test.dump_after = (int)frame + 20;
                }
            }
        }
    } else if (!strcmp(what, "pathmenu") || !strcmp(what, "pathmenulook") || !strcmp(what, "pathmenuback") ||
               !strcmp(what, "pathmenuhidden") || !strcmp(what, "pathmenuonly") || !strcmp(what, "pathmenukey") ||
               !strcmp(what, "pathmenuesc") || !strcmp(what, "pathmenuperm") || !strcmp(what, "pathmenuroot") ||
               !strcmp(what, "pathmenulonglook") || !strcmp(what, "pathmenulongkey") ||
               !strcmp(what, "pathmenulongkeylook") || !strcmp(what, "pathmenulongwheel") ||
               !strcmp(what, "pathmenulongclip")) {
        /* 路径栏分隔箭头的同级菜单。夹具由 selftest.sh 造好，起点和看点：
         *   pathmenu、look、back、key 从 $SRC/menu/bravo 起步，先开「显示隐藏文件」：
         *     点开「menu」段后面那枚箭头，菜单里 .secret、alpha、bravo 三项，bravo（第 3 项）打着勾
         *   pathmenuhidden 同一夹具但保持隐藏开关关着：只有 alpha、bravo 两项（隐藏的 .secret 不列）
         *   pathmenuonly 从 $SRC/solo/inside 起步：上一级里只有一个文件夹和一个文件，菜单只列前者
         *   pathmenuperm 从 $SRC/noperm/x 起步：上一级没有读权限，菜单给空态
         *   pathmenuroot 从 /Users 起步：根卷那枚箭头列根目录下的文件夹，谁也不打勾
         *   pathmenulonglook、key、keylook、wheel、clip 从 $SRC/longmenu/long12 起步：28 项放不进窗口，
         *     菜单长到窗口边距以内并在面板里滚动；key 从末尾把 long28 滚进视野再回车跳过去，
         *     keylook 只看键盘滚到 long28，wheel 用滚轮滚到底，clip 点面板下沿外不选中溢出的行
         * look 只开着看（转储在菜单开着的时候打，截图给肉眼核勾）；menu/…/key 各走一条真的跳转 */
        static int sep_seg = -2;                 /* 要点开的箭头在第几段后面（夹具段名在路径里只出现一次） */
        const char *want = !strcmp(what, "pathmenuperm") ? "noperm"
                         : !strcmp(what, "pathmenuonly") ? "solo"
                         : !strcmp(what, "pathmenuroot") ? "Macintosh HD"
                         : !strncmp(what, "pathmenulong", 12) ? "longmenu" : "menu";
        bool show_all = !strcmp(what, "pathmenu") || !strcmp(what, "pathmenulook") ||
                        !strcmp(what, "pathmenuback") || !strcmp(what, "pathmenukey");
        if (frame == 5) {
            sep_seg = -2;
            afe_pane *p = afe_active(a);
            p->show_hidden = show_all;           /* 工具栏那只眼睛做的事：按场景的要求拨隐藏开关 */
            afe_refresh_view(a);
            a->test.dump_after = !strcmp(what, "pathmenuesc") ? 200
                               : !strcmp(what, "pathmenuback") ? 220 : 160;   /* 转储在场景代码之前打：后退要赶在它前头 */
        }
        if (sep_seg == -2) {
            char sg[32][96];
            int sn = afe_path_segments(afe_active(a)->dir.path, sg, 32);
            for (int i = 0; i + 1 < sn; i++)
                if (!strcmp(sg[i], want)) { sep_seg = i; break; }
            if (sep_seg == -2) sep_seg = -1;                 /* 路径里没有那段：这步作废，别点别的 */
        }
        if (sep_seg >= 0 && a->test.pathsep[sep_seg].w > 0)
            selftest_click_rect(ui, a->test.pathsep[sep_seg], frame, 100);
        if ((!strcmp(what, "pathmenu") || !strcmp(what, "pathmenuback")) && a->test.pathitem[1].w > 0)
            selftest_click_rect(ui, a->test.pathitem[1], frame, 140);    /* 菜单第二项 alpha（开隐藏后 .secret 排第一） */
        if (!strcmp(what, "pathmenukey")) {                  /* 菜单刚开时谁也没高亮：↓↓ 移到 alpha，回车也算数 */
            if (frame == 120 || frame == 122) cui_input_key(ui, CUI_KEY_DOWN, true, 0);
            if (frame == 121 || frame == 123) cui_input_key(ui, CUI_KEY_DOWN, false, 0);
            if (frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
            if (frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
        }
        if (!strcmp(what, "pathmenulongkey") || !strcmp(what, "pathmenulongkeylook")) {
            /* 指针起初停在 long03 附近：↑↑↑ 绕到最后一项 long28，并把它滚进视野 */
            if (frame == 120 || frame == 122 || frame == 124) cui_input_key(ui, CUI_KEY_UP, true, 0);
            if (frame == 121 || frame == 123 || frame == 125) cui_input_key(ui, CUI_KEY_UP, false, 0);
        }
        if (!strcmp(what, "pathmenulongkey")) {
            if (frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
            if (frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
        }
        if (!strcmp(what, "pathmenulongwheel")) {
            if (frame == 120 && a->test.pathmenu_panel.w > 0)
                cui_input_mouse_move(ui, a->test.pathmenu_panel.x + 40, a->test.pathmenu_panel.y + 100);
            if (frame == 125) cui_input_scroll(ui, 0, -10000);   /* 滚轮一直滚到菜单底 */
        }
        if (!strcmp(what, "pathmenulongclip") && frame >= 130 && frame <= 132 && a->test.pathmenu_panel.w > 0) {
            float x = a->test.pathmenu_panel.x + 40;
            float y = a->test.pathmenu_panel.y + a->test.pathmenu_panel.h + 4;   /* 面板下沿外、窗口内 */
            if (frame == 130) cui_input_mouse_move(ui, x, y);
            if (frame == 131) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 132) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        }
        if (!strcmp(what, "pathmenuesc") && frame == 140) cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
        if (!strcmp(what, "pathmenuesc") && frame == 141) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
        if (!strcmp(what, "pathmenuback") && frame == 160) afe_back(a);  /* 跳过去再后退：回来（转储另等到 220） */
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
    } else if (!strcmp(what, "nmenuglobal")) {    /* 全局搜索框开着：同一套模态门禁 */
        if (frame == 5) { afe_global_search_open(a); a->test.dump_after = 120; }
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
