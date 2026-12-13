/* 模态对话框。打开期间 afe_input_free 会拦住底下的手动命中。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 对话框                                                              */
/* ------------------------------------------------------------------ */

/* 新建文件夹、新建文件：输入一个名字，建好后刷新并选中新项目 */
static void dialog_new_entry(cui_ctx *ui, afe_app *a, bool *open, const char *title, const char *label,
                             const char *ok_label, const char *description, bool file) {
    afe_pane *p = afe_active(a);
    cui_dialog(ui, title, open, .width = 420, .description = description) {
        int flags = cui_input(ui, file ? "newfile" : "newfolder", a->dialogs.text, sizeof a->dialogs.text,
                              .label = label, .autofocus = true);
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) *open = false;
            if (cui_button(ui, ok_label, .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) {
                char err[256];
                bool ok = file ? afe_op_touch(p->dir.path, a->dialogs.text, err, sizeof err)
                               : afe_op_mkdir(p->dir.path, a->dialogs.text, err, sizeof err);
                if (ok) {
                    *open = false;
                    afe_reload_select(a, a->dialogs.text);
                } else {
                    afe_note(a, err, CUI_TONE_DANGER);
                }
            }
        }
    }
}

static void dialog_rename(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "重命名", &a->dialogs.rename, .width = 420) {
        int flags = cui_input(ui, "rename", a->dialogs.text, sizeof a->dialogs.text, .label = "新名称", .autofocus = true);
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.rename = false;
            if (cui_button(ui, "确定", .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) {
                char err[256];
                if (afe_op_rename(a->dialogs.target, a->dialogs.text, err, sizeof err)) {
                    a->dialogs.rename = false;
                    afe_reload_select(a, a->dialogs.text);
                } else {
                    afe_note(a, err, CUI_TONE_DANGER);
                }
            }
        }
    }
}

/* 前往文件夹：输入一个路径，回车（或点「打开」）在新标签页里打开。
 * 相对路径按当前标签页的文件夹算；一边输入一边把换算出来的绝对路径显示在下面（只是字符串换算，不读盘）*/
static void dialog_goto(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char resolved[AFE_PATH_MAX], preview[AFE_PATH_MAX + 16];
    const char *hint = "可以输入 /tmp、~/.ssh 这样的路径，也可以用 ./、../，或者直接写当前文件夹里面的名字";
    if (afe_path_resolve(p->dir.path, a->dialogs.goto_text, resolved, sizeof resolved)) {
        snprintf(preview, sizeof preview, "将打开：%s", resolved);
        hint = preview;
    }
    cui_dialog(ui, "前往文件夹", &a->dialogs.goto_open, .width = 540, .description = "在新标签页里打开") {
        int flags = cui_input(ui, "gotopath", a->dialogs.goto_text, sizeof a->dialogs.goto_text,
                              .placeholder = "/tmp、~/.ssh、../ …", .autofocus = true, .clearable = true,
                              .error = a->dialogs.goto_err[0] ? a->dialogs.goto_err : NULL, .hint = hint);
        if (flags & CUI_CHANGED) { afe_job_detach(&a->dialogs.goto_job); a->dialogs.goto_err[0] = 0; }    /* 一改输入，上一次的报错就收起来 */
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.goto_open = false;
            if (cui_button(ui, "打开", .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) afe_goto_submit(a);
        }
    }
}

static void dialog_trash(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char desc[256];
    snprintf(desc, sizeof desc, "将把 %d 个项目移到废纸篓，之后可以在访达里恢复。", p->sel.count);
    cui_dialog(ui, "移到废纸篓", &a->dialogs.trash, .width = 420, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.trash = false;
            if (cui_button(ui, "移到废纸篓", .variant = CUI_BUTTON_DANGER)) afe_trash_confirm(a);
        }
    }
}

static void dialog_delete(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char desc[256];
    snprintf(desc, sizeof desc, "将永久删除 %d 个项目。不经过废纸篓，删了就找不回来。", p->sel.count);
    cui_dialog(ui, "彻底删除", &a->dialogs.delete, .width = 440, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.delete = false;
            if (a->test.enabled) a->test.del_btn = cui_get_rect(ui, cui_make_id(ui, "删除"));
            if (cui_button(ui, "删除", .variant = CUI_BUTTON_DANGER)) afe_delete_confirm(a);
        }
    }
}

