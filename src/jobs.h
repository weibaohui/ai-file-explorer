#ifndef AFE_JOBS_H
#define AFE_JOBS_H

#include "base.h"

struct cui_ctx;

/* ------------------------------------------------------------------ */
/* 后台任务（jobs.c）                                                  */
/* ------------------------------------------------------------------ */
typedef void (*afe_job_work)(afe_job *j);   /* 在工作线程里跑：只碰磁盘和 j 上的计数，不碰界面状态 */
typedef void (*afe_job_done)(afe_job *j);   /* 界面线程接收或释放 user，返回后由 jobs.c 释放 j */

typedef enum { AFE_JOB_LOAD = 0, AFE_JOB_TRANSFER, AFE_JOB_DELETE, AFE_JOB_LAUNCH, AFE_JOB_QUICKLOOK, AFE_JOB_PROPS, AFE_JOB_AI, AFE_JOB_PREFLIGHT } afe_job_kind;
/* LAUNCH、QUICKLOOK、PROPS、AI：状态栏不画（一闪而过，或者进度画在别处）*/

struct afe_job {
    afe_job_kind kind;                     /* AFE_JOB_*：状态栏据此决定画读取提示还是进度条 */
    afe_job_work work;
    afe_job_done done;
    void *user;                   /* 任务的参数与结果，由 done 接管 */
    volatile int cancel;          /* 界面线程置 1，工作函数看到后尽快收手 */
    volatile int measured;        /* 总量统计出来了（之前进度条是不定的）*/
    volatile int foreground;      /* 启动类任务：子进程过了等待时间还没退出，界面不用再等它 */
    volatile uint64_t done_bytes, total_bytes;
    volatile int done_items, total_items;
    int wake_ms;                  /* 界面隔多久看它一次进度（毫秒），只有界面线程碰；0 是默认的 16 */
    char title[96];               /* 进度条上的名字 */
    afe_job *next;                /* 完成队列，jobs.c 内部用 */
    afe_job *app_next;            /* a->jobs 链表，只有界面线程碰 */
};

/* 起一个线程跑 work；跑完后由最近一次 afe_jobs_poll 在界面线程上调用 done。
 * 起不了线程时改为当场跑完（宁可不流畅也不能不做）*/
afe_job *afe_job_run(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title);
/* 同上，但起不了线程时返回 NULL、什么都不做（user 还是调用方的）：给「可以不做的事」用，
 * 比如统计文件夹大小——把它放到界面线程上跑会把界面卡住 */
afe_job *afe_job_run_async(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title);
/* 界面线程按类型遍历任务。首次传 NULL，之后传上次返回的任务，期间不可 poll。 */
const afe_job *afe_jobs_next(const afe_app *a, afe_job_kind kind, const afe_job *previous);
bool afe_job_cancelled(const afe_job *j);
void afe_job_cancel(afe_job *j);
/* 界面不再等它了：它跑完之前也不为它申请唤醒（结果回来时照常收尾）*/
void afe_job_unwatch(afe_job *j);
/* 界面线程放弃结果时使用。请求取消、停止轮询并清空持有者的指针，done 仍会执行。 */
void afe_job_detach(afe_job **slot);
/* 工作线程里汇报进度：bytes / items 为 0 的那一项不计 */
void afe_job_add(afe_job *j, uint64_t bytes, int items);
void afe_job_set_total(afe_job *j, uint64_t bytes, int items);
/* 界面线程读进度：不想要的指针传 NULL */
void afe_job_read(const afe_job *j, uint64_t *done_bytes, uint64_t *total_bytes, int *done_items, int *total_items, bool *measured);

/* 后台任务跑完后的收尾：在一帧的最开头调用（此时没有任何控件在遍历目录数据）。
 * 有任务在跑时顺带申请下一次唤醒，全部结束后不再申请，事件循环照常睡眠 */
void afe_jobs_poll(struct cui_ctx *ui, afe_app *a);
/* 还有没有界面要盯着的任务（启动类任务里等过头的那些不算，见 afe_job.foreground）*/
bool afe_jobs_waiting(const afe_app *a);

#endif /* AFE_JOBS_H */
