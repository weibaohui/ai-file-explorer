#include "internal.h"

/* 收藏夹的管理窗口（ui_bookmarks.c）。bmgr 是只打开看一眼；bmgr-步骤+步骤… 依次做：
 *   open[:n]     打开窗口（先选中第 n 个收藏）
 *   menu         系统菜单栏 →「收藏夹」→「管理收藏夹…」
 *   tabmenu      标签页的右键菜单 →「跳转到收藏的文件夹 ›」→「管理收藏夹…」
 *   side:n       侧栏里第 n 个收藏上右键 →「管理收藏夹…」
 *   pick         点「添加…」。挑哪个文件夹由 AFE_SELFTEST_PICK 给：几个拿 | 隔开，挑一回用一个，- 是这一回取消了
 *   repath       点「更改…」（同上）
 *   row:n        点第 n 个收藏那一行；row2:n 点两下（进那个文件夹）
 *   name:<字>    点进名字那一栏，全选，打字；path:<字> 是路径那一栏；search:<字> 是搜索框
 *   remove / up / down  点那三个按钮；del 按 delete；knext / kprev 按 ↓ / ↑；enter / esc 按回车 / Esc
 *   bs           按一下退格（输入框里正在打字的时候）
 *   close        点「完成」
 * name:、path:、search: 冒号后面没字的，是全选以后按一下退格（把原来的删掉）
 * tabmenu、side:n 各占 290 / 130 帧（要等菜单出来），其余每步 16 帧。
 * 这些步骤会改收藏：书签文件由 AFE_BOOKMARKS_FILE 指到沙盒里，并且只在当前文件夹确实是调用方指定的时才做。
 * 全部做完 30 帧以后打转储（进了别的文件夹也算做完）*/
