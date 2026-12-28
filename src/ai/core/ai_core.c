/*
 * ai_core.c —— AI 模块对外的入口：建、放、每帧接进根布局、自测的转储
 *
 * 模块里的状态都收在一个 afe_ai 里（afe_app.ai）。界面别的地方只在四个地方碰到它：
 * 标题栏的按钮（afe_ai_toolbar）、行的右键菜单（afe_ai_menu）、设置框（afe_ai_settings）、
 * 根布局最后的那一块（afe_ai_frame）。没开面板的时候这些地方什么都不画，
 * 界面同没带 AI 的构建一模一样。
 *
 * 空闲：面板开着但没有任务在跑的时候，这里不申请任何唤醒，事件循环照常睡眠。
 * 只有后台任务在跑的那一会儿才由任务那套机制定时醒来看进度。
 */
#include "../ai_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void afe_ai_init(afe_app *a) {
    afe_ai *ai = calloc(1, sizeof *ai);
    if (!ai) return;                 /* 建不出来就当这次没带 AI：菜单里的入口是灰的，别的照常 */
    ai->opt_strategy = AFE_AI_STRAT_PLAIN;
    a->ai = ai;
    afe_ai_key_init(a);               /* 旧 settings.conf 的明文密钥搬进钥匙串；不可用时原地退回 */
    afe_skills_refresh(a, false);
}

void afe_ai_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    afe_job_detach(&ai->scan_job);
    afe_ai_dupe_release(a);           /* 重复文件清理的后台任务与内存一并放掉 */
    afe_skill_release(a);             /* 技能的转换任务一并叫停 */
    afe_ai_result_release(a);         /* 面板上挂着的技能对话也放掉 */
    afe_ai_hist_clear(a);             /* 历史里的对话一起放掉 */
    afe_ai_jhist_release(a);          /* 操作记录历史与恢复任务 */
    /* 还在跑的叫停。进程都要退出了，它们的收尾不会再跑：请求、任务连同它们各一份的拷贝就不放了。
     * 改名改到一半的那一个：等它把手上的这一项做完、操作记录跟上再走（最多等两秒） */
    afe_job_detach(&ai->job);
    afe_job_detach(&ai->ping);
    afe_ai_workers_wait(2000);
    afe_ai_task_free(ai->task);
    free(ai);
    a->ai = NULL;
}

void afe_ai_panel_toggle(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (!ai->panel) { ai->panel = true; ai->jlist_dirty = true; return; }
    if (afe_ai_busy(a)) { afe_note(a, ai->jhist_job ? "正在恢复" : "正在改名字", CUI_TONE_WARNING); return; }
    /* 做完的任务留着：下次打开面板还能看到结果、还能撤销。没做完的（还没改过盘上的东西）不要了。
     * 挂着的技能对话也留着（正在生成的追问一起留着：收尾自己会处理） */
    if (!ai->task || !afe_ai_task_is_result(ai->task->state)) afe_ai_task_dismiss(a);
    ai->panel = false;
}

void afe_ai_frame(cui_ctx *ui, afe_app *a) {
    if (a->ai && a->ai->panel) afe_ai_panel(ui, a);
}

void afe_ai_toolbar(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    cui_box(ui, .id = "aibtn", .dir = CUI_STACK) {     /* 套一层：拖窗口的判断（afe_title_blank）要知道它占哪儿 */
        if (cui_icon_button(ui, CUI_ICON_SPARKLES, .tooltip = "AI 面板：让模型帮选中的项目起名字", .selected = ai->panel))
            afe_ai_panel_toggle(a);
    }
    ai->dbg_btn = cui_get_rect(ui, cui_make_id(ui, "aibtn"));
}

cui_rect afe_ai_button_rect(const afe_app *a) {
    return a->ai ? a->ai->dbg_btn : (cui_rect){ 0, 0, 0, 0 };
}

bool afe_ai_busy(const afe_app *a) {
    const afe_ai *ai = a->ai;
    return ai && ((ai->task && ai->task->state == AFE_AI_EXECUTING) || ai->jhist_job);
}

bool afe_ai_streaming(const afe_app *a) {
    const afe_ai *ai = a->ai;
    return ai && (ai->skill_job != NULL || (ai->result && ai->result->follow));
}

static void set_str(const char *key, const char *value) { printf("SET %s=%s\n", key, value); }
static void set_int(const char *key, long value) { printf("SET %s=%ld\n", key, value); }

