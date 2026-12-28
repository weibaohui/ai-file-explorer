#include "internal.h"
#include "../../src/extensions.h"

#include "../../src/ai/ai_internal.h"

/* 自测：AI 智能重命名的一串动作。场景名是 airename-<动作>+<动作>+…，每个动作等上一步的效果出来了再做：
 *   sel        选中当前文件夹里的全部项目
 *   selone:<名字>  只选中叫这个名字的那一项（别的都去掉）
 *   begin      直接建任务（同右键菜单里选了「智能重命名…」）
 *   menu       走真的路：右键第一行 → 鼠标停到「AI 智能操作」上 → 点级联菜单里的「智能重命名…」
 *   menuset    同上，点的是级联菜单里的「AI 设置…」（设置框打开，切到 AI 那一栏）
 *   start      点「开始分析」
 *   confirm    等方案出来以后点「确认重命名」
 *   undo       等做完以后点「撤销改名」
 *   stop       改名进行中、已经改了至少一项的时候点「叫停」（配 AFE_TEST_AI_EXEC_DELAY 把改名拖慢）
 *   cancel     分析进行中点「取消」（配会拖时间的假模型 mock-slow）
 *   deselect   方案出来以后去掉头一行的勾
 *   edit       方案出来以后点进头一行的新名字，全选，换成「手改的名字」（扩展名不动）
 *   editat     同上，改的是 AFE_AI_TEST_EDIT 写的那几项（"第几行:新名字"，几项之间用 + 隔开）；直接调函数，不走输入框
 *   reset      点「重置」
 *   text       开始分析以前勾上「附带文本文件的开头」
 *   images     开始分析以前勾上「附带图片内容」
 *   novision   开始分析以前：把设置里的 ai.vision 关掉（配 images：勾了看图又把「支持图片输入」关了，一张图都不该发）
 *   symdir:<名字>  方案出来以后、确认以前：在这个文件夹里放一个叫这个名字的替身，指到文件夹外面（配 mock-organize：
 *              目标文件夹成了替身，确认以后该核对出来，什么都不能挪）
 *   swap       方案出来以后、确认以前：把头一个文件的内容改掉（像别的程序动过它）。确认以后这一项该被跳过
 *   taken      方案出来以后、确认以前：在文件夹里放一个同名的文件。确认以后该停下来回到方案，什么也不改
 *   orig       改完以后：在文件夹里放一个文件，占着头一项原来的名字（配 undo：这一项该撤销不成，也不盖掉它）
 *   origlast   改完以后：在文件夹里放一个文件，占着最后一项原来的名字（撤销时最先轮到的那一项）
 *   rootro     撤销做了一部分以后：把根目录权限改成打不开（验证根目录打不开时撤销计数不把已撤销项算失败）
 *   grab       改名进行中、已经改了一项以后：抢在第二项前面把它的目标名字占掉（配 AFE_TEST_AI_EXEC_DELAY）。
 *              这一项该改名失败，别的照改
 *   go         分析进行中在子文件夹里开一个新标签页（配会拖时间的假模型 mock-slow）：任务的范围不该跟着变
 *   quit       改名进行中、已经改了一项的时候退出程序（配 AFE_TEST_AI_EXEC_DELAY）。退出以前该等改名的那一线程收手
 *   toggle     开关面板（直接调函数）
 *   addfile:<相对路径>  在这个文件夹里放一个文件（路径里可以带一层文件夹）：像别的程序在分析以后动过这个文件夹
 *   btn        点标题栏里那个 AI 按钮
 *   undocall   做完以后直接调一次「撤销」（撤销过一次了，按钮已经收起来了：函数自己该拦住）
 *   done       点「完成」
 * aiset-… 是设置框里的几步（场景一开始先打开设置框，切到 AI 那一栏； airename-…+menuset 以后也能接这几步）：
 *   on             点「启用 AI 功能」
 *   url:<地址>     把接口地址换成这个（点进输入框、全选、打字）
 *   ping           点「测试连接」，等它回来
 * 这些场景会改文件：只在当前文件夹确实是调用方指定的沙盒时才跑。全部做完 30 帧以后打转储；
 * 设了 AFE_AI_EARLY 的，转储一打完就退出（不为截图的场景不用干等到帧数上限）*/
