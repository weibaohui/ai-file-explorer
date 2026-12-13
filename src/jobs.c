/*
 * jobs.c —— 后台任务：一个任务一个线程，完成后回到界面线程收尾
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

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WAKE_INTERVAL 0.016f    /* 有任务在跑时隔多久看一次进度（秒）*/
#define WORKER_STACK  (4u << 20)  /* 拷贝、删除按目录层级递归，每层带两个路径缓冲 */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static afe_job *g_done;         /* 跑完了、等界面线程收尾的任务 */

static void *thread_main(void *arg) {
    afe_job *j = arg;
    j->work(j);
    /* 结果先写完再加锁入队：界面线程取任务时也在这个锁上，所以一定看得到完整的结果 */
    pthread_mutex_lock(&g_lock);
    j->next = g_done;
    g_done = j;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static afe_job *job_start(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title,
                         bool allow_inline) {
    afe_job *j = calloc(1, sizeof *j);
    if (!j) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    j->kind = kind;
    j->work = work;
    j->done = done;
    j->user = user;
    snprintf(j->title, sizeof j->title, "%s", title ? title : "");

    /* 先挂进 a->jobs 再起线程：线程可能抢在返回前就跑完，届时 poll 要能在链上找到它 */
    j->app_next = a->jobs;
    a->jobs = j;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, WORKER_STACK);
    pthread_t tid;
    int rc = pthread_create(&tid, &attr, thread_main, j);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        if (!allow_inline) {
            /* 调用方说了不当场跑：从运行链上摘下来，把这个没跑过的任务放掉（user 还是调用方的）*/
            for (afe_job **pp = &a->jobs; *pp; pp = &(*pp)->app_next)
                if (*pp == j) { *pp = j->app_next; break; }
            free(j);
            return NULL;
        }
        /* 起不了线程（额度用完）：就在原地跑完，宁可不流畅也不能不做 */
        fprintf(stderr, "afe: 起不了后台线程（%s），改在当前线程执行\n", strerror(rc));
        thread_main(j);    /* 同样入队，等 poll 再交给 done */
    }
    return j;
}

afe_job *afe_job_run(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title) {
    return job_start(a, kind, work, done, user, title, true);
}

afe_job *afe_job_run_async(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user, const char *title) {
    return job_start(a, kind, work, done, user, title, false);
}

const afe_job *afe_jobs_next(const afe_app *a, afe_job_kind kind, const afe_job *previous) {
    const afe_job *j = previous ? previous->app_next : a->jobs;
    while (j && j->kind != kind) j = j->app_next;
    return j;
}

bool afe_job_cancelled(const afe_job *j) { return j && __atomic_load_n(&j->cancel, __ATOMIC_RELAXED) != 0; }
void afe_job_cancel(afe_job *j)          { if (j) __atomic_store_n(&j->cancel, 1, __ATOMIC_RELAXED); }
void afe_job_unwatch(afe_job *j)         { if (j) __atomic_store_n(&j->foreground, 1, __ATOMIC_RELAXED); }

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
        free(j);
    }

    /* 还有要盯着的任务才申请唤醒。启动类任务里子进程过了等待时间还没退出的，工作线程
     * 会一直陪它到结束（可能很久），界面不用守着，空闲时照样睡眠 */
    double wake = next_wake(a);
    if (wake >= 0.0) cui_request_wakeup(ui, (float)wake);
}
