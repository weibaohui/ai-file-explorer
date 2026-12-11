/*
 * ui_dialogs.c —— 行内右键菜单、文件区域空白处的右键菜单、各类对话框
 *
 * 右键菜单要挂在"上一个交互控件"上，所以由视图在命中行之后调用；
 * 对话框是模态的，打开期间 afe_input_free 返回 false，底下的手动命中全部停用。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "ai/ai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 行内右键菜单                                                        */
/* ------------------------------------------------------------------ */

void afe_ui_item_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item, bool narrow_anchor) {
    if (narrow_anchor) {
        /* CUI 的弹出层把"锚点上一帧的宽度"当作菜单的最小宽度。列表行的点击面是整行宽的
         * 隐形按钮，直接挂上去菜单会被撑满一行；紧跟着放一个同 id 的 1×1 占位，记录下来的
         * 锚点宽度就成了 1，菜单才会按内容宽度弹在鼠标处 */
        cui_box(ui, .id = "", .width = CUI_PX(1), .height = CUI_PX(1));
    }
    if (!cui_context_menu_begin(ui, "ctx")) return;
    /* 菜单项包在一个滚动容器里：弹出层最高 420 像素，项数多的菜单（文件夹上右键有十四项）
     * 不够放，超出面板的部分会画到背景外面去；装进滚动容器后出滚动条，滚一滚都够得着。
     * 项数少的菜单容器就是内容自己的高度，看不出差别（同「打开方式 ›」的应用列表、设置框的正文）*/
    cui_scroll(ui, .id = "ctxbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0) {
        /* 右键时这一行已经选中。只选了它一个，「打开」开的就是它；连别的项目一起选着，「打开」和
         * 后面那些动作都作用在全部选中项上 */
        bool one = p->sel.count <= 1;
        if (cui_menu_item(ui, "打开", .icon = CUI_ICON_EXTERNAL_LINK, .shortcut = K_CMD "↓")) {
            if (one) afe_defer_open_item(a, item);
            else afe_defer_open_selected(a);       /* 要进文件夹，得等这一帧画完 */
        }
        afe_ui_openwith_menu(ui, a, p, item);      /* 「打开方式 ›」：鼠标停上去，右边展开能打开它的应用 */
        if (p->dir.items[item].is_dir && cui_menu_item(ui, "在终端中打开", .icon = CUI_ICON_TERMINAL)) {
            char full[AFE_PATH_MAX];
            afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, item));
            afe_terminal_open(a, full);
        }
        if (cui_menu_item(ui, "在访达中显示", .icon = CUI_ICON_SEARCH)) afe_reveal(a);
        /* 属性：文件和文件夹都有（只选了一个的时候）。文件的大小自己就有，文件夹的要点了
         * 「计算大小」在后台数 */
        if (one && cui_menu_item(ui, "属性", .icon = CUI_ICON_INFO)) afe_properties(a);
        cui_menu_separator(ui);
        /* 右键时这一行已经选中，下面的动作都作用在选中项上 */
        if (cui_menu_item(ui, "拷贝", .icon = CUI_ICON_COPY, .shortcut = K_CMD "C")) afe_clip_copy(a, false);
        if (cui_menu_item(ui, "剪切", .icon = CUI_ICON_SCISSORS, .shortcut = K_CMD "X")) afe_clip_copy(a, true);
        if (cui_menu_item(ui, "制作副本", .icon = CUI_ICON_LAYERS, .shortcut = K_CMD "D")) afe_duplicate(a);
        if (cui_menu_item(ui, "拷贝路径", .icon = CUI_ICON_LINK, .shortcut = K_OPT K_CMD "C")) afe_copy_path(a);
        cui_menu_separator(ui);
        /* 选了好几项时重命名是灰的：一次只能改一个名字 */
        if (cui_menu_item(ui, "重命名", .icon = CUI_ICON_PENCIL, .shortcut = "F2", .disabled = !one)) afe_rename(a);
        afe_ai_menu(ui, a, p, item);        /* 「AI 智能操作 ›」：鼠标停上去，右边展开能做的事（不带 AI 的构建里什么都不画）*/
        if (cui_menu_item(ui, "移到废纸篓", .icon = CUI_ICON_TRASH_2, .shortcut = K_CMD "⌫", .danger = true)) afe_trash(a);
        if (cui_menu_item(ui, "彻底删除…", .icon = CUI_ICON_CIRCLE_X, .shortcut = K_OPT K_CMD "⌫", .danger = true)) afe_delete(a);
    }
    if (a->selftest) {
        a->dbg_ctx[0] = cui_get_rect(ui, cui_make_id(ui, "打开"));
        a->dbg_ctx[1] = cui_get_rect(ui, cui_make_id(ui, "在访达中显示"));
        a->dbg_ctx[2] = cui_get_rect(ui, cui_make_id(ui, "重命名"));
        a->dbg_ctx[3] = cui_get_rect(ui, cui_make_id(ui, "彻底删除…"));
        a->dbg_ctx[4] = cui_get_rect(ui, cui_make_id(ui, "属性"));
    }
    cui_context_menu_end(ui);
    a->menu_open_frame = cui_frame_count(ui);
}