/* 快速预览面板还开着时的那个确认框：删的是正在预览的这一项（面板不会关，确认完接着预览挨着的那一项）。
 * 按键都在 afe_quicklook_keys 里被拦下归对话框，面板里的快捷键先不响应 */
static void dialog_ql_delete(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    char desc[256];
    snprintf(desc, sizeof desc, "将把正在预览的「%s」永久删除。不经过废纸篓，删了就找不回来。", q->name);
    cui_dialog(ui, "彻底删除", &a->dialogs.ql_delete, .width = 440, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dialogs.ql_delete = false;
            if (a->test.enabled) a->test.del_btn = cui_get_rect(ui, cui_make_id(ui, "删除"));
            if (cui_button(ui, "删除", .variant = CUI_BUTTON_DANGER)) afe_quicklook_delete_confirm(a);
        }
    }
}

/* 粘贴时撞了名字：列出前几个同名的，让用户选跳过、保留两者还是替换 */
static void dialog_conflict(cui_ctx *ui, afe_app *a) {
    const afe_conflicts *c = afe_paste_conflicts(a);
    if (!c) { a->dialogs.conflict = false; return; }
    char desc[AFE_PATH_MAX + 96];
    snprintf(desc, sizeof desc, "目标文件夹 %s 中已有 %d 个同名项目。", c->destination, c->count);
    /* persistent + no_close_button：只能从四个按钮里选一个走，否则 transfers.pending 会悬在那里 */
    cui_dialog(ui, c->move ? "移动时遇到同名项目" : "粘贴时遇到同名项目", &a->dialogs.conflict,
               .width = 460, .description = desc, .persistent = true, .no_close_button = true) {
        cui_column(ui, .width = CUI_FILL, .gap = 6) {
            for (int i = 0; i < c->shown; i++) {
                cui_row(ui, .width = CUI_FILL, .gap = 8) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 14, CUI_COLOR_WARNING);
                    cui_text(ui, c->examples[i], .size = 13, .nowrap = true);
                }
            }
            if (c->count > c->shown)
                cui_text(ui, "……", .size = 13, .color = CUI_COLOR_TEXT_MUTED);
            cui_text(ui, "所选的处理方式会用到所有同名的项目上。替换会先把旧的那份移到废纸篓。",
                     .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) afe_paste_resolve(a, AFE_CONFLICT_ASK);
            if (cui_button(ui, "跳过", .variant = CUI_BUTTON_SECONDARY)) afe_paste_resolve(a, AFE_CONFLICT_SKIP);
            if (cui_button(ui, "保留两者", .variant = CUI_BUTTON_SECONDARY)) afe_paste_resolve(a, AFE_CONFLICT_KEEP_BOTH);
            if (cui_button(ui, "替换", .variant = CUI_BUTTON_DANGER)) afe_paste_resolve(a, AFE_CONFLICT_REPLACE);
        }
    }
}

static void shortcut_row(cui_ctx *ui, const char *keys, const char *what) {
    cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 12) {
        cui_box(ui, .width = CUI_PX(168)) { cui_kbd(ui, keys); }
        cui_text(ui, what, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
    }
}