/* 自测的转储。密钥本身不打印，只说有没有、多长 */
void afe_ai_dump(const afe_app *a) {
    const afe_ai *ai = a->ai;
    if (!ai) { set_str("ai", "off"); return; }
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    char host[256] = "";
    bool url_ok = afe_ai_url_check(c.url, host, sizeof host, NULL, 0);
    set_int("ai.journalwrites", afe_ai_journal_save_calls);
    set_int("ai.enabled", c.enabled);
    set_str("ai.url", c.url);
    set_str("ai.model", c.model);
    {   char models[8][64];                        /* 名单里有几个模型（模型选择器读的那份）*/
        set_int("ai.models", afe_ai_models_load(a, models, 8));
    }
    set_str("ai.host", url_ok ? host : "!");
    set_int("ai.keylen", c.key[0] ? (long)strlen(c.key) : 0);
    set_str("ai.keysrc", ai->key_src[0] ? ai->key_src : "none");
    set_int("ai.keydegraded", ai->key_degraded ? 1 : 0);
    set_int("ai.panel", ai->panel);
    set_int("ai.result", ai->result ? 1 : 0);         /* 面板上挂着技能对话（output=panel 的回答）*/
    set_int("ai.turns", ai->result ? ai->result->turn_n : 0);   /* 对话走到第几轮（请求 + 回答各算一轮）*/
    set_int("ai.tok", ai->result && ai->result->turn_n && !ai->result->turns[ai->result->turn_n - 1].mine
                      ? (int)ai->result->turns[ai->result->turn_n - 1].tokens : 0);   /* 最后一条回答的 token 消耗 */
    set_str("ai.src", ai->result ? ai->result->src : "-");      /* 当前对话是哪个文件的 */
    set_int("ai.hist", ai->hist_n);                   /* 历史里收着几场对话（最近用过的在前）*/
    set_int("ai.streaming", afe_ai_streaming(a) ? 1 : 0);       /* 有流式回答正在到货 */
    set_int("ai.ping", ai->ping ? 1 : ai->ping_ok ? 2 : 3);   /* 1 在测，2 上一次测通了，3 上一次没测通 */
    set_str("ai.pingmsg", ai->ping_msg);
    set_int("ai.menurow", ai->dbg_row.h > 0);
    set_int("ai.packs", ai->catalog.pack_n);                  /* 技能包数量 */
    set_int("ai.skills", ai->catalog.skill_n);                /* 声明式技能加载了几个（skills 文件夹）*/
    set_int("ai.skills_enabled", afe_skills_enabled_count(a));
    set_int("ai.partial", ai->catalog.partial ? 1 : 0);
    set_int("ai.submenu", ai->open && ai->dbg_item2.w > 0);
    set_int("ai.menuskills", ai->dbg_skill_n);
    /* 每个技能的去向（manifest 的 output）；user 模板太长，只报长度，不把内容打出来 */
    for (int i = 0; i < ai->catalog.skill_n; i++) {
        char key[24], val[32];
        snprintf(key, sizeof key, "ai.skillout%d", i);
        set_str(key, ai->catalog.skills[i].out_mode == AFE_SKILL_OUT_CLIPBOARD ? "clipboard"
                    : ai->catalog.skills[i].out_mode == AFE_SKILL_OUT_PANEL ? "panel" : "sibling");
        snprintf(key, sizeof key, "ai.skillin%d", i);
        set_str(key, ai->catalog.skills[i].in_image ? "image" : ai->catalog.skills[i].dir_input ? "dirlisting" : "text");
        snprintf(key, sizeof key, "ai.skillutpl%d", i);
        size_t un = strlen(ai->catalog.skills[i].user_tpl);
        snprintf(val, sizeof val, un ? "%zu" : "-", un);
        set_str(key, val);
    }
    set_int("ai.menuitem", ai->dbg_item.h > 0);
    set_int("ai.menuready", ai->menu_drawn ? ai->ready : -1);   /* -1：还没画过这个菜单 */
    set_str("ai.menuhint", ai->menu_drawn ? ai->hint : "-");
    set_int("ai.busy", afe_ai_busy(a));
    if (ai->jlist_loaded && ai->jlist_dirty) afe_ai_jhist_list_reload((afe_app *)a);
    set_int("ai.jhist", ai->jlist_n);
    set_int("ai.jhistparsed", ai->jlist_parsed);
    for (int i = 0; i < ai->jlist_n; i++) {
        const afe_ai_jsum *e = &ai->jlist[i];
        printf("JHIST %d state=%s corrupt=%d ops=%d done=%d failed=%d skipped=%d undone=%d undo_failed=%d recoverable=%d name=%s root=%s\n",
               i, e->state, e->corrupt ? 1 : 0, e->op_n, e->done, e->failed, e->skipped, e->undone,
               e->undo_failed, e->recoverable ? 1 : 0, e->name, e->root[0] ? e->root : "-");
    }
    set_int("ai.jview", ai->jview.open ? 1 : 0);
    if (ai->jview.open) {
        char why[160] = "";
        bool can = afe_ai_jhist_can_recover(&ai->jview, why, sizeof why);
        set_str("ai.jviewstate", ai->jview.sum.state);
        set_str("ai.jviewmsg", ai->jview.msg[0] ? ai->jview.msg : "-");
        set_str("ai.jwhy", can || !why[0] ? "-" : why);
        set_int("ai.jrecover", can ? 1 : 0);
        set_int("ai.jbusy", ai->jhist_job ? 1 : 0);
        for (int i = 0; i < ai->jview.op_n; i++) {
            const afe_ai_joprec *op = &ai->jview.ops[i];
            printf("JOP %d action=%s from=%s to=%s status=%d err=%s\n", i,
                   afe_ai_op_action_name(op->action), op->from, op->to, op->status,
                   op->error[0] ? op->error : "-");
        }
    }
    afe_ai_dupe_dump(ai->dupe);       /* 重复文件清理任务开着就多打一份它的转储 */
    {                                 /* AI 筛选应用的结果（测试断言用）*/
        afe_pane *fp = afe_active((afe_app *)a);
        printf("SET ai.filterset=%d type=%d size=%d date=%d ext=%s busy=%d\n",
               fp && afe_filter_active(&fp->filter) ? 1 : 0,
               fp ? (int)fp->filter.type : 0, fp ? (int)fp->filter.size : 0, fp ? (int)fp->filter.date : 0,
               fp && fp->filter.extension[0] ? fp->filter.extension : "-", afe_ai_filter_busy(a) ? 1 : 0);
        /* 每个页签各有没有筛选条件（按页签的顺序，逗号隔开）：条件落在当初问的那个页签上，不是碰巧开着的这个 */
        printf("SET ai.filtertabs=");
        for (int i = 0; i < a->browser.count; i++)
            printf("%s%d", i ? "," : "", afe_filter_active(&a->browser.tabs[i].filter) ? 1 : 0);
        printf("\n");
    }

    const afe_ai_task *t = ai->task;
    set_int("ai.task", t ? 1 : 0);
    if (!t) return;
    printf("SET ai.state=%s tkind=%d n=%d ops=%d sel=%d rev=%d aprev=%d ok=%d failed=%d skipped=%d batch=%d/%d sendtext=%d strategy=%d\n",
           afe_ai_state_name(t->state), t->kind, t->n, t->op_n, afe_ai_task_selected(t), t->revision, t->approved_revision,
           t->ok, t->failed, t->skipped, t->batch, t->batches, t->send_text, t->strategy);
    printf("SET ai.msg=%s\n", t->message[0] ? t->message : ai->err[0] ? ai->err : "-");
    int undoable = 0;                                           /* 还改着名字的项数：大于 0 才有「撤销改名」可点 */
    for (int i = 0; i < t->op_n; i++) undoable += t->ops[i].status == AFE_AI_S_DONE;
    set_int("ai.undo", undoable);
    set_int("ai.ms", t->an_ms);                                 /* 分析用了多久（毫秒）*/
    printf("SET ai.journal=%s\n", t->journal[0] ? t->journal : "-");
    for (int i = 0; i < t->op_n; i++) {
        const afe_ai_op *op = &t->ops[i];
        /* why：方案阶段核对出来的问题；err：动手以后这一项的结果说明（改成了、为什么没改）。都没有是 - */
        printf("AIOP %d action=%s from=%s to=%s sel=%d conflict=%s status=%d err=%s why=%s\n", i,
               afe_ai_op_action_name(op->action), op->from, op->to,
               op->selected ? 1 : 0, afe_ai_conflict_name(op->conflict), op->status,
               op->error[0] ? op->error : "-", op->why[0] ? op->why : "-");
    }
}