static void rename_steps(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const char *in) {
    afe_ai *ai = a->ai;
    static char steps[12][128];
    static int nsteps, idx, armed;
    static uint64_t since, at;   /* 当前这一步的条件是哪一帧齐的（0 是还没齐）、从哪一帧开始动手 */
    static bool acting, next;    /* 正在动手；这一步做完了 */
    static double t_dialog;      /* 设置框是哪一刻打开的（按时间等它淡入、滚到位：帧来得快慢不等）*/
    static uint64_t quit_at;     /* 转储打完以后哪一帧退出（AFE_AI_EARLY）*/
    static bool executed;        /* 这个任务动手改过文件了（改完又回到方案的那种也算）*/
    if (!ai) return;
    bool settings = !strncmp(what, "aiset", 5);
    if (frame == 5) {
        nsteps = idx = armed = 0;
        since = at = 0;
        acting = next = false;
        quit_at = 0;
        executed = false;
        t_dialog = 0;
        const char *p = strchr(what, '-');
        for (const char *s = p ? p + 1 : what; *s && nsteps < 12; ) {
            const char *plus = strchr(s, '+');
            size_t len = plus ? (size_t)(plus - s) : strlen(s);
            if (len >= sizeof steps[0]) len = sizeof steps[0] - 1;
            memcpy(steps[nsteps], s, len);
            steps[nsteps][len] = 0;
            nsteps++;
            if (!plus) break;
            s = plus + 1;
        }
        a->test.dump_after = 1000000;                  /* 什么时候打由这里定（转储另外还要等没有要盯的后台任务）*/
        afe_ai_test_delay_ms = atoi(getenv("AFE_TEST_AI_EXEC_DELAY") ? getenv("AFE_TEST_AI_EXEC_DELAY") : "0");
        if (settings) {                             /* 同右键菜单里的「AI 设置…」：打开设置框，切到 AI 那一栏 */
            afe_settings_open_tab(a, AFE_SET_TAB_AI);
        }
    }
    /* 设置框是淡入的：按时间等它稳下来（帧来得快慢不等，不能按帧数等）再动设置框里的东西 */
    if (a->dialogs.settings) { if (!t_dialog) t_dialog = afe_now_ms(); } else t_dialog = 0;
    bool settled = a->dialogs.settings && afe_now_ms() - t_dialog >= 1000.0;
    /* 只在沙盒里动文件：当前文件夹得是调用方给的那个，或者它里面的文件夹（go 这一步会切到子文件夹去）*/
    const char *active = afe_active(a)->dir.path;
    size_t inlen = in ? strlen(in) : 0;
    if (!inlen || strncmp(active, in, inlen) || (active[inlen] && active[inlen] != '/')) return;
    if (next) { idx++; since = 0; acting = false; next = false; }   /* 上一步在上一帧做完了 */
    afe_ai_task *t = ai->task;
    int state = t ? t->state : -1;
    bool idle = !ai->job;
    bool result = state == AFE_AI_DONE || state == AFE_AI_PARTIAL || state == AFE_AI_RECOVERY;

    if (idx >= nsteps) {
        if (a->test.dumped) chmod(in, 0755);   /* ro 场景改过权限：转储打完就恢复，沙盒才删得掉 */
        if (!armed) { armed = 1; a->test.dump_after = (int)frame + 30; }
        /* 自己约着下一帧（同属性那几个场景，见 wakeprops 前面的说明）*/
        cui_request_wakeup(ui, 0.01f);
        /* 自测只看转储、不看画面的那些场景（AFE_AI_EARLY）：转储打完就走，不用等到截图的那一帧 */
        if (getenv("AFE_AI_EARLY") && a->test.dumped) {
            if (!quit_at) quit_at = frame + 3;
            if (frame >= quit_at) cui_app_quit(NULL);
        }
        return;
    }
    /* 截图模式、隐藏模式下帧来得很慢的地方也要走得动：全程自己约着 */
    cui_request_wakeup(ui, 0.01f);
    const char *st = steps[idx];

    if (state == AFE_AI_EXECUTING) executed = true;

    /* 这一步等不到了：任务已经走过它能动手的那一步（分析没成，后面的「确认」就永远等不到方案）。
     * 不干等：这一串到此为止，剩下的步骤不做。need 是这一步最早能在哪个阶段动手：
     * 0 建好了清单，1 分析中，2 方案，3 改名中，4 改完了；没有任务也行的步骤是 -1 */
    static const char *const at2[] = { "confirm", "deselect", "edit", "editat", "reset", "swap", "taken", NULL };
    static const char *const at3[] = { "stop", "grab", "quit", NULL };
    static const char *const at4[] = { "orig", "origlast", "rootro", "undo", "undocall", NULL };
    int need = !strcmp(st, "start") || !strcmp(st, "text") || !strcmp(st, "images") || !strcmp(st, "novision") ? 0
             : !strcmp(st, "ro") ? 0 : !strcmp(st, "go") ? 1 : !strncmp(st, "symdir:", 7) ? 2 : -1;
    for (int i = 0; need < 0 && at2[i]; i++) need = !strcmp(st, at2[i]) ? 2 : need;
    for (int i = 0; need < 0 && at3[i]; i++) need = !strcmp(st, at3[i]) ? 3 : need;
    for (int i = 0; need < 0 && at4[i]; i++) need = !strcmp(st, at4[i]) ? 4 : need;
    int stage = state < 0 ? 0 : state == AFE_AI_CREATED ? 0 : state == AFE_AI_ANALYZING ? 1 : state == AFE_AI_REVIEWING ? 2
             : state == AFE_AI_EXECUTING ? 3 : state == AFE_AI_FAILED || state == AFE_AI_CANCELLED ? 5 : 4;
    bool hopeless = need >= 0 && (stage >= 5 || (need == 0 ? stage > 0 : need == 3 ? executed && stage != 3 : stage > need));
    if (hopeless && !acting) { idx = nsteps; return; }    /* 正在动手的那几帧不算：比如「开始分析」点下去，任务就离开「建好了」了 */

    /* 这一步的条件齐了没有。齐了先记下是哪一帧，隔 20 帧再动手：控件的矩形是上一帧的，
     * 面板淡入、列表排好也要几帧。中途条件又不成立了（比如任务换了一个）就重新等 */
    bool ready = false;
    uint64_t wait = 20;
    int done_items = 0;
    if (ai->job) afe_job_read(ai->job, NULL, NULL, &done_items, NULL, NULL);
    if (!strcmp(st, "sel") || !strcmp(st, "begin") || !strcmp(st, "obegin") || !strcmp(st, "ro") || !strcmp(st, "toggle") || !strcmp(st, "menu") || !strcmp(st, "menuset") ||
        !strncmp(st, "selone:", 7) || !strncmp(st, "addfile:", 8))
        ready = frame >= 8;
    else if (!strcmp(st, "start") || !strcmp(st, "text") || !strcmp(st, "images") || !strcmp(st, "novision")) ready = state == AFE_AI_CREATED;
    else if (!strcmp(st, "confirm")) ready = state == AFE_AI_REVIEWING && idle;
    else if (!strcmp(st, "undo")) ready = result && idle && ai->dbg_undo.h > 0;
    else if (!strcmp(st, "stop")) { ready = state == AFE_AI_EXECUTING && done_items >= 1; wait = 2; }
    else if (!strcmp(st, "cancel")) ready = state == AFE_AI_ANALYZING;
    else if (!strcmp(st, "deselect") || !strcmp(st, "edit") || !strcmp(st, "editat") || !strcmp(st, "reset") ||
             !strcmp(st, "swap") || !strcmp(st, "taken") || !strncmp(st, "symdir:", 7))
        ready = state == AFE_AI_REVIEWING && idle;
    else if (!strcmp(st, "orig") || !strcmp(st, "origlast")) ready = result && idle && t && t->op_n > 0;
    else if (!strcmp(st, "rootro")) ready = result && idle;
    else if (!strcmp(st, "grab")) { ready = state == AFE_AI_EXECUTING && done_items >= 1 && t && t->op_n > 1; wait = 2; }
    else if (!strcmp(st, "go")) ready = state == AFE_AI_ANALYZING;
    else if (!strcmp(st, "quit")) { ready = state == AFE_AI_EXECUTING && done_items >= 1; wait = 2; }
    else if (!strcmp(st, "done")) ready = state >= 0 && state != AFE_AI_EXECUTING && idle && ai->dbg_done.h > 0;
    else if (!strcmp(st, "on")) ready = settled && ai->dbg_switch.h > 0;
    else if (!strncmp(st, "url:", 4)) ready = settled && ai->dbg_url.h > 0;
    else if (!strncmp(st, "key:", 4)) ready = settled && ai->dbg_key.h > 0;
    else if (!strcmp(st, "ping")) ready = settled && ai->dbg_test.h > 0;
    else if (!strcmp(st, "btn")) ready = ai->dbg_btn.h > 0;
    else if (!strcmp(st, "retrytask")) ready = idle && (state == AFE_AI_FAILED || state == AFE_AI_CANCELLED);
    else if (!strcmp(st, "undocall")) ready = result && idle;
    /* 条件齐了就记下那一帧（since），隔 wait 帧动手（at）。动手以后的几帧里条件多半已经不成立了
     * （比如点了「开始分析」，任务就不在 CREATED 了）：这几帧只管把动作做完、走到下一步，不再看条件 */
    if (!ready && !acting) { since = 0; return; }
    if (!acting) {
        if (!since) since = frame;
        /* AI 那一栏比设置框高：「测试连接」多半在折叠线下面。等着的这 20 帧里把那一行
         * 滚进可见范围（reveal 按上一帧的布局滚，喊几帧才到位），不滚的话点击会落在
         * 设置框外面，把它点没了 */
    /* 「测试连接」在 AI 那一栏的末尾：设置框加高到 500 以后它在可视区里，直接点 */
        if (frame < since + wait) return;
        acting = true;
        at = since + wait;
        if (getenv("AFE_TRACE")) fprintf(stderr, "TRACE ai step=%s at=%llu state=%d\n", st, (unsigned long long)at, state);
    }

    if (!strcmp(st, "menu") || !strcmp(st, "menuset")) {   /* 右键第一行 → 停到「AI 智能操作」→ 点级联菜单里的一项 */
        if (frame == at) {
            cui_rect row = a->test.row_count > 0 ? a->test.row[0] : (cui_rect){ 0, 0, 0, 0 };
            afe_pane *p = afe_active(a);                  /* 只选中了一项：在它上面右键（右键点到别的行上，选中的就换成那一行了）*/
            int only = -1, nsel = 0;
            for (int r = 0; p && r < p->dir.view_count; r++) {
                int i = p->dir.view[r];
                if (i >= 0 && i < p->dir.count && p->sel.flags && p->sel.flags[i]) { only = r; nsel++; }
            }
            if (nsel == 1 && only > 0 && a->test.row_count > 0) row.y += (float)only * AFE_ROW_H;   /* 样本都不满一屏，没滚动过 */
            cui_input_mouse_move(ui, row.x + row.w * 0.5f, row.y + row.h * 0.5f);
        }
        if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == at + 100)                                 /* 菜单出来了：鼠标停到那一项上，级联菜单展开 */
            cui_input_mouse_move(ui, ai->dbg_row.x + ai->dbg_row.w * 0.5f, ai->dbg_row.y + ai->dbg_row.h * 0.5f);
        selftest_click_rect(ui, !strcmp(st, "menu") ? ai->dbg_item : ai->dbg_item2, frame, at + 200);
        if (frame >= at + 206) next = true;
        return;
    }
    if (!strcmp(st, "edit") || !strncmp(st, "url:", 4) || !strncmp(st, "key:", 4)) {
        /* 点进输入框，全选，打字（打进去的字替掉原来选中的）*/
        cui_rect inp = !strcmp(st, "edit") ? ai->dbg_edit
                     : !strncmp(st, "url:", 4) ? ai->dbg_url : ai->dbg_key;
        selftest_click_rect(ui, inp, frame, at);
        if (frame == at + 6) cui_input_key(ui, CUI_KEY_A, true, CUI_MOD_PRIMARY);
        if (frame == at + 7) cui_input_key(ui, CUI_KEY_A, false, CUI_MOD_PRIMARY);
        if (frame == at + 8) cui_input_key(ui, CUI_KEY_NONE, false, 0);   /* 松开 ⌘：按着它的时候打进去的字不算数 */
        if (frame == at + 12) cui_input_text(ui, !strcmp(st, "edit") ? "手改的名字" : st + 4);
        if (frame >= at + 16) next = true;
        return;
    }

    if (frame == at) {                            /* 不用点、直接调的那几步只做一次 */
        if (!strcmp(st, "sel")) afe_select_all(a);
        else if (!strncmp(st, "selone:", 7)) afe_select_by_name(a, st + 7);
        else if (!strncmp(st, "addfile:", 8)) {
            /* 在任务所在的文件夹里放一个文件。名字里可以带一层文件夹（sub/新文件.txt）：
             * 像别的程序在分析以后往这个文件夹里放过东西 */
            char rel[512], dir[AFE_PATH_MAX], *slash;
            snprintf(rel, sizeof rel, "%s", st + 8);
            if ((slash = strchr(rel, '/'))) *slash = 0;
            afe_path_join(dir, sizeof dir, in, rel);
            int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dfd >= 0) {
                int fd = openat(dfd, slash ? slash + 1 : rel, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (fd >= 0) {
                    static const char text[] = "别的程序刚建的文件\n";
                    if (write(fd, text, sizeof text - 1) < 0) {}
                    close(fd);
                }
                close(dfd);
            }
        }
        else if (!strcmp(st, "begin")) afe_ai_task_begin(a, afe_active(a));
        else if (!strcmp(st, "obegin")) afe_ai_organize_begin(a, afe_active(a));
        else if (!strcmp(st, "ro")) chmod(in, 0555);   /* 方案出来以前把文件夹变成只读：预检该报不可写 */
        else if (!strcmp(st, "rootro")) chmod(in, 0000);   /* 撤销到一半以后根目录打不开：验证撤销失败计数不吞掉已撤销项 */
        else if (!strcmp(st, "toggle")) afe_ai_panel_toggle(a);
        else if (!strcmp(st, "novision")) afe_settings_set(a, "ai.vision", "0");   /* 勾了看图以后，用户在设置里把「支持图片输入」关了 */
        else if (!strncmp(st, "symdir:", 7)) {
            /* 方案出来以后、确认以前：要挪进去的那个目标文件夹的位置上，有人放了一个替身
             * （指到这个文件夹外面的另一个文件夹）。确认以后该核对出来，一份都不挪 */
            char outside[AFE_PATH_MAX], link[AFE_PATH_MAX];
            snprintf(outside, sizeof outside, "%s-symlink-target", in);   /* 和这个文件夹并排 */
            mkdir(outside, 0755);
            afe_path_join(link, sizeof link, in, st + 7);
            symlink(outside, link);
        }
        else if (!strcmp(st, "retrytask")) afe_ai_task_retry(a);
        else if (!strcmp(st, "undocall")) afe_ai_task_undo(a);
        else if (!strcmp(st, "editat")) {
            const char *e = getenv("AFE_AI_TEST_EDIT");
            if (e) {
                char buf[400];
                snprintf(buf, sizeof buf, "%s", e);
                for (char *item = strtok(buf, "+"); item; item = strtok(NULL, "+")) {
                    char *colon = strchr(item, ':');
                    if (colon) { *colon = 0; afe_ai_task_edited(a, atoi(item), colon + 1); }
                }
            }
        } else if ((!strcmp(st, "orig") || !strcmp(st, "origlast")) && t && t->op_n > 0) {
            char path[AFE_PATH_MAX];
            int oi = !strcmp(st, "origlast") ? t->op_n - 1 : 0;
            afe_path_join(path, sizeof path, in, t->ops[oi].from);
            FILE *fp = fopen(path, "w");          /* 改完以后，别人在文件夹里放了一个文件，正好叫它原来的名字 */
            if (fp) { fputs("别的程序刚建的文件\n", fp); fclose(fp); }
        } else if (!strcmp(st, "grab") && t && t->op_n > 1) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[1].to);
            FILE *fp = fopen(path, "w");          /* 核对完了、还没轮到第二项：有人抢先占了它的目标名字 */
            if (fp) { fputs("别人抢先占了这个名字\n", fp); fclose(fp); }
        } else if (!strcmp(st, "go")) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/sub", in);
            afe_tab_open(a, path, NULL);          /* 用户这时切到了别的文件夹 */
        } else if (!strcmp(st, "quit")) {
            cui_app_quit(NULL);                   /* 用户这时退出了程序 */
        } else if (!strcmp(st, "swap") && t && t->op_n > 0) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[0].from);
            FILE *fp = fopen(path, "w");          /* 像别的程序动过它：内容、大小、修改时间都变了 */
            if (fp) { fputs("被别的程序改过了\n", fp); fclose(fp); }
        } else if (!strcmp(st, "taken") && t && t->op_n > 0) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[0].to);
            FILE *fp = fopen(path, "w");          /* 分析完以后，文件夹里冒出来一个同名的 */
            if (fp) { fputs("别人先占了这个名字\n", fp); fclose(fp); }
        }
    }
    /* 要点的那几步：按下、松开分在三帧里（selftest_click_rect），做完再走下一步 */
    cui_rect r = ai->dbg_start;
    if (!strcmp(st, "confirm")) r = ai->dbg_confirm;
    else if (!strcmp(st, "undo")) r = ai->dbg_undo;
    else if (!strcmp(st, "stop") || !strcmp(st, "cancel")) r = ai->dbg_cancel;
    else if (!strcmp(st, "deselect")) r = ai->dbg_chk;
    else if (!strcmp(st, "reset")) r = ai->dbg_reset;
    else if (!strcmp(st, "text")) r = ai->dbg_text;
    else if (!strcmp(st, "images")) r = ai->dbg_images;
    else if (!strcmp(st, "done")) r = ai->dbg_done;
    else if (!strcmp(st, "on")) r = ai->dbg_switch;
    else if (!strcmp(st, "ping")) r = ai->dbg_test;
    else if (!strcmp(st, "btn")) r = ai->dbg_btn;
    if (!strcmp(st, "start") || !strcmp(st, "confirm") || !strcmp(st, "undo") || !strcmp(st, "stop") ||
        !strcmp(st, "cancel") || !strcmp(st, "deselect") || !strcmp(st, "reset") || !strcmp(st, "text") ||
        !strcmp(st, "images") ||
        !strcmp(st, "done") || !strcmp(st, "on") || !strcmp(st, "ping") || !strcmp(st, "btn")) {
        if (frame == at && getenv("AFE_TRACE"))
            fprintf(stderr, "TRACE ai click %s rect=%.0f %.0f %.0f %.0f\n", st, r.x, r.y, r.w, r.h);
        /* 带说明的勾选框、开关：记下的矩形连说明文字一起，中心不在那个框上。点它左上角的那一块 */
        if (!strcmp(st, "text") || !strcmp(st, "images") || !strcmp(st, "on")) r = (cui_rect){ r.x, r.y, AFE_MIN(r.w, 20.0f), AFE_MIN(r.h, 20.0f) };
        selftest_click_rect(ui, r, frame, at);
    }
    if (frame >= at + 4) next = true;
}

