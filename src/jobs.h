#ifndef AFE_JOBS_H
#define AFE_JOBS_H

#include "base.h"

struct cui_ctx;

/* ------------------------------------------------------------------ */
/* 后台任务（jobs.c）                                                  */
/* ------------------------------------------------------------------ */
typedef void (*afe_job_work)(afe_job *j);   /* 在工作线程里跑：只碰磁盘和 j 上的计数，不碰界面状态 */
typedef void (*afe_job_done)(afe_job *j);   /* 界面线程接收或释放 user，返回后由 jobs.c 释放 j */

typedef enum { AFE_JOB_LOAD = 0, AFE_JOB_TRANSFER, AFE_JOB_DELETE, AFE_JOB_LAUNCH, AFE_JOB_QUICKLOOK,
               AFE_JOB_PROPS, AFE_JOB_AI, AFE_JOB_PREFLIGHT, AFE_JOB_INDEX, AFE_JOB_DUPE,
               AFE_JOB_SCAN, AFE_JOB_USAGE, AFE_JOB_APPSCAN, AFE_JOB_KIND_COUNT } afe_job_kind;
/* LAUNCH、QUICKLOOK、PROPS、AI、INDEX、DUPE、USAGE：状态栏不画（一闪而过，或者进度画在别处）。
 * SCAN：只读的后台扫描（收藏夹检查、终端检测、缩略图尺寸扫描……），进任务管理器但不暂停。*/

typedef enum { AFE_QUEUE_DISK, AFE_QUEUE_NAV, AFE_QUEUE_MODELS, AFE_QUEUE_USAGE } afe_queue_kind;
typedef struct {
    const char *name;
    afe_queue_kind queue;
} afe_job_info;

/* 诊断和独立工具也使用同一份名称表，不要求链接工作线程或任务管理器。 */
static inline afe_job_info afe_job_describe(int kind) {
    static const afe_job_info table[AFE_JOB_KIND_COUNT] = {
        [AFE_JOB_LOAD]      = { "LOAD",      AFE_QUEUE_NAV },
        [AFE_JOB_TRANSFER]  = { "TRANSFER",  AFE_QUEUE_DISK },
        [AFE_JOB_DELETE]    = { "DELETE",    AFE_QUEUE_DISK },
        [AFE_JOB_LAUNCH]    = { "LAUNCH",    AFE_QUEUE_DISK },
        [AFE_JOB_QUICKLOOK] = { "QUICKLOOK", AFE_QUEUE_DISK },
        [AFE_JOB_PROPS]     = { "PROPS",     AFE_QUEUE_DISK },
        [AFE_JOB_AI]        = { "AI",        AFE_QUEUE_MODELS },
        [AFE_JOB_PREFLIGHT] = { "PREFLIGHT", AFE_QUEUE_DISK },
        [AFE_JOB_INDEX]     = { "INDEX",     AFE_QUEUE_NAV },
        [AFE_JOB_DUPE]      = { "DUPE",      AFE_QUEUE_DISK },
        [AFE_JOB_SCAN]      = { "SCAN",      AFE_QUEUE_DISK },
        [AFE_JOB_USAGE]     = { "USAGE",     AFE_QUEUE_USAGE },
        [AFE_JOB_APPSCAN]   = { "APPSCAN",   AFE_QUEUE_DISK },
    };
    if ((unsigned)kind >= AFE_JOB_KIND_COUNT) return (afe_job_info){ NULL, AFE_QUEUE_DISK };
    return table[kind];
}

/* 任务所处的阶段。RUNNING 且 paused 为真时界面显示「正在暂停…」，到检查点后变 PAUSED。
 * DONE 只出现在工作线程跑完、等界面线程收尾的短暂窗口里，任务管理器不再把它当活任务。*/
typedef enum { AFE_JOB_STATE_QUEUED = 0, AFE_JOB_STATE_RUNNING, AFE_JOB_STATE_PAUSED, AFE_JOB_STATE_DONE } afe_job_state;

/* 历史记录里的结束方式。FAILED 由 owner 在 done 里用 afe_job_fail 标出来。*/
typedef enum { AFE_JOB_OK = 0, AFE_JOB_CANCELLED, AFE_JOB_FAILED } afe_job_outcome;

/* 界面线程在任务释放前收一份历史；由 tasks.c 注册，测试里可以不注册。*/
typedef void (*afe_job_recorder)(const afe_job *j, int outcome);

