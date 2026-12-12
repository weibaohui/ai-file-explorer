/*
 * ui_ai_panel.c —— 靠在窗口右边的 AI 面板
 *
 * 这里只管画。清单、方案、任务走到了哪一步都在 ai_task.c（只在界面线程上改），网络和改名都在后台线程上。
 * 面板按任务走到了哪一步画哪一屏：
 *   没有任务   怎么用、会发什么；还没启用的话给一条去设置的路
 *   CREATED    先把「发给谁、发什么」说清楚，选命名策略，点「开始分析」
 *   ANALYZING  进度，能取消
 *   REVIEWING  方案逐条列出来：勾不勾、新名字能改、模型的理由，有问题的写明原因。
 *              底下是「重置」「确认重命名」
 *   EXECUTING 进度，能叫停（叫停是后面的不做，改过的留着，能撤销）
 *   做完了    结果逐条列出来，能撤销、能收起
 *
 * 没有任务、但挂着技能的结果（output=panel 的技能，比如「总结文件内容」）：整页 Markdown
 * 渲染模型的回答，底下「复制」「完成」。任务还在的时候任务优先，收了再显示它。
 *
 * 没有转圈的动画：进度条只画已经问完的批次、已经改完的项数，数字不变它就不动。
 */
#include "ai/ai_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLAN_ROW_H   84.0f    /* 方案里一行的高度：勾选框、新名字的输入框、一行说明 */
#define RESULT_ROW_H 54.0f    /* 结果里一行的高度 */

static bool is_result(int state) {
    return state == AFE_AI_DONE || state == AFE_AI_PARTIAL || state == AFE_AI_RECOVERY;
}

static void panel_header(cui_ctx *ui, afe_app *a, const char *title, bool busy) {
    cui_row(ui, .width = CUI_FILL, .pad_left = 14, .pad_right = 10, .pad_top = 10, .pad_bottom = 8, .gap = 8,
            .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, CUI_ICON_SPARKLES, 16, CUI_COLOR_ACCENT);
        cui_label(ui, title);
        cui_spacer(ui);
        if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM, .disabled = busy,
                            .tooltip = busy ? "改完才能收起" : "收起"))
            afe_ai_panel_toggle(a);
    }
}

/* ------------------------------------------------------------------ */
/* 没有任务                                                             */
/* ------------------------------------------------------------------ */
static void screen_hint(cui_ctx *ui, afe_app *a) {
    char line[192];
    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, "智能重命名");
        cui_text(ui, "选中文件，右键「AI 智能操作」。", .size = 13);
    }
    if (afe_ai_ready(a)) {
        afe_ai_cfg c;
        afe_ai_cfg_load(a, &c);
        char host[256] = "";
        (void)afe_ai_url_check(c.url, host, sizeof host, NULL, 0);
        snprintf(line, sizeof line, "发往 %s · %s", host, c.model);
        cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_MUTED);
    } else {
        cui_text(ui, "还没有启用", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        if (cui_button(ui, "去设置", .icon = CUI_ICON_SETTINGS)) a->pend_kind = AFE_PEND_AI_SETTINGS;
    }
}

/* ------------------------------------------------------------------ */
/* CREATED：说清楚发什么，选命名策略                                    */
/* ------------------------------------------------------------------ */
static void screen_created(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    char host[256] = "", line[224];
    (void)afe_ai_url_check(c.url, host, sizeof host, NULL, 0);

    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, "智能重命名");
        snprintf(line, sizeof line, "%d 项 · 发往 %s · %s", t->n, host[0] ? host : "?", c.model);
        cui_text(ui, line, .size = 13, .nowrap = true);
    }

    cui_label(ui, "命名策略");
    int sel = ai->opt_strategy;
    (void)cui_radio(ui, "项目名称 + 文档类型 + 版本号", &sel, AFE_AI_STRAT_PROJECT);
    (void)cui_radio(ui, "日期 + 文档名称 + 版本号", &sel, AFE_AI_STRAT_DATE);
    (void)cui_radio(ui, "简洁语义命名", &sel, AFE_AI_STRAT_PLAIN);
    if (sel != ai->opt_strategy) { ai->opt_strategy = sel; ai->err[0] = 0; }
    if (ai->opt_strategy == AFE_AI_STRAT_PROJECT)
        (void)cui_input(ui, "aiproj", ai->opt_project, sizeof ai->opt_project, .label = "项目名称", .placeholder = "文件夹名");
    bool txt = ai->opt_text;
    (void)cui_checkbox(ui, "附带文本文件的开头", &txt, .description = "只读 txt、md、csv，每个 1 KB");
    ai->opt_text = txt;
    ai->dbg_text = cui_get_rect(ui, cui_last_id(ui));

    if (cui_button(ui, "开始分析", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_SPARKLES, .full_width = true))
        afe_ai_task_start(a);
    ai->dbg_start = cui_get_rect(ui, cui_make_id(ui, "开始分析"));
    if (ai->err[0]) cui_text(ui, ai->err, .size = 12, .color = CUI_COLOR_DANGER);
}