/* ------------------------------------------------------------------ */
/* 文件区域的空白处                                                    */
/* ------------------------------------------------------------------ */

void afe_ui_file_area_begin(cui_ctx *ui, afe_app *a) {
    a->filearea = cui_get_rect(ui, cui_make_id(ui, "filearea"));                   /* 上一帧的矩形（native_mac.m 要问）*/
    if (a->selftest) a->dbg_list = a->filearea;                                     /* 自测也要用 */
    cui_box_begin(ui, &(cui_box){ .id = "filearea", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL });
    /* 叠层的最底层：不画任何东西，只求有个控件接住空白处的鼠标。有行、有格子的地方
     * 都被后面画的内容盖着，只有空白处才轮到它成为"鼠标底下的控件" */
    /* 鼠标底下是不是这块空白（点着滚动条的时候不是）：从空白处按下左键才开始框选（marquee.c）*/
    a->blank_hover = cui_canvas(ui, "blank", CUI_FILL, CUI_FILL, NULL, NULL, 0).hovered;
}

void afe_ui_file_area_end(cui_ctx *ui, afe_app *a, afe_pane *p) {
    /* 同编号的零尺寸画布。右键按下的那一帧，底下那块画布正被鼠标压着（ui->hot 就是它），
     * 这个成了"上一个交互控件"，cui_context_menu_begin 一比对，菜单就弹在鼠标处。
     * 平时它当菜单的锚点：同一个编号记下的矩形以最后画的为准，宽度是 0，
     * 菜单不会被撑成整块区域那么宽 */
    cui_canvas(ui, "blank", CUI_PX(0), CUI_PX(0), NULL, NULL, 0);
    afe_marquee_draw(ui, a);                     /* 框选的矩形，盖在行的上面 */
    if (cui_context_menu_begin(ui, "blankctx")) {
        /* 空白处的菜单说的是"当前这个文件夹"：新建、粘贴都落在这里，不动已经选中的项目。
         * 菜单项同样包在滚动容器里（理由同行内的那个菜单）*/
        cui_scroll(ui, .id = "blankbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0) {
            if (cui_menu_item(ui, "新建文件夹", .icon = CUI_ICON_FOLDER, .shortcut = K_S K_CMD "N")) afe_new_folder(a);
            if (cui_menu_item(ui, "新建文件", .icon = CUI_ICON_FILE, .shortcut = K_OPT K_CMD "N")) afe_new_file(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "粘贴", .icon = CUI_ICON_CLIPBOARD, .shortcut = K_CMD "V",
                              .disabled = !a->clip.valid || a->clip.count == 0)) afe_paste(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "在终端中打开", .icon = CUI_ICON_TERMINAL)) afe_terminal_open(a, p->dir.path);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "刷新", .icon = CUI_ICON_REFRESH_CW, .shortcut = K_CMD "R")) afe_reload(a);
            if (cui_menu_item(ui, "显示隐藏文件", .icon = CUI_ICON_EYE, .shortcut = K_S K_CMD ".", .checked = p->show_hidden))
                afe_toggle_hidden(a);
            if (a->selftest) {
                a->dbg_menu[0] = cui_get_rect(ui, cui_make_id(ui, "新建文件夹"));
                a->dbg_menu[1] = cui_get_rect(ui, cui_make_id(ui, "新建文件"));
                a->dbg_menu[2] = cui_get_rect(ui, cui_make_id(ui, "粘贴"));
            }
        }
        cui_context_menu_end(ui);
        a->menu_open_frame = cui_frame_count(ui);
    }
    cui_box_end(ui);
}

