/*
 * ui_ai_panel.c —— 靠在窗口右边的 AI 面板
 *
 * 这里只管画。清单、方案、任务走到了哪一步都在 rename/task.c（只在界面线程上改），网络和改名都在后台线程上。
 * 面板按任务走到了哪一步画哪一屏：
 *   没有任务   怎么用、会发什么（模型可以现场换一个：模型选择器）；还没启用的话给一条去设置的路
 *   CREATED    先把「发给谁、发什么」说清楚，选命名策略，点「开始分析」
 *   ANALYZING  agent 状态条 + 步骤轨道 + 每一批一个工具调用行，能取消
 *   REVIEWING  方案逐条列出来：勾不勾、新名字能改、新旧的对比（单行 diff）、模型的理由。
 *              底下是「重置」「确认重命名」
 *   EXECUTING  agent 状态条 + 步骤轨道（写记录 → 逐项改名 → 刷新），能叫停
 *   做完了    结果逐条列出来，能撤销、能收起
 *
 * 没有任务、但挂着技能的对话（output=panel 的技能，比如「总结文件内容」）：聊天那一套——
 * 请求是右边的气泡，回答整段 Markdown，底下回复操作条（复制/重新生成/赞踩），
 * 最下面追问输入框（busy 时发送变停止）。回答还在到货（技能首答或追问）时是
 * 打字三点，出了第一个字就流式渲染。技能任务还在跑、对话还没挂出来时：先画
 * 「生成中」那一屏，到字就流式显示。任务在的时候任务优先。
 *
 * 没有转圈的动画：进度只画已经问完的批次、已经改完的项数，数字不变它就不动。
 */
#include "../ai_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLAN_ROW_H   148.0f    /* 方案里一行的高度：勾选框、新名字的输入框、新旧对比的 diff、一行说明 */
#define RESULT_ROW_H 54.0f     /* 结果里一行的高度 */
#define LIVE_SNAPSHOT_MAX 65536   /* 流式回答一帧最多渲染这么多：更长的回答流式期间显示开头这段，
                                   * 收完显示全文（cui_markdown 是整块重画，没有增量的画法）*/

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
/* 模型选择器（面板和设置共用）：名单里的模型一行一个，选中即换           */
/* ------------------------------------------------------------------ */
void afe_ai_model_picker(cui_ctx *ui, afe_app *a, const char *id, bool ghost) {
    afe_ai *ai = a->ai;
    char names[8][64];
    int n = afe_ai_models_load(a, names, 8);
    if (n <= 0) return;
    cui_model models[8];
    memset(models, 0, sizeof models);
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    int sel = 0;
    for (int k = 0; k < n; k++) {
        models[k].name = names[k];
        if (!strcmp(names[k], c.model)) sel = k;
    }
    if (cui_model_picker(ui, id, models, n, &sel, .placement = CUI_PLACE_BOTTOM_START, .ghost = ghost)) {
        char line[96];
        if (!afe_ai_model_use(a, names[sel])) {       /* 设置存满了：界面别动，实话实说 */
            afe_note(a, "没换成（设置没存上）", CUI_TONE_DANGER);
        } else {
            if (ai->s_filled) snprintf(ai->s_model, sizeof ai->s_model, "%s", names[sel]);
            snprintf(line, sizeof line, "换成了 %s", names[sel]);
            afe_note(a, line, CUI_TONE_SUCCESS);
        }
    }
    ai->dbg_model = cui_get_rect(ui, cui_make_id(ui, id));
}

/* ------------------------------------------------------------------ */
/* 没有任务                                                             */
/* ------------------------------------------------------------------ */
static void screen_hint(cui_ctx *ui, afe_app *a) {
    cui_empty_state(ui, "没有正在进行的任务", .icon = CUI_ICON_SPARKLES);
    if (afe_ai_ready(a)) {
        afe_ai_cfg c;
        afe_ai_cfg_load(a, &c);
        char host[256] = "";
        (void)afe_ai_url_check(c.url, host, sizeof host, NULL, 0);
        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, host[0] ? host : "?", .size = 12, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            afe_ai_model_picker(ui, a, "aimodelhint", false);
        }
        /* 最近对话：完成、换文件跑技能收进来的那几场。点一场接着问 */
        int hn = afe_ai_history_count(a);
        if (hn > 0) {
            cui_label(ui, "最近对话");
            for (int k = 0; k < hn; k++) {
                const afe_ai_result *h = afe_ai_history_at(a, k);
                if (!h) break;
                cui_push_id_int(ui, k);
                if (cui_list_item(ui, h->skill, .icon = CUI_ICON_SPARKLES, .subtitle = h->src))
                    afe_ai_history_pick(a, k);
                cui_pop_id(ui);
            }
        }
    } else {
        cui_text(ui, "还没有启用", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        if (cui_button(ui, "去设置", .icon = CUI_ICON_SETTINGS)) afe_defer_ai_settings(a);
    }
    /* 操作记录历史：只读列表，点开看逐项明细。即使 AI 没启用也能看 */
    afe_ai_jhist_list_ensure(a);
    int jn = a->ai->jlist_n;
    if (jn > 0) {
        cui_label(ui, "任务记录");
        for (int k = 0; k < jn; k++) {
            const afe_ai_jsum *e = &a->ai->jlist[k];
            char trail[32];
            snprintf(trail, sizeof trail, "%d/%d", e->done, e->op_n);
            cui_push_id_int(ui, k);
            if (cui_list_item(ui, afe_ai_jhist_state_label(e->state),
                              .icon = e->corrupt ? CUI_ICON_CIRCLE_ALERT : CUI_ICON_HISTORY,
                              .subtitle = e->corrupt ? e->name : e->root[0] ? e->root : e->name,
                              .trailing = e->corrupt ? NULL : trail))
                afe_ai_jhist_open(a, k);
            if (k == 0) a->ai->dbg_jitem = cui_get_rect(ui, cui_last_id(ui));
            cui_pop_id(ui);
        }
    }
}