static void dialog_shortcuts(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "快捷键", &a->dialogs.shortcuts, .width = 560) {
        /* 和设置框一样，正文放在能滚动的区域里：对话框最高只有窗口减 48，窗口矮的时候下半截会被截掉 */
        cui_scroll(ui, .id = "keys", .width = CUI_FILL, .height = CUI_FILL, .pad = 0, .fade_edges = true) {
            cui_column(ui, .width = CUI_FILL, .gap = 8) {
                shortcut_row(ui, K_CMD "↑ / " K_CMD "↓", "上一级 / 打开");
                shortcut_row(ui, K_CMD "[ / " K_CMD "]", "后退 / 前进");
                shortcut_row(ui, "↑ ↓ Home End", "移动光标（加 " K_S " 连选）");
                shortcut_row(ui, "PgUp PgDn", "翻页");
                shortcut_row(ui, K_CMD "点 / " K_CTRL "点", "加选一项（再点一下把它去掉）");
                shortcut_row(ui, K_S "点", "从原来选的那一项连选到点的这一项");
                shortcut_row(ui, "Enter", "打开（双击同效）");
                shortcut_row(ui, "空格 / " K_CMD "Y", "快速预览（面板开着时方向键换项目）");
                shortcut_row(ui, "Delete", "快速预览的面板里：正在看的这一项移到废纸篓");
                shortcut_row(ui, K_OPT K_CMD "⌫", "快速预览的面板里：正在看的这一项彻底删除（弹确认框）");
                shortcut_row(ui, K_OPT "空格", "选中 / 取消选中光标所在的项目");
                shortcut_row(ui, K_CMD "A / Esc", "全选 / 取消选择");
                shortcut_row(ui, K_CMD "1 / " K_CMD "2", "列表视图 / 图标视图");
                shortcut_row(ui, K_S K_CMD ".", "显示或隐藏隐藏文件");
                shortcut_row(ui, K_CMD "F", "过滤当前文件夹");
                shortcut_row(ui, K_CMD "R / F5", "重新读取目录");
                shortcut_row(ui, K_CMD "T / " K_CMD "W", "新建标签页 / 关闭标签页");
                shortcut_row(ui, K_S K_CMD "N / " K_OPT K_CMD "N", "新建文件夹 / 新建文件");
                shortcut_row(ui, K_CMD "C / " K_CMD "X / " K_CMD "V", "拷贝 / 剪切 / 粘贴");
                shortcut_row(ui, K_CMD "D", "制作副本");
                shortcut_row(ui, K_CMD "B", "收藏 / 取消收藏当前文件夹");
                shortcut_row(ui, K_OPT K_CMD "B", "管理收藏夹");
                shortcut_row(ui, K_S K_CMD "G", "前往文件夹：输入一个路径，在新标签页里打开");
                shortcut_row(ui, K_OPT K_CMD "C", "拷贝路径");
                shortcut_row(ui, "F2", "重命名");
                shortcut_row(ui, K_CMD "⌫ / " K_OPT K_CMD "⌫", "移到废纸篓 / 彻底删除");
                shortcut_row(ui, K_CMD "I", "显示或隐藏内存占用");
                shortcut_row(ui, K_CMD ",", "设置（比如用哪个终端）");
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.shortcuts = false;
        }
    }
}

static void dialog_about(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "关于 FileExplorer", &a->dialogs.about, .width = 460) {
        cui_column(ui, .width = CUI_FILL, .gap = 10) {
            cui_text(ui, "一个用 C 写的 macOS 文件管理器，界面由 CUI 即时模式库驱动。",
                     .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, "省 CPU 的几条约定：", .size = 13);
            cui_column(ui, .width = CUI_FILL, .gap = 4, .pad_left = 12) {
                cui_text(ui, "· 目录只在进入或刷新时读一次，不在帧循环里读盘", .size = 12,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, "· 目录读取和排序在后台完成，支持快速切换文件夹", .size = 12,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, "· 拷贝、移动、删除都在后台跑，带进度、可取消", .size = 12,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, "· 只构建可见行，十万级目录也是常数开销", .size = 12,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, "· 没有常驻动画；后台任务结束后事件循环睡眠，不产生帧", .size = 12,
                         .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.about = false;
        }
    }
}

void afe_ui_dialogs(cui_ctx *ui, afe_app *a) {
    if (a->dialogs.new_folder) dialog_new_entry(ui, a, &a->dialogs.new_folder, "新建文件夹", "名称", "创建",
                                            "在当前文件夹里创建一个新文件夹", false);
    if (a->dialogs.new_file)   dialog_new_entry(ui, a, &a->dialogs.new_file, "新建文件", "名称（含扩展名）", "创建",
                                            "在当前文件夹里创建一个空的文件", true);
    if (a->dialogs.rename)     dialog_rename(ui, a);
    if (a->dialogs.goto_open)       dialog_goto(ui, a);
    if (a->dialogs.trash)      dialog_trash(ui, a);
    if (a->dialogs.delete)     dialog_delete(ui, a);
    if (a->dialogs.ql_delete)  dialog_ql_delete(ui, a);
    if (a->dialogs.conflict)   dialog_conflict(ui, a);
    if (a->dialogs.shortcuts)  dialog_shortcuts(ui, a);
    if (a->dialogs.about)      dialog_about(ui, a);
    if (a->dialogs.props)      afe_ui_props_dialog(ui, a);    /* ui_props.c */
    afe_ui_bookmarks(ui, a);            /* 「收藏夹」管理窗口（ui_bookmarks.c；没开就什么都不画）*/
    afe_ui_settings_dialog(ui, a);        /* ui_settings.c */
    afe_props_frame(ui, a);               /* 属性面板已经关了的话，它的后台任务这一帧就收掉 */
}
