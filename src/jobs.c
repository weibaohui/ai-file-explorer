/*
 * jobs.c —— 后台任务：按类别限流，队列内先进先出，完成后回到界面线程收尾
 *
 * 文件管理器里所有"可能很慢"的事（读大目录、拷贝、移动、删除）都放到这里跑，
 * 界面线程永远只做常数时间的工作。任务自己带进度和取消标志；界面线程每帧调
 * afe_jobs_poll：有任务在跑就申请一次唤醒（约 60 次/秒），全部结束后不再申请，
 * 事件循环照常睡眠，空闲时依然是零 CPU。用不着看得那么勤的任务可以自己把
 * wake_ms 调大（属性面板统计大小是 120 毫秒一次）；界面不再等哪个任务了，
 * afe_job_unwatch 之后它跑不跑完都不再为它申请唤醒。
 *
 * 线程分工：工作函数只碰磁盘和 j 上的几个计数；界面状态只在 done 里改，
 * 而 done 永远在界面线程上被调用。
 */
#include "app.h"
#include "monotonic.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAKE_INTERVAL 0.016f    /* 有任务在跑时隔多久看一次进度（秒）*/
#define WORKER_STACK  (4u << 20)  /* 拷贝、删除按目录层级递归，每层带两个路径缓冲 */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pause_cv = PTHREAD_COND_INITIALIZER;
static afe_job *g_done;         /* 跑完了、等界面线程收尾的任务 */
static afe_job_recorder g_recorder;
static uint64_t g_seq;

/* 每类按需创建常驻线程，空闲时睡眠。慢传输和模型请求不能占满导航线程。 */
typedef struct {
    pthread_cond_t ready;
    int limit, workers, busy, pending, paused;
    afe_job *head, *tail;
} job_queue;

static job_queue disk = { .ready = PTHREAD_COND_INITIALIZER, .limit = 4 };
static job_queue navigation = { .ready = PTHREAD_COND_INITIALIZER, .limit = 2 };
static job_queue models = { .ready = PTHREAD_COND_INITIALIZER, .limit = 2 };
static job_queue usage = { .ready = PTHREAD_COND_INITIALIZER, .limit = 1 };

static pthread_once_t diag_once = PTHREAD_ONCE_INIT;
static bool diagnostics;

static void init_diagnostics(void) {
    const char *v = getenv("AFE_DIAGNOSTICS");
    diagnostics = v && !strcmp(v, "1");
}

bool afe_diagnostics(void) {
    pthread_once(&diag_once, init_diagnostics);
    return diagnostics;
}

static void *thread_main(void *arg) {
    job_queue *q = arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        while (!q->head) pthread_cond_wait(&q->ready, &g_lock);
        afe_job *j = q->head;
        q->head = j->next;
        if (!q->head) q->tail = NULL;
        q->pending--;
        q->busy++;
        j->started_at = afe_now_ms();
        __atomic_store_n(&j->state, AFE_JOB_STATE_RUNNING, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&g_lock);

        /* 即使排队时被取消也交给 work，部分任务需要配对释放工作线程计数。 */
        double start = afe_diagnostics() ? j->started_at : 0;
        j->work(j);
        if (start) {
            double end = afe_now_ms();
            fprintf(stderr, "afe job=%d queue_ms=%.1f work_ms=%.1f cancelled=%d%s\n",
                    j->kind, start - j->queued_at, end - start, afe_job_cancelled(j),
                    end - j->queued_at >= 200 ? " slow" : "");
        }

        pthread_mutex_lock(&g_lock);
        if (__atomic_load_n(&j->paused, __ATOMIC_RELAXED)) {
            __atomic_store_n(&j->paused, 0, __ATOMIC_RELAXED);
            if (q->paused > 0) q->paused--;
        }
        q->busy--;
        __atomic_store_n(&j->state, AFE_JOB_STATE_DONE, __ATOMIC_RELAXED);
        j->next = g_done;
        g_done = j;
    }
    return NULL;
}

afe_job *afe_job_run_ex(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user,
                        const char *title, const char *detail) {
    afe_job *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->kind = kind;
    j->work = work;
    j->done = done;
    j->user = user;
    j->app = a;
    j->seq = __atomic_add_fetch(&g_seq, 1, __ATOMIC_RELAXED);
    j->queued_at = afe_now_ms();
    snprintf(j->title, sizeof j->title, "%s", title ? title : "");
    snprintf(j->detail, sizeof j->detail, "%s", detail ? detail : "");

    job_queue *q = (kind == AFE_JOB_LOAD || kind == AFE_JOB_INDEX) ? &navigation
                  : kind == AFE_JOB_AI ? &models
                  : kind == AFE_JOB_USAGE ? &usage : &disk;
    pthread_mutex_lock(&g_lock);
    if (q->pending >= 64) {
        pthread_mutex_unlock(&g_lock);
        free(j);
        return NULL;
    }
    if (q->workers < q->limit && q->busy + q->pending >= q->workers) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, WORKER_STACK);
        pthread_t tid;
        int rc = pthread_create(&tid, &attr, thread_main, q);
        pthread_attr_destroy(&attr);
        if (!rc) q->workers++;
        else if (!q->workers) {
            pthread_mutex_unlock(&g_lock);
            free(j);
            return NULL;
        }
    }
    j->queue = q;
    j->app_next = a->jobs;
    a->jobs = j;
    if (q->tail) q->tail->next = j;
    else q->head = j;
    q->tail = j;
    q->pending++;
    pthread_cond_signal(&q->ready);
    pthread_mutex_unlock(&g_lock);
    /* 本帧 poll 之后提交的任务也需要下一帧，尤其是防抖定时器触发的索引。 */
    if (a->ui) cui_request_wakeup(a->ui, WAKE_INTERVAL);
    return j;
}

