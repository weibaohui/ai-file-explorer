/*
 * ui_settings.c —— 设置对话框
 *
 * 改了马上生效、马上存盘，没有"确定"这一步：关掉对话框就是保存了。
 * 这里只管界面；值存在 afe_app.settings 里，怎么读写文件在 settings.c。外观（明暗、主题色）
 * 怎么用上去在 theme.c。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "ai/ai.h"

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

/* ------------------------------------------------------------------ */
/* 外观：浅色还是深色、主题色（值、怎么用上、色块的颜色都在 theme.c）      */
/* ------------------------------------------------------------------ */

static const char *const k_accent_label[CUI_ACCENT_COUNT] = { "中性", "紫色", "蓝色", "绿色", "琥珀色", "橙色", "珊瑚色", "玫红色" };

typedef struct { cui_color color; bool selected; } afe_swatch;

/* 一个色块：实心的圆点；选中的那个外面多一圈描边 */
static void paint_swatch(cui_ctx *ui, cui_rect r, void *user) {
    const afe_swatch *d = user;
    cui_vec2 c = { r.x + r.w * 0.5f, r.y + r.h * 0.5f };
    float rad = r.w * 0.5f - 3.0f;
    if (d->selected) {
        cui_draw_circle(ui, c, rad, cui_color_of(ui, CUI_COLOR_FOREGROUND));
        cui_draw_circle(ui, c, rad - 1.5f, cui_color_of(ui, CUI_COLOR_BACKGROUND));
        rad -= 3.5f;
    }
    cui_draw_circle(ui, c, rad, d->color);
}

static void appearance_section(cui_ctx *ui, afe_app *a) {
    cui_label(ui, "外观");
    /* 明暗：跟着系统走，或者固定成浅色、深色。一选马上就换，整个窗口连这个设置框一起换 */
    static const char *const modes[] = { "跟随系统", "浅色", "深色" };
    static const char *const mode_icons[] = { CUI_ICON_MONITOR, CUI_ICON_SUN, CUI_ICON_MOON };
    int mode = afe_theme_mode(a);
    if (cui_segmented(ui, "thememode", modes, 3, &mode, .icons = mode_icons)) afe_theme_set(a, mode);
    if (a->selftest) a->dbg_theme_seg = cui_get_rect(ui, cui_last_id(ui));   /* 自测要去点最后一段 */

    /* 主题色：一排色块，点一个就换。选中的那个外面有描边，右边写着它的名字 */
    cui_accent cur = afe_theme_accent(a);
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        for (int i = 0; i < CUI_ACCENT_COUNT; i++) {
            afe_swatch d = { afe_theme_swatch(ui, (cui_accent)i), i == (int)cur };
            char id[16];
            snprintf(id, sizeof id, "accent%d", i);
            /* focusable：Tab 能走到色块上，回车或空格选它 */
            cui_canvas_result r = cui_canvas_ex(ui, id, CUI_PX(28), CUI_PX(28), paint_swatch, &d, sizeof d,
                                                &(cui_canvas_opts){ .focusable = true });
            cui_tooltip(ui, k_accent_label[i]);
            if (a->selftest) a->dbg_accent[i] = cui_get_rect(ui, cui_last_id(ui));
            if (r.clicked) afe_theme_set_accent(a, (cui_accent)i);
        }
        cui_text(ui, k_accent_label[cur], .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
    }
}

void afe_ui_settings_dialog(cui_ctx *ui, afe_app *a) {
    if (!a->dlg_settings) return;
    afe_pane *p = afe_active(a);

    cui_dialog(ui, "设置", &a->dlg_settings, .width = 560) {
        /* 正文放在能滚动的区域里。对话框最高只有窗口减 48 那么高，窗口矮的时候下半截会被截掉、够不着；
         * 现在能滚出来看，底下的「好」一直在 */
        if (a->ai) afe_ai_settings_reveal(ui, a);   /* 从右键菜单的「AI 设置…」进来：把排在最后的 AI 那一栏滚进可见范围 */
        cui_scroll(ui, .id = "setbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0, .fade_edges = true) {
            cui_column(ui, .width = CUI_FILL, .gap = 6) {
                /* 常驻放最顶上：不用滚动就看得见、点得着 */
                bool resident = afe_resident_on(a);
                if (cui_checkbox(ui, "常驻系统状态栏", &resident)) afe_set_resident(a, resident);
                if (a->selftest) { a->dbg_resident = cui_get_rect(ui, cui_last_id(ui)); a->dbg_resident_id = cui_last_id(ui); }

                cui_box(ui, .height = CUI_PX(8));
                appearance_section(ui, a);      /* 外观：浅色还是深色、主题色 */

                cui_box(ui, .height = CUI_PX(8));
                bool anim = afe_anim_on(a);
                if (cui_checkbox(ui, "动画效果", &anim)) afe_set_anim(a, anim);

                cui_box(ui, .height = CUI_PX(8));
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
                                      .label = "命令", .error = error);
                if (flags & (CUI_CHANGED | CUI_SUBMITTED)) save_command(a);

                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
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
                if (cui_checkbox(ui, "显示内存占用", &a->show_perf)) afe_set_show_perf(a, a->show_perf);

                cui_box(ui, .height = CUI_PX(8));
                cui_label(ui, "标签页");
                bool restore = afe_session_restore_on(a);
                if (cui_checkbox(ui, "启动时恢复上次的标签页", &restore))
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

                /* AI 排在最后：前面几栏的位置不给它挪动 */
                afe_ai_settings(ui, a);           /* AI：开不开、接口地址、模型、密钥（ui_ai_settings.c；不带 AI 的构建里什么都不画）*/
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dlg_settings = false;
        }
    }
}
