/*
 * tasks.c —— 后台任务管理器：快照、历史、能力表和重跑
 *
 * jobs.c 只管调度、暂停原语和任务本身的字段；这里负责把「现在有哪些任务、各自是什么状态、
 * 能对它做什么」整理成一份界面线程能直接画的东西。历史不挂在 afe_job 上：任务一结束就被释放，
 * 所以 afe_jobs_poll 在释放前通过 recorder 钩子把 title / detail / 耗时 / 结果抄进 ring。
 *
 * 重新开始不做通用「重放 work」：user 归 owner 所有，任务结束后已经释放，盲重跑会踩悬空指针。
 * 按 kind 由 owner 在界面线程上重建任务；owner 已经销毁（页签关了、属性面板关了、路径没了）时
 * 按钮置灰，不提供假按钮。
 */
#include "app.h"
#include "ops.h"
#include "ai/ai.h"
#include "monotonic.h"

#include <stdio.h>
#include <string.h>

static bool kind_is_nav(afe_job_kind kind) { return kind == AFE_JOB_LOAD || kind == AFE_JOB_INDEX; }
static bool kind_is_ai(afe_job_kind kind) { return kind == AFE_JOB_AI; }

const char *afe_task_kind_name(afe_job_kind kind) {
    switch (kind) {
    case AFE_JOB_LOAD: return "LOAD";
    case AFE_JOB_TRANSFER: return "TRANSFER";
    case AFE_JOB_DELETE: return "DELETE";
    case AFE_JOB_LAUNCH: return "LAUNCH";
    case AFE_JOB_QUICKLOOK: return "QUICKLOOK";
    case AFE_JOB_PROPS: return "PROPS";
    case AFE_JOB_AI: return "AI";
    case AFE_JOB_PREFLIGHT: return "PREFLIGHT";
    case AFE_JOB_INDEX: return "INDEX";
    case AFE_JOB_DUPE: return "DUPE";
    case AFE_JOB_SCAN: return "SCAN";
    case AFE_JOB_USAGE: return "USAGE";
    }
    return "?";
}

const char *afe_task_queue_label(afe_job_kind kind) {
    if (kind == AFE_JOB_USAGE) return "空间分析";
    return kind_is_nav(kind) ? "导航" : kind_is_ai(kind) ? "AI" : "磁盘";
}

bool afe_tasks_listed(afe_job_kind kind) {
    switch (kind) {
    case AFE_JOB_LOAD: case AFE_JOB_TRANSFER: case AFE_JOB_DELETE: case AFE_JOB_PROPS:
    case AFE_JOB_AI: case AFE_JOB_PREFLIGHT: case AFE_JOB_INDEX: case AFE_JOB_DUPE:
    case AFE_JOB_SCAN: case AFE_JOB_USAGE:
        return true;
    default:
        return false;                 /* 启动终端、快速预览、缩略图解码这类一闪而过的不进列表 */
    }
}

bool afe_tasks_can_pause(afe_job_kind kind) {
    switch (kind) {
    case AFE_JOB_PROPS: case AFE_JOB_DUPE: case AFE_JOB_USAGE:
    case AFE_JOB_PREFLIGHT: case AFE_JOB_TRANSFER: case AFE_JOB_DELETE:
        return true;
    default:
        return false;                 /* 读目录、重排索引、AI 流式请求、只读扫描不给暂停 */
    }
}

bool afe_tasks_can_stop(afe_job_kind kind) { return afe_tasks_listed(kind); }

static bool pane_alive(const afe_app *a, uint64_t uid) {
    return uid && afe_pane_by_uid((afe_app *)a, uid) != NULL;
}