struct afe_job {
    afe_job_kind kind;                     /* AFE_JOB_*：状态栏据此决定画读取提示还是进度条 */
    afe_job_work work;
    afe_job_done done;
    void *user;                   /* 任务的参数与结果，由 done 接管 */
    afe_app *app;                 /* 提交它的应用：暂停 / 继续时补一次唤醒用 */
    void *queue;                  /* jobs.c 内部的 job_queue，用来数「这一组已经暂停了几个」*/
    volatile int cancel;          /* 界面线程置 1，工作函数看到后尽快收手 */
    volatile int paused;          /* 界面线程置 1 请求暂停；工作线程到检查点后把 state 改成 PAUSED */
    volatile int state;           /* AFE_JOB_STATE_*：排队 / 运行 / 暂停 / 收尾 */
    volatile int failed;          /* done 里标一下这一趟算失败（历史记录画「失败」）*/
    volatile int measured;        /* 总量统计出来了（之前进度条是不定的）*/
    volatile int unwatched;      /* 启动类任务：子进程过了等待时间还没退出，界面不用再等它 */
    volatile uint64_t done_bytes, total_bytes;
    volatile int done_items, total_items;
    int wake_ms;                  /* 界面隔多久看它一次进度（毫秒），只有界面线程碰；0 是默认的 16 */
    char title[96];               /* 进度条上的名字 */
    char detail[192];             /* 任务管理器里的目标，比如「统计大小：/Users/…」*/
    char target_path[AFE_PATH_MAX];   /* 重新开始要用的目标路径（能重跑的 kind 才填）*/
    uint64_t target_uid;          /* 重新开始要用的页签身份（LOAD / INDEX）*/
    uint64_t seq;                 /* 入队序号：排队中的任务按它排 */
    double queued_at, started_at; /* 毫秒，单调时钟；started_at 在工作线程取走任务时填 */
    afe_job *next;                /* 等待或完成队列，jobs.c 内部用 */
    afe_job *app_next;            /* a->jobs 链表，只有界面线程碰 */
};

/* 每组最多等候 64 项。入队失败返回 NULL，user 仍归调用方。成功后 work 在后台执行，done 在界面线程收尾。 */
afe_job *afe_job_run(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title);
/* 同上，多带一句目标说明（任务管理器里显示）。*/
afe_job *afe_job_run_ex(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user,
                        const char *title, const char *detail);
/* 任务创建后补目标信息（只有界面线程碰；工作线程不读）。target_uid 给 LOAD / INDEX，path 给 PROPS / DUPE。*/
void afe_job_set_detail(afe_job *j, const char *detail);
void afe_job_set_target(afe_job *j, uint64_t uid, const char *path);
/* 界面线程按类型遍历任务。首次传 NULL，之后传上次返回的任务，期间不可 poll。 */
const afe_job *afe_jobs_next(const afe_app *a, afe_job_kind kind, const afe_job *previous);
bool afe_job_cancelled(const afe_job *j);
void afe_job_cancel(afe_job *j);
/* 请求取消并等到工作线程完全退出；正常退出前确保清理任务写完日志。 */
void afe_job_cancel_and_wait(afe_job *j);
/* 请求暂停 / 继续。暂停按队列限一个：同一组里已经有一个暂停（或正在暂停）的任务时返回 false。
 * 排队中、已经收尾的任务不能暂停。*/
bool afe_job_pause(afe_job *j);
void afe_job_resume(afe_job *j);
bool afe_job_paused(const afe_job *j);
int  afe_job_state_of(const afe_job *j);
bool afe_job_failed(const afe_job *j);
void afe_job_fail(afe_job *j);
/* 工作线程在检查点调用：没暂停时立刻返回 true；暂停了就睡在这里，继续后返回 true，被取消返回 false。
 * 已经检查 cancel 的地方都可以换成它（它把取消也一起看了）。*/
bool afe_job_pause_point(afe_job *j);
/* 历史记录钩子（tasks.c 注册；不注册时静默跳过）*/
void afe_jobs_set_recorder(afe_job_recorder fn);
/* 退出：把还活着的任务全部叫停并唤醒暂停中的工作线程*/
void afe_jobs_cancel_all(afe_app *a);
/* 这一类任务所在队列允许同时跑几个（导航 2、AI 2、磁盘 4）*/
int afe_job_queue_limit(afe_job_kind kind);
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
/* 还有没有界面要盯着的任务（启动类任务里等过头的那些不算，见 afe_job.unwatched）*/
bool afe_jobs_waiting(const afe_app *a);

/* ------------------------------------------------------------------ */
/* 有上限的本地并行任务池（空间扫描的工作块调度）                       */
/* ------------------------------------------------------------------ */
typedef struct afe_pool afe_pool;
typedef void (*afe_pool_task)(void *ctx, void *task);
typedef void (*afe_parallel_fn)(void *ctx, int index);

/* 最多 max_threads 个线程同时跑（含调用线程），待处理队列最多 queue_cap 项。
 * 辅助线程用低优先级和磁盘限流；不做无上限线程或队列。 */
afe_pool *afe_pool_new(void *ctx, afe_pool_task fn, int max_threads, int queue_cap);
/* 排队一个任务；队列满时返回 false，由调用方就地执行（背压），不会无限堆积。 */
bool afe_pool_submit(afe_pool *p, void *task);
/* 调用线程先执行 first（可为 NULL），再一起把队列跑空；参与期间降为低优先级，返回前恢复并
 * join 掉全部辅助线程。 */
void afe_pool_run(afe_pool *p, void *first_task);
void afe_pool_free(afe_pool *p);

/* 把 [0, count) 逐个交给 fn：最多 workers 个线程（含调用线程）并行取号，每号恰好跑一次。
 * 工作函数自己检查 afe_job_pause_point；取消/暂停时没跑到的号仍会被取走，但函数应当立刻返回。 */
void afe_parallel_for(int workers, int count, afe_parallel_fn fn, void *ctx);

#endif /* AFE_JOBS_H */