/* ------------------------------------------------------------------ */
/* CREATED：说清楚发什么，选命名策略                                    */
/* ------------------------------------------------------------------ */
static void screen_created(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    const afe_ai_task *t = ai->task;
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    char host[256] = "", line[224];
    (void)afe_ai_url_check(c.url, host, sizeof host, NULL, 0);

    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, t->kind == AFE_AI_TASK_ORGANIZE ? "AI 整理此文件夹" : "智能重命名");
        snprintf(line, sizeof line, "%d 项 · 发往 %s · %s", t->n, host[0] ? host : "?", c.model);
        cui_text(ui, line, .size = 13, .nowrap = true);
    }

    if (t->kind != AFE_AI_TASK_ORGANIZE) {
        cui_label(ui, "命名策略");
        int sel = ai->opt_strategy;
        (void)cui_radio(ui, "项目名称 + 文档类型 + 版本号", &sel, AFE_AI_STRAT_PROJECT);
        (void)cui_radio(ui, "日期 + 文档名称 + 版本号", &sel, AFE_AI_STRAT_DATE);
        (void)cui_radio(ui, "简洁语义命名", &sel, AFE_AI_STRAT_PLAIN);
        if (sel != ai->opt_strategy) { ai->opt_strategy = sel; ai->err[0] = 0; }
        if (ai->opt_strategy == AFE_AI_STRAT_PROJECT)
            (void)cui_input(ui, "aiproj", ai->opt_project, sizeof ai->opt_project, .label = "项目名称", .placeholder = "文件夹名");
    }
    bool txt = ai->opt_text;
    (void)cui_checkbox(ui, "附带文本文件的开头", &txt, .description = "只读 txt、md、csv，每个 1 KB");
    ai->opt_text = txt;
    ai->dbg_text = cui_get_rect(ui, cui_last_id(ui));
    if (t->kind != AFE_AI_TASK_ORGANIZE && afe_ai_vision(a)) {   /* 整理不看图；设置里关了图片识别也不出这一项 */
        bool img = ai->opt_images;
        (void)cui_checkbox(ui, "附带图片内容", &img, .description = "图片文件整个发给模型看（一批最多 10 项）");
        ai->opt_images = img;
        ai->dbg_images = cui_get_rect(ui, cui_last_id(ui));
    }

    if (cui_button(ui, "开始分析", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_SPARKLES, .full_width = true))
        afe_ai_task_start(a);
    ai->dbg_start = cui_get_rect(ui, cui_make_id(ui, "开始分析"));
    if (ai->err[0]) cui_text(ui, ai->err, .size = 12, .color = CUI_COLOR_DANGER);
}