/* 操作记录历史与保守恢复：aijhist-<步骤>+<步骤>…
 *   open        打开 AI 面板（没有任务时显示只读历史列表）
 *   pick        点历史列表里的第一项，进详情
 *   recover     点详情里的「恢复」，等后台任务跑完
 *   force       不经过按钮直接调恢复（测损坏/未完成记录被拒绝）
 *   waitfirst   等恢复至少做完一项（配 AFE_TEST_AI_EXEC_DELAY 好在中途叫停）
 *   cancel      点「叫停」
 *   waitidle    等后台恢复结束、留下可读结果
 *   back        点「返回」回到历史列表
 * 结束时转储；设了 AFE_AI_EARLY 的，转储完就退出 */
static void jhist_steps(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const char *in) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    static char steps[10][64];
    static int nsteps, idx;
    static bool armed, acted, next;
    static uint64_t since, at, quit_at;
    const char *active = afe_active(a)->dir.path;
    size_t inlen = in ? strlen(in) : 0;
    if (!inlen || strncmp(active, in, inlen) || (active[inlen] && active[inlen] != '/')) return;
    if (frame == 5) {
        nsteps = idx = 0; armed = acted = next = false; since = at = quit_at = 0;
        const char *p = strchr(what, '-');
        for (const char *s = p ? p + 1 : what; *s && nsteps < 10; ) {
            const char *plus = strchr(s, '+');
            size_t len = plus ? (size_t)(plus - s) : strlen(s);
            if (len >= sizeof steps[0]) len = sizeof steps[0] - 1;
            memcpy(steps[nsteps], s, len);
            steps[nsteps][len] = 0;
            nsteps++;
            if (!plus) break;
            s = plus + 1;
        }
        a->test.dump_after = 1000000;
        afe_ai_test_delay_ms = atoi(getenv("AFE_TEST_AI_EXEC_DELAY") ? getenv("AFE_TEST_AI_EXEC_DELAY") : "0");
    }
    if (next) { idx++; since = 0; acted = false; next = false; }
    if (idx >= nsteps) {
        if (!armed) { armed = true; a->test.dump_after = (int)frame + 30; }
        cui_request_wakeup(ui, 0.01f);
        if (getenv("AFE_AI_EARLY") && a->test.dumped) {
            if (!quit_at) quit_at = frame + 3;
            if (frame >= quit_at) cui_app_quit(NULL);
        }
        return;
    }
    cui_request_wakeup(ui, 0.01f);
    const char *st = steps[idx];
    bool ready = false;
    if (!strcmp(st, "open")) ready = frame >= 8;
    else if (!strcmp(st, "pick")) ready = ai->panel && ai->dbg_jitem.w > 0 && !ai->jview.open && !ai->jhist_job;
    else if (!strcmp(st, "recover")) ready = ai->jview.open && ai->dbg_jrecover.w > 0 && !ai->jhist_job;
    else if (!strcmp(st, "force")) ready = ai->jview.open && !ai->jhist_job;
    else if (!strcmp(st, "waitfirst")) {
        int done = 0;
        if (ai->jhist_job) afe_job_read(ai->jhist_job, NULL, NULL, &done, NULL, NULL);
        ready = ai->jhist_job && done >= 1;
    } else if (!strcmp(st, "cancel")) ready = ai->jhist_job && ai->dbg_jcancel.w > 0;
    else if (!strcmp(st, "waitidle")) ready = !ai->jhist_job && ai->jview.msg[0];
    else if (!strcmp(st, "back")) ready = ai->jview.open && ai->dbg_jback.w > 0 && !ai->jhist_job;
    if (!ready && !acted) { since = 0; return; }
    if (!acted) {
        if (!since) since = frame;
        if (frame < since + 4) return;
        acted = true;
        at = since + 4;
        if (getenv("AFE_TRACE")) fprintf(stderr, "TRACE jhist step=%s at=%llu\n", st, (unsigned long long)at);
    }
    if (!strcmp(st, "waitfirst") || !strcmp(st, "waitidle")) { next = true; return; }
    if (!strcmp(st, "open")) {
        if (!ai->panel) afe_ai_panel_toggle(a);
    } else if (!strcmp(st, "pick")) {
        selftest_click_rect(ui, ai->dbg_jitem, frame, at);
    } else if (!strcmp(st, "recover")) {
        selftest_click_rect(ui, ai->dbg_jrecover, frame, at);
    } else if (!strcmp(st, "cancel")) {
        selftest_click_rect(ui, ai->dbg_jcancel, frame, at);
    } else if (!strcmp(st, "back")) {
        selftest_click_rect(ui, ai->dbg_jback, frame, at);
    } else if (!strcmp(st, "force")) {
        afe_ai_jhist_recover(a);
    }
    if (frame >= at + 4) next = true;
}