/* ------------------------------------------------------------------ */
/* ANALYZING：进度                                                      */
/* ------------------------------------------------------------------ */
static void screen_analyzing(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    char host[256] = "", line[224];
    (void)afe_ai_url_check(c.url, host, sizeof host, NULL, 0);
    int done = 0, total = 0;
    if (ai->job) afe_job_read(ai->job, NULL, NULL, &done, &total, NULL);

    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, "正在分析…");
        snprintf(line, sizeof line, "%d 项 · %d 批", t->n, total > 0 ? total : t->batches);
        cui_text(ui, line, .size = 13);
        if (total > 1) cui_progress(ui, (float)done / (float)total, .show_value = false);
        else cui_text(ui, "正在等模型回答…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        snprintf(line, sizeof line, "发往 %s · %s", host[0] ? host : "?", c.model);
        cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
    }
    if (cui_button(ui, "取消", .icon = CUI_ICON_X, .full_width = true)) afe_ai_task_cancel(a);
    ai->dbg_cancel = cui_get_rect(ui, cui_make_id(ui, "取消"));
}

/* 分析没成（或者叫停了）：说原因，能换一种策略重来 */
static void screen_failed_analysis(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    cui_alert(ui, t->state == AFE_AI_CANCELLED ? "已取消" : "没有分析成", .description = t->message,
              .tone = t->state == AFE_AI_CANCELLED ? CUI_TONE_NEUTRAL : CUI_TONE_DANGER);
    if (cui_button(ui, "重新分析", .icon = CUI_ICON_REFRESH_CW, .full_width = true)) {
        t->state = AFE_AI_CREATED;               /* 清单还在：换一种策略再问一遍 */
        t->message[0] = 0;
        ai->err[0] = 0;
    }
    ai->dbg_start = cui_get_rect(ui, cui_make_id(ui, "重新分析"));
    if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
    ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
}

/* ------------------------------------------------------------------ */
/* REVIEWING：方案                                                      */
/* ------------------------------------------------------------------ */
/* 方案里的一行。新名字的输入框直接写在 op->to 上：每敲一个字就核对一遍（不碰磁盘的那几项）*/
static void plan_row(cui_ctx *ui, afe_app *a, int i) {
    afe_ai *ai = a->ai;
    afe_ai_op *op = &ai->task->ops[i];
    bool bad = op->conflict != AFE_AI_C_NONE;
    cui_push_id_int(ui, i);
    cui_column(ui, .width = CUI_FILL, .gap = 4, .pad_top = 8, .clip = true) {
        bool on = op->selected;
        bool changed = cui_checkbox(ui, op->from, &on, .disabled = bad || op->status == AFE_AI_S_DONE);
        if (i == 0) ai->dbg_chk0 = cui_last_id(ui);        /* 自测：记下这两个控件的编号，下面按上一帧的布局取矩形 */
        if (changed) afe_ai_task_toggle(a, i, on);
        int flags = cui_input(ui, "ainew", op->to, sizeof op->to, .size = CUI_SIZE_SM);
        if (flags & CUI_CHANGED) afe_ai_task_edited(a, i, op->to);
        if (flags & (CUI_BLURRED | CUI_SUBMITTED)) afe_ai_task_blur(a, i);
        if (i == 0) {
            ai->dbg_edit = cui_get_rect(ui, cui_last_id(ui));
            ai->dbg_chk = cui_get_rect(ui, ai->dbg_chk0);
        }
        /* 「名字不变」不算出了问题（模型觉得这个文件不用改），不写成警告的颜色 */
        cui_text(ui, bad ? op->why : op->reason, .size = 12, .nowrap = true,
                 .color = !bad ? CUI_COLOR_TEXT_MUTED : op->conflict == AFE_AI_C_SAME ? CUI_COLOR_TEXT_SECONDARY : CUI_COLOR_WARNING);
    }
    cui_pop_id(ui);
}