static void selftest_bmgr(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const char *in) {
    static char steps[16][160];
    static int nsteps, idx, armed;
    static uint64_t at;             /* 当前这一步从哪一帧开始 */
    afe_bmgr *m = &a->bookmarks.manager;
    if (frame == 5) {
        nsteps = idx = armed = 0;
        at = 60;
        const char *p = strchr(what, '-');
        for (const char *s = p ? p + 1 : ""; *s && nsteps < (int)(sizeof steps / sizeof steps[0]); ) {
            const char *plus = strchr(s, '+');
            size_t len = plus ? (size_t)(plus - s) : strlen(s);
            if (len >= sizeof steps[0]) len = sizeof steps[0] - 1;
            memcpy(steps[nsteps], s, len);
            steps[nsteps][len] = 0;
            nsteps++;
            if (!plus) break;
            s = plus + 1;
        }
        if (!nsteps) { snprintf(steps[0], sizeof steps[0], "open"); nsteps = 1; }   /* 光一个 bmgr：打开看一眼 */
        a->test.dump_after = 1000000;                 /* 什么时候打由这里定（转储另外还要等没有要盯的后台任务）*/
    }
    /* 全程自己约着下一帧（同属性那几个场景，见 wakeprops 前面的说明）*/
    cui_request_wakeup(ui, 0.02f);
    bool here = in && *in && !strcmp(afe_active(a)->dir.path, in);
    if (idx >= nsteps || !here) {
        if (!armed) { armed = 1; a->test.dump_after = (int)frame + 30; }
        return;
    }
    const char *st = steps[idx];
    uint64_t t = at;
    if (!strcmp(st, "tabmenu")) {                /* 右键菜单和级联菜单要从一开头就等着它们出来 */
        selftest_tab_jump(ui, a, frame, 0);
        selftest_click_rect(ui, a->test.fav[3], frame, 260);
        if (frame >= 290) { idx++; at = 290; }
        return;
    }
    if (frame < t) return;
    if (!strncmp(st, "side:", 5)) {
        int n = atoi(st + 5);
        cui_rect r = n >= 0 && n < 8 ? m->dbg_side[n] : (cui_rect){0, 0, 0, 0};
        if (frame == t + 1) cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        if (frame == t + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == t + 3) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        selftest_click_rect(ui, m->dbg_side_menu, frame, t + 100);
        if (frame >= t + 130) { idx++; at = t + 130; }
        return;
    }
    if (!strcmp(st, "open")) afe_bmgr_open(a, -1);
    else if (!strncmp(st, "open:", 5)) afe_bmgr_open(a, atoi(st + 5));
    else if (!strcmp(st, "menu")) afe_native_menu_click("收藏夹", "管理收藏夹…");
    else if (!strcmp(st, "pick")) selftest_click_rect(ui, m->dbg_add, frame, t + 2);
    else if (!strcmp(st, "repath")) selftest_click_rect(ui, m->dbg_pick, frame, t + 2);
    else if (!strcmp(st, "remove")) selftest_click_rect(ui, m->dbg_remove, frame, t + 2);
    else if (!strcmp(st, "up")) selftest_click_rect(ui, m->dbg_up, frame, t + 2);
    else if (!strcmp(st, "down")) selftest_click_rect(ui, m->dbg_down, frame, t + 2);
    else if (!strcmp(st, "close")) selftest_click_rect(ui, m->dbg_close, frame, t + 2);
    else if (!strncmp(st, "row:", 4) || !strncmp(st, "row2:", 5)) {
        bool twice = !strncmp(st, "row2:", 5);
        int n = atoi(st + (twice ? 5 : 4));
        cui_rect r = n >= 0 && n < AFE_BOOKMARKS_MAX ? m->dbg_rows[n] : (cui_rect){0, 0, 0, 0};
        selftest_click_rect(ui, r, frame, t + 1);
        if (twice) selftest_click_rect(ui, r, frame, t + 7);
    } else if (!strncmp(st, "name:", 5) || !strncmp(st, "path:", 5) || !strncmp(st, "search:", 7)) {
        /* 点进输入框，全选，打字（打进去的字替掉原来选中的）*/
        cui_rect r = !strncmp(st, "name:", 5) ? m->dbg_name : !strncmp(st, "path:", 5) ? m->dbg_path : m->dbg_search;
        selftest_click_rect(ui, r, frame, t + 1);
        if (frame == t + 6) cui_input_key(ui, CUI_KEY_A, true, CUI_MOD_PRIMARY);
        if (frame == t + 7) cui_input_key(ui, CUI_KEY_A, false, CUI_MOD_PRIMARY);
        if (frame == t + 8) cui_input_key(ui, CUI_KEY_NONE, false, 0);   /* 松开 ⌘：按着它的时候打进去的字不算数 */
        if (*(strchr(st, ':') + 1)) {               /* 冒号后面没字：全选以后按一下退格，把原来的删掉 */
            if (frame == t + 11) cui_input_text(ui, strchr(st, ':') + 1);
        } else {
            if (frame == t + 11) cui_input_key(ui, CUI_KEY_BACKSPACE, true, 0);
            if (frame == t + 12) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
        }
    } else if (!strcmp(st, "del") || !strcmp(st, "bs") || !strcmp(st, "knext") || !strcmp(st, "kprev") ||
               !strcmp(st, "enter") || !strcmp(st, "esc")) {
        cui_key k = !strcmp(st, "del") ? CUI_KEY_DELETE : !strcmp(st, "bs") ? CUI_KEY_BACKSPACE :
                    !strcmp(st, "knext") ? CUI_KEY_DOWN : !strcmp(st, "kprev") ? CUI_KEY_UP :
                    !strcmp(st, "enter") ? CUI_KEY_ENTER : CUI_KEY_ESCAPE;
        if (frame == t + 4) cui_input_key(ui, k, true, 0);
        if (frame == t + 5) cui_input_key(ui, k, false, 0);
    }
    if (frame >= t + 16) { idx++; at = t + 16; }
}