/* ------------------------------------------------------------------ */
/* 对话框                                                              */
/* ------------------------------------------------------------------ */

/* 新建文件夹、新建文件：输入一个名字，建好后刷新并选中新项目 */
static void dialog_new_entry(cui_ctx *ui, afe_app *a, bool *open, const char *title, const char *label,
                             const char *ok_label, const char *description, bool file) {
    afe_pane *p = afe_active(a);
    cui_dialog(ui, title, open, .width = 420, .description = description) {
        int flags = cui_input(ui, file ? "newfile" : "newfolder", a->dlg_text, sizeof a->dlg_text,
                              .label = label, .autofocus = true);
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) *open = false;
            if (cui_button(ui, ok_label, .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) {
                char err[256];
                bool ok = file ? afe_op_touch(p->dir.path, a->dlg_text, err, sizeof err)
                               : afe_op_mkdir(p->dir.path, a->dlg_text, err, sizeof err);
                if (ok) {
                    *open = false;
                    afe_reload_select(a, a->dlg_text);
                } else {
                    afe_note(a, err, CUI_TONE_DANGER);
                }
            }
        }
    }
}

static void dialog_rename(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "重命名", &a->dlg_rename, .width = 420) {
        int flags = cui_input(ui, "rename", a->dlg_text, sizeof a->dlg_text, .label = "新名称", .autofocus = true);
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dlg_rename = false;
            if (cui_button(ui, "确定", .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) {
                char err[256];
                if (afe_op_rename(a->dlg_target, a->dlg_text, err, sizeof err)) {
                    a->dlg_rename = false;
                    afe_reload_select(a, a->dlg_text);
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
    if (afe_path_resolve(p->dir.path, a->goto_text, resolved, sizeof resolved)) {
        snprintf(preview, sizeof preview, "将打开：%s", resolved);
        hint = preview;
    }
    cui_dialog(ui, "前往文件夹", &a->dlg_goto, .width = 540, .description = "在新标签页里打开") {
        int flags = cui_input(ui, "gotopath", a->goto_text, sizeof a->goto_text,
                              .placeholder = "/tmp、~/.ssh、../ …", .autofocus = true, .clearable = true,
                              .error = a->goto_err[0] ? a->goto_err : NULL, .hint = hint);
        if (flags & CUI_CHANGED) a->goto_err[0] = 0;    /* 一改输入，上一次的报错就收起来 */
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dlg_goto = false;
            if (cui_button(ui, "打开", .variant = CUI_BUTTON_PRIMARY) || (flags & CUI_SUBMITTED)) afe_goto_submit(a);
        }
    }
}

static void dialog_trash(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char desc[256];
    snprintf(desc, sizeof desc, "将把 %d 个项目移到废纸篓，之后可以在访达里恢复。", p->sel.count);
    cui_dialog(ui, "移到废纸篓", &a->dlg_trash, .width = 420, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dlg_trash = false;
            if (cui_button(ui, "移到废纸篓", .variant = CUI_BUTTON_DANGER)) afe_trash_confirm(a);
        }
    }
}

static void dialog_delete(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    char desc[256];
    snprintf(desc, sizeof desc, "将永久删除 %d 个项目。不经过废纸篓，删了就找不回来。", p->sel.count);
    cui_dialog(ui, "彻底删除", &a->dlg_delete, .width = 440, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dlg_delete = false;
            if (a->selftest) a->dbg_del_btn = cui_get_rect(ui, cui_make_id(ui, "删除"));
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
    cui_dialog(ui, "彻底删除", &a->dlg_ql_delete, .width = 440, .description = desc) {
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST)) a->dlg_ql_delete = false;
            if (a->selftest) a->dbg_del_btn = cui_get_rect(ui, cui_make_id(ui, "删除"));
            if (cui_button(ui, "删除", .variant = CUI_BUTTON_DANGER)) afe_quicklook_delete_confirm(a);
        }
    }
}