/* 结果里的一行：原来的名字，下面是改成了什么（或者为什么没改）*/
static void result_row(cui_ctx *ui, afe_app *a, int i) {
    const afe_ai_op *op = &a->ai->task->ops[i];
    const char *icon = CUI_ICON_CIRCLE;
    cui_color color = CUI_COLOR_TEXT_SECONDARY;
    if (op->status == AFE_AI_S_DONE) { icon = CUI_ICON_CIRCLE_CHECK; color = CUI_COLOR_SUCCESS; }
    else if (op->status == AFE_AI_S_FAILED || op->status == AFE_AI_S_UNDO_FAILED) { icon = CUI_ICON_CIRCLE_X; color = CUI_COLOR_DANGER; }
    else if (op->status == AFE_AI_S_SKIPPED) { icon = CUI_ICON_CIRCLE_ALERT; color = CUI_COLOR_WARNING; }
    else if (op->status == AFE_AI_S_UNDONE) icon = CUI_ICON_ROTATE_CCW;
    cui_push_id_int(ui, i);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .pad_top = 8, .align = CUI_ALIGN_START, .clip = true) {
        cui_icon(ui, icon, 16, color);
        cui_column(ui, .width = CUI_FILL, .gap = 2) {
            cui_text(ui, op->from, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            if (op->status == AFE_AI_S_DONE)
                cui_text(ui, op->to, .size = 13, .font = CUI_FONT_MEDIUM, .color = CUI_COLOR_ACCENT, .nowrap = true);
            else if (op->status == AFE_AI_S_UNDONE)
                cui_text(ui, "改回了原来的名字", .size = 13, .nowrap = true);
            else
                cui_text(ui, op->error[0] ? op->error : "没有改", .size = 12, .color = color, .nowrap = true);
        }
    }
    cui_pop_id(ui);
}

