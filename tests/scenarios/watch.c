#include "internal.h"

static int g_watch_ms;   /* watch 场景：从写盘到被文件监听叫醒隔了多少毫秒（转储完补打一行）*/

bool selftest_watch(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *in = paths->in;
    bool in_src = paths->in_src;
    if (!strcmp(what, "watch")) {
        /* 文件监听（watch.c）：绕开应用自己的操作，直接在磁盘上写几个文件——和别的程序改的
         * 一模一样，应用自己的刷新路径看不见它们。列表里出现新名字、SET watch 涨了，就是监听
         * 自己刷的（这一路没有任何输入回放）。
         * 关键还要验「睡着也能被叫醒」：写完文件就不再约帧了（画面不动，事件循环真的睡死），
         * 能叫醒它的只剩监听投的合成事件；留一颗 30 秒的看门狗，监听万一来不了也不至于吊死，
         * 而且看门狗那帧照样往下走，watch_ms 会从几百毫秒变成三万，断言当场抓住。
         * 相位：1 等启动的活儿干完（读目录、检测终端）；2 直接写：新建 new.txt、建文件夹
         * newdir、把 b.txt 改名成 renamed.txt（动之前先选上 link：重扫完还得选着它，证明按
         * 名字恢复选中这条路在监听触发的刷新上也是通的），写完只约看门狗；3 被叫醒的头一帧：
         * 记下从写盘到醒隔了多少毫秒，然后自己约帧，等列表里出现新名字再放行转储（十五秒还
         * 等不到也放行，让断言拿实际结果说话）；4 转储完补打一行延迟，退出 */
        static double t0 = 0, t_write = 0;
        static int phase = 0, printed = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;         /* 先把转储按住：监听刷完了再放 */
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 && !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char f[AFE_PATH_MAX], g[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s/new.txt", in);
            int fd = open(f, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) close(fd);
            snprintf(f, sizeof f, "%s/newdir", in);
            mkdir(f, 0755);
            /* 先选上一个不被这次改动影响的 link：重扫完还得选着它，证明按名字恢复选中
             * 这条路在监听触发的刷新上也是通的 */
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count; i++)
                if (!strcmp(afe_entry_name(&p->dir, i), "link")) { afe_select_toggle(a, i); break; }
            snprintf(f, sizeof f, "%s/b.txt", in);
            snprintf(g, sizeof g, "%s/renamed.txt", in);
            rename(f, g);
            t_write = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            g_watch_ms = (int)(afe_now_ms() - t_write);   /* 写完之后没约过帧：这一帧只能是被监听叫醒的 */
            phase = 3;
        } else if (phase == 3) {
            bool seen = false;
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count && !seen; i++)
                seen = !strcmp(afe_entry_name(&p->dir, i), "new.txt");
            if (seen || afe_now_ms() - t_write >= 15000.0) { a->test.dump_after = (int)frame + 10; phase = 4; }
        } else if (phase == 4 && a->test.dumped) {
            if (!printed) { printed = 1; printf("SET watch_ms=%d\n", g_watch_ms); fflush(stdout); }
            cui_app_quit(NULL);
            phase = 5;
        }
        if (phase == 1) cui_request_wakeup(ui, 0.05f);           /* 心跳：等启动的活儿干完 */
        else if (phase == 2) cui_request_wakeup(ui, 30.0f);      /* 看门狗：监听叫不醒也得走到转储 */
        else if (phase == 3 || (phase == 4 && !a->test.dumped)) cui_request_wakeup(ui, 0.05f);   /* 醒过来了：照常走完 */
    } else if (!strcmp(what, "watchroot")) {
        /* 监听目录本身被改名走、再改回来（WatchRoot）：绕开应用直接 POSIX 操作。把页签
         * 的目录整个挪走，趁它不在监听路径上的时候往里写个新文件，再挪回原位——挪走、
         * 写文件这两步监听都收不到（不在盯着的路径上），能靠的只有挪回来那次 RootChanged：
         * 事件路径就是监听目录自己，页签靠它才知道过期，恢复后的列表里才有那个趁乱写
         * 进去的新文件。挪回来之后不再约帧（前面几步有心跳保证走得动），这一帧只能是
         * 被监听叫醒的；留一颗 30 秒的看门狗，监听万一来不了也不至于吊死。
         * 相位：1 等启动的活儿干完；2 挪走；3 趁乱写；4 挪回来，只约看门狗；5 被叫醒的
         * 头一帧记下延迟；6 等新文件刷进列表（十五秒等不到也放行，让断言拿实际结果说
         * 话）；7 转储完补打一行延迟，退出 */
        static double t0 = 0, t_op = 0;
        static int phase = 0, printed = 0, root_ms = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;         /* 先把转储按住：监听刷完了再放 */
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 && !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char f[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s.away", in);
            rename(in, f);                   /* 监听着的目录本身被挪走 */
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2 && afe_now_ms() - t_op >= 700.0) {
            char f[AFE_PATH_MAX], g[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s.away", in);
            snprintf(g, sizeof g, "%s/restored.txt", f);
            int fd = open(g, O_WRONLY | O_CREAT | O_EXCL, 0644);   /* 趁乱写：这时监听看不见它 */
            if (fd >= 0) close(fd);
            t_op = afe_now_ms();
            phase = 3;
        } else if (phase == 3 && afe_now_ms() - t_op >= 300.0) {
            char f[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s.away", in);
            rename(f, in);                   /* 挪回原位：监听的根又出现了 */
            t_op = afe_now_ms();
            phase = 4;
        } else if (phase == 4) {
            root_ms = (int)(afe_now_ms() - t_op);   /* 挪回来之后没约过帧：这一帧只能是被监听叫醒的 */
            phase = 5;
        } else if (phase == 5) {
            bool seen = false;
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count && !seen; i++)
                seen = !strcmp(afe_entry_name(&p->dir, i), "restored.txt");
            if (seen || afe_now_ms() - t_op >= 15000.0) { a->test.dump_after = (int)frame + 10; phase = 6; }
        } else if (phase == 6 && a->test.dumped) {
            if (!printed) { printed = 1; printf("SET watchroot_ms=%d\n", root_ms); fflush(stdout); }
            cui_app_quit(NULL);
            phase = 7;
        }
        if (phase == 1 || phase == 2 || phase == 3) cui_request_wakeup(ui, 0.1f);   /* 心跳：前面几步走得动就行 */
        else if (phase == 4) cui_request_wakeup(ui, 30.0f);      /* 看门狗：监听叫不醒也得走到转储 */
        else if (phase == 5 || (phase == 6 && !a->test.dumped)) cui_request_wakeup(ui, 0.05f);   /* 醒过来了：照常走完 */
    } else if (!strcmp(what, "watchpatch")) {
        /* 直接子项增量：建文件、改权限、加替身、改名。转储里应有新名字和 000 权限，
         * 且 patch 计数涨过、fallback 仍是 0。RootChanged 与事件丢失场景另测回退。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/patchtarget", in);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
            if (fd >= 0) close(fd);
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2 && afe_now_ms() - t_op >= 250.0) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/patchtarget", in);
            chmod(path, 0000);
            t_op = afe_now_ms();
            phase = 3;
        } else if (phase == 3 && afe_now_ms() - t_op >= 250.0) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/patchlink", in);
            symlink("patchtarget", path);
            t_op = afe_now_ms();
            phase = 4;
        } else if (phase == 4 && afe_now_ms() - t_op >= 250.0) {
            char from[AFE_PATH_MAX], to[AFE_PATH_MAX];
            snprintf(from, sizeof from, "%s/patchtarget", in);
            snprintf(to, sizeof to, "%s/patchfinal", in);
            rename(from, to);
            chmod(to, 0000);
            t_op = afe_now_ms();
            phase = 5;
        } else if (phase == 5) {
            afe_pane *p = afe_active(a);
            bool target = false, link = false;
            for (int i = 0; i < p->dir.count; i++) {
                const char *name = afe_entry_name(&p->dir, i);
                if (!strcmp(name, "patchfinal")) target = true;
                if (!strcmp(name, "patchlink")) link = true;
            }
            if ((target && link) || afe_now_ms() - t_op >= 15000.0) {
                a->test.dump_after = (int)frame + 10;
                phase = 6;
            }
        } else if (phase == 6 && a->test.dumped) {
            cui_app_quit(NULL);
            phase = 7;
        }
        if (phase >= 1 && phase < 5) cui_request_wakeup(ui, 0.05f);
        else if (phase == 5 || (phase == 6 && !a->test.dumped)) cui_request_wakeup(ui, 0.05f);
    } else return false;
    return true;
}
