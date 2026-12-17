#include "internal.h"

/* 起始文件夹的上一级（$SANDBOX）。夹具放在这里，不放进正在被监听的 $SRC：
 * 在 $SRC 里新建目录会触发重扫，把刚打开的右键菜单关掉 */
static bool parent_dir(const char *path, char *out, size_t cap) {
    if (!path) return false;
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    while (n > 0 && path[n - 1] != '/') n--;
    while (n > 1 && path[n - 1] == '/') n--;
    if (n == 0 || n >= cap) return false;
    memcpy(out, path, n);
    out[n] = 0;
    return true;
}

bool selftest_openwith(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *in = paths->in;
    bool in_src = paths->in_src;
    if (!strcmp(what, "owextlong")) {
        /* 26 / 27 个字符的扩展名：open.<ext> 的键连同 NUL 分别是 32 / 33 字节，
         * 设置键要放得下（上限 27 个字符），不能保存失败或者被截断 */
        if (in_src && frame == 5) {
            a->test.dump_after = 100;
            afe_open_rule_set(a, "aaaaaaaaaaaaaaaaaaaaaaaaaa", "/System/Applications/TextEdit.app");
            afe_open_rule_set(a, "bbbbbbbbbbbbbbbbbbbbbbbbbbb", "/System/Applications/TextEdit.app");
        }
        return true;
    }
    if (!strncmp(what, "ow", 2)) {
        /* 打开方式（openwith.c）。自测里启动命令只记下参数（SET args0 / args1），不会真的去开应用。
         *   owmenu            右键 →「打开方式」：列表的样子（截图）。owpick / owpicklast 点头一行 / 最后一行
         *   owalways          按住 ⌥ 点头一行：设成这种文件的默认
         *   owreset           设过规则的：列表里多一项「恢复系统默认」，点它
         *   owother           「其他应用…」：打开设置框，扩展名先填好。owesc：Esc 只收起级联菜单
         *   owfolder(alt)     文件夹的「打开方式」（按着 ⌥ 点也不会设规则）。owunknown 系统不认识的扩展名
         *   owmany            选了三项（两个 .txt、一个 .jpg），右键其中一项 →「打开方式」：同扩展名的几项一起打开
         *   owedge / owgrid   贴着窗口右缘的、图标视图里的级联菜单（截图）
         *   owrule / owdefault  双击打开：设过规则的用规则里的应用，没设过的交给系统默认的。owmulti 选了几项一起打开
         *   owiconmiss        规则里的应用目录读不了：菜单项在、退回占位图标，其他应用照常加载
         *   owiconcache       换上另一类文件的规则重新打开菜单：同一个应用图标不重复解码
         *   owset*            设置框里那一栏：加一条、删一条、改已有的、写错了的提示、样子（截图）*/
        afe_pane *op = afe_active(a);
        static uint64_t t0 = 0;                      /* 设置框里那一栏画出来是第几帧：后面的动作从它起算 */
        static uint64_t cache_t = 0;                 /* owiconcache：第一遍图标就绪以后，后面的动作从它起算 */
        static int cache_stage = 0;
        bool alt = !strcmp(what, "owalways") || !strcmp(what, "owfolderalt");
        bool folder = !strncmp(what, "owfolder", 8), unknown = !strcmp(what, "owunknown");
        bool cache = !strcmp(what, "owiconcache");
        bool last = !strcmp(what, "owpicklast"), reset = !strcmp(what, "owreset");
            bool other = !strcmp(what, "owother"), esc = !strcmp(what, "owesc"), stay = !strcmp(what, "owstay");
        bool set = !strncmp(what, "owset", 5), add = !strcmp(what, "owsetadd"), bad = !strcmp(what, "owseterr");
        int row = folder ? 0 : unknown ? 2 : 1;      /* sub / a.zzqq / a.txt */
        if (in_src && frame == 5) {
            a->test.dump_after = 420;
            t0 = 0;
            cache_t = 0;
            cache_stage = 0;
            if (cache) {
                afe_open_rule_set(a, "txt", "/System/Applications/TextEdit.app");
                afe_open_rule_set(a, "sh", "/System/Applications/TextEdit.app");
                a->test.dump_after = 900;
            }
            if (!strcmp(what, "owiconmiss")) {
                static char denied[AFE_PATH_MAX];
                char sandbox[AFE_PATH_MAX];
                if (!parent_dir(in, sandbox, sizeof sandbox)) return false;
                snprintf(denied, sizeof denied, "%s/afe-openwith-denied.app", sandbox);
                if (mkdir(denied, 0755) != 0) return false;
                if (chmod(denied, 0000) != 0) return false;
                if (access(denied, R_OK | X_OK) == 0) {
                    chmod(denied, 0755);
                    rmdir(denied);
                    return false;
                }
                afe_open_rule_set(a, "txt", denied);
            }
            if (unknown) {                           /* 系统不认识的扩展名：现建一个文件 */
                char f[AFE_PATH_MAX];
                snprintf(f, sizeof f, "%s/a.zzqq", in);
                FILE *fp = fopen(f, "w");
                if (fp) { fputc('z', fp); fclose(fp); }
                afe_reload(a);
                a->test.dump_after = 560;
            }
            if (!strcmp(what, "owrule") || !strcmp(what, "owmulti") || reset)
                afe_open_rule_set(a, "txt", "/System/Applications/TextEdit.app");
            if (!strcmp(what, "owrule")) afe_open_item(a, op->dir.view[1]);       /* a.txt */
            if (!strcmp(what, "owdefault")) afe_open_item(a, op->dir.view[2]);    /* b.txt */
            if (!strcmp(what, "owmulti") || !strcmp(what, "owmany")) {   /* a.txt、b.txt、照片.jpg */
                static const char *const names[] = { "a.txt", "b.txt", "照片.jpg" };
                for (int k = 0; k < 3; k++)
                    for (int i = 0; i < op->dir.count; i++)
                        if (!strcmp(afe_entry_name(&op->dir, i), names[k])) { afe_select_toggle(a, i); break; }
                if (!strcmp(what, "owmulti")) afe_open_selected(a);
            }
            if (set) {
                afe_settings_open_tab(a, AFE_SET_TAB_OPENWITH);
                a->test.dump_after = 640;
                if (!strcmp(what, "owsetremove") || !strcmp(what, "owsetedit"))
                    afe_open_rule_set(a, "md", "/System/Applications/TextEdit.app");
                if (!strcmp(what, "owsetremove")) afe_open_rule_set(a, "txt", "/System/Applications/Preview.app");
                if (!strcmp(what, "owsetlook")) {    /* 几条规则的样子：有一条指向已经不在了的应用 */
                    afe_open_rule_set(a, "txt", "/System/Applications/TextEdit.app");
                    afe_open_rule_set(a, "md", "/System/Applications/TextEdit.app");
                    afe_open_rule_set(a, "png", "/System/Applications/Preview.app");
                    afe_open_rule_set(a, "c", "/no/such/App.app");
                }
            }
        }
        if (!strcmp(what, "owiconmiss") && frame == (uint64_t)a->test.dump_after) {
            static char denied[AFE_PATH_MAX];
            char sandbox[AFE_PATH_MAX];
            if (parent_dir(in, sandbox, sizeof sandbox)) {
                snprintf(denied, sizeof denied, "%s/afe-openwith-denied.app", sandbox);
                chmod(denied, 0755);
                rmdir(denied);
            }
        }
        if (!set) {
            /* 第 100 帧在那一行上右键，第 200 帧把鼠标挪到「打开方式」上，级联菜单展开；第 320 帧动手。
             * owedge 贴着窗口右缘右键（菜单和级联都放不下右边，得往左展开）；owgrid 在图标视图里 */
            bool edge = !strcmp(what, "owedge"), grid = !strcmp(what, "owgrid");
            cui_rect r = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){ 0, 0, 0, 0 };
            if (grid) {                               /* 图标视图：a.txt 的格子（视图里的第 1 项）*/
                cui_push_id_int(ui, 1);
                r = cui_get_rect(ui, cui_make_id(ui, "cell"));
                cui_pop_id(ui);
                if (frame == 5) afe_set_view(a, AFE_VIEW_GRID);
            } else {
                r.y += (float)row * AFE_ROW_H;
            }
            if (frame == 100) cui_input_mouse_move(ui, edge ? r.x + r.w - 24.0f : r.x + r.w * 0.5f, r.y + r.h * 0.5f);
            if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
            if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
            if (frame == 200) {
                cui_rect o = a->test.ow_row;
                cui_input_mouse_move(ui, o.x + o.w * 0.5f, o.y + o.h * 0.5f);
            }
            if (alt && frame >= 300 && frame <= 322) cui_input_key(ui, CUI_KEY_NONE, false, CUI_MOD_ALT);
            /* 头一行（「打开」会用的那个应用）：owpick，和按住 ⌥ 的、文件夹的、多选的那几个场景都点它 */
            if (!strcmp(what, "owpick") || alt || folder || !strcmp(what, "owmany"))
                selftest_click_rect(ui, a->test.ow[0].rect, frame, 320);
            if (last) {
                int k = a->test.ow_count < 12 ? a->test.ow_count - 1 : 11;
                if (k >= 0) selftest_click_rect(ui, a->test.ow[k].rect, frame, 320);
            }
            if (reset) selftest_click_rect(ui, a->test.ow_reset, frame, 320);
            if (other) selftest_click_rect(ui, a->test.ow_other, frame, 320);
            /* 「打开方式」这一项本身点一下：菜单和级联菜单都不收起（鼠标一直停在它上面）*/
            if (stay && (frame == 321 || frame == 322)) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, frame == 321);
            if (esc && (frame == 320 || frame == 321)) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 320, 0);
            /* 只看样子的场景等图标回来就收尾；要点行号的场景不动定时器，免得提前收尾漏掉点击 */
            bool passive = !strcmp(what, "owmenu") || !strcmp(what, "owedge") || !strcmp(what, "owgrid");
            if (frame > 120 && a->test.ow_textedit_icon && a->ow.icon_loaded > 0 &&
                passive && (uint64_t)a->test.dump_after > frame + 20)
                a->test.dump_after = frame + 20;
            if (cache) {
                /* 第一遍：右键 a.txt（规则指向文本编辑），等图标贴好。Esc 收掉级联和右键菜单，
                 * 再右键 script.sh（另一条规则也指向文本编辑）重新打开，同一个应用路径不该再解码 */
                if (cache_stage == 0 && frame > 220 && a->test.ow_textedit_icon &&
                    a->test.ow_textedit_paint && a->ow.icon_loaded > 0) {
                    cache_t = frame + 10;
                    cache_stage = 1;
                }
                if (cache_stage == 1) {
                    if (frame == cache_t || frame == cache_t + 20) cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
                    if (frame == cache_t + 1 || frame == cache_t + 21) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
                    if (frame == cache_t + 60) {
                        cui_rect rr = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){ 0, 0, 0, 0 };
                        rr.y += 4.0f * AFE_ROW_H;      /* sub、a.txt、b.txt、link、script.sh */
                        cui_input_mouse_move(ui, rr.x + rr.w * 0.5f, rr.y + rr.h * 0.5f);
                    }
                    if (frame == cache_t + 61) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
                    if (frame == cache_t + 62) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
                    if (frame == cache_t + 100) {
                        cui_rect o = a->test.ow_row;
                        cui_input_mouse_move(ui, o.x + o.w * 0.5f, o.y + o.h * 0.5f);
                    }
                    if (frame > cache_t + 105 && a->test.ow_textedit_icon && a->test.ow_textedit_paint &&
                        a->test.ow_textedit_loads == 1) {
                        cache_stage = 2;
                        if ((uint64_t)a->test.dump_after > frame + 40)
                            a->test.dump_after = (int)(frame + 40);
                    }
                }
            }
        } else if (in_src && t0 == 0 && frame >= 100 && a->test.ow_add[2].h > 0 && a->ow.installed_count > 0) {
            /* 对话框淡入以后那一栏才有矩形，从这一帧起排后面的动作。还得等应用列表真的从后台问回来：
             * 按钮不等列表就画出来了，机器特别忙时列表要到几百帧以后才回来——列表还没回来就在下拉框里
             * 按 ↓ 和回车，什么也选不上，「添加」加不进去（installed_count 是列表回来时才有的）*/
            t0 = frame;
        }
        if (set && t0) {
            uint64_t t = t0;
            /* owsetadd：写扩展名 → 点开下拉框 → ↓ 高亮第一项 → 回车选中 → 点「添加」。
             * owseterr：什么都不写就点「添加」是一种提示；写了带空格的扩展名、选了应用再点是另一种；
             * 退格删干净、改写成 .TXT（规范成小写的 txt），选过的应用还留着，这次加得进去 */
            if (bad) selftest_click_rect(ui, a->test.ow_add[2], frame, t + 2);
            if (add || bad) selftest_click_rect(ui, a->test.ow_add[0], frame, t + 10);
            if (add && frame == t + 12) cui_input_text(ui, "md");
            if (bad && frame == t + 20) cui_input_text(ui, "a b");
            if (add || bad) selftest_click_rect(ui, a->test.ow_add[1], frame, add ? t + 20 : t + 30);
            uint64_t kd = add ? t + 40 : t + 50;              /* ↓ 高亮第一项 */
            uint64_t ke = kd + 5;                             /* 回车选中 */
            if (frame == kd || frame == kd + 1) cui_input_key(ui, CUI_KEY_DOWN, frame == kd, 0);
            if (frame == ke || frame == ke + 1) cui_input_key(ui, CUI_KEY_ENTER, frame == ke, 0);
            if (add || bad) selftest_click_rect(ui, a->test.ow_add[2], frame, add ? t + 60 : t + 65);
            if (bad) {
                /* 选完应用，键盘焦点回到了下拉框上：改扩展名之前先再点一下输入框 */
                selftest_click_rect(ui, a->test.ow_add[0], frame, t + 72);
                if (frame >= t + 78 && frame <= t + 80) cui_input_key(ui, CUI_KEY_BACKSPACE, true, 0);
                if (frame == t + 81) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
                if (frame == t + 88) cui_input_text(ui, ".TXT");
                selftest_click_rect(ui, a->test.ow_add[2], frame, t + 98);
            }
            /* owsetedit：规则里已有的扩展名，下拉框先对到规则里的应用上 */
            if (!strcmp(what, "owsetedit")) {
                selftest_click_rect(ui, a->test.ow_add[0], frame, t + 10);
                if (frame == t + 20) cui_input_text(ui, "md");
            }
            if (!strcmp(what, "owsetremove")) selftest_click_rect(ui, a->test.ow_rm[0], frame, t + 10);
        }
    } else return false;
    return true;
}
