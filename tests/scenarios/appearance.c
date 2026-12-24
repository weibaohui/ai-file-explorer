#include "internal.h"

bool selftest_appearance(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    bool in_src = paths->in_src;
    if (!strncmp(what, "palette", 7)) {
        bool choose = !strcmp(what, "palettechoose");
        bool edit = !strcmp(what, "paletteedit") || !strcmp(what, "paletteunreadable");
        bool reset = !strcmp(what, "palettereset");
        if (frame == 5) {
            if (choose || edit || reset) {
                afe_settings_open_tab(a, AFE_SET_TAB_APPEARANCE);
            }
            if (!strcmp(what, "palettedark")) afe_theme_set(a, AFE_THEME_DARK);
            if (!strcmp(what, "palettelight")) afe_theme_set(a, AFE_THEME_LIGHT);
            if (!strcmp(what, "palettedefault")) afe_theme_set_preset(a, 0);
            a->test.dump_after = choose || edit || reset ? 200 : 60;
        }
        if (choose) {
            selftest_click_rect(ui, a->test.palette_preset, frame, 100);
            if (frame == 125 || frame == 126) cui_input_key(ui, CUI_KEY_DOWN, frame == 125, 0);
            if (frame == 128 || frame == 129) cui_input_key(ui, CUI_KEY_ENTER, frame == 128, 0);
        }
        if (edit) {
            cui_rect picker = a->test.palette_picker;
            selftest_click_rect(ui, picker, frame, 100);
            /* 选择器朝下展开，点击弹出层底部的第一个色块。 */
            cui_rect first_swatch = { picker.x + 12, picker.y + picker.h + 207, 22, 22 };
            selftest_click_rect(ui, first_swatch, frame, 125);
            /* 先关闭浮层，再提交草稿。 */
            cui_rect outside = { picker.x + 280, picker.y + picker.h + 32, 1, 1 };
            selftest_click_rect(ui, outside, frame, 135);
            selftest_click_rect(ui, a->test.palette_save, frame, 150);
        }
        if (reset) selftest_click_rect(ui, a->test.palette_reset, frame, 100);
    } else if (!strcmp(what, "extbuttons")) {
        if (frame == 5) {
            afe_settings_open_tab(a, AFE_SET_TAB_APPEARANCE);
            a->test.dump_after = 180;
        }
        selftest_click_rect(ui, a->test.theme_download, frame, 120);
    } else if (!strcmp(what, "extupdatefail") || !strcmp(what, "extupdateok") ||
               !strcmp(what, "extupdatebadsha") || !strcmp(what, "extupdatecancel") ||
               !strcmp(what, "extupdatenosha")) {
        static uint64_t click_at, observe_at;
        bool cancel = !strcmp(what, "extupdatecancel");
        bool nosha = !strcmp(what, "extupdatenosha");
        bool fail = !strcmp(what, "extupdatefail");
        if (frame == 5) {
            afe_settings_open_tab(a, AFE_SET_TAB_APPEARANCE);
            a->test.dump_after = fail ? 320 : 1000000000;
            click_at = observe_at = 0;
        }
        selftest_click_rect(ui, a->test.theme_download, frame, 70);
        if (!fail && click_at == 0 && observe_at == 0) {
            bool confirming = afe_ext_update_awaiting_confirm(a->ext_update);
            cui_rect btn = cancel ? a->test.theme_cancel : a->test.theme_confirm;
            bool rect_ok = confirming && btn.w > 0 && btn.h > 0;
            if (nosha) {
                /* 无法验证时停在确认阶段：看到确认界面就交给结果核对。 */
                if (rect_ok) observe_at = frame + 10;
                else if (frame >= 450) observe_at = frame + 10;
            } else if (rect_ok && (cancel || afe_ext_update_verified(a->ext_update))) {
                click_at = frame + 10;
            } else if (frame >= 450) {
                /* 有限等待：查询或校验失败时也进结果检查，别一直等按钮。 */
                click_at = frame + 10;
            }
        }
        if (click_at != 0) {
            /* selftest_click_rect 只在 click_at 那一帧和之后两帧注入，不能按帧号挡掉。 */
            if (cancel) selftest_click_rect(ui, a->test.theme_cancel, frame, click_at);
            else selftest_click_rect(ui, a->test.theme_confirm, frame, click_at);
            if (frame == click_at + 3) a->test.dump_after = frame + 80;
        } else if (observe_at != 0 && frame == observe_at) {
            a->test.dump_after = frame + 30;
        }
    } else if (!strcmp(what, "extthemeopen")) {
        if (frame == 5) {
            afe_settings_open_tab(a, AFE_SET_TAB_APPEARANCE);
            a->test.dump_after = 180;
        }
    } else if (!strcmp(what, "extthemelimit")) {
        if (frame == 5) {
            afe_theme_refresh(a, true);
            a->test.dump_after = 260;
        }
    } else if (!strcmp(what, "extthemesurface")) {
        if (frame == 5) a->test.dump_after = 200;
    } else if ((!strncmp(what, "theme", 5) || !strncmp(what, "accent", 6)) &&
               strncmp(what, "exttheme", 8) != 0) {
        /* 外观（theme.c）。名字里带着哪个词就做哪件事：
         *   dark / light / system   换成深色、浅色、跟随系统
         *   green / blue            主题色换成绿色、换回蓝色
         *   settings                顺手打开设置框（看「外观」那一节的样子）
         *   click                   在设置框里点：themeclick 点「深色」那一段，accentclick 点绿色的色块 */
        bool swatch = !strncmp(what, "accent", 6);
        bool dark = strstr(what, "dark") != NULL, light = strstr(what, "light") != NULL;
        bool green = strstr(what, "green") != NULL, blue = strstr(what, "blue") != NULL;
        bool dialog = strstr(what, "settings") != NULL || strstr(what, "click") != NULL;
        if (frame == 5) {
            if (dark) afe_theme_set(a, AFE_THEME_DARK);
            else if (light) afe_theme_set(a, AFE_THEME_LIGHT);
            else if (strstr(what, "system")) afe_theme_set(a, AFE_THEME_SYSTEM);
            if (green) afe_theme_set_accent(a, CUI_ACCENT_GREEN);
            else if (blue) afe_theme_set_accent(a, CUI_ACCENT_BLUE);
            if (dialog) afe_settings_open(a);
            a->test.dump_after = dialog ? 200 : 60;
        }
        /* 等设置框淡入完再点。先切到「外观」标签页，再点选择器或色块 */
        if (strstr(what, "click")) selftest_click_rect(ui, a->test.set_tab[AFE_SET_TAB_APPEARANCE], frame, 100);
        if (strstr(what, "click") && frame == 150) {
            cui_rect r = swatch ? a->test.accent[CUI_ACCENT_GREEN] : a->test.theme_seg;
            cui_input_mouse_move(ui, r.x + r.w * (swatch ? 0.5f : 5.0f / 6.0f), r.y + r.h * 0.5f);
        }
        if (strstr(what, "click") && (frame == 151 || frame == 152))
            cui_input_mouse_button(ui, CUI_MOUSE_LEFT, frame == 151);
    } else if (!strncmp(what, "font", 4)) {
        /* 字体（fonts.c）：fontpick 在设置 → 外观里点开字体下拉框，选第 1 个本机字体；
         * 其余名字只看启动后的状态（设置文件里预先写好 font = …） */
        bool pick = !strcmp(what, "fontpick");
        if (frame == 5) {
            if (pick) afe_settings_open_tab(a, AFE_SET_TAB_APPEARANCE);
            a->test.dump_after = pick ? 240 : 90;
        }
        if (pick) {
            selftest_click_rect(ui, a->test.font_select, frame, 100);
            if (frame == 125 || frame == 126) cui_input_key(ui, CUI_KEY_DOWN, frame == 125, 0);
            if (frame == 128 || frame == 129) cui_input_key(ui, CUI_KEY_ENTER, frame == 128, 0);
        }
    } else if (!strcmp(what, "restore")) {       /* 什么都不做：看启动时恢复了哪些标签页 */
    } else if (!strcmp(what, "session")) {       /* 三个标签页，锁一个、涂两个颜色：存盘，下次原样恢复 */
        if (frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            a->browser.tabs[0].locked = true;
            afe_set_tab_color(a, 0, 4);
            afe_tab_insert(a, arg, 1);
            afe_tab_insert(a, sub, 2);
            afe_set_tab_color(a, 2, 1);
            afe_switch_tab(a, 1);                /* 最后开着的是第二个 */
        }
    } else if (!strcmp(what, "setsession")) {    /* 把"启动时恢复上次的标签页"关掉 */
        if (frame == 5) afe_settings_set(a, "session_restore", "0");
    } else if (!strcmp(what, "termfg")) {        /* 跑在前台不退出的命令 */
        /* 结果打成 FG <过了 3 秒还等不等它> <头 0.6 秒的帧数> <之后 1.2 秒的帧数> <它退出后任务表里还剩几个>：
         *   等着它的时候界面每 16 ms 醒一次（帧数多）；过了 3 秒就不该再醒（帧数接近 0），
         *   而它退出之后子进程要被收掉、任务从表里摘掉（剩 0 个）。
         * cui_request_wakeup 每帧只记最早的那一个：后台任务每帧申请的 16 ms 会把这里约的长唤醒冲掉，
         * 所以要等到"它已经被标记成不用等了"的那一帧才约下一次，那时只剩我这一份。
         * 这个场景不能带 --shot：截图模式会一直出帧，量不出"空闲时醒不醒"。
         * 不截图的隐藏窗口启动后只走 3 帧就睡了，所以要赶在第 2 帧把命令发出去 */
        static double t0, t2, t3;
        static int f1, f2, phase;
        if (in_src && frame == 2) {
            t0 = afe_now_ms();
            /* 没写 {path} 的命令会把路径补在最后，所以要包一层 sh：直接写 sleep 4 会变成 sleep 4 / */
            afe_launch_command(a, "/bin/sh -c \"sleep 4\" {path}", "/", "测试：前台命令", NULL, false);
        }
        if (in_src && frame > 2) {
            double t = (afe_now_ms() - t0) / 1000.0;
            bool given_up = !afe_jobs_waiting(a);   /* 长驻子进程已交给系统事件回收 */
            if (getenv("AFE_TRACE")) fprintf(stderr, "TRACE t=%.3f frame=%llu phase=%d jobs=%d given_up=%d redraw=%d\n", t, (unsigned long long)frame, phase, a->jobs != NULL, given_up, cui_needs_redraw(ui));
            if (phase == 0 && t >= 1.0) {
                f1 = (int)frame; phase = 1;
            } else if (phase == 1 && t >= 1.6) {
                a->test.fg[0] = (int)frame - f1;
                phase = 2;
            } else if (phase == 2 && (given_up || t >= 6.0)) {
                a->test.fg[1] = given_up ? 1 : 0;     /* 到 6 秒还没放弃也算 0，下面几项照样量 */
                f2 = (int)frame; t2 = t;
                phase = 3;
                cui_request_wakeup(ui, 1.3f);
            } else if (phase == 3 && t >= t2 + 1.2) {
                a->test.fg[2] = (int)frame - f2;
                t3 = t;
                phase = 4;
                cui_request_wakeup(ui, 0.6f);
            } else if (phase == 4 && t >= t3 + 0.4) {
                int left = 0;
                for (afe_job *j = a->jobs; j; j = j->app_next) left++;
                printf("FG %d %d %d %d\n", a->test.fg[1], a->test.fg[0], a->test.fg[2], left);
                fflush(stdout);
                phase = 5;
                cui_request_wakeup(ui, 1.0f);
            } else if (phase == 5) {
                cui_app_quit(NULL);
            } else if (phase >= 3) {
                cui_request_wakeup(ui, 0.2f);        /* 约的那次来早了：再约一次，别让测试卡死 */
            }
        }
    } else return false;
    return true;
}
