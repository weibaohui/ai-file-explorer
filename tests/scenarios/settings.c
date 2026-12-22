#include "internal.h"
#include <errno.h>

static void perm_set_errors(afe_app *a, int fda, int desktop, int documents, int downloads,
                            int removable, int network) {
    int errors[AFE_PERM_COUNT] = { fda, desktop, documents, downloads, removable, network };
    a->test.perm_inject = true;
    memcpy(a->test.perm_errors, errors, sizeof errors);
}

static afe_job *perm_fda_job;

typedef struct { int result; } fda_probe_request;

static void fda_probe_work(afe_job *j) {
    fda_probe_request *request = calloc(1, sizeof *request);
    if (!request) { afe_job_fail(j); return; }
    request->result = afe_permissions_fda_probe();
    j->user = request;
}

static void fda_probe_done(afe_job *j) {
    fda_probe_request *request = j->user;
    if (!request) return;
    afe_app *a = j->app;
    if (afe_job_cancelled(j)) { free(request); return; }
    a->permissions.error[0] = request->result;
    a->permissions.status[0] = afe_permissions_classify(request->result);
    a->permissions.runs++;
    free(request);
}

bool selftest_settings(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *in = paths->in;
    bool in_src = paths->in_src;
    /* 设置与终端。都不会真的把终端打开：命令用的是 touch、true、sleep。
     * 以下凡是启动命令的都只在自己的沙盒里跑（in_src）*/
    if (!strcmp(what, "settings")) {        /* 设置对话框的样子（截图）*/
        if (frame == 5) afe_settings_open(a);
    } else if (!strncmp(what, "settab", 6)) {   /* 临时调试：settab<数字> 点第 k 项；settabs:3,1,6 依次点这几项 */
        int seq[16], n = 0;
        if (what[6] == 's' || what[6] == 'f') {
            for (const char *p = what + 8; *p && n < 16; p++) {
                if (*p >= '0' && *p <= '7') seq[n++] = *p - '0';
            }
        } else if (what[6] >= '0' && what[6] <= '7') {
            seq[n++] = what[6] - '0';
        }
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 100 + (uint64_t)n * (what[6] == 'f' ? 3 : 40) + 60; }
        for (int i = 0; i < n; i++)
            selftest_click_rect(ui, a->test.set_tab[seq[i]], frame, 100 + (uint64_t)i * (what[6] == 'f' ? 3 : 40));
    } else if (!strncmp(what, "settabr", 7) && what[7] >= '0' && what[7] <= '7') {   /* 临时调试：走真的 AppKit 事件队列点第 k 项 */
        int k = what[7] - '0';
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 170; }
        if (frame == 20) afe_native_test_show_transparent();
        if (frame == 100 || frame == 103) {
            cui_rect r = a->test.set_tab[k];
            afe_native_test_ctrl_click(r.x + r.w * 0.5f, r.y + r.h * 0.5f, frame == 100, false);
        }
    } else if (!strcmp(what, "permfdaloop")) {   /* Safari 前面挡一个 ELOOP，后面放可读的 Mail：不能被前者遮蔽 */
        if (frame == 5) {
            a->dialogs.settings = true;
            a->settings.tab = AFE_SET_TAB_PERMISSIONS;
            a->settings.scroll_tab = -1;
            perm_fda_job = afe_job_run(a, AFE_JOB_SCAN, fda_probe_work, fda_probe_done, NULL, "探测完全磁盘访问");
            if (!perm_fda_job) a->test.dump_after = (int)frame + 2;
        }
        if (perm_fda_job && a->permissions.runs >= 1) {
            perm_fda_job = NULL;
            a->test.dump_after = (int)frame + 2;
        }
    } else if (!strcmp(what, "termscan")) {      /* 装了哪些终端 */
        if (frame == 5) afe_terminal_scan(a);
    } else if (!strcmp(what, "setpick")) {       /* 在设置框里点一个第三方终端的单选项。
                                                 * 截图模式头几十帧跑得飞快，对话框那时还在淡入，
                                                 * 所以等到第 100 帧再点，转储也要等点击之后 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 110; }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_TERMINAL], frame, 60);
        if (frame == 100) {
            cui_rect r = a->test.row[2];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "setkey")) {         /* ⌘, 打开设置 */
        if (frame == 5) cui_input_key(ui, CUI_KEY_COMMA, true, CUI_MOD_PRIMARY);
        if (frame == 6) cui_input_key(ui, CUI_KEY_COMMA, false, CUI_MOD_PRIMARY);
    } else if (!strcmp(what, "setterm")) {
        if (frame == 5) afe_settings_set(a, "terminal", afe_terminals[1].command);
    } else if (!strcmp(what, "setperf")) {
        if (frame == 5) afe_set_show_perf(a, false);
    } else if (!strcmp(what, "statusclick")) {     /* 点状态栏右下角的内存占用量：弹出「运行状态」 */
        if (frame == 5) a->test.dump_after = 160;        /* 转储要等点击以后（小窗淡入完的那一帧再看截图）*/
        if (frame == 100) {                         /* 照上一帧记下的矩形去点 */
            cui_rect r = a->test.status_pill;
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "statusesc")) {       /* 选着一项，开着「运行状态」按 Esc：只收起小窗，选中的不取消 */
        if (frame == 5) a->test.dump_after = 200;
        selftest_click_item(ui, a, frame, 20, 1, false, 0);   /* 第二行是 a.txt（第一行是文件夹 sub）*/
        if (frame == 60) a->status.open = true;
        if (frame == 150) cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
        if (frame == 151) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
    } else if (!strcmp(what, "selfres")) {      /* 「运行状态」小窗里的 CPU 占用：真的点开（同 statusclick），等读数量满一个整秒再打
                                                 * （量的是小窗淡入完了以后那一个整秒，没量出来之前是「—」）。内存占用量可能在设置里关过，先打开 */
        static double t0;                       /* 点开是哪一刻。按时间等，不看帧号：空闲的时候一帧多快看机器 */
        if (frame == 5) { afe_set_show_perf(a, true); a->test.dump_after = 100000; }
        if (frame == 100) {                     /* 照上一帧记下的矩形去点 */
            cui_rect r = a->test.status_pill;
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (frame == 103) t0 = afe_now_ms();
        if (frame > 103 && afe_now_ms() - t0 >= 1700.0) a->test.dump_after = (int)frame;   /* 小窗淡入半秒、再量一个整秒 */
    } else if (!strcmp(what, "selfbusy")) {     /* 同上，但小窗是直接打开的，并且从第 6 帧起每帧故意空转 25 毫秒：CPU 的读数该明显上去 */
        if (frame == 5) { afe_set_show_perf(a, true); a->test.dump_after = 75; a->status.open = true; }
        if (frame >= 6) {
            double t = afe_now_ms();
            while (afe_now_ms() - t < 25.0) { }
        }
    } else if (!strcmp(what, "setplace")) {         /* 在设置框里点「下载」的勾选框：从侧栏去掉；再点一下又回来 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 110; }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_SIDEBAR], frame, 60);
        if (frame == 100) {
            cui_rect r = a->test.row[5];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "places")) {          /* 设置里关掉三项之后的侧栏（截图）*/
        if (frame == 5) {
            afe_set_place_hidden(a, 3, true);
            afe_set_place_hidden(a, 6, true);
            afe_set_place_hidden(a, 7, true);
        }
    } else if (!strcmp(what, "placesall")) {      /* 个人收藏全关掉：连「个人收藏」这个标题也不显示（截图）*/
        if (frame == 5) for (int i = 0; i < afe_favorite_count; i++) afe_set_place_hidden(a, i, true);
    } else if (!strcmp(what, "sidebarfaildrag")) { /* 磁盘存不上：设置表塞满后，界面宽度要回滚 */
        if (frame == 5) {
            a->test.dump_after = 320;
            while (a->settings.count < AFE_SETTINGS_MAX) {
                afe_setting *filler = &a->settings.items[a->settings.count];
                snprintf(filler->key, sizeof filler->key, "filler%d", a->settings.count);
                snprintf(filler->value, sizeof filler->value, "1");
                a->settings.count++;
            }
        }
        cui_rect sidebar = a->sidebar.hidden ? (cui_rect){0} : cui_get_rect(ui, cui_make_id(ui, "sidebar"));
        cui_rect handle = cui_get_rect(ui, cui_make_id(ui, "sidebarsplit"));
        if (handle.w <= 0) handle = (cui_rect){ sidebar.x + sidebar.w + 1.0f, sidebar.y, 6.0f, sidebar.h };
        if (frame == 100) cui_input_mouse_move(ui, handle.x + handle.w * 0.5f, handle.y + handle.h * 0.5f);
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_move(ui, 300.0f, handle.y + handle.h * 0.5f);
        if (frame == 120) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "sidebarpersist")) {  /* 什么都不做：确认上一次拖出来的宽度真的落盘 */
    } else if (!strncmp(what, "sidebarsplit", 12)) { /* 拖把手；default 是真实双击复位，dragclick 验证拖动后单击不算双击 */
        bool dbl = !strcmp(what, "sidebarsplitdefault");
        bool dragclick = !strcmp(what, "sidebarsplitdragclick");
        bool max = !strcmp(what, "sidebarsplitmax");
        float target = max ? 700.0f : dragclick || dbl ? 340.0f : 300.0f;
        uint64_t drag_end = dbl || dragclick ? 110 : 120;
        cui_rect sidebar = a->sidebar.hidden ? (cui_rect){0} : cui_get_rect(ui, cui_make_id(ui, "sidebar"));
        cui_rect handle = cui_get_rect(ui, cui_make_id(ui, "sidebarsplit"));
        if (handle.w <= 0) handle = (cui_rect){ sidebar.x + sidebar.w + 1.0f, sidebar.y, 6.0f, sidebar.h };
        if (frame == 5) {
            a->test.dump_after = dbl ? 180 : dragclick || max ? 150 : 130;
            if (max) cui_app_set_size(a->ca, 760, 480);
        }
        if (frame == 100) cui_input_mouse_move(ui, handle.x + handle.w * 0.5f, handle.y + handle.h * 0.5f);
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_move(ui, target, handle.y + handle.h * 0.5f);
        if (frame == drag_end) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (dragclick && frame == 111) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (dragclick && frame == 112) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (dbl && frame == 130) {
            cui_input_mouse_move(ui, handle.x + handle.w * 0.5f, handle.y + handle.h * 0.5f);
        }
        if (dbl && frame == 131) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (dbl && frame == 132) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (dbl && frame == 135) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (dbl && frame == 136) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "setsessionclick")) {   /* 在设置框里点掉"启动时恢复上次的标签页"（同 setpick，要等淡入结束）*/
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 110; }
        if (frame == 100) {
            cui_rect r = a->test.row[4];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "termopen")) {      /* 给的是文件：在它所在的文件夹里执行 */
        if (in_src && frame == 5) {
            char file[AFE_PATH_MAX];
            snprintf(file, sizeof file, "%s/sub/inner.txt", in);
            afe_settings_set(a, "terminal", "/usr/bin/touch {path}/标记6.txt");
            afe_terminal_open(a, file);
        }
    } else if (!strcmp(what, "termrun")) {       /* 各种写法的命令，{path} 都换得对 */
        if (in_src && frame == 5) {
            static char dir[AFE_PATH_MAX], file[AFE_PATH_MAX], cmd[AFE_SET_VALUE_MAX];
            snprintf(dir, sizeof dir, "%s/it's $HOME \"q\" (x)", in);
            afe_launch_command(a, "/usr/bin/touch {path}/标记1.txt", dir, "测试", NULL, false);
            afe_launch_command(a, "/usr/bin/touch \"{path}/标记 2.txt\"", dir, "测试", NULL, false);
            afe_launch_command(a, "'/usr/bin/touch' {path}/标记3.txt", dir, "测试", NULL, false);
            afe_launch_command(a, "/usr/bin/touch {path}/it\\'s.txt", dir, "测试", NULL, false);
            snprintf(cmd, sizeof cmd, "/usr/bin/touch -r %s/a.txt", in);   /* 没写 {path}：路径放最后 */
            snprintf(file, sizeof file, "%s/b.txt", in);
            afe_launch_command(a, cmd, file, "测试", NULL, false);
        }
    } else if (!strcmp(what, "termfail")) {      /* 命令跑起来了但没成功：把它自己的报错拿到提示条里 */
        if (in_src && frame == 5) afe_launch_command(a, "/usr/bin/touch /afe-no-such-dir/x", in, "打开终端", NULL, false);
    } else if (!strcmp(what, "termnoprogram")) {
        if (in_src && frame == 5) afe_launch_command(a, "/afe/no/such/program {path}", in, "打开终端", NULL, false);
    } else if (!strcmp(what, "termquote")) {     /* 引号没成对：根本不启动 */
        if (in_src && frame == 5) afe_launch_command(a, "/usr/bin/touch \"abc", in, "打开终端", NULL, false);
    } else if (!strcmp(what, "termsuccess")) {   /* 设置里的"试一下"：成功也说一声 */
        if (in_src && frame == 5) afe_launch_command(a, "/usr/bin/true", in, "打开终端", NULL, true);
    } else if (!strcmp(what, "termmissing")) {   /* 选中的终端已经不在了：挑一个这台机器上没装的 */
        static bool done;
        if (in_src && frame == 5) afe_terminal_scan(a);
        if (in_src && frame > 5 && frame < 80 && !done && !a->terminal.scanning) {
            for (int i = 0; i < afe_terminal_count; i++) {
                if (a->terminal.found & (1u << i)) continue;
                afe_settings_set(a, "terminal", afe_terminals[i].command);
                afe_terminal_open(a, in);
                break;
            }
            done = true;
        }
    } else if (!strcmp(what, "termopenfail")) { /* 自己改的命令里应用不存在：把 open 的话转给用户 */
        if (in_src && frame == 5) {
            afe_settings_set(a, "terminal", "open -b com.example.no-such-terminal {path}");
            afe_terminal_open(a, in);
        }
    } else if (!strcmp(what, "permnoprobe")) {   /* 启动、打开设置其他页都不探测权限 */
        if (frame == 5) { afe_settings_open(a); a->test.dump_after = 130; }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_APPEARANCE], frame, 60);
    } else if (!strcmp(what, "permstates")) {    /* 六项状态：已授权 / 未授权 / 未检测到 / 检测失败 */
        static bool scheduled;
        if (frame == 5) {
            scheduled = false;
            perm_set_errors(a, 0, EACCES, ENOENT, EIO, EPERM, ENOENT);
            afe_settings_open(a);
            a->test.dump_after = 1000000000;
        }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_PERMISSIONS], frame, 60);
        if (!scheduled && a->permissions.runs >= 1) {
            scheduled = true;
            a->test.dump_after = (int)frame + 2;
        }
    } else if (!strcmp(what, "permpanes")) {     /* 未授权项按钮分别打开 FDA 和文件与文件夹页 */
        static int which, denied[AFE_PERM_COUNT], denied_count, done;
        static uint64_t click_at;
        if (frame == 5) {
            which = 0; denied_count = 0; done = 0; click_at = 0;
            perm_set_errors(a, EPERM, EACCES, 0, 0, EPERM, EACCES);
            for (int i = 0; i < AFE_PERM_COUNT; i++)
                if (a->test.perm_errors[i] == EACCES || a->test.perm_errors[i] == EPERM)
                    denied[denied_count++] = i;
            afe_settings_open(a);
            a->test.dump_after = 1000000000;
        }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_PERMISSIONS], frame, 60);
        if (!done && a->permissions.runs >= 1) {
            if (click_at == 0) click_at = frame + 2;
            if (which < denied_count) {
                selftest_click_rect(ui, a->test.perm_btn[denied[which]], frame, click_at);
                if (frame >= click_at + 4) {
                    which++;
                    click_at = frame + 2;
                }
            } else {
                done = 1;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "permrefresh")) {   /* 点「重新检测」后状态刷新 */
        static bool rechecking, done;
        static uint64_t recheck_at;
        if (frame == 5) {
            rechecking = done = false;
            recheck_at = 0;
            perm_set_errors(a, EPERM, EACCES, ENOENT, 0, EPERM, ENOENT);
            afe_settings_open(a);
            a->test.dump_after = 1000000000;
        }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_PERMISSIONS], frame, 60);
        if (!done && !rechecking && a->permissions.runs >= 1 && frame > 60) {
            rechecking = true;
            perm_set_errors(a, 0, 0, 0, 0, 0, 0);
            recheck_at = frame + 2;
        }
        if (rechecking && !done) {
            selftest_click_rect(ui, a->test.perm_recheck, frame, recheck_at);
            if (a->permissions.runs >= 2) {
                done = true;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "permdedupe")) {    /* 已在检测时重复触发不另起任务 */
        static bool done;
        if (frame == 5) {
            done = false;
            perm_set_errors(a, 0, 0, 0, 0, 0, 0);
            afe_settings_open_tab(a, AFE_SET_TAB_PERMISSIONS);
            afe_permissions_probe(a);
            afe_permissions_probe(a);
            a->test.dump_after = 1000000000;
        }
        if (!done && a->permissions.runs >= 1) {
            done = true;
            a->test.dump_after = (int)frame + 2;
        }
    } else if (!strcmp(what, "permstartfail")) { /* 检测任务没启动也不卡在检测中，能再点重试 */
        static bool saw_fail, done;
        static uint64_t retry_at;
        if (frame == 5) {
            saw_fail = done = false;
            retry_at = 0;
            perm_set_errors(a, 0, 0, 0, 0, 0, 0);
            a->test.perm_fail_jobs = 1;
            afe_settings_open(a);
            a->test.dump_after = 1000000000;
        }
        selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_PERMISSIONS], frame, 60);
        if (!saw_fail && a->permissions.job == NULL && a->permissions.status[0] == AFE_PERM_ERROR) {
            saw_fail = true;
            a->test.perm_start_fail_seen = 1;
            retry_at = frame + 2;
        }
        if (saw_fail && !done) {
            selftest_click_rect(ui, a->test.perm_recheck, frame, retry_at);
            if (a->permissions.runs >= 1) {
                done = true;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "permcancel")) {    /* 取消完成后不留在「检测中」，再点「重新检测」能恢复 */
        static bool cancelled, cancel_done, done;
        static uint64_t retry_at;
        if (frame == 5) {
            cancelled = cancel_done = done = false;
            retry_at = 0;
            a->test.perm_delay_ms = 200;         /* 保证取消时任务还在跑，不和完成回调抢时序 */
            perm_set_errors(a, 0, 0, 0, 0, 0, 0);
            afe_settings_open_tab(a, AFE_SET_TAB_PERMISSIONS);
            a->test.dump_after = 1000000000;
        }
        if (!cancelled && a->permissions.job) {
            cancelled = true;
            a->test.perm_delay_ms = 0;
            afe_job_cancel(a->permissions.job);
        }
        if (cancelled && !cancel_done && a->permissions.job == NULL && a->permissions.runs == 0 &&
            a->permissions.status[0] == AFE_PERM_ERROR && a->permissions.error[0] == ECANCELED) {
            cancel_done = true;
            a->test.perm_cancel_seen = 1;
            a->test.perm_cancel_status = a->permissions.status[0];
            a->test.perm_cancel_error = a->permissions.error[0];
            retry_at = frame + 2;
        }
        if (cancel_done && !done) {
            selftest_click_rect(ui, a->test.perm_recheck, frame, retry_at);
            if (a->permissions.runs >= 1 && a->permissions.job == NULL) {
                done = true;
                a->test.dump_after = (int)frame + 2;
            }
        }
    } else if (!strcmp(what, "permstale")) {     /* 旧任务晚到不覆盖新任务的结果 */
        static int phase;
        if (frame == 5) {
            phase = 0;
            a->test.perm_delay_ms = 300;         /* 旧任务慢，确保新任务先完成 */
            perm_set_errors(a, EPERM, EPERM, EPERM, EPERM, EPERM, EPERM);
            afe_permissions_probe(a);
            a->test.dump_after = 1000000000;
        } else if (frame == 6 && phase == 0) {
            phase = 1;
            a->test.perm_delay_ms = 0;
            afe_permissions_release(a);          /* 放弃旧任务：槽位清空，旧任务会被取消 */
            perm_set_errors(a, 0, 0, 0, 0, 0, 0);
            afe_permissions_probe(a);            /* 新任务：全已授权 */
        }
        if (phase == 1 && a->permissions.job == NULL && a->permissions.runs >= 1 &&
            a->test.perm_done_calls >= 2) {
            phase = 2;
            a->test.dump_after = (int)frame + 2;
        }
    } else return false;
    return true;
}
