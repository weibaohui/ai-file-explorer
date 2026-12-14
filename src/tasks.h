#ifndef AFE_TASKS_H
#define AFE_TASKS_H

#include "base.h"
#include "jobs.h"
#include <cui/cui.h>

#define AFE_TASK_HISTORY 16

/* 最近结束的一项任务。任务释放以后还要能看、能重跑，所以字段全抄一份，不挂 afe_job。*/
typedef struct {
    afe_job_kind kind;
    char title[96];
    char detail[192];
    double started_at, ended_at;   /* 毫秒，单调时钟 */
    uint64_t done_bytes, total_bytes;
    int done_items, total_items;
    bool measured;
    int outcome;                   /* afe_job_outcome */
    uint64_t target_uid;           /* LOAD / INDEX：页签身份 */
    char target_path[AFE_PATH_MAX];/* PROPS / DUPE：要重算或重扫的路径 */
} afe_task_record;

typedef struct {
    bool open;                     /* 任务管理器面板开着 */
    afe_task_record hist[AFE_TASK_HISTORY];
    int hist_head;                 /* 下一条写在这里 */
    int hist_count;
} afe_task_state;

/* 启动时注册历史记录钩子（jobs.c 在任务释放前调）。*/
void afe_tasks_init(afe_app *a);

/* 能力表：任务管理器只画这里允许的按钮。*/
const char *afe_task_kind_name(afe_job_kind kind);
const char *afe_task_queue_label(afe_job_kind kind);
bool afe_tasks_listed(afe_job_kind kind);
bool afe_tasks_can_pause(afe_job_kind kind);
bool afe_tasks_can_stop(afe_job_kind kind);
/* 历史行能不能重跑：看 owner 和路径还在不在（页签关了就灰）。*/
bool afe_tasks_can_restart(const afe_app *a, const afe_task_record *r);

/* 现在列在面板里的活任务数 / 其中暂停（含正在暂停）数，状态栏用。*/
int afe_tasks_active_count(const afe_app *a);
int afe_tasks_paused_count(const afe_app *a);

/* 面板入口（⌥⌘T、视图菜单、状态栏「N 个任务」）。*/
void afe_tasks_open(afe_app *a);
void afe_tasks_toggle(afe_app *a);

/* 行尾按钮。pause 返回 false 表示这个队列已经有暂停任务（调用方提示一声）。*/
bool afe_tasks_pause(afe_app *a, afe_job *j);
void afe_tasks_resume(afe_app *a, afe_job *j);
void afe_tasks_stop(afe_app *a, afe_job *j);
void afe_tasks_restart(afe_app *a, const afe_task_record *r);

/* 最近结束的第 k 条（0 最新）。*/
const afe_task_record *afe_tasks_history_at(const afe_app *a, int k);

/* 自测转储：SET tasks… / TASK / HIST 行。*/
void afe_tasks_dump(const afe_app *a);

/* 面板（ui_tasks.c）。*/
void afe_ui_tasks_dialog(cui_ctx *ui, afe_app *a);

#endif /* AFE_TASKS_H */