/* ------------------------------------------------------------------ */
/* ANALYZING：agent 状态条 + 步骤轨道 + 每批一个工具调用行                */
/* ------------------------------------------------------------------ */
static void screen_analyzing(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    const afe_ai_task *t = ai->task;
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    char host[256] = "", line[224];
    (void)afe_ai_url_check(c.url, host, sizeof host, NULL, 0);
    int done = 0, total = 0;
    if (ai->job) afe_job_read(ai->job, NULL, NULL, &done, &total, NULL);
    int batches = total > 0 ? total : t->batches;

    cui_agent_status(ui, "正在分析", .status = CUI_TASK_RUNNING, .seconds = afe_ai_task_an_seconds(t));

    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, t->kind == AFE_AI_TASK_ORGANIZE ? "AI 整理此文件夹" : "智能重命名");
        snprintf(line, sizeof line, "%d 项 · 发往 %s · %s", t->n, host[0] ? host : "?", c.model);
        cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
    }

    /* 步骤轨道：读清单（完了）→ 问模型（进行中，写着到第几批）→ 整理方案（等着）*/
    snprintf(line, sizeof line, batches > 1 ? "第 %d / %d 批" : "共 %d 项", t->batch + 1, batches > 0 ? batches : 1);
    cui_plan_step steps[3] = {
        { .title = "读取文件清单", .status = CUI_TASK_DONE },
        { .title = "逐批问模型", .detail = batches > 1 ? line : NULL, .status = CUI_TASK_RUNNING },
        { .title = "整理方案", .status = CUI_TASK_PENDING },
    };
    cui_agent_plan(ui, "aiplan", steps, 3, .title = "分析步骤");

    /* 每一批一个工具调用行：跑完的打勾，正在跑的转圈，还没跑的空着。批次太多只画头几行 */
    int show = batches < 6 ? batches : 6;
    if (show < 1) show = 1;
    for (int i = 0; i < show; i++) {
        cui_push_id_int(ui, i);
        int items = t->n - i * AFE_AI_BATCH;
        if (items > AFE_AI_BATCH) items = AFE_AI_BATCH;
        if (items < 0) items = 0;
        snprintf(line, sizeof line, "第 %d 批 · %d 项", i + 1, items);
        cui_task_status st = i < t->batch ? CUI_TASK_DONE : i == t->batch ? CUI_TASK_RUNNING : CUI_TASK_PENDING;
        cui_tool_call(ui, "aibatch", "询问模型", .icon = CUI_ICON_SPARKLES, .detail = line, .status = st);
        cui_pop_id(ui);
    }
    if (batches > show) cui_text(ui, "……后面还有几批", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
    else if (batches <= 1) cui_text(ui, "正在等模型回答…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);

    if (cui_button(ui, "取消", .icon = CUI_ICON_X, .full_width = true)) afe_ai_task_cancel(a);
    ai->dbg_cancel = cui_get_rect(ui, cui_make_id(ui, "取消"));
}

/* 分析没成（或者叫停了）：说原因，能换一种策略重来 */
static void screen_failed_analysis(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    const afe_ai_task *t = ai->task;
    cui_alert(ui, t->state == AFE_AI_CANCELLED ? "已取消" : "没有分析成", .description = t->message,
              .tone = t->state == AFE_AI_CANCELLED ? CUI_TONE_NEUTRAL : CUI_TONE_DANGER);
    if (cui_button(ui, "重新分析", .icon = CUI_ICON_REFRESH_CW, .full_width = true)) afe_ai_task_retry(a);
    ai->dbg_start = cui_get_rect(ui, cui_make_id(ui, "重新分析"));
    if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
    ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
}

/* ------------------------------------------------------------------ */
/* REVIEWING：方案                                                      */
/* ------------------------------------------------------------------ */
/* 方案里的一行。输入框只改草稿。任务模块对照旧名校验，再更新选中项和版本。
 * 名字有变化时在下面画一行新旧对比（单行 diff：去掉的划掉、补上的亮出来） */
static void plan_row(cui_ctx *ui, afe_app *a, int i) {
    afe_ai *ai = a->ai;
    const afe_ai_op *op = &ai->task->ops[i];
    bool bad = op->conflict != AFE_AI_C_NONE;
    cui_push_id_int(ui, i);
    cui_column(ui, .width = CUI_FILL, .gap = 4, .pad_top = 8, .clip = true) {
        if (ai->task->kind == AFE_AI_TASK_ORGANIZE) {
            /* 整理的方案没有名字可改：勾/去勾就够了。mkdir 一行、move 一行 */
            char label[AFE_NAME_MAX * 2 + 24];
            if (op->action == AFE_AI_A_MKDIR)
                snprintf(label, sizeof label, "新建文件夹「%s」", op->to);
            else
                snprintf(label, sizeof label, "%s → %s/", op->from, op->target_dir);
            bool on = op->selected;
            bool changed = cui_checkbox(ui, label, &on, .disabled = bad || op->status == AFE_AI_S_DONE);
            if (i == 0) ai->dbg_chk0 = cui_last_id(ui);
            if (changed) afe_ai_task_toggle(a, i, on);
            if (i == 0) ai->dbg_chk = cui_get_rect(ui, ai->dbg_chk0);
        } else {
            bool on = op->selected;
            bool changed = cui_checkbox(ui, op->from, &on, .disabled = bad || op->status == AFE_AI_S_DONE);
            if (i == 0) ai->dbg_chk0 = cui_last_id(ui);        /* 自测：记下这两个控件的编号，下面按上一帧的布局取矩形 */
            if (changed) afe_ai_task_toggle(a, i, on);
            char draft[sizeof op->to];
            snprintf(draft, sizeof draft, "%s", op->to);
            int flags = cui_input(ui, "ainew", draft, sizeof draft, .size = CUI_SIZE_SM);
            if (flags & CUI_CHANGED) afe_ai_task_edited(a, i, draft);
            if (flags & (CUI_BLURRED | CUI_SUBMITTED)) afe_ai_task_blur(a, i);
            if (i == 0) {
                ai->dbg_edit = cui_get_rect(ui, cui_last_id(ui));
                ai->dbg_chk = cui_get_rect(ui, ai->dbg_chk0);
            }
            bad = op->conflict != AFE_AI_C_NONE;
            /* 新旧名字的对比：划掉的是原名，亮出来的是建议的名字。名字没变（模型觉得不用改）
             * 就不画这一块。diff 每帧重算，但对一两行的文本来说便宜 */
            if (strcmp(op->from, op->to))
                (void)cui_diff_view(ui, "aidiff", op->from, op->to, .mode = CUI_DIFF_INLINE, .context = 0, .size = 11);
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
    const afe_ai_task *t = a->ai->task;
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
    const afe_ai_task *t = ai->task;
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
        /* 鼠标按下时输入框失焦，补扩展名可能改变勾选数。按下与松开必须命中同一按钮。 */
        snprintf(line, sizeof line, t->kind == AFE_AI_TASK_ORGANIZE ? "确认整理（%d）###confirm-rename" : "确认重命名（%d）###confirm-rename", sel);
        if (cui_button(ui, line, .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_CHECK, .full_width = true, .disabled = sel == 0))
            afe_ai_task_confirm(a);
        ai->dbg_confirm = cui_get_rect(ui, cui_last_id(ui));
        if (ai->err[0]) cui_text(ui, ai->err, .size = 12, .color = CUI_COLOR_DANGER);
    }
}

/* ------------------------------------------------------------------ */
/* EXECUTING：agent 状态条 + 步骤轨道                                    */
/* ------------------------------------------------------------------ */
static void screen_executing(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    const afe_ai_task *t = ai->task;
    char line[AFE_PATH_MAX + 64];
    int done = 0, total = 0;
    if (ai->job) afe_job_read(ai->job, NULL, NULL, &done, &total, NULL);

    bool org = t->kind == AFE_AI_TASK_ORGANIZE;           /* 文案跟着任务种类走：整理任务里不出现「改名」*/
    cui_agent_status(ui, t->message[0] ? t->message : org ? "正在整理" : "正在改名", .status = CUI_TASK_RUNNING,
                     .seconds = afe_ai_task_ex_seconds(t));
    snprintf(line, sizeof line, "%d / %d 项", done, total);
    cui_plan_step steps[3] = {
        { .title = "写操作记录", .detail = "先记下来，做错了能撤销", .status = CUI_TASK_DONE },
        { .title = org ? "逐项整理" : "逐项改名", .detail = line, .status = CUI_TASK_RUNNING },
        { .title = "刷新文件夹", .status = CUI_TASK_PENDING },
    };
    cui_agent_plan(ui, "aiexplan", steps, 3, .title = "执行步骤");
    cui_tool_call(ui, "airenex", org ? "批量整理" : "批量改名", .icon = CUI_ICON_PENCIL, .detail = line, .status = CUI_TASK_RUNNING);

    if (cui_button(ui, "叫停", .icon = CUI_ICON_X, .full_width = true)) afe_ai_task_cancel(a);
    ai->dbg_cancel = cui_get_rect(ui, cui_make_id(ui, "叫停"));
}

/* ------------------------------------------------------------------ */
/* 做完了：结果                                                         */
/* ------------------------------------------------------------------ */
static void strip_result(cui_ctx *ui, afe_app *a) {
    const afe_ai_task *t = a->ai->task;
    bool org = t->kind == AFE_AI_TASK_ORGANIZE;
    const char *title = org ? "整理好了" : "改好了";
    cui_tone tone = CUI_TONE_SUCCESS;
    if (t->state == AFE_AI_RECOVERY) { title = org ? "做到一半停下了" : "改到一半停下了"; tone = CUI_TONE_DANGER; }
    else if (t->state == AFE_AI_PARTIAL) { title = org ? "整理了一部分" : "改了一部分"; tone = CUI_TONE_WARNING; }
    else if (t->ok == 0) title = org ? "都还原了" : "都改回去了";
    cui_alert(ui, title, .description = t->message, .tone = tone);
}

static void footer_result(cui_ctx *ui, afe_app *a) {
    const afe_ai_task *t = a->ai->task;
    int done = 0;
    for (int i = 0; i < t->op_n; i++) done += t->ops[i].status == AFE_AI_S_DONE;
    cui_separator(ui);
    cui_row(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
        if (done) {
            const char *undo = t->kind == AFE_AI_TASK_ORGANIZE ? "撤销整理" : "撤销改名";
            if (cui_button(ui, undo, .icon = CUI_ICON_ROTATE_CCW, .full_width = true)) afe_ai_task_undo(a);
            a->ai->dbg_undo = cui_get_rect(ui, cui_make_id(ui, undo));
        }
        a->ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
    }
}

/* 分析完了才失败（操作记录写不下来……）：没有改过任何东西，只有一句原因 */
static void screen_failed(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    const afe_ai_task *t = ai->task;
    cui_alert(ui, "没有改成", .description = t->message, .tone = CUI_TONE_DANGER);
    if (cui_button(ui, "回到方案", .icon = CUI_ICON_ARROW_LEFT, .full_width = true)) afe_ai_task_retry(a);
    if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
    ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
}

/* 模型一条建议也没给 */
static void screen_empty(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_text(ui, "没有建议", .size = 13);
    }
    if (cui_button(ui, "重新分析", .icon = CUI_ICON_REFRESH_CW, .full_width = true)) afe_ai_task_retry(a);
    ai->dbg_start = cui_get_rect(ui, cui_make_id(ui, "重新分析"));
    if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_task_dismiss(a);
    ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
}

/* ------------------------------------------------------------------ */
/* 技能的对话（output=panel）：聊天 + 流式 + 追问                         */
/* ------------------------------------------------------------------ */

/* 最后一条模型回答的那一轮（copy_text 和 token 消耗都从它读；追问失败时最后一轮
 * 是用户的问题，不能拿它的 token 数充数）。没有回答返回 NULL */
static const afe_ai_turn *last_answer_turn(const afe_ai_result *res) {
    for (int i = res->turn_n - 1; i >= 0; i--)
        if (!res->turns[i].mine) return &res->turns[i];
    return NULL;
}

/* 模型的回答：头像 + 署名 + 气泡，一个画法两处用（收完的回答和正在流式的这一条）。
 * 不直接用 cui_chat_message：它的新消息浮现动画按正文哈希记账，流式里正文一直在长，
 * 每帧都重播一遍会闪；而且它里面的 markdown 不认 .streaming。样式照它抄：
 * 头像 28、署名一行、气泡底色圆角 18、markdown compact */
static void assistant_reply(cui_ctx *ui, const char *author, const char *id, const char *text, bool streaming) {
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
        cui_avatar_opts ao;
        memset(&ao, 0, sizeof ao);
        ao.size = 28;
        cui_avatar_ex(ui, author, &ao);
        cui_column(ui, .gap = 3) {
            cui_text(ui, author, .size = 11, .font = CUI_FONT_MEDIUM, .color = CUI_COLOR_TEXT_SECONDARY);
            cui_box(ui, .width = CUI_FILL, .bg = CUI_COLOR_SURFACE_MUTED, .radius = 18, .pad_x = 13, .pad_y = 8) {
                cui_markdown(ui, id, text, .compact = true, .fit_content = true, .streaming = streaming);
            }
        }
    }
}

