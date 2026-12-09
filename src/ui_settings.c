/*
 * ui_settings.c —— 设置对话框
 *
 * 改了马上生效、马上存盘，没有"确定"这一步：关掉对话框就是保存了。
 * 这里只管界面；值存在 afe_app.settings 里，怎么读写文件在 settings.c。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <string.h>

/* 命令框里的内容存进设置：去掉两头的空白；清空了等于回到默认的终端 */
static void save_command(afe_app *a) {
    char cmd[AFE_SET_VALUE_MAX];
    snprintf(cmd, sizeof cmd, "%s", a->set_cmd);
    size_t n = strlen(cmd);
    while (n && (cmd[n - 1] == ' ' || cmd[n - 1] == '\t')) cmd[--n] = 0;
    char *v = cmd;
    while (*v == ' ' || *v == '\t') v++;
    afe_settings_set(a, "terminal", v);
}

/* 命令框里当前这一行是哪个终端的默认命令；框空着时按默认的终端算 */
static int selected_terminal(const afe_app *a) {
    return afe_terminal_preset_of(a->set_cmd[0] ? a->set_cmd : afe_terminals[0].command);
}

void afe_ui_settings_dialog(cui_ctx *ui, afe_app *a) {
    if (!a->dlg_settings) return;
    afe_pane *p = afe_active(a);

    cui_dialog(ui, "设置", &a->dlg_settings, .width = 560,
               .description = "改了马上生效，关掉以后也记得住") {
        /* 正文放在能滚动的区域里。对话框最高只有窗口减 48 那么高，窗口矮的时候下半截会被截掉、够不着；
         * 现在能滚出来看，底下的「好」一直在 */
        cui_scroll(ui, .id = "setbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0, .fade_edges = true) {
            cui_column(ui, .width = CUI_FILL, .gap = 6) {
                cui_label(ui, "在终端中打开");
                /* 列的是检测到已经装了的终端。点一个，就是把它的默认命令填到下面的命令框里；
                 * 没装的只有"当前选的正是它"时才列出来，免得选了个不存在的却不知道 */
                int sel = selected_terminal(a);
                int picked = -1;
                if (a->term_scanning && !a->term_found)
                    cui_text(ui, "正在找装了哪些终端…", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
                for (int i = 0; i < afe_terminal_count; i++) {
                    bool installed = (a->term_found & (1u << i)) != 0;
                    if (installed) {
                        if (cui_radio(ui, afe_terminals[i].label, &sel, i)) picked = i;
                        /* 自测用：记下第一个可选的第三方终端的位置，好让合成输入去点它。
                         * 控件的矩形要等下一帧才查得到，所以每帧都更新（dbg_pick 存的是序号加一）*/
                        if (a->selftest && i > 0 && (a->dbg_pick == 0 || a->dbg_pick == i + 1)) {
                            a->dbg_pick = i + 1;
                            a->dbg_row[2] = cui_get_rect(ui, cui_last_id(ui));
                        }
                    } else if (i == sel) {
                        if (cui_radio(ui, afe_terminals[i].label, &sel, i,
                                      .description = "没有找到这个应用，可能已经被移走或删掉了")) picked = i;
                    }
                }
                if (picked >= 0) {
                    snprintf(a->set_cmd, sizeof a->set_cmd, "%s", afe_terminals[picked].command);
                    save_command(a);
                }

                /* 命令可以自己改：换成别的程序、加参数都行。改完和哪个终端的默认命令都不一样，
                 * 就是自定义命令，上面的小圆点全部空着 */
                char err[128];
                const char *error = afe_command_check(a->set_cmd, err, sizeof err) ? NULL : err;
                int flags = cui_input(ui, "termcmd", a->set_cmd, sizeof a->set_cmd,
                                      .label = "命令", .error = error,
                                      .hint = "{path} 会换成文件夹的路径。按空白拆成参数后直接执行，不经过 shell，"
                                              "所以路径里有空格或引号也没关系");
                if (flags & (CUI_CHANGED | CUI_SUBMITTED)) save_command(a);

                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_text(ui, "试的时候会真的把终端打开", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
                    cui_spacer(ui);
                    if (cui_button(ui, "用当前文件夹试一下", .icon = CUI_ICON_PLAY)) {
                        save_command(a);
                        afe_launch_command(a, a->set_cmd, p->dir.path, "打开终端", NULL, true);
                    }
                }

                cui_box(ui, .height = CUI_PX(8));  /* 两个设置之间留一点空 */
                afe_ui_openwith_settings(ui, a);   /* 打开方式：哪些扩展名用哪个应用打开（ui_openwith.c）*/

                cui_box(ui, .height = CUI_PX(8));
                cui_label(ui, "状态栏");
                if (cui_checkbox(ui, "显示性能信息", &a->show_perf,
                                 .description = "状态栏右下角的读盘耗时、帧耗时和累计帧数"))
                    afe_set_show_perf(a, a->show_perf);

                cui_box(ui, .height = CUI_PX(8));
                cui_label(ui, "标签页");
                bool restore = afe_session_restore_on(a);
                if (cui_checkbox(ui, "启动时恢复上次的标签页", &restore,
                                 .description = "记着上次开着哪些文件夹、哪些锁定了、是什么颜色"))
                    afe_settings_set(a, "session_restore", restore ? "1" : "0");
                if (a->selftest) a->dbg_row[4] = cui_get_rect(ui, cui_last_id(ui));   /* 自测要去点它 */

                cui_box(ui, .height = CUI_PX(8));
                cui_label(ui, "侧栏的「个人收藏」");
                /* 只列这个机器上有的文件夹（和侧栏里出现的条件一样），勾掉的不进侧栏。排成四列，对话框不至于太高 */
                cui_box(ui, .dir = CUI_GRID, .columns = 4, .width = CUI_FILL, .gap = 2) {
                    for (int i = 0; i < afe_favorite_count; i++) {
                        if (!(a->favorite_exists & (1u << i))) continue;
                        bool on = afe_favorite_shown(a, i);
                        if (cui_checkbox(ui, afe_favorites[i].label, &on)) afe_set_place_hidden(a, i, !on);
                        if (a->selftest && i == AFE_DBG_FAVORITE) a->dbg_row[5] = cui_get_rect(ui, cui_last_id(ui));
                    }
                }
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dlg_settings = false;
        }
    }
}