/* 方案上面那一行：几条建议、全选、都不改 */
static void strip_review(cui_ctx *ui, afe_app *a) {
    afe_ai_task *t = a->ai->task;
    char line[64];
    cui_row(ui, .width = CUI_FILL, .pad_left = 14, .pad_right = 12, .pad_top = 8, .pad_bottom = 4, .gap = 6,
            .align = CUI_ALIGN_CENTER) {
        snprintf(line, sizeof line, "建议 %d 条", t->op_n);
        cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        cui_spacer(ui);
        if (cui_button(ui, "全选", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) afe_ai_task_select_all(a, true);
        if (cui_button(ui, "都不改", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) afe_ai_task_select_all(a, false);
    }
    if (t->message[0])
        cui_box(ui, .width = CUI_FILL, .pad_x = 14) { cui_text(ui, t->message, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY); }
    if (t->op_n < t->n) {
        char note[64];
        snprintf(note, sizeof note, "%d 项没有建议", t->n - t->op_n);
        cui_box(ui, .width = CUI_FILL, .pad_x = 14) { cui_text(ui, note, .size = 12, .color = CUI_COLOR_TEXT_MUTED); }
    }
}

static void footer_review(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    char line[96];
    int sel = afe_ai_task_selected(t), bad = 0, same = 0;
    for (int i = 0; i < t->op_n; i++) {
        bad += t->ops[i].conflict != AFE_AI_C_NONE && t->ops[i].conflict != AFE_AI_C_SAME;
        same += t->ops[i].conflict == AFE_AI_C_SAME;
    }
    cui_separator(ui);
    cui_column(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
            snprintf(line, sizeof line, "已勾选 %d 项", sel);
            cui_text(ui, line, .size = 13, .nowrap = true);
            if (bad) {
                snprintf(line, sizeof line, "· %d 项有问题", bad);
                cui_text(ui, line, .size = 12, .color = CUI_COLOR_WARNING, .nowrap = true);
            }
            if (same) {
                snprintf(line, sizeof line, "· %d 项名字不变", same);
                cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
            cui_spacer(ui);
            if (cui_button(ui, "重置", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) afe_ai_task_reset(a);
            ai->dbg_reset = cui_get_rect(ui, cui_make_id(ui, "重置"));
        }
        snprintf(line, sizeof line, "确认重命名（%d）", sel);
        if (cui_button(ui, line, .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_CHECK, .full_width = true, .disabled = sel == 0))
            afe_ai_task_confirm(a);
        ai->dbg_confirm = cui_get_rect(ui, cui_last_id(ui));
        if (ai->err[0]) cui_text(ui, ai->err, .size = 12, .color = CUI_COLOR_DANGER);
    }
}

/* ------------------------------------------------------------------ */
/* EXECUTING：进度                                                      */
/* ------------------------------------------------------------------ */
static void screen_executing(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    char line[AFE_PATH_MAX + 64];
    int done = 0, total = 0;
    if (ai->job) afe_job_read(ai->job, NULL, NULL, &done, &total, NULL);
    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, t->message[0] ? t->message : "正在改名…");
        cui_progress(ui, total > 0 ? (float)done / (float)total : 0.0f, .show_value = false);
        snprintf(line, sizeof line, "%d / %d 项", done, total);
        cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
    }
    if (cui_button(ui, "叫停", .icon = CUI_ICON_X, .full_width = true)) afe_ai_task_cancel(a);
    ai->dbg_cancel = cui_get_rect(ui, cui_make_id(ui, "叫停"));
}

/* ------------------------------------------------------------------ */
/* 做完了：结果                                                         */
/* ------------------------------------------------------------------ */
static void strip_result(cui_ctx *ui, afe_app *a) {
    afe_ai_task *t = a->ai->task;
    const char *title = "改好了";
    cui_tone tone = CUI_TONE_SUCCESS;
    if (t->state == AFE_AI_RECOVERY) { title = "改到一半停下了"; tone = CUI_TONE_DANGER; }
    else if (t->state == AFE_AI_PARTIAL) { title = "改了一部分"; tone = CUI_TONE_WARNING; }
    else if (t->ok == 0) title = "都改回去了";
    cui_alert(ui, title, .description = t->message, .tone = tone);
}

static void footer_result(cui_ctx *ui, afe_app *a) {
    afe_ai_task *t = a->ai->task;
    int done = 0;
    for (int i = 0; i < t->op_n; i++) done += t->ops[i].status == AFE_AI_S_DONE;
    cui_separator(ui);
    cui_row(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
        if (done) {
            if (cui_button(ui, "撤销改名", .icon = CUI_ICON_ROTATE_CCW, .full_width = true)) afe_ai_task_undo(a);
            a->ai->dbg_undo = cui_get_rect(ui, cui_make_id(ui, "撤销改名"));
        }
        a->ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
    }
}

/* 分析完了才失败（操作记录写不下来……）：没有改过任何东西，只有一句原因 */
static void screen_failed(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    cui_alert(ui, "没有改成", .description = t->message, .tone = CUI_TONE_DANGER);
    if (cui_button(ui, "回到方案", .icon = CUI_ICON_ARROW_LEFT, .full_width = true)) { t->state = AFE_AI_REVIEWING; t->message[0] = 0; }
    if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
    ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
}

/* 模型一条建议也没给 */
static void screen_empty(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_text(ui, "没有建议", .size = 13);
    }
    if (cui_button(ui, "重新分析", .icon = CUI_ICON_REFRESH_CW, .full_width = true)) {
        ai->task->state = AFE_AI_CREATED;
        ai->task->message[0] = 0;
        ai->err[0] = 0;
    }
    ai->dbg_start = cui_get_rect(ui, cui_make_id(ui, "重新分析"));
    if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
    ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
}

void afe_ai_panel_toggle(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (!ai->panel) { ai->panel = true; return; }
    if (afe_ai_busy(a)) { afe_note(a, "正在改名字", CUI_TONE_WARNING); return; }
    /* 做完的任务留着：下次打开面板还能看到结果、还能撤销。没做完的（还没改过盘上的东西）不要了 */
    if (!ai->task || !is_result(ai->task->state)) afe_ai_task_dismiss(a);
    ai->panel = false;
}

