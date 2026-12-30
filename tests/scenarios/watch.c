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
            char from[AFE_PATH_MAX], to[AFE_PATH_MAX];
            snprintf(from, sizeof from, "%s/patchtarget", in);
            snprintf(to, sizeof to, "%s/patchfinal", in);
            rename(from, to);
            chmod(to, 0000);
            t_op = afe_now_ms();
            phase = 4;
        } else if (phase == 4 && afe_now_ms() - t_op >= 250.0) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/patchlink", in);
            symlink("patchfinal", path);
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
    } else if (!strcmp(what, "watchdelete")) {
        /* 直接子项删除：先等新建的文件补进列表，再删掉，列表也要增量刷掉。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        static long p0 = 0, f0 = 0;
        static long dp = 0, df = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/gone.txt", in);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) close(fd);
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2 || phase == 3) {
            afe_pane *p = afe_active(a);
            bool seen = false;
            for (int i = 0; i < p->dir.count && !seen; i++)
                seen = !strcmp(afe_entry_name(&p->dir, i), "gone.txt");
            bool want_seen = phase == 2;
            if (((seen == want_seen) && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                if (phase == 2) {
                    char path[AFE_PATH_MAX];
                    snprintf(path, sizeof path, "%s/gone.txt", in);
                    unlink(path);
                    p0 = afe_watch_patch_count();
                    f0 = afe_watch_fallback_count();
                    t_op = afe_now_ms();
                    phase = 3;
                } else {
                    dp = afe_watch_patch_count() - p0;
                    df = afe_watch_fallback_count() - f0;
                    a->test.dump_after = (int)frame + 10;
                    phase = 4;
                }
            }
        } else if (phase == 4 && a->test.dumped) {
            printf("SET watchdelete_delta=%ld|%ld\n", dp, df);
            fflush(stdout);
            cui_app_quit(NULL);
            phase = 5;
        }
        if (phase >= 1 && phase < 4) cui_request_wakeup(ui, 0.05f);
        else if (phase == 4 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchattr")) {
        /* 属性变化单独验证：创建先落定，再 chmod，增量计数要从这一步之后涨。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        static long p0 = 0, f0 = 0;
        static long dp = 0, df = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/attr.txt", in);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) close(fd);
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2 || phase == 3) {
            afe_pane *p = afe_active(a);
            bool seen = false;
            bool mode_ok = false;
            for (int i = 0; i < p->dir.count; i++) {
                if (strcmp(afe_entry_name(&p->dir, i), "attr.txt")) continue;
                seen = true;
                mode_ok = (p->dir.items[i].mode & 07777) == 0600;
            }
            bool ready = phase == 2 ? seen : mode_ok;
            if ((ready && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                if (phase == 2) {
                    char path[AFE_PATH_MAX];
                    snprintf(path, sizeof path, "%s/attr.txt", in);
                    chmod(path, 0600);
                    p0 = afe_watch_patch_count();
                    f0 = afe_watch_fallback_count();
                    t_op = afe_now_ms();
                    phase = 3;
                } else {
                    dp = afe_watch_patch_count() - p0;
                    df = afe_watch_fallback_count() - f0;
                    a->test.dump_after = (int)frame + 10;
                    phase = 4;
                }
            }
        } else if (phase == 4 && a->test.dumped) {
            printf("SET watchattr_delta=%ld|%ld\n", dp, df);
            fflush(stdout);
            cui_app_quit(NULL);
            phase = 5;
        }
        if (phase >= 1 && phase < 4) cui_request_wakeup(ui, 0.05f);
        else if (phase == 4 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchloss")) {
        /* 事件丢失：写完文件后把待补名字全部作废，只能走整目录重读。
         * 转储里要有新文件，fallback 至少一次，回退原因是 1（丢失）。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/lost.txt", in);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) close(fd);
            afe_watch_test_lost(a);
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            bool seen = false;
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count && !seen; i++)
                seen = !strcmp(afe_entry_name(&p->dir, i), "lost.txt");
            if ((seen && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                a->test.dump_after = (int)frame + 10;
                phase = 3;
            }
        } else if (phase == 3 && a->test.dumped) {
            cui_app_quit(NULL);
            phase = 4;
        }
        if (phase >= 1 && phase < 3) cui_request_wakeup(ui, 0.05f);
        else if (phase == 3 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchthrottle")) {
        /* 合并上限：4096 个不同名字不触发节流，再来 1 个必须恰好记一次节流并走整目录回退
         * （原因 3）；同一名字重复 5000 次不涨节流；下一批 4097 个又恰好再记一次。
         * 用自测钩子走和回调相同的 pending_add 路径，不依赖 FSEvents 时序。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        static long base_throttle = 0, base_fallback = 0, base_reload = 0;
        static uint64_t base_gen = 0, first_gen0 = 0;
        static int base_commit = 0, first_commit0 = 0;
        static long bound_cap = -1, bound_over = -1;
        static long first_throttle = -1, first_fallback = -1, first_reload = -1, first_reason = -1;
        static long first_gen = -1;
        static int first_commit = -1;
        static long dup_p0 = 0, dup_t0 = 0, dup_f0 = 0;
        static long dup_throttle = -1, dup_fallback = -1, dup_patch = -1;
        static long second_t0 = 0, second_f0 = 0, second_r0 = 0;
        static long second_throttle = -1, second_fallback = -1, second_reload = -1, second_reason = -1;
        static long second_gen = -1;
        static int second_commit = -1;
        static bool intact = false;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded &&
                   afe_watch_pending_reloads(afe_active(a)->watch_path) == 0) {
            base_throttle = afe_watch_throttled_count();
            base_fallback = afe_watch_fallback_count();
            base_reload = afe_watch_reload_count();
            /* load_gen 在 afe_pane_reload 发起读取前就加一，只能证明「发起过」；任务启动失败
             * 也会让它涨。load_commits 只在 load_done 真正提交结果时加一，两者都涨才算重载完成。 */
            base_gen = afe_active(a)->load_gen;
            base_commit = a->test.load_commits;
            afe_watch_test_flood(a, 4096, true);
            bound_cap = afe_watch_throttled_count() - base_throttle;
            afe_watch_test_flood(a, 1, true);
            bound_over = afe_watch_throttled_count() - base_throttle;
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            afe_pane *p = afe_active(a);
            if ((afe_watch_reload_count() > base_reload && p->load_gen > base_gen &&
                 a->test.load_commits > base_commit &&
                 !p->loading && afe_watch_pending_reloads(p->watch_path) == 0) ||
                afe_now_ms() - t_op >= 15000.0) {
                first_throttle = afe_watch_throttled_count() - base_throttle;
                first_fallback = afe_watch_fallback_count() - base_fallback;
                first_reload = afe_watch_reload_count() - base_reload;
                first_reason = afe_watch_fallback_reason();
                first_gen = (long)(p->load_gen - base_gen);
                first_commit = a->test.load_commits - base_commit;
                bool has_a = false, has_link = false;
                for (int i = 0; i < p->dir.count; i++) {
                    const char *nm = afe_entry_name(&p->dir, i);
                    if (!strcmp(nm, "a.txt")) has_a = true;
                    if (!strcmp(nm, "link")) has_link = true;
                }
                bool index_ok = p->dir.view_count == p->dir.count;
                for (int r = 0; index_ok && r < p->dir.view_count; r++) {
                    int it = p->dir.view[r];
                    if (it < 0 || it >= p->dir.count || p->dir.row_of[it] != r) index_ok = false;
                }
                intact = p->dir.loaded && has_a && has_link && index_ok;
                dup_p0 = afe_watch_patch_count();
                dup_t0 = afe_watch_throttled_count();
                dup_f0 = afe_watch_fallback_count();
                afe_watch_test_flood(a, 5000, false);
                t_op = afe_now_ms();
                phase = 3;
            }
        } else if (phase == 3) {
            afe_pane *p = afe_active(a);
            if ((afe_watch_patch_count() > dup_p0 && !p->loading &&
                 afe_watch_pending_reloads(p->watch_path) == 0) ||
                afe_now_ms() - t_op >= 15000.0) {
                dup_throttle = afe_watch_throttled_count() - dup_t0;
                dup_fallback = afe_watch_fallback_count() - dup_f0;
                dup_patch = afe_watch_patch_count() - dup_p0;
                second_t0 = afe_watch_throttled_count();
                second_f0 = afe_watch_fallback_count();
                second_r0 = afe_watch_reload_count();
                first_gen0 = p->load_gen;
                first_commit0 = a->test.load_commits;
                /* 同一防抖窗口涌入超过两倍上限（8194）个不同名字：只记一次节流，只做一次重载。 */
                afe_watch_test_flood(a, 8194, true);
                t_op = afe_now_ms();
                phase = 4;
            }
        } else if (phase == 4) {
            afe_pane *p = afe_active(a);
            if ((afe_watch_reload_count() > second_r0 && p->load_gen > first_gen0 &&
                 a->test.load_commits > first_commit0 &&
                 !p->loading && afe_watch_pending_reloads(p->watch_path) == 0) ||
                afe_now_ms() - t_op >= 15000.0) {
                second_throttle = afe_watch_throttled_count() - second_t0;
                second_fallback = afe_watch_fallback_count() - second_f0;
                second_reload = afe_watch_reload_count() - second_r0;
                second_reason = afe_watch_fallback_reason();
                second_gen = (long)(p->load_gen - first_gen0);
                second_commit = a->test.load_commits - first_commit0;
                a->test.dump_after = (int)frame + 10;
                phase = 5;
            }
        } else if (phase == 5 && a->test.dumped) {
            printf("SET watchthrottle_bound=%ld|%ld\n", bound_cap, bound_over);
            printf("SET watchthrottle_first=%ld|%ld|%ld|%ld\n",
                   first_throttle, first_fallback, first_reload, first_reason);
            printf("SET watchthrottle_dup=%ld|%ld|%ld\n", dup_throttle, dup_fallback, dup_patch);
            printf("SET watchthrottle_second=%ld|%ld|%ld|%ld\n",
                   second_throttle, second_fallback, second_reload, second_reason);
            printf("SET watchthrottle_reload_gen=%ld|%ld\n", first_gen, second_gen);
            printf("SET watchthrottle_load_commit=%d|%d\n", first_commit, second_commit);
            printf("SET watchthrottle_intact=%d\n", intact ? 1 : 0);
            fflush(stdout);
            cui_app_quit(NULL);
            phase = 6;
        }
        if (phase >= 1 && phase < 5) cui_request_wakeup(ui, 0.05f);
        else if (phase == 5 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchlink")) {
        /* 替身条目显示的是目标的属性：只改目标、不动替身，替身也要跟着更新。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        static long p0 = 0, f0 = 0;
        static long dp = 0, df = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/a.txt", in);
            chmod(path, 0640);
            p0 = afe_watch_patch_count();
            f0 = afe_watch_fallback_count();
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            afe_pane *p = afe_active(a);
            bool link_ok = false;
            for (int i = 0; i < p->dir.count; i++) {
                if (strcmp(afe_entry_name(&p->dir, i), "link")) continue;
                link_ok = (p->dir.items[i].mode & 07777) == 0640;
            }
            if ((link_ok && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                dp = afe_watch_patch_count() - p0;
                df = afe_watch_fallback_count() - f0;
                a->test.dump_after = (int)frame + 10;
                phase = 3;
            }
        } else if (phase == 3 && a->test.dumped) {
            printf("SET watchlink_delta=%ld|%ld\n", dp, df);
            fflush(stdout);
            cui_app_quit(NULL);
            phase = 4;
        }
        if (phase >= 1 && phase < 3) cui_request_wakeup(ui, 0.05f);
        else if (phase == 3 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchbulk")) {
        /* 批量改名：先生成一批文件并等它们补进列表，再一口气全改名。
         * 一次事件批次里同时有旧名字（删除提示）和新名字（新增）。 */
        enum { BULK_N = 8 };
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        static long p0 = 0, f0 = 0;
        static long dp = 0, df = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char path[AFE_PATH_MAX];
            for (int i = 0; i < BULK_N; i++) {
                snprintf(path, sizeof path, "%s/bulk%d", in, i);
                int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
                if (fd >= 0) close(fd);
            }
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            afe_pane *p = afe_active(a);
            int names_n = 0;
            for (int i = 0; i < p->dir.count; i++)
                if (!strncmp(afe_entry_name(&p->dir, i), "bulk", 4)) names_n++;
            if ((names_n == BULK_N && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                char from[AFE_PATH_MAX], to[AFE_PATH_MAX];
                for (int i = 0; i < BULK_N; i++) {
                    snprintf(from, sizeof from, "%s/bulk%d", in, i);
                    snprintf(to, sizeof to, "%s/bulkr%d", in, i);
                    rename(from, to);
                }
                p0 = afe_watch_patch_count();
                f0 = afe_watch_fallback_count();
                t_op = afe_now_ms();
                phase = 3;
            }
        } else if (phase == 3) {
            afe_pane *p = afe_active(a);
            int renamed = 0;
            bool old_left = false;
            for (int i = 0; i < p->dir.count; i++) {
                const char *name = afe_entry_name(&p->dir, i);
                if (!strncmp(name, "bulkr", 5)) renamed++;
                else if (!strncmp(name, "bulk", 4)) old_left = true;
            }
            if ((renamed == BULK_N && !old_left && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                dp = afe_watch_patch_count() - p0;
                df = afe_watch_fallback_count() - f0;
                a->test.dump_after = (int)frame + 10;
                phase = 4;
            }
        } else if (phase == 4 && a->test.dumped) {
            printf("SET watchbulk_delta=%ld|%ld\n", dp, df);
            fflush(stdout);
            cui_app_quit(NULL);
            phase = 5;
        }
        if (phase >= 1 && phase < 4) cui_request_wakeup(ui, 0.05f);
        else if (phase == 4 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchreplace")) {
        /* 目录整体替换：同名路径换成另一个 inode。旧快照的身份对不上，只能整目录重读。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            char away[AFE_PATH_MAX], path[AFE_PATH_MAX];
            snprintf(away, sizeof away, "%s.old", in);
            snprintf(path, sizeof path, "%s/fresh.txt", in);
            rename(in, away);
            mkdir(in, 0755);
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) close(fd);
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            afe_pane *p = afe_active(a);
            bool fresh = false;
            for (int i = 0; i < p->dir.count && !fresh; i++)
                fresh = !strcmp(afe_entry_name(&p->dir, i), "fresh.txt");
            if ((fresh && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                a->test.dump_after = (int)frame + 10;
                phase = 3;
            }
        } else if (phase == 3 && a->test.dumped) {
            cui_app_quit(NULL);
            phase = 4;
        }
        if (phase >= 1 && phase < 3) cui_request_wakeup(ui, 0.05f);
        else if (phase == 3 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else if (!strcmp(what, "watchperm")) {
        /* 目录权限被拿掉：直接子项没法核对，必须整目录重读；权限恢复后再自己刷回来。 */
        static double t0 = 0, t_op = 0;
        static int phase = 0;
        static long reloads0 = 0;
        if (in_src && frame == 2) {
            a->test.dump_after = 1 << 30;
            t0 = afe_now_ms();
            phase = 1;
        } else if (phase == 1 && afe_now_ms() - t0 >= 1500.0 &&
                   !a->terminal.scanning && afe_active(a)->dir.loaded) {
            reloads0 = afe_watch_reload_count();
            chmod(in, 0000);
            t_op = afe_now_ms();
            phase = 2;
        } else if (phase == 2) {
            if (afe_watch_reload_count() > reloads0 || afe_now_ms() - t_op >= 15000.0) {
                chmod(in, 0755);
                t_op = afe_now_ms();
                phase = 3;
            }
        } else if (phase == 3) {
            afe_pane *p = afe_active(a);
            bool back = false;
            for (int i = 0; i < p->dir.count && !back; i++)
                back = !strcmp(afe_entry_name(&p->dir, i), "a.txt");
            if ((back && afe_watch_pending_reloads(p->watch_path) != 1) ||
                afe_now_ms() - t_op >= 15000.0) {
                a->test.dump_after = (int)frame + 10;
                phase = 4;
            }
        } else if (phase == 4 && a->test.dumped) {
            cui_app_quit(NULL);
            phase = 5;
        }
        if (phase >= 1 && phase < 4) cui_request_wakeup(ui, 0.05f);
        else if (phase == 4 && !a->test.dumped) cui_request_wakeup(ui, 0.05f);
    } else return false;
    return true;
}