static void screen_skill_result(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai->result;
    char scroll_id[32];
    snprintf(scroll_id, sizeof scroll_id, "airesult-%u", ai->result_version);
    bool busy = res->follow != NULL || ai->skill_job != NULL;   /* 回答正在生成：发送变停止，完成先不让点 */

    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = 12, .pad_top = 12) {
        cui_scroll(ui, .id = scroll_id, .width = CUI_FILL, .height = CUI_FILL, .gap = 10) {
            cui_card(ui, .width = CUI_FILL, .pad = 12) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_column(ui, .width = CUI_FILL, .gap = 1) {
                        cui_label(ui, res->skill);
                        cui_text(ui, res->src, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
                    }
                    /* 历史下拉：最近几场（当前这场也在名单里，标在最前面），点哪场切哪场 */
                    int hn = afe_ai_history_count(a);
                    if (hn > 0) {
                        char labels[9][128];
                        const char *items[9];
                        int n = 0;
                        snprintf(labels[n], sizeof labels[0], "%s · %s", res->skill, res->src);
                        items[n] = labels[n];
                        n++;
                        for (int k = 0; k < hn && n < 8; k++) {
                            const afe_ai_result *h = afe_ai_history_at(a, k);
                            snprintf(labels[n], sizeof labels[0], "%s · %s", h->skill, h->src);
                            items[n] = labels[n];
                            n++;
                        }
                        int pick = 0;
                        if (cui_select(ui, "aihist", items, n, &pick, .placeholder = "最近对话") && pick > 0)
                            afe_ai_history_pick(a, pick - 1);
                    }
                }
            }
            cui_chat_divider(ui, "今天");
            for (int i = 0; i < res->turn_n; i++) {
                afe_ai_turn *turn = &res->turns[i];
                if (turn->mine)
                    cui_chat_message(ui, turn->text, .mine = true, .last_in_group = true);
                else {
                    char mid[24];
                    snprintf(mid, sizeof mid, "aians%d", i);
                    /* 署名用这条回答自己的模型（追问可能换过模型），没有再落到对话的模型名 */
                    assistant_reply(ui, turn->model ? turn->model : res->model[0] ? res->model : "AI",
                                    mid, turn->text, false);
                }
            }
            /* 还在到货的回答：没字是打字三点，出了第一个字就流式渲染（和收完的同一个气泡）*/
            if (ai->skill_job || res->follow) {
                static char live[LIVE_SNAPSHOT_MAX];   /* static：一帧一份快照，不必每次进栈 */
                size_t n = afe_ai_stream_snapshot(ai->stream, live, sizeof live);
                if (!n) cui_typing_indicator(ui, res->model[0] ? res->model : "模型");
                else assistant_reply(ui, res->model[0] ? res->model : "模型", "aistream", live, true);
            } else {
                /* 回复操作条：复制（按钮自己变勾）、重新生成、赞踩，行尾是这条回答的 token 消耗。
                 * 还没有回答（首答失败，对话只剩问题）就不画操作条——但留着「重新生成」这一条路 */
                const afe_ai_turn *la = last_answer_turn(res);
                if (la) {
                    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                        int act = cui_response_actions(ui, "aiacts", .copy_text = la->text, .vote = &res->vote, .no_share = true);
                        if (act & CUI_RESPONSE_COPY) afe_note(a, "已复制到剪贴板", CUI_TONE_SUCCESS);
                        if (act & CUI_RESPONSE_REGENERATE) afe_ai_result_regenerate(a);
                        if (la->tokens > 0 && res->ctx_used > 0) {
                            char tok[64];
                            long limit = afe_ai_context_limit(a);
                            if (limit > 0)
                                snprintf(tok, sizeof tok, "%ld tok · 上下文 %ld / %ld", la->tokens, res->ctx_used, limit);
                            else
                                snprintf(tok, sizeof tok, "%ld tok", la->tokens);
                            cui_spacer(ui);
                            cui_text(ui, tok, .size = 11, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
                        }
                    }
                    /* 自测要去点的「复制」：按钮画在 response actions 里面，按它嵌套的编号找回矩形 */
                    cui_push_id(ui, "aiacts");
                    cui_push_id(ui, "copy");
                    ai->dbg_copy = cui_get_rect(ui, cui_make_id(ui, "#copy-button"));
                    cui_pop_id(ui);
                    cui_pop_id(ui);
                } else {
                    /* 首答失败（超时、叫停）：对话只剩问题。给一条「重新生成」的路，不用重跑技能 */
                    if (cui_button(ui, "重新生成", .icon = CUI_ICON_REFRESH_CW, .full_width = true))
                        afe_ai_result_regenerate(a);
                }
            }
        }
    }

    /* 追问：带着这一场的对话（最初的请求原文 + 到现在的回答）接着问 */
    cui_separator(ui);
    cui_column(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        int ev = cui_chat_composer(ui, "aicomposer", res->draft, sizeof res->draft,
                                   .placeholder = "接着问点什么…", .busy = busy);
        ai->dbg_composer = cui_get_rect(ui, cui_make_id(ui, "aicomposer"));
        if ((ev & CUI_COMPOSER_SEND) && res->draft[0]) {
            afe_ai_result_follow(a, res->draft);
            res->draft[0] = 0;
        }
        if ((ev & CUI_COMPOSER_STOP) && res->follow) afe_job_cancel(res->follow);
        if ((ev & CUI_COMPOSER_STOP) && ai->skill_job) afe_job_cancel(ai->skill_job);   /* 首答也能停 */
        cui_row(ui, .width = CUI_FILL, .gap = 8) {
            if (cui_button(ui, "完成", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM, .disabled = busy,
                           .tooltip = busy ? "回答还在生成" : NULL)) {
                afe_ai_result_finish(a);               /* 这场收进历史（能从最近对话切回来），面板收起 */
                ai->panel = false;
            }
            ai->dbg_result_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
        }
    }
}

