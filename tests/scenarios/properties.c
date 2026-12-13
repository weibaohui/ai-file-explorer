#include "internal.h"

bool selftest_properties(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *in = paths->in;
    if (!strncmp(what, "prop", 4)) {
        /* 文件夹的「属性」面板（props.c / ui_props.c）。状态看 SET prop_* 行。
         *   props          沙盒里：右键第一行（sub）→ 菜单里点「属性」→ 等基本信息读到 → 点「计算大小」→ 等算完。
         *                  sub 里面有子文件夹、一个没权限的文件夹、两个替身（selftest.sh 事先摆好）
         *   propsbig       当前文件夹（四万个文件的那个）：打开它的属性，点「计算大小」，量统计期间界面卡不卡
         *   propsstop      同上，但把统计拖慢（每看 128 项睡 3 毫秒），统计进行了 250 毫秒时按 Esc 关掉面板：
         *                  统计必须马上停（看它停在第几项、从关面板到工作线程收手隔了多久）
         *   propsstopbtn   同上，但点的是面板上的「停止」：面板不关，按钮变回「计算大小」；再点一次，这回算完
         *   propsgone      打开一个不在了的文件夹：面板说明读不到，「计算大小」不画
         *   propsrun       只为截图：把统计拖得很慢（每看 128 项睡 20 毫秒），截到「正在统计…」的样子
         *   propshidden    沙盒里的 .vault：名字以点开头（隐藏）、锁着（uchg）的空文件夹
         *   propslink      沙盒里的 sublink：指回 sub 的替身，面板说的该是它指的那个文件夹
         *   propsfile      沙盒里的 a.txt：文件也有「属性」，大小是它自己的字节数，没有「计算大小」*/
        static int stage = 0, watch_after_close = -1, printed = 0, esc_sent = 0;
        static int first_stopped = 0, first_seen = 0;
        static uint64_t t1 = 0, t3 = 0, stop_at = 0, esc_frame = 0;
        static double t_run = -1.0, first_stop_ms = -1.0, first_scan_ms = 0.0;
        afe_props *ps = &a->props;
        bool via_menu = !strcmp(what, "props") || !strcmp(what, "propsfile"), gone = !strcmp(what, "propsgone");
        bool file_props = !strcmp(what, "propsfile");
        int ctx_row = file_props ? 2 : 0;             /* propsfile 右键第 3 行的 a.txt（sub、a.zzqq、a.txt）*/
        bool hidden_dir = !strcmp(what, "propshidden"), link_dir = !strcmp(what, "propslink");
        bool by_esc = !strcmp(what, "propsstop"), by_button = !strcmp(what, "propsstopbtn");
        if (frame == 5) {
            stage = 0;
            watch_after_close = -1;
            printed = esc_sent = 0;
            stop_at = 0;
            t_run = -1.0;
            a->test.dump_after = 1000000;                     /* 什么时候打由这里定：等该发生的都发生了
                                                             （转储另外还要等没有要盯的后台任务）*/
            a->test.props_delay_us = !strcmp(what, "propsrun") ? 20000 : by_esc || by_button ? 3000 : 0;
            char special[AFE_PATH_MAX];
            if (gone) afe_props_show(a, "/afe-selftest-no-such-dir/no-such-folder");
            else if (hidden_dir || link_dir) {
                snprintf(special, sizeof special, "%s/%s", in, hidden_dir ? ".vault" : "sublink");
                afe_props_show(a, special);
            } else if (!via_menu) afe_props_show(a, afe_active(a)->dir.path);
        }
        if (stage == 0) {
            if (via_menu) {
                cui_rect crow = a->test.row[0]; crow.y += (float)ctx_row * AFE_ROW_H;
                selftest_ctx_click(ui, a, frame, 40, crow, 4);   /* 右键那一行 → 第 140 帧点「属性」*/
                if (a->dialogs.props && ps->state == AFE_PROPS_READY) { stage = 1; t1 = frame; }
            } else if (ps->state != AFE_PROPS_LOADING) {
                stage = 1;
                t1 = frame;
            }
        } else if (stage == 1) {
            if (gone) {
                if (frame == t1 + 20) a->test.dump_after = frame + 3;
            } else if (file_props || !ps->info.is_dir) {
                /* 文件的属性：大小自己就有，没有「计算大小」按钮——直接收工打转储 */
                if (frame == t1 + 20) a->test.dump_after = frame + 3;
            } else {
                selftest_click_rect(ui, ps->dbg_btn, frame, t1 + 30);     /* 面板淡入完，点「计算大小」*/
                if (frame == t1 + 32) stage = 2;
            }
        } else if (stage == 2) {
            if (ps->size_state == AFE_SIZE_RUNNING && t_run < 0.0) t_run = cui_time(ui);
            bool midway = t_run >= 0.0 && cui_time(ui) - t_run >= 0.25;   /* 统计进行了 250 毫秒：停在半路上 */
            if (by_esc) {
                if (midway && !esc_sent) {
                    cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);           /* 关掉面板 */
                    esc_sent = 1;
                    esc_frame = frame;
                }
                if (esc_sent && frame == esc_frame + 1) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
                if (!a->dialogs.props && watch_after_close < 0)
                    watch_after_close = afe_jobs_waiting(a) ? 1 : 0;      /* 关掉以后界面还等不等它 */
                if (watch_after_close >= 0 && !ps->size_job && !ps->info_job && ps->dbg_stopped) {
                    stage = 3;                                            /* 线程收手了，收尾也做完了 */
                    a->test.dump_after = frame + 3;
                }
            } else if (by_button) {
                if (midway && !stop_at) stop_at = frame;
                if (stop_at) selftest_click_rect(ui, ps->dbg_btn, frame, stop_at);   /* 点「停止」：面板不关 */
                if (stop_at && frame > stop_at + 4 && !ps->size_job && ps->dbg_stopped) {
                    first_stopped = ps->dbg_stopped;                      /* 头一趟是被叫停的，记下来 */
                    first_seen = ps->dbg_seen;
                    first_stop_ms = ps->dbg_stop_ms;
                    first_scan_ms = a->test.props_scan_ms;
                    stage = 4;
                    t3 = frame;
                }
            } else if (ps->size_state == AFE_SIZE_DONE || (ps->size_state == AFE_SIZE_NONE && frame > t1 + 36)) {
                stage = 5;                                                /* 算完了（没点着按钮的话原样打出来看）*/
                a->test.dump_after = frame + 3;
            }
        } else if (stage == 4) {
            selftest_click_rect(ui, ps->dbg_btn, frame, t3 + 5);          /* 再点一次「计算大小」，这回算完 */
            if (ps->size_state == AFE_SIZE_DONE) { stage = 5; a->test.dump_after = frame + 3; }
        }
        if (a->test.dumped && !printed) {
            printed = 1;
            printf("SET prop_close_watch=%d\n", watch_after_close);       /* 关掉面板后的头一帧界面还等不等那个任务 */
            printf("SET prop_first=%d|%d|%.1f|%.0f\n", first_stopped, first_seen, first_stop_ms, first_scan_ms);
        }
        /* 这些场景全程自己约着下一帧（每秒 50 次）。截图模式也不是一直出帧：后台任务一收尾、画面不再变，
         * 事件循环就睡了（这正是要的）。可是 (1) 场景还没走完的时候要等「线程收手以后再过两帧」这种条件，
         * (2) --shot 要等帧数到了上限才拍图、程序才退，转储打完以后没有唤醒的话帧来得很慢很慢（满负载下
         * 最后几百帧走了好几分钟）。自己约着，两件事都有着落；场景就算出错，到帧数上限也一定会退出 */
        cui_request_wakeup(ui, 0.02f);
    } else if (!strcmp(what, "wakeprops")) {
        /* 名字别用 prop 开头：上面那个块按前缀接场景（我叫过一次 propswake，被它接走，界面睡了再没醒过）。
         * 不带 --shot（截图模式一直出帧，量不出醒不醒）。等启动时的活儿都干完（检测终端、读目录），打开当前
         * 文件夹（四万个文件的那个）的属性，点「计算大小」，统计拖慢到三秒左右；这里自己每 0.5 秒约一次
         * 唤醒当心跳。量两段：
         *   统计进行中的 1 秒里界面醒了几次（统计自己每 120 毫秒约一次，加上心跳，十次上下）
         *   关掉面板以后的 1 秒里醒了几次（只剩心跳，两三次），线程是不是收手了
         * 结果打成 WAKE <统计中的 1 秒> <关掉以后的 1 秒> <是不是被叫停的> <停在第几项> <从关到收手多少毫秒>
         * <关掉以后那一秒本程序自己的平均 CPU，百分数乘 10>（就是「运行状态」小窗里 CPU 占用的算法） */
        static double t0 = 0, tc = 0, t_open = 0;
        static int f0 = 0, fc = 0, phase = 0;
        afe_props *ps = &a->props;
        if (frame == 2) {                    /* 赶在窗口睡着之前：不截图的隐藏模式只走 3 帧就睡 */
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 2500.0 && !a->terminal.scanning && afe_active(a)->dir.loaded) {
            a->test.props_delay_us = 10000;   /* 启动时的活儿都干完了，再打开面板 */
            afe_props_show(a, afe_active(a)->dir.path);
            t_open = afe_now_ms();
            phase = 2;
        } else if (phase == 2 && afe_now_ms() - t_open >= 1000.0 && ps->state == AFE_PROPS_READY) {
            afe_props_size_start(a);        /* 面板淡入完（那期间界面本来就要出帧），开始统计 */
            t0 = afe_now_ms();
            f0 = (int)frame;
            phase = 3;
        } else if (phase == 3 && afe_now_ms() - t0 >= 1000.0) {
            a->test.fg[0] = (int)frame - f0;                            /* 统计进行中的 1 秒 */
            a->test.fg[2] = cui_needs_redraw(ui) ? 1 : 0;               /* 那一刻界面自己还有没有要重画的 */
            a->dialogs.props = false;                                      /* 关掉面板 */
            tc = afe_now_ms();
            fc = (int)frame;
            afe_res_restart(a, cui_time(ui), false);
            afe_res_sample(a, cui_time(ui));   /* 从这一刻记起：量关掉以后的这一秒，程序自己用了多少 CPU */
            phase = 4;
        } else if (phase == 4 && afe_now_ms() - tc >= 1020.0) {          /* 多等 20 毫秒：取样窗口要实打实满一个整秒 */
            a->test.fg[1] = (int)frame - fc;                            /* 关掉以后的 1 秒 */
            phase = 5;
            afe_res_sample(a, cui_time(ui));  /* 满一秒了 */
            printf("WAKE %d %d %d %d %.1f %d %d\n", a->test.fg[0], a->test.fg[1], ps->dbg_stopped, ps->dbg_seen,
                   ps->dbg_stop_ms, a->test.fg[2], (int)(a->status.self_cpu * 10.0f + 0.5f));
            fflush(stdout);
        } else if (phase == 5) {
            cui_app_quit(NULL);
        }
        if (phase >= 1) cui_request_wakeup(ui, phase <= 2 ? 0.1f : 0.5f);  /* 心跳 */
    } else return false;
    return true;
}