bool afe_tasks_can_restart(const afe_app *a, const afe_task_record *r) {
    if (!a || !r) return false;
    switch (r->kind) {
    case AFE_JOB_LOAD:
    case AFE_JOB_INDEX:
        return pane_alive(a, r->target_uid);
    case AFE_JOB_PROPS:
        return r->target_path[0] && afe_op_exists(r->target_path);
    case AFE_JOB_DUPE:
#ifdef AFE_ENABLE_AI
        return a->ai && r->target_path[0] && afe_op_exists(r->target_path) &&
               afe_pane_by_path((afe_app *)a, r->target_path) != NULL;
#else
        (void)a;
        return false;
#endif
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* 历史                                                                */
/* ------------------------------------------------------------------ */

static void record_job(const afe_job *j, int outcome) {
    if (!j || !j->app || !afe_tasks_listed(j->kind)) return;
    afe_app *a = j->app;
    afe_task_record *r = &a->tasks.hist[a->tasks.hist_head];
    memset(r, 0, sizeof *r);
    r->kind = j->kind;
    snprintf(r->title, sizeof r->title, "%s", j->title);
    snprintf(r->detail, sizeof r->detail, "%s", j->detail);
    r->started_at = j->started_at > 0 ? j->started_at : j->queued_at;
    r->ended_at = afe_now_ms();
    afe_job_read(j, &r->done_bytes, &r->total_bytes, &r->done_items, &r->total_items, &r->measured);
    r->outcome = outcome;
    r->target_uid = j->target_uid;
    snprintf(r->target_path, sizeof r->target_path, "%s", j->target_path);
    a->tasks.hist_head = (a->tasks.hist_head + 1) % AFE_TASK_HISTORY;
    if (a->tasks.hist_count < AFE_TASK_HISTORY) a->tasks.hist_count++;
}

void afe_tasks_init(afe_app *a) {
    (void)a;
    afe_jobs_set_recorder(record_job);
}

const afe_task_record *afe_tasks_history_at(const afe_app *a, int k) {
    if (!a || k < 0 || k >= a->tasks.hist_count) return NULL;
    int i = (a->tasks.hist_head - 1 - k + AFE_TASK_HISTORY * 2) % AFE_TASK_HISTORY;
    return &a->tasks.hist[i];
}

/* ------------------------------------------------------------------ */
/* 统计与入口                                                          */
/* ------------------------------------------------------------------ */

int afe_tasks_active_count(const afe_app *a) {
    int n = 0;
    for (const afe_job *j = a->jobs; j; j = j->app_next)
        if (afe_tasks_listed(j->kind) && afe_job_state_of(j) != AFE_JOB_STATE_DONE) n++;
    return n;
}

int afe_tasks_paused_count(const afe_app *a) {
    int n = 0;
    for (const afe_job *j = a->jobs; j; j = j->app_next)
        if (afe_tasks_listed(j->kind) && afe_job_state_of(j) != AFE_JOB_STATE_DONE && afe_job_paused(j)) n++;
    return n;
}

void afe_tasks_open(afe_app *a) {
    a->tasks.open = true;
    if (a->ui) cui_request_wakeup(a->ui, 0.016f);
}

void afe_tasks_toggle(afe_app *a) {
    if (a->tasks.open) {
        a->tasks.open = false;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        afe_tasks_open(a);
    }
}

bool afe_tasks_pause(afe_app *a, afe_job *j) {
    (void)a;
    if (!j || !afe_tasks_can_pause(j->kind) || afe_job_state_of(j) != AFE_JOB_STATE_RUNNING) return false;
    return afe_job_pause(j);
}

void afe_tasks_resume(afe_app *a, afe_job *j) { (void)a; afe_job_resume(j); }

void afe_tasks_stop(afe_app *a, afe_job *j) { (void)a; afe_job_cancel(j); }

void afe_tasks_restart(afe_app *a, const afe_task_record *r) {
    if (!afe_tasks_can_restart(a, r)) return;
    switch (r->kind) {
    case AFE_JOB_LOAD: {
        afe_pane *p = afe_pane_by_uid(a, r->target_uid);
        if (p) afe_pane_reload(a, p, NULL);
        break;
    }
    case AFE_JOB_INDEX: {
        afe_pane *p = afe_pane_by_uid(a, r->target_uid);
        if (p) afe_pane_rebuild_uid(a, r->target_uid);
        break;
    }
    case AFE_JOB_PROPS:
        afe_props_show_size(a, r->target_path);
        break;
    case AFE_JOB_DUPE: {
#ifdef AFE_ENABLE_AI
        afe_pane *p = afe_pane_by_path(a, r->target_path);
        if (p) afe_ai_dupe_begin(a, p);
#endif
        break;
    }
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
/* 自测转储                                                            */
/* ------------------------------------------------------------------ */

static const char *state_name(const afe_job *j) {
    int st = afe_job_state_of(j);
    if (st == AFE_JOB_STATE_PAUSED) return "paused";
    if (st == AFE_JOB_STATE_QUEUED) return "queued";
    if (st == AFE_JOB_STATE_DONE) return "done";
    return afe_job_paused(j) ? "pausing" : "running";
}

void afe_tasks_dump(const afe_app *a) {
    printf("SET tasks_open=%d\n", a->tasks.open ? 1 : 0);
    printf("SET tasks_active=%d paused=%d hist=%d\n", afe_tasks_active_count(a), afe_tasks_paused_count(a),
           a->tasks.hist_count);
    int i = 0;
    for (const afe_job *j = a->jobs; j; j = j->app_next) {
        if (!afe_tasks_listed(j->kind) || afe_job_state_of(j) == AFE_JOB_STATE_DONE) continue;
        uint64_t db = 0, tb = 0;
        int di = 0, ti = 0;
        bool measured = false;
        afe_job_read(j, &db, &tb, &di, &ti, &measured);
        printf("TASK %d %s %s %d %llu %s | %s | %llu/%llu %d/%d %d\n", i++, afe_task_kind_name(j->kind),
               state_name(j), afe_job_paused(j) ? 1 : 0, (unsigned long long)j->seq, j->title[0] ? j->title : "-",
               j->detail[0] ? j->detail : "-", (unsigned long long)db, (unsigned long long)tb, di, ti,
               measured ? 1 : 0);
    }
    for (int k = 0; k < a->tasks.hist_count; k++) {
        const afe_task_record *r = afe_tasks_history_at(a, k);
        if (!r) continue;
        const char *out = r->outcome == AFE_JOB_CANCELLED ? "cancelled" : r->outcome == AFE_JOB_FAILED ? "failed" : "done";
        printf("HIST %d %s %s %.0f %s | %s | %llu/%llu %d/%d %d\n", k, afe_task_kind_name(r->kind), out,
               r->ended_at - r->started_at, r->title[0] ? r->title : "-", r->detail[0] ? r->detail : "-",
               (unsigned long long)r->done_bytes, (unsigned long long)r->total_bytes, r->done_items, r->total_items,
               r->measured ? 1 : 0);
    }
    printf("SET tasks_caps=LOAD:list,stop,restart;INDEX:list,stop,restart;PROPS:list,pause,stop,restart;"
           "DUPE:list,pause,stop,restart;AI:list,stop;PREFLIGHT:list,pause,stop;TRANSFER:list,pause,stop;"
           "DELETE:list,pause,stop;SCAN:list,stop;USAGE:list,pause,stop\n");
}