/* 粘贴时撞了名字：列出前几个同名的，让用户选跳过、保留两者还是替换 */
static void dialog_conflict(cui_ctx *ui, afe_app *a) {
    afe_transfer *t = a->pend_transfer;
    if (!t) { a->dlg_conflict = false; return; }
    char desc[128];
    snprintf(desc, sizeof desc, "这个文件夹里已经有 %d 个同名的项目。", a->pend_conflicts);
    /* persistent + no_close_button：只能从四个按钮里选一个走，否则 pend_transfer 会悬在那里 */
    cui_dialog(ui, t->move ? "移动时遇到同名项目" : "粘贴时遇到同名项目", &a->dlg_conflict,
               .width = 460, .description = desc, .persistent = true, .no_close_button = true) {
        cui_column(ui, .width = CUI_FILL, .gap = 6) {
            char dst[AFE_PATH_MAX];
            int shown = 0;
            for (int i = 0; i < t->count && shown < 5; i++) {
                afe_path_join(dst, sizeof dst, t->dst_dir, t->names[i]);
                if (!afe_op_exists(dst)) continue;
                cui_row(ui, .width = CUI_FILL, .gap = 8) {
                    cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 14, CUI_COLOR_WARNING);
                    cui_text(ui, t->names[i], .size = 13, .nowrap = true);
                }
                shown++;
            }
            if (a->pend_conflicts > shown)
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
    cui_dialog(ui, "快捷键", &a->dlg_shortcuts, .width = 560) {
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
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dlg_shortcuts = false;
        }
    }
}

static void dialog_about(cui_ctx *ui, afe_app *a) {
    cui_dialog(ui, "关于 FileExplorer", &a->dlg_about, .width = 460) {
        cui_column(ui, .width = CUI_FILL, .gap = 10) {
            cui_text(ui, "一个用 C 写的 macOS 文件管理器，界面由 CUI 即时模式库驱动。",
                     .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, "省 CPU 的几条约定：", .size = 13);
            cui_column(ui, .width = CUI_FILL, .gap = 4, .pad_left = 12) {
                cui_text(ui, "· 目录只在进入或刷新时读一次，不在帧循环里读盘", .size = 12,
                         .color = CUI_COLOR_TEXT_SECONDARY);
                cui_text(ui, "· 小目录当场读完，大目录和网络盘交给后台线程，界面不卡", .size = 12,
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
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dlg_about = false;
        }
    }
}

void afe_ui_dialogs(cui_ctx *ui, afe_app *a) {
    if (a->dlg_new_folder) dialog_new_entry(ui, a, &a->dlg_new_folder, "新建文件夹", "名称", "创建",
                                            "在当前文件夹里创建一个新文件夹", false);
    if (a->dlg_new_file)   dialog_new_entry(ui, a, &a->dlg_new_file, "新建文件", "名称（含扩展名）", "创建",
                                            "在当前文件夹里创建一个空的文件", true);
    if (a->dlg_rename)     dialog_rename(ui, a);
    if (a->dlg_goto)       dialog_goto(ui, a);
    if (a->dlg_trash)      dialog_trash(ui, a);
    if (a->dlg_delete)     dialog_delete(ui, a);
    if (a->dlg_ql_delete)  dialog_ql_delete(ui, a);
    if (a->dlg_conflict)   dialog_conflict(ui, a);
    if (a->dlg_shortcuts)  dialog_shortcuts(ui, a);
    if (a->dlg_about)      dialog_about(ui, a);
    if (a->dlg_props)      afe_ui_props_dialog(ui, a);    /* ui_props.c */
    afe_ui_bookmarks(ui, a);            /* 「收藏夹」管理窗口（ui_bookmarks.c；没开就什么都不画）*/
    afe_ui_settings_dialog(ui, a);        /* ui_settings.c */
    afe_props_frame(ui, a);               /* 属性面板已经关了的话，它的后台任务这一帧就收掉 */
}