bool selftest_ai(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *in = paths->in;
    if (!strcmp(what, "skillrun")) {         /* 声明式技能：右键 a.txt 走真的菜单路径（菜单开着=截图为
                                                   * 证），转换走 afe_skill_run——和菜单项同一个入口。
                                                   * 合成点击对滚动容器的坐标差是已知的脆弱点，不赌坐标 */
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) { cui_rect r = a->test.row[0]; r.y += 1.0f * AFE_ROW_H;   /* 第二行：b.txt（第一行是 a.txt）*/
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 150) afe_skill_run(a, 0);    /* 第一个技能：转换为 Markdown */
        if (frame == 152) a->test.dump_after = frame + 40;   /* 转换是后台任务：收工再打转储 */
    }
    else if (!strcmp(what, "skillclip")) {        /* manifest 写了 user 模板和 "output":"clipboard" 的技能：
                                                   * 右键 b.txt 走真的菜单路径，转换走 afe_skill_run（和菜单项同一个
                                                   * 入口）。回答不落盘、进剪贴板：自测用 pbpaste 对答案，正好断言
                                                   * 「发给模型的就是渲染后的模板」（假模型 mock-echo 把 user 消息原样带回）*/
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) { cui_rect r = a->test.row[0]; r.y += 1.0f * AFE_ROW_H;   /* 第二行：b.txt */
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->test.dump_after = frame + 40;
    }
    else if (!strcmp(what, "skillbin")) {         /* 模板里的 {{content}} 遇上二进制：换成一句说明，不装作读过。
                                                   * 没写 output 的技能照旧落在旁边的 .md 里（mock-echo 把收到的
                                                   * user 消息原样带回，.md 的内容就是渲染后的模板）；不赌行序，按名字选中 */
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "blob.bin");
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->test.dump_after = frame + 40;
    }
    else if (!strcmp(what, "skillimg") || !strcmp(what, "skillimgfifo")) {
        /* 按名字选中 logo.png。同一路径分别放普通文件和管道，测试图片输入和类型检查。 */
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "logo.png");
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->test.dump_after = frame + 40;
    }
    else if (!strncmp(what, "skilldir", 8)) {       /* 文件夹技能（input=dirlisting）：选中子文件夹（名字跟在后面：
                                                   * skilldir:文件夹名；没写就是 sub），{{dirlisting}} 换成目录清单
                                                   * （mock-echo 把收到的 user 消息原样带回），没写 output：落成它旁边的 <文件夹名>.md */
        const char *name = what[8] == ':' && what[9] ? what + 9 : "sub";
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, name);
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->test.dump_after = frame + 40;
    }
    else if (!strncmp(what, "aidupe", 6)) {       /* 重复文件清理：扫描 → AI 建议（REVIEWING）→
                                                   * toggle 步点第一个成员的勾选框（换保留份）→
                                                   * keepmod 步把第一组要保留的那一份改掉（像别的程序动过它）→
                                                   * confirm 步点「移到废纸篓」。结果出来打转储 */
        static bool clicked1, clicked2, modded, dumped;
        static uint64_t ready_at;
        if (frame == 5) {
            a->test.dump_after = 1000000;
            clicked1 = clicked2 = modded = dumped = false;
            ready_at = 0;
        }
        if (frame == 100) afe_ai_dupe_begin(a, afe_active(a));
        afe_ai_dupe *d = a->ai ? a->ai->dupe : NULL;
        if (d && d->state == AFE_DUPE_REVIEWING && !ready_at) ready_at = frame;
        if (d && d->state == AFE_DUPE_REVIEWING && ready_at && !modded && strstr(what, "keepmod") && frame >= ready_at + 20) {
            modded = true;
            /* 预览出来了、动手以前：第一组要保留的那一份被别的程序改了（内容、大小、修改时间都变了）。
             * 这一组不能再清：清走的那份就成了独一份 */
            for (int k = 0; k < d->group[0].n; k++)
                if (d->group[0].member[k].keep) {
                    char path[AFE_PATH_MAX];
                    afe_path_join(path, sizeof path, afe_active(a)->dir.path, d->group[0].member[k].path);
                    FILE *fp = fopen(path, "w");
                    if (fp) { fputs("被别的程序改过了\n", fp); fclose(fp); }
                }
        }
        if (d && d->state == AFE_DUPE_REVIEWING && ready_at && !clicked1 && strstr(what, "toggle") && frame >= ready_at + 20) {
            /* 点击是三帧的事（挪过去、按下、松开）：这几帧都得调到，做完才算点了。
             * 勾选框的矩形连着右边的说明文字，中心不在框上：点它左上角的那一块 */
            cui_rect r = a->ai->dbg_chk;
            r = (cui_rect){ r.x, r.y, AFE_MIN(r.w, 20.0f), AFE_MIN(r.h, 20.0f) };
            selftest_click_rect(ui, r, frame, ready_at + 20);   /* 换第一组的保留份 */
            if (frame >= ready_at + 23) clicked1 = true;
        }
        if (d && d->state == AFE_DUPE_REVIEWING && ready_at && !clicked2 && strstr(what, "confirm") && frame >= ready_at + 40) {
            selftest_click_rect(ui, a->ai->dbg_confirm, frame, ready_at + 40);
            if (frame >= ready_at + 43) clicked2 = true;
        }
        if (!dumped && ((clicked1 || clicked2) || (d && d->state == AFE_DUPE_REVIEWING && frame >= ready_at + 60))) {
            a->test.dump_after = frame + 40;
            dumped = true;
        }
        cui_request_wakeup(ui, 0.01f);
    }
    else if (!strncmp(what, "aifilter", 8)) {     /* AI 筛选：点 ✦ 打开弹层 → 输入框打一句话 → 点「筛选」。
                                                   * 模型回来条件就生效了（VIEW 里只剩符合的），结果打转储。
                                                   * 后缀 tab：请求还在路上的时候开一个别的文件夹的页签、切过去
                                                   * （配会晚点回答的 mock-filter-late）：条件该落在当初问的那个页签上。
                                                   * click_rect 每帧都要调（它自己看 frame 到没到点）*/
        bool tab = strstr(what, "tab") != NULL;
        static bool dumped;
        if (frame == 5) { a->test.dump_after = 1000000; dumped = false; }
        selftest_click_rect(ui, a->ai->dbg_filter_btn, frame, 100);
        if (frame == 140) selftest_click_rect(ui, a->ai->dbg_filter_input, frame, 140);
        if (frame >= 140 && frame <= 150) selftest_click_rect(ui, a->ai->dbg_filter_input, frame, 140);
        if (frame == 148) cui_input_key(ui, CUI_KEY_A, true, CUI_MOD_PRIMARY);
        if (frame == 149) cui_input_key(ui, CUI_KEY_A, false, CUI_MOD_PRIMARY);
        if (frame == 150) { cui_input_key(ui, CUI_KEY_NONE, false, 0); cui_input_text(ui, "找 pdf"); }
        if (frame >= 170 && frame <= 176) selftest_click_rect(ui, a->ai->dbg_filter_go, frame, 170);
        if (tab && frame == 200) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/sub2", in);
            afe_tab_open(a, path, NULL);          /* 用户这时切到了别的文件夹 */
        }
        if (!dumped && a->ai && !a->ai->filter_job && frame > 180) {
            a->test.dump_after = frame + 30;
            dumped = true;
        }
        cui_request_wakeup(ui, 0.01f);
    }
    else if (!strncmp(what, "skillpanelhist", 14)) {  /* 对话历史：b.txt 上总结一场，再换 a.txt 总结
                                                       *（b.txt 那场收进历史，当前变成 a.txt 的）。
                                                       * 后缀 pick 再从最近对话切回 b.txt 那场。
                                                       * 放在 skillpanel 那条之前：历史场景的名字以
                                                       * "skillpanel" 开头，前缀匹配会先吞掉它 */
        bool pick = !strcmp(what, "skillpanelhistpick");
        static bool ran1, ran2, done_all;
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "b.txt");
        if (frame == 150) afe_skill_run(a, 0);
        if (!ran1 && frame >= 300 && a->ai->result && !a->ai->skill_job && !a->ai->result->follow) {
            ran1 = true;
            afe_select_by_name(a, "a.txt");
        }
        if (ran1 && !ran2 && frame >= 350) { ran2 = true; afe_skill_run(a, 0); }
        if (ran2 && !done_all && a->ai->result && !a->ai->skill_job && !a->ai->result->follow) {
            done_all = true;
            if (pick) afe_ai_history_pick(a, 0);   /* 切回最近一场：b.txt 的对话 */
            a->test.dump_after = frame + 30;
        }
    }
    else if (!strncmp(what, "skillpanel", 10)) {  /* output=panel 的技能：回答挂进右边的 AI 面板（跟重命名
                                                   * 任务同一个框），Markdown 渲染、面板自己打开。后缀 copy
                                                   * 到点上点「复制」（剪贴板对答案），done 点「完成」（清掉
                                                   * 结果、面板收起），follow 追问一句（新的一轮，回答流式回
                                                   * 来），regen 重新生成。不赌行序，按名字选中 */
        bool copy = !strcmp(what, "skillpanelcopy"), done = !strcmp(what, "skillpaneldone");
        bool follow = !strcmp(what, "skillpanelfollow"), regen = !strcmp(what, "skillpanelregen");
        static bool followed;                          /* 只触发一次（每个场景是独立的进程）*/
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "b.txt");
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152 && !copy && !done && !follow && !regen) a->test.dump_after = frame + 60;   /* 转换收工、面板画出来就打转储 */
        if (copy) { selftest_click_rect(ui, a->ai->dbg_copy, frame, 240); if (frame == 242) a->test.dump_after = frame + 40; }
        if (done) { selftest_click_rect(ui, a->ai->dbg_result_done, frame, 240); if (frame == 242) a->test.dump_after = frame + 40; }
        /* 追问 / 重新生成：等第一场回答挂出来了再触发（流式要一两秒），收工再打转储 */
        if (follow && frame >= 200 && !followed && a->ai->result && !a->ai->result->follow && !a->ai->skill_job) {
            followed = true;
            afe_ai_result_follow(a, "一句话概括一下");
            a->test.dump_after = frame + 600;
        }
        if (regen && frame >= 200 && !followed && a->ai->result && !a->ai->result->follow && !a->ai->skill_job) {
            followed = true;
            afe_ai_result_regenerate(a);
            a->test.dump_after = frame + 600;
        }
    }
    else if (!strcmp(what, "aimodelpick")) {      /* 模型选择器画在面板上；换模型走 afe_ai_model_use
                                                   * （选择器选中那一下的同一个入口）：名单、当前模型都该存住 */
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 150) { afe_ai_model_use(a, "mock-echo"); a->test.dump_after = frame + 30; }
    }
    else if (!strcmp(what, "aikeychain")) {
        if (frame == 5) a->test.dump_after = 80;
    }
    else if (!strcmp(what, "aikeychain-req")) {
        rename_steps(ui, a, "airename-sel+begin+start+confirm", frame, in);   /* 迁移/回退以后照样能带着密钥发请求 */
    }
    else if (!strcmp(what, "aikeychain-set")) {
        char sc[160];
        const char *k = getenv("AFE_AI_TEST_KEY");
        snprintf(sc, sizeof sc, "aiset-key:%s", k ? k : "");
        rename_steps(ui, a, sc, frame, in);
    }
    else if (!strcmp(what, "aikeychain-clear")) {
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 40) { afe_ai_key_store(a, ""); a->test.dump_after = 80; }
    }
    else if (!strcmp(what, "aijhist-seed")) {
        rename_steps(ui, a, "airename-sel+begin+start+confirm", frame, in);
    }
    else if (!strcmp(what, "aijhist-seed-organize")) {
        rename_steps(ui, a, "aiorganize-obegin+start+confirm", frame, in);
    }
    else if (!strcmp(what, "aijhist-undostop")) {
        rename_steps(ui, a, "airename-sel+begin+start+confirm+undo+stop", frame, in);
    }
    else if (!strcmp(what, "aijhist-undostop-organize")) {
        rename_steps(ui, a, "aiorganize-obegin+start+confirm+undo+stop", frame, in);
    }
    else if (!strncmp(what, "aijhist", 7)) {
        jhist_steps(ui, a, what, frame, in);
    }
    else if (!strcmp(what, "renamemenu")) {       /* 智能重命名现在是 kind=rename 的技能：右键 →
                                                   * AI 智能操作 › 技能项，点下去建的是同一个重命名任务、
                                                   * 开的是同一个面板；「开始分析」发的 system 就是 SKILL.md
                                                   * （mock 抓到的请求体里找得到标志句） */
        if (frame == 5) a->test.dump_after = 1000000;
        if (frame == 60) afe_select_only(a, afe_active(a)->dir.view[0]);
        if (frame == 100) { cui_rect r = a->test.row[0];   /* 右键第一行（选中的就是它）*/
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 200) { cui_rect r = a->ai->dbg_row;   /* 停在「AI 智能操作」上：级联菜单展开 */
                            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f); }
        selftest_click_rect(ui, a->ai->dbg_skill[0], frame, 300);
        selftest_click_rect(ui, a->ai->dbg_start, frame, 380);
        if (frame == 382) a->test.dump_after = frame + 300;   /* 分析是后台任务：收工再打转储 */
    }
    else if (!strcmp(what, "aimenupack")) {       /* 设置「AI 菜单」栏：识别 meta.json + skills/ 技能包，点开关关闭 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 180; }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_AI_MENUS], frame, 70);
        selftest_click_rect(ui, a->ai->dbg_pack_sw[0], frame, 120);
    }
    else if (!strcmp(what, "aiextbuttons")) {
        if (frame == 5) {
            afe_settings_open(a);
            a->test.dump_after = 180;
        }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_AI_MENUS], frame, 70);
        selftest_click_rect(ui, a->test.ai_skills_download, frame, 120);
    }
    else if (!strcmp(what, "aiextupdatefail") || !strcmp(what, "aiextupdateok")) {
        static uint64_t click_at;
        bool fail = !strcmp(what, "aiextupdatefail");
        if (frame == 5) {
            afe_settings_open(a);
            a->test.dump_after = fail ? 360 : 1000000000;
            click_at = 0;
        }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_AI_MENUS], frame, 70);
        selftest_click_rect(ui, a->test.ai_skills_download, frame, 120);
        if (!fail && click_at == 0) {
            bool confirming = afe_ext_update_awaiting_confirm(a->ext_update);
            bool rect_ok = confirming && a->test.ai_skills_confirm.w > 0 &&
                           a->test.ai_skills_confirm.h > 0;
            if (rect_ok && afe_ext_update_verified(a->ext_update)) click_at = frame + 10;
            else if (frame >= 450) click_at = frame + 10;
        }
        if (!fail && click_at != 0) {
            selftest_click_rect(ui, a->test.ai_skills_confirm, frame, click_at);
            if (frame == click_at + 3) a->test.dump_after = frame + 80;
        }
    }
    else if (!strcmp(what, "aiextskillslong")) {
        if (frame == 5) a->test.dump_after = 200;
        if (frame == 120) {
            afe_pack_set_enabled(a, 0, false);
            for (int i = 0; i < a->ai->catalog.skill_n; i++)
                if (a->ai->catalog.skills[i].pack_idx < 0)
                    afe_standalone_skill_set_enabled(a, i, false);
        }
    }
    else if (!strcmp(what, "aiextskills") || !strcmp(what, "aiextskillslongreload")) {
        if (frame == 5) a->test.dump_after = 200;
    }
    else if (!strcmp(what, "aiextskillslimit") || !strcmp(what, "aiextpacklimit")) {
        if (frame == 5) afe_skills_refresh(a, true);
        if (frame == 5) a->test.dump_after = 260;
    }
    else if (!strcmp(what, "aimenudisabled") || !strcmp(what, "aimenuenabled")) { /* 对照技能包开关前后的级联菜单 */
        if (frame == 5) a->test.dump_after = 200;
        if (frame == 100) { cui_rect r = a->test.row[0]; r.y += 1.0f * AFE_ROW_H;
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 140) {
            cui_rect r = a->ai->dbg_row;
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
    }
    else if (!strcmp(what, "aiorganize-crossvol")) {
        /* AI 方案路径的跨卷映射：直接拿 /dev 当目标文件夹跑一次共享核对，不碰盘上的东西 */
        if (frame == 5) {
            a->test.dump_after = 60;
            int fd = open(in, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0) {
                const char *why = "";
                int c = afe_ai_disk_check(fd, AFE_AI_A_MOVE, "a.txt", "a.txt", "/dev", false,
                                          NULL, false, false, &why);
                snprintf(a->test.ai_disk, sizeof a->test.ai_disk, "%s|%s", afe_ai_conflict_name(c), why);
                close(fd);
            }
        }
    } else if (
               !strncmp(what, "airename", 8) || !strncmp(what, "aiorganize", 10) || !strncmp(what, "aiset", 5)) {
        rename_steps(ui, a, what, frame, in);
    } else if (!strcmp(what, "wakeai")) {
        /* 同 wakeprops，量的是 AI 面板：面板开着、没有任务在跑的那一秒里界面醒了几次。
         * 这里自己每 0.5 秒约一次唤醒当心跳，所以两次上下是正常的；再多就是有别的东西在偷偷醒着。
         * WAKE <那一秒里醒了几 次> <那一秒里本程序自己的 CPU，百分数乘 10> */
        static double t0 = 0;
        static int f0 = 0, phase = 0;
        if (frame == 2) { t0 = afe_now_ms(); phase = 1; }
        else if (phase == 1 && afe_now_ms() - t0 >= 2500.0 && !a->terminal.scanning && afe_active(a)->dir.loaded) {
            if (!getenv("AFE_WAKEAI_CLOSED")) a->ai->panel = true;   /* 打开面板（没有任务）；设了 AFE_WAKEAI_CLOSED 就不开 */
            t0 = afe_now_ms();
            phase = 2;
        } else if (phase == 2 && afe_now_ms() - t0 >= 1000.0) {   /* 面板淡入完 */
            t0 = afe_now_ms();
            f0 = (int)frame;
            afe_res_restart(a, cui_time(ui), false);           /* 从这一刻起量一秒本程序自己的 CPU */
            afe_res_sample(a, cui_time(ui));
            phase = 3;
        } else if (phase == 3 && afe_now_ms() - t0 >= 1020.0) {
            afe_res_sample(a, cui_time(ui));
            printf("WAKE %d %d\n", (int)frame - f0, (int)(a->status.self_cpu * 10.0f + 0.5f));
            fflush(stdout);
            phase = 4;
        } else if (phase == 4) {
            cui_app_quit(NULL);
        }
        if (phase >= 1) cui_request_wakeup(ui, phase <= 2 ? 0.1f : 0.5f);    /* 心跳 */
    } else return false;
    return true;
}