/* 技能还在跑、对话还没挂出来：卡片 + 打字三点（出了字就流式渲染）*/
static void screen_skill_live(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    cui_card(ui, .width = CUI_FILL, .pad = 12) {
        cui_label(ui, ai->live_skill[0] ? ai->live_skill : "AI");
        if (ai->live_src[0]) cui_text(ui, ai->live_src, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
    }
    static char live[LIVE_SNAPSHOT_MAX];
    size_t n = afe_ai_stream_snapshot(ai->stream, live, sizeof live);
    if (!n) cui_typing_indicator(ui, c.model[0] ? c.model : "模型");
    else assistant_reply(ui, c.model[0] ? c.model : "模型", "ailive", live, true);
}

/* ------------------------------------------------------------------ */
/* 面板左缘的宽度把手：按住左右拖改宽度，松手存进设置                     */
/* ------------------------------------------------------------------ */
#define PANEL_W_MIN  260.0f
#define PANEL_W_MAX  720.0f
#define PANEL_W_KEY  "ai.panel_w"

/* 面板最宽能到多少：给左边的文件区域至少留 360 点 */
static float panel_width_max(cui_ctx *ui) {
    cui_vec2 vp = cui_viewport_size(ui);
    return AFE_MAX(PANEL_W_MIN, AFE_MIN(PANEL_W_MAX, vp.x - 360.0f));
}

/* 现在面板该多宽：拖过的从设置里读，没拖过按窗口宽度算 */
static float panel_width(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    cui_vec2 vp = cui_viewport_size(ui);
    float max_w = AFE_MAX(PANEL_W_MIN, vp.x - 360.0f);
    if (ai->panel_w > 0) return AFE_MIN(AFE_MAX(ai->panel_w, PANEL_W_MIN), max_w);
    return AFE_MIN(360.0f, AFE_MAX(280.0f, vp.x * 0.27f));   /* 没拖过：窗口宽的 27%，窗口窄的时候窄一点 */
}

static void panel_splitter(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    /* 一条 6px 宽的把手贴着面板左缘：平时隐形（面板自己的分隔线还在），悬停和拖动中亮出来 */
    bool hot = ai->split_drag || ai->split_hot;
    if (hot) cui_box(ui, .id = "aisplit", .width = CUI_PX(6), .height = CUI_FILL, .bg = CUI_COLOR_BORDER) { }
    else cui_box(ui, .id = "aisplit", .width = CUI_PX(6), .height = CUI_FILL) { }
    ai->split_hot = cui_last_hovered(ui);
    if (ai->split_hot && !ai->split_drag) cui_set_cursor(ui, CUI_CURSOR_RESIZE_EW);
    if (ai->split_hot && cui_mouse_clicked(ui, CUI_MOUSE_LEFT)) {
        ai->split_drag = true;
        ai->split_w0 = panel_width(ui, a);
        ai->split_mx0 = cui_mouse_pos(ui).x;
    }
    if (ai->split_drag) {
        float w = ai->split_w0 - (cui_mouse_pos(ui).x - ai->split_mx0);   /* 面板在右边：往左拖是加宽 */
        ai->panel_w = AFE_MIN(AFE_MAX(w, PANEL_W_MIN), panel_width_max(ui));
        if (!cui_mouse_down(ui, CUI_MOUSE_LEFT)) {     /* 松手：存住 */
            ai->split_drag = false;
            char v[24];
            snprintf(v, sizeof v, "%d", (int)ai->panel_w);
            afe_settings_set(a, PANEL_W_KEY, v);
        }
    }
}
/* ------------------------------------------------------------------ */
/* 重复文件清理：dupe.c 的几屏                                          */
/* ------------------------------------------------------------------ */
#define DUPE_ROW_H 44.0f

static void dupe_row(cui_ctx *ui, afe_app *a, int row) {
    afe_ai *ai = a->ai;
    afe_ai_dupe *d = ai->dupe;
    int g = afe_ai_dupe_row_group(d, row), k = afe_ai_dupe_row_member(d, row);
    if (g < 0) return;
    const afe_dupe_group *grp = &d->group[g];
    if (k < 0) {
        /* 组头：第几组、几份、能省多少 */
        char sz[32], line[160];
        afe_fmt_size(grp->save_bytes, sz, sizeof sz);
        snprintf(line, sizeof line, "第 %d 组 · %d 份相同 · 勾上的能省 %s", g + 1, grp->n, sz);
        cui_text(ui, line, .size = 13, .font = CUI_FONT_MEDIUM, .color = CUI_COLOR_ACCENT, .nowrap = true);
        return;
    }
    const afe_dupe_member *m = &grp->member[k];
    cui_push_id_int(ui, row);
    cui_column(ui, .width = CUI_FILL, .gap = 2, .clip = true) {
        char sz[32];
        afe_fmt_size(m->size, sz, sizeof sz);
        char label[1100];
        snprintf(label, sizeof label, "%s", m->path);
        bool keep = m->keep;
        bool changed = cui_checkbox(ui, label, &keep,
                                    .disabled = d->state != AFE_DUPE_REVIEWING || m->status == AFE_AI_S_DONE,
                                    .description = sz);
        /* 自测点「换保留份」要点的那个框：第一个未保留的成员（点保留中的那个没有意义）*/
        if (!m->keep && d->dbg_chk.w <= 0) {
            d->dbg_chk0 = cui_last_id(ui);
            d->dbg_chk = cui_get_rect(ui, d->dbg_chk0);
        }
        if (changed && d->state == AFE_DUPE_REVIEWING) afe_ai_dupe_toggle_keep(a, row);
        if (m->error[0])
            cui_text(ui, m->error, .size = 12, .nowrap = true, .color = CUI_COLOR_WARNING);
        else if (m->keep && d->state == AFE_DUPE_REVIEWING)
            cui_text(ui, "保留这一份", .size = 12, .nowrap = true, .color = CUI_COLOR_TEXT_MUTED);
        else if (m->status == AFE_AI_S_DONE)
            cui_text(ui, "已移到废纸篓（找回要手动移回原处）", .size = 12, .nowrap = true, .color = CUI_COLOR_TEXT_MUTED);
    }
    cui_pop_id(ui);
}

static void screen_dupe(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_dupe *d = ai->dupe;
    d->dbg_chk = (cui_rect){ 0, 0, 0, 0 };                /* 每帧重新记（虚拟列表里画到哪个才算哪个）*/
    bool working = d->state == AFE_DUPE_SCANNING || d->state == AFE_DUPE_ANALYZING || d->state == AFE_DUPE_EXECUTING;
    if (working) {
        cui_agent_status(ui,
                         d->state == AFE_DUPE_SCANNING ? "正在查找重复文件"
                         : d->state == AFE_DUPE_ANALYZING ? "AI 正在建议保留哪份"
                                                          : "正在清理重复文件",
                         .status = CUI_TASK_RUNNING,
                         .seconds = afe_ai_dupe_seconds(d));
        if (ai->dupe_job) {
            int items;
            afe_job_read(ai->dupe_job, NULL, NULL, &items, NULL, NULL);
            char line[128];
            snprintf(line, sizeof line, "看过 %d 项", items);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        }
        cui_spacer(ui);
        if (cui_button(ui, "叫停", .variant = CUI_BUTTON_GHOST, .full_width = true)) afe_ai_dupe_cancel(a);
        ai->dbg_cancel = cui_get_rect(ui, cui_make_id(ui, "叫停"));
        return;
    }

    /* 结果与选择：组头 + 成员，行高一致 */
    bool reviewing = d->state == AFE_DUPE_REVIEWING;
    if (d->message[0])
        cui_box(ui, .width = CUI_FILL, .pad_x = 14, .pad_top = 8) {
            cui_text(ui, d->message, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        }
    if (d->group_n > 0) {
        int rows = afe_ai_dupe_rows(d);
        cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = 12) {
            int first, last;
            cui_virtual_list(ui, "aidupes", rows, DUPE_ROW_H, CUI_FILL, &first, &last) {
                for (int i = first; i < last; i++) dupe_row(ui, a, i);
            }
        }
    } else cui_spacer(ui);

    cui_separator(ui);
    cui_column(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        if (reviewing) {
            char line[128], sz[32];
            /* 可省的大小按「每组留一份、其余清走」算：勾上的加起来 */
            uint64_t save = 0;
            for (int i = 0; i < d->group_n; i++)
                for (int k = 0; k < d->group[i].n; k++)
                    if (d->group[i].member[k].selected) save += d->group[i].member[k].size;
            afe_fmt_size(save, sz, sizeof sz);
            snprintf(line, sizeof line, "勾着 %d 份 · 能省 %s", d->selected, sz);
            cui_text(ui, line, .size = 13, .nowrap = true);
            cui_text(ui, "移到废纸篓，找回要手动移回原处", .size = 12, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            snprintf(line, sizeof line, "移到废纸篓（%d）###dupe-confirm", d->selected);
            if (cui_button(ui, line, .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_TRASH_2,
                           .full_width = true, .disabled = d->selected == 0))
                afe_ai_dupe_confirm(a);
            ai->dbg_confirm = cui_get_rect(ui, cui_last_id(ui));   /* ### 的标签：编号在画完它以后才知道 */
            ai->dbg_chk = d->dbg_chk;
        } else {
            if (d->journal[0]) {
                char line[128];
                snprintf(line, sizeof line, "操作记录：%d 份清走了", d->ok);
                cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
            if (cui_button(ui, "完成", .variant = CUI_BUTTON_PRIMARY, .full_width = true))
                afe_ai_dupe_dismiss(a);
            ai->dbg_done = cui_get_rect(ui, cui_make_id(ui, "完成"));
        }
        if (ai->err[0]) cui_text(ui, ai->err, .size = 12, .color = CUI_COLOR_DANGER);
    }
}

/* ------------------------------------------------------------------ */
/* 操作记录历史：只读列表在空面板里，点开看逐项明细；能恢复的给一个入口   */
/* ------------------------------------------------------------------ */
static const char *jop_status_label(const afe_ai_joprec *op) {
    switch (op->status) {
    case AFE_AI_S_PENDING: return "待办";
    case AFE_AI_S_DONE: return op->action == AFE_AI_A_TRASH ? "已移入废纸篓" : "改好了";
    case AFE_AI_S_FAILED: return "没改成";
    case AFE_AI_S_SKIPPED: return "跳过";
    case AFE_AI_S_UNDONE: return "已撤销";
    case AFE_AI_S_UNDO_FAILED: return "撤销失败";
    default: return "?";
    }
}

static void jop_row(cui_ctx *ui, afe_app *a, int i) {
    const afe_ai_joprec *op = &a->ai->jview.ops[i];
    const char *icon = CUI_ICON_CIRCLE;
    cui_color color = CUI_COLOR_TEXT_SECONDARY;
    if (op->status == AFE_AI_S_DONE) { icon = CUI_ICON_CIRCLE_CHECK; color = CUI_COLOR_SUCCESS; }
    else if (op->status == AFE_AI_S_FAILED || op->status == AFE_AI_S_UNDO_FAILED) { icon = CUI_ICON_CIRCLE_X; color = CUI_COLOR_DANGER; }
    else if (op->status == AFE_AI_S_SKIPPED) { icon = CUI_ICON_CIRCLE_ALERT; color = CUI_COLOR_WARNING; }
    else if (op->status == AFE_AI_S_UNDONE) icon = CUI_ICON_ROTATE_CCW;
    char title[AFE_NAME_MAX * 2 + 32], detail[256];
    if (op->action == AFE_AI_A_MKDIR) snprintf(title, sizeof title, "新建 %s", op->to);
    else if (op->action == AFE_AI_A_TRASH) snprintf(title, sizeof title, "%s → 废纸篓", op->from);
    else snprintf(title, sizeof title, "%s → %s", op->from, op->to);
    const char *label = jop_status_label(op);
    if (op->error[0]) snprintf(detail, sizeof detail, "%s：%s", label, op->error);
    else snprintf(detail, sizeof detail, "%s", label);
    cui_push_id_int(ui, i);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .pad_top = 8, .align = CUI_ALIGN_START, .clip = true) {
        cui_icon(ui, icon, 16, color);
        cui_column(ui, .width = CUI_FILL, .gap = 2) {
            cui_text(ui, title, .size = 13, .font = CUI_FONT_MEDIUM, .nowrap = true);
            cui_text(ui, detail, .size = 12, .color = op->error[0] ? color : CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }
    }
    cui_pop_id(ui);
}

static void screen_jhist(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_jview *v = &ai->jview;
    char line[256];
    cui_column(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .gap = 8) {
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            if (cui_button(ui, "返回", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                           .icon = CUI_ICON_ARROW_LEFT, .disabled = ai->jhist_job != NULL))
                afe_ai_jhist_close(a);
            ai->dbg_jback = cui_get_rect(ui, cui_last_id(ui));
            cui_spacer(ui);
            if (ai->jhist_job) {
                int done = 0, total = 0;
                afe_job_read(ai->jhist_job, NULL, NULL, &done, &total, NULL);
                snprintf(line, sizeof line, "%d / %d", done, total);
                cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
        }
        cui_label(ui, afe_ai_jhist_state_label(v->sum.state));
        if (v->sum.root[0])
            cui_text(ui, v->sum.root, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        if (v->sum.corrupt) {
            cui_alert(ui, "记录损坏", .description = v->sum.error[0] ? v->sum.error : "读不出来",
                      .tone = CUI_TONE_DANGER);
        } else {
            snprintf(line, sizeof line, "%d 项 · 改好 %d · 失败 %d · 跳过 %d · 已撤销 %d · 撤销失败 %d",
                     v->sum.op_n, v->sum.done, v->sum.failed, v->sum.skipped, v->sum.undone, v->sum.undo_failed);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }
    }
    if (!v->sum.corrupt && v->op_n > 0) {
        cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = 12) {
            int first, last;
            cui_virtual_list(ui, "jops", v->op_n, 62.0f, CUI_FILL, &first, &last) {
                for (int i = first; i < last; i++) jop_row(ui, a, i);
            }
        }
    } else {
        cui_spacer(ui);
    }
    cui_separator(ui);
    cui_column(ui, .width = CUI_FILL, .pad_x = 12, .pad_top = 10, .pad_bottom = 12, .gap = 8) {
        char why[180] = "";
        bool can = afe_ai_jhist_can_recover(v, why, sizeof why);
        if (ai->jhist_job) {
            if (cui_button(ui, "叫停", .icon = CUI_ICON_X, .full_width = true)) afe_ai_jhist_cancel(a);
            ai->dbg_jcancel = cui_get_rect(ui, cui_last_id(ui));
        } else if (can) {
            if (cui_button(ui, "恢复", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_ROTATE_CCW,
                           .full_width = true))
                afe_ai_jhist_recover(a);
            ai->dbg_jrecover = cui_get_rect(ui, cui_last_id(ui));
        } else if (why[0] && !v->msg[0]) {
            cui_text(ui, why, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        }
        if (v->msg[0]) cui_text(ui, v->msg, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
    }
}

void afe_ai_panel(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    const afe_ai_task *t = ai->task;
    int state = t ? t->state : -1;
    bool listing = t && t->op_n > 0 && (state == AFE_AI_REVIEWING || afe_ai_task_is_result(state));
    float w = panel_width(ui, a);                  /* 拖过的用拖出来的宽度，没拖过按窗口宽度算 */

    ai->dbg_chk = ai->dbg_edit = ai->dbg_start = ai->dbg_confirm = ai->dbg_reset = ai->dbg_cancel = ai->dbg_undo =
        ai->dbg_done = ai->dbg_text = ai->dbg_copy = ai->dbg_result_done = ai->dbg_composer = ai->dbg_model =
        ai->dbg_jitem = ai->dbg_jback = ai->dbg_jrecover = ai->dbg_jcancel = (cui_rect){ 0, 0, 0, 0 };

    cui_separator(ui);                             /* 和文件区域之间的一道线，同侧栏那一道 */
    /* 宽度不写：这行包住「把手 + 面板」，排在本行（侧栏 + 文件区域）的最后——
     * 面板贴着窗口右缘，拖动改的是左缘的位置，最右侧始终不动 */
    cui_row(ui, .id = "aipanelrow", .height = CUI_FILL, .gap = 0) {
        panel_splitter(ui, a);                     /* 左缘的宽度把手：按住左右拖 */
        cui_column(ui, .id = "aipanel", .width = CUI_PX(w), .height = CUI_FILL, .bg = CUI_COLOR_SURFACE) {
        panel_header(ui, a,
                     ai->dupe ? "查找重复文件" : t ? (t->kind == AFE_AI_TASK_ORGANIZE ? "AI 整理此文件夹" : "智能重命名")
                     : ai->result ? ai->result->skill : ai->skill_job ? ai->live_skill
                     : ai->jview.open ? "任务记录" : "AI 智能操作",
                     state == AFE_AI_EXECUTING || (ai->dupe && (ai->dupe->state == AFE_DUPE_EXECUTING)) ||
                     ai->jhist_job != NULL);
        cui_separator(ui);

        if (ai->dupe) {
            screen_dupe(ui, a);                    /* 重复文件清理：开着时面板整个是它的 */
        } else if (listing) {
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
            screen_skill_result(ui, a);            /* 技能的对话（output=panel）：任务优先，任务收了再显示它 */
        } else if (!t && ai->skill_job) {
            screen_skill_live(ui, a);              /* 技能还在跑：打字三点、出了字就流式渲染 */
        } else if (!t && ai->jview.open) {
            screen_jhist(ui, a);                   /* 操作记录详情：只读 + 保守恢复 */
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
}