afe_job *afe_job_run(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title) {
    return afe_job_run_ex(a, kind, work, done, user, title, NULL);
}

void afe_job_set_detail(afe_job *j, const char *detail) {
    if (j) snprintf(j->detail, sizeof j->detail, "%s", detail ? detail : "");
}

void afe_job_set_target(afe_job *j, uint64_t uid, const char *path) {
    if (!j) return;
    j->target_uid = uid;
    snprintf(j->target_path, sizeof j->target_path, "%s", path ? path : "");
}

const afe_job *afe_jobs_next(const afe_app *a, afe_job_kind kind, const afe_job *previous) {
    const afe_job *j = previous ? previous->app_next : a->jobs;
    while (j && j->kind != kind) j = j->app_next;
    return j;
}

bool afe_job_cancelled(const afe_job *j) { return j && __atomic_load_n(&j->cancel, __ATOMIC_RELAXED) != 0; }
void afe_job_unwatch(afe_job *j)         { if (j) __atomic_store_n(&j->foreground, 1, __ATOMIC_RELAXED); }
int  afe_job_state_of(const afe_job *j)  { return j ? __atomic_load_n(&j->state, __ATOMIC_RELAXED) : AFE_JOB_STATE_QUEUED; }
bool afe_job_paused(const afe_job *j)    { return j && __atomic_load_n(&j->paused, __ATOMIC_RELAXED) != 0; }
bool afe_job_failed(const afe_job *j)    { return j && __atomic_load_n(&j->failed, __ATOMIC_RELAXED) != 0; }
void afe_job_fail(afe_job *j)            { if (j) __atomic_store_n(&j->failed, 1, __ATOMIC_RELAXED); }

void afe_job_cancel(afe_job *j) {
    if (!j) return;
    __atomic_store_n(&j->cancel, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_pause_cv);          /* 暂停中的工作线程也要醒过来收手 */
    pthread_mutex_unlock(&g_lock);
    if (j->app && j->app->ui) cui_request_wakeup(j->app->ui, WAKE_INTERVAL);
}