bool selftest_bookmarks(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    const char *in = paths->in;
    bool in_src = paths->in_src;
    /* 收藏夹。只读目录、不动别的文件，但要往收藏里加几项：书签文件由 AFE_BOOKMARKS_FILE 指到沙盒里，
     * 所以这些场景只在起始文件夹确实是调用方指定的（in_src）时才跑。in 是第一个标签页的文件夹，arg 是第二个 */
    if (!strcmp(what, "favmenu")) {          /* 系统菜单栏的「收藏夹」：点一个收藏，开着的标签页就过去 */
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_add(a, arg);
            afe_bookmarks_save(a);
            a->test.dump_after = 260;
        }
        if (frame == 200) afe_native_menu_click("收藏夹", "sub");   /* 点收藏夹里的第一项 */
    } else if (!strcmp(what, "favkey")) {         /* ⌘B：收藏，再按一次取消；侧栏里本来就有的收藏不了 */
        static bool armed = false;
        if (in_src && frame == 5) armed = true;   /* 只在自己的沙盒里按 ⌘B */
        if (armed && (frame == 10 || frame == 40 || frame == 60 || frame == 90))
            cui_input_key(ui, CUI_KEY_B, true, CUI_MOD_PRIMARY);
        if (armed && (frame == 11 || frame == 41 || frame == 61 || frame == 91))
            cui_input_key(ui, CUI_KEY_B, false, CUI_MOD_PRIMARY);
        if (armed && frame == 30) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_go(a, sub, true);
        }
        if (armed && frame == 80) {
            const char *home = getenv("HOME");
            afe_go(a, home ? home : "/", true);
        }
        if (armed && frame == 110) afe_go(a, in, true);
        if (frame == 5) a->test.dump_after = 150;
    } else if (!strcmp(what, "favopen") || !strcmp(what, "favjump") || !strcmp(what, "favclose") ||
               !strcmp(what, "favstay") || !strcmp(what, "favempty") || !strcmp(what, "favjumplock")) {
        /* 标签页的右键菜单 → 鼠标停在「跳转到收藏的文件夹」上，级联菜单就展开了。
         * 两个标签页 [起始文件夹, 个人文件夹*]，右键点的是没开着的第一个：跳转过去以后要切到它 */
        bool empty = !strcmp(what, "favempty");
        if (in_src && frame == 5) {
            if (!empty) {
                char sub[AFE_PATH_MAX];
                snprintf(sub, sizeof sub, "%s/sub", in);
                afe_bookmarks_add(a, sub);
                afe_bookmarks_add(a, arg);
                afe_bookmarks_save(a);
            }
            afe_new_tab(a);
            a->browser.tabs[0].locked = !strcmp(what, "favjumplock");
            a->test.dump_after = 330;
        }
        selftest_tab_jump(ui, a, frame, 0);
        if (!strcmp(what, "favjump") || !strcmp(what, "favjumplock"))
            selftest_click_rect(ui, a->test.fav[1], frame, 260);                             /* 级联菜单的第一项 */
        if (!strcmp(what, "favstay")) selftest_click_rect(ui, a->test.fav[0], frame, 260);   /* 「跳转到」这一项本身 */
        if (!strcmp(what, "favempty")) selftest_click_rect(ui, a->test.fav[2], frame, 260);  /* 「收藏这个文件夹」 */
        if (!strcmp(what, "favclose") && frame == 260) {                                    /* 挪到别的菜单项上 */
            cui_rect r = a->test.row[3];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
    } else if (!strcmp(what, "favmany")) {        /* 收藏得多了，级联菜单里要滚动：滚到底，点最后一项 */
        if (in_src && frame == 5) {
            afe_bookmarks_add(a, in);             /* 起始文件夹自己也收藏了：底下就不列「收藏这个文件夹」*/
            const char *dir = getenv("AFE_SELFTEST_FAV");   /* 里面是 f01、f02……（selftest.sh 建的）*/
            for (int i = 1; i <= 40 && dir; i++) {
                char p[AFE_PATH_MAX];
                snprintf(p, sizeof p, "%s/f%02d", dir, i);
                if (afe_op_is_dir(p)) afe_bookmarks_add(a, p);
            }
            afe_bookmarks_save(a);
            afe_new_tab(a);
            a->test.dump_after = 360;
        }
        selftest_tab_jump(ui, a, frame, 0);
        if (frame == 240) {                                /* 鼠标挪进级联菜单（停在第一项上）*/
            cui_rect r = a->test.fav[1];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 260) cui_input_scroll(ui, 0, -40);     /* 滚到底 */
        selftest_click_rect(ui, a->test.fav[2], frame, 300); /* 最后一项 */
    } else if (!strcmp(what, "favedge")) {        /* 标签页开到右边了：右键菜单贴着窗口右缘，级联菜单改往左展开（截图）*/
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_add(a, arg);
            afe_bookmarks_save(a);
            const char *dir = getenv("AFE_SELFTEST_FAV");
            for (int i = 1; i <= 7 && dir; i++) {         /* 连同起始文件夹一共 8 个标签页 */
                char p[AFE_PATH_MAX];
                snprintf(p, sizeof p, "%s/f%02d", dir, i);
                if (afe_op_is_dir(p)) afe_tab_insert(a, p, -1);
            }
            a->test.dump_after = 330;
        }
        selftest_tab_jump(ui, a, frame, a->browser.count - 1);
    } else if (!strcmp(what, "favmenutoggle")) {  /* 系统菜单栏「收藏夹」里的「收藏当前文件夹」，点两次 */
        if (frame == 5) a->test.dump_after = 440;
        if (frame == 200) afe_native_menu_click("收藏夹", "收藏当前文件夹");
        if (frame == 380) afe_native_menu_click("收藏夹", "取消收藏当前文件夹");
    } else if (!strcmp(what, "favlabels")) {      /* 两个同名的收藏：名字里带上上一级才分得清 */
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, sub);
            snprintf(sub, sizeof sub, "%s/sub", arg);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_add(a, arg);
            afe_bookmarks_save(a);
        }
    } else if (!strncmp(what, "bmgr", 4)) {
        selftest_bmgr(ui, a, what, frame, in);
    } else return false;
    return true;
}