/* ------------------------------------------------------------------ */
/* 技能的结果（output=panel）：Markdown 渲染，能复制、能收               */
/* ------------------------------------------------------------------ */
static void screen_skill_result(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai->result;
    char scroll_id[32];
    snprintf(scroll_id, sizeof scroll_id, "airesult-%u", ai->result_version);
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = 12, .pad_top = 12) {
        cui_scroll(ui, .id = scroll_id, .width = CUI_FILL, .height = CUI_FILL, .gap = 10) {
            cui_card(ui, .width = CUI_FILL, .pad = 12) {
                cui_label(ui, res->skill);
                cui_text(ui, res->src, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
            (void)cui_markdown(ui, "airesultmd", res->text);
        }
    }
    cui_separator(ui);
    cui_row(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        if (cui_button(ui, "复制", .icon = CUI_ICON_COPY, .full_width = true)) {
            if (afe_native_clipboard_set(res->text)) afe_note(a, "已复制到剪贴板", CUI_TONE_SUCCESS);
            else afe_note(a, "复制不进剪贴板", CUI_TONE_DANGER);
        }
        ai->dbg_copy = cui_get_rect(ui, cui_make_id(ui, "复制"));
        if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) {
            afe_ai_result_release(a);              /* 和任务屏的「完成」一样：清掉、面板也收起 */
            ai->panel = false;
        }
        ai->dbg_result_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
    }
}

/* ------------------------------------------------------------------ */
/* 整块面板                                                            */
/* ------------------------------------------------------------------ */
void afe_ai_panel(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    int state = t ? t->state : -1;
    bool listing = t && t->op_n > 0 && (state == AFE_AI_REVIEWING || is_result(state));
    cui_vec2 vp = cui_viewport_size(ui);
    float w = AFE_MIN(360.0f, AFE_MAX(280.0f, vp.x * 0.27f));   /* 窗口窄的时候窄一点，给文件区域留地方 */

    ai->dbg_chk = ai->dbg_edit = ai->dbg_start = ai->dbg_confirm = ai->dbg_reset = ai->dbg_cancel = ai->dbg_undo =
        ai->dbg_done = ai->dbg_text = ai->dbg_copy = ai->dbg_result_done = (cui_rect){ 0, 0, 0, 0 };

    cui_separator(ui);                             /* 和文件区域之间的一道线，同侧栏那一道 */
    cui_column(ui, .id = "aipanel", .width = CUI_PX(w), .height = CUI_FILL, .bg = CUI_COLOR_SURFACE) {
        panel_header(ui, a,
                     t ? "智能重命名" : ai->result ? ai->result->skill : "AI 智能操作",
                     state == AFE_AI_EXECUTING);
        cui_separator(ui);

        if (listing) {
            if (state == AFE_AI_REVIEWING) strip_review(ui, a);
            else strip_result(ui, a);
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = 12) {
                int first, last;
                cui_virtual_list(ui, "aiops", t->op_n, state == AFE_AI_REVIEWING ? PLAN_ROW_H : RESULT_ROW_H, CUI_FILL,
                                 &first, &last) {
                    for (int i = first; i < last; i++) {
                        if (state == AFE_AI_REVIEWING) plan_row(ui, a, i);
                        else result_row(ui, a, i);
                    }
                }
            }
            if (state == AFE_AI_REVIEWING) footer_review(ui, a);
            else footer_result(ui, a);
        } else if (!t && ai->result) {
            screen_skill_result(ui, a);            /* 技能的回答（output=panel）：任务优先，任务收了再显示它 */
        } else {
            cui_scroll(ui, .id = "aibody", .width = CUI_FILL, .height = CUI_FILL, .pad = 12, .gap = 10) {
                if (!t) screen_hint(ui, a);
                else if (state == AFE_AI_CREATED) screen_created(ui, a);
                else if (state == AFE_AI_ANALYZING) screen_analyzing(ui, a);
                else if (state == AFE_AI_EXECUTING) screen_executing(ui, a);
                else if (state == AFE_AI_REVIEWING) screen_empty(ui, a);
                /* FAILED 有两种：方案都有了、动手的时候没成（回到方案），和分析就没成（重新分析）*/
                else if (state == AFE_AI_FAILED && t->op_n > 0) screen_failed(ui, a);
                else screen_failed_analysis(ui, a);      /* 分析没成、取消 */
            }
        }
    }
}