bool afe_job_pause(afe_job *j) {
    if (!j) return false;
    pthread_mutex_lock(&g_lock);
    job_queue *q = j->queue;
    int state = __atomic_load_n(&j->state, __ATOMIC_RELAXED);
    if (__atomic_load_n(&j->paused, __ATOMIC_RELAXED)) {
        pthread_mutex_unlock(&g_lock);
        return true;                              /* 已经请求过了：按钮按两下不算错 */
    }
    if (state != AFE_JOB_STATE_RUNNING || !q || q->paused > 0) {
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    q->paused++;
    __atomic_store_n(&j->paused, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_lock);
    if (j->app && j->app->ui) cui_request_wakeup(j->app->ui, 0.05f);   /* 工作线程到检查点后要重画成「暂停中」*/
    if (afe_diagnostics()) fprintf(stderr, "afe job=%d pause requested\n", j->kind);
    return true;
}

void afe_job_resume(afe_job *j) {
    if (!j) return;
    pthread_mutex_lock(&g_lock);
    job_queue *q = j->queue;
    if (__atomic_load_n(&j->paused, __ATOMIC_RELAXED)) {
        __atomic_store_n(&j->paused, 0, __ATOMIC_RELAXED);
        if (q && q->paused > 0) q->paused--;
        if (__atomic_load_n(&j->state, __ATOMIC_RELAXED) == AFE_JOB_STATE_PAUSED)
            __atomic_store_n(&j->state, AFE_JOB_STATE_RUNNING, __ATOMIC_RELAXED);
        pthread_cond_broadcast(&g_pause_cv);
    }
    pthread_mutex_unlock(&g_lock);
    if (afe_diagnostics()) fprintf(stderr, "afe job=%d resume\n", j->kind);
    if (j->app && j->app->ui) cui_request_wakeup(j->app->ui, WAKE_INTERVAL);
}

bool afe_job_pause_point(afe_job *j) {
    if (!j) return true;
    if (!__atomic_load_n(&j->paused, __ATOMIC_RELAXED))
        return __atomic_load_n(&j->cancel, __ATOMIC_RELAXED) == 0;

    pthread_mutex_lock(&g_lock);
    job_queue *q = j->queue;
    for (;;) {
        if (__atomic_load_n(&j->cancel, __ATOMIC_RELAXED)) {
            if (__atomic_load_n(&j->paused, __ATOMIC_RELAXED)) {
                __atomic_store_n(&j->paused, 0, __ATOMIC_RELAXED);
                if (q && q->paused > 0) q->paused--;
            }
            pthread_mutex_unlock(&g_lock);
            return false;
        }
        if (!__atomic_load_n(&j->paused, __ATOMIC_RELAXED)) {
            if (__atomic_load_n(&j->state, __ATOMIC_RELAXED) == AFE_JOB_STATE_PAUSED)
                __atomic_store_n(&j->state, AFE_JOB_STATE_RUNNING, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_lock);
            return true;
        }
        if (__atomic_load_n(&j->state, __ATOMIC_RELAXED) != AFE_JOB_STATE_PAUSED) {
            __atomic_store_n(&j->state, AFE_JOB_STATE_PAUSED, __ATOMIC_RELAXED);
            if (afe_diagnostics()) fprintf(stderr, "afe job=%d paused at checkpoint\n", j->kind);
        }
        pthread_cond_wait(&g_pause_cv, &g_lock);
    }
}

void afe_jobs_set_recorder(afe_job_recorder fn) { g_recorder = fn; }

void afe_job_detach(afe_job **slot) {
    afe_job *j = *slot;
    if (!j) return;
    *slot = NULL;
    afe_job_cancel(j);
    afe_job_unwatch(j);
}

void afe_job_add(afe_job *j, uint64_t bytes, int items) {
    if (!j) return;
    if (bytes) (void)__atomic_add_fetch(&j->done_bytes, bytes, __ATOMIC_RELAXED);
    if (items) (void)__atomic_add_fetch(&j->done_items, items, __ATOMIC_RELAXED);
}

void afe_job_set_total(afe_job *j, uint64_t bytes, int items) {
    if (!j) return;
    __atomic_store_n(&j->total_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_store_n(&j->total_items, items, __ATOMIC_RELAXED);
    __atomic_store_n(&j->measured, 1, __ATOMIC_RELAXED);
}

void afe_job_read(const afe_job *j, uint64_t *done_bytes, uint64_t *total_bytes, int *done_items, int *total_items, bool *measured) {
    if (done_bytes)   *done_bytes = __atomic_load_n(&j->done_bytes, __ATOMIC_RELAXED);
    if (total_bytes)  *total_bytes = __atomic_load_n(&j->total_bytes, __ATOMIC_RELAXED);
    if (done_items)   *done_items = __atomic_load_n(&j->done_items, __ATOMIC_RELAXED);
    if (total_items)  *total_items = __atomic_load_n(&j->total_items, __ATOMIC_RELAXED);
    if (measured)     *measured = __atomic_load_n(&j->measured, __ATOMIC_RELAXED) != 0;
}

/* 界面还要盯着的任务里，看得最勤的那个隔多久看一次（秒）；都不用盯了返回 -1 */
static double next_wake(const afe_app *a) {
    double best = -1.0;
    for (afe_job *j = a->jobs; j; j = j->app_next) {
        if (__atomic_load_n(&j->foreground, __ATOMIC_RELAXED)) continue;
        int state = __atomic_load_n(&j->state, __ATOMIC_RELAXED);
        /* DONE 还要让界面再跑一帧来摘完成链；只跳过真正暂停住的任务。*/
        if (state == AFE_JOB_STATE_PAUSED) continue;
        double w = j->wake_ms > 0 ? (double)j->wake_ms / 1000.0 : (double)WAKE_INTERVAL;
        if (best < 0.0 || w < best) best = w;
    }
    return best;
}

bool afe_jobs_waiting(const afe_app *a) { return next_wake(a) >= 0.0; }

void afe_jobs_poll(cui_ctx *ui, afe_app *a) {
    pthread_mutex_lock(&g_lock);
    afe_job *list = g_done;
    g_done = NULL;
    pthread_mutex_unlock(&g_lock);

    while (list) {
        afe_job *j = list;
        list = j->next;
        /* 从运行链上摘下来再收尾：done 里可能又会起新任务 */
        for (afe_job **pp = &a->jobs; *pp; pp = &(*pp)->app_next) {
            if (*pp == j) { *pp = j->app_next; break; }
        }
        j->done(j);
        if (g_recorder) {
            int outcome = afe_job_cancelled(j) ? AFE_JOB_CANCELLED : afe_job_failed(j) ? AFE_JOB_FAILED : AFE_JOB_OK;
            g_recorder(j, outcome);
        }
        free(j);
    }

    double wake = next_wake(a);
    if (wake >= 0.0) cui_request_wakeup(ui, (float)wake);
}

void afe_jobs_cancel_all(afe_app *a) {
    for (afe_job *j = a->jobs; j; j = j->app_next) afe_job_cancel(j);
}

int afe_job_queue_limit(afe_job_kind kind) {
    if (kind == AFE_JOB_LOAD || kind == AFE_JOB_INDEX) return navigation.limit;
    if (kind == AFE_JOB_AI) return models.limit;
    if (kind == AFE_JOB_USAGE) return usage.limit;
    return disk.limit;
}
