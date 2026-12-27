/* 只给测试目标替换 pthread_create，稳定覆盖无法创建线程的两种处理路径。 */
#ifdef pthread_create
#undef pthread_create
#endif
#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../src/app.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); abort(); } } while (0)

static afe_app app;
static pthread_t main_thread;
static bool fail_start;
static int completions, wakes, created;

int afe_test_create(pthread_t *thread, const pthread_attr_t *attr, void *(*work)(void *), void *arg) {
    if (fail_start) return EAGAIN;
    created++;
    return pthread_create(thread, attr, work, arg);
}

/* 记录调度请求，不需要启动窗口或事件循环。 */
void cui_request_wakeup(cui_ctx *ui, float seconds) {
    CHECK(seconds > 0);
    (void)ui;
    wakes++;
}

static void work(afe_job *j) {
    CHECK(j->kind == AFE_JOB_TRANSFER);
    CHECK(!pthread_equal(main_thread, pthread_self()));
    afe_job_set_total(j, 64, 2);
    afe_job_add(j, 32, 1);
}

static void done(afe_job *j) {
    CHECK(pthread_equal(main_thread, pthread_self()));
    CHECK(!app.jobs);
    uint64_t bytes, total;
    int items, count;
    bool measured;
    afe_job_read(j, &bytes, &total, &items, &count, &measured);
    CHECK(measured && bytes == 32 && total == 64 && items == 1 && count == 2);
    CHECK(afe_job_cancelled(j) == (completions == 0));
    completions++;
    /* 模拟同名预检完成后提交传输。新任务必须留到下次 poll。 */
    if (completions == 2) afe_job_run(&app, AFE_JOB_TRANSFER, work, done, NULL, "follow-up");
}

static int gate, drained, navigated;
static void hold(afe_job *j) {
    CHECK(!pthread_equal(main_thread, pthread_self()));
    while (!__atomic_load_n(&gate, __ATOMIC_ACQUIRE))
        nanosleep(&(struct timespec){0, 1000000}, NULL);
}

static void count_done(afe_job *j) {
    CHECK(pthread_equal(main_thread, pthread_self()));
    if (j->kind == AFE_JOB_LOAD) navigated++;
    else drained++;
}

static void navigate(afe_job *j) {
    CHECK(!pthread_equal(main_thread, pthread_self()));
}

/* 暂停测试：工作函数每次检查点前加一，done 在界面线程上记一笔。 */
typedef struct {
    volatile int steps, stop, done, finished;
} pause_probe;

static void probe_work(afe_job *j) {
    pause_probe *p = j->user;
    CHECK(!pthread_equal(main_thread, pthread_self()));
    while (!p->stop && afe_job_pause_point(j)) {
        p->steps++;
        nanosleep(&(struct timespec){0, 2000000}, NULL);
    }
    p->finished = 1;
}

static void probe_done(afe_job *j) {
    pause_probe *p = j->user;
    CHECK(pthread_equal(main_thread, pthread_self()));
    p->done = 1;
}

static int records, last_outcome;
static void record(const afe_job *j, int outcome) {
    CHECK(pthread_equal(main_thread, pthread_self()));
    CHECK(j && j->kind == AFE_JOB_TRANSFER);
    records++;
    last_outcome = outcome;
}

static void wait_state(afe_job *j, int state) {
    for (int i = 0; i < 5000 && afe_job_state_of(j) != state; i++) {
        afe_jobs_poll(NULL, &app);
        if (afe_job_state_of(j) != state) nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(afe_job_state_of(j) == state);
}

static void poll_until(int *counter, int target) {
    for (int i = 0; i < 5000 && *counter < target; i++) {
        afe_jobs_poll(NULL, &app);
        if (*counter < target) nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(*counter == target);
}

typedef struct {
    int id;
} pool_item;

typedef struct {
    volatile int done, active, peak;
    volatile int seen[16];
    int delay_ms;
} pool_probe;

static void pool_task(void *ctx, void *task) {
    pool_probe *p = ctx;
    pool_item *item = task;
    int cur = __atomic_add_fetch(&p->active, 1, __ATOMIC_RELAXED);
    int peak = __atomic_load_n(&p->peak, __ATOMIC_RELAXED);
    while (cur > peak &&
           !__atomic_compare_exchange_n(&p->peak, &peak, cur, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (p->delay_ms > 0)
        nanosleep(&(struct timespec){0, (long)p->delay_ms * 1000000}, NULL);
    CHECK(item->id >= 0 && item->id < 16);
    __atomic_add_fetch(&p->seen[item->id], 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&p->active, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&p->done, 1, __ATOMIC_RELAXED);
}

typedef struct {
    volatile int active, peak, done;
    volatile int seen[128];
    int delay_ms;
} parallel_probe;

static void parallel_task(void *ctx, int index) {
    parallel_probe *p = ctx;
    CHECK(index >= 0 && index < 128);
    int cur = __atomic_add_fetch(&p->active, 1, __ATOMIC_RELAXED);
    int peak = __atomic_load_n(&p->peak, __ATOMIC_RELAXED);
    while (cur > peak &&
           !__atomic_compare_exchange_n(&p->peak, &peak, cur, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    if (p->delay_ms > 0)
        nanosleep(&(struct timespec){0, (long)p->delay_ms * 1000000}, NULL);
    __atomic_add_fetch(&p->seen[index], 1, __ATOMIC_RELAXED);
    __atomic_sub_fetch(&p->active, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&p->done, 1, __ATOMIC_RELAXED);
}

int main(void) {
    static const char *names[] = { "LOAD", "TRANSFER", "DELETE", "LAUNCH", "QUICKLOOK",
        "PROPS", "AI", "PREFLIGHT", "INDEX", "DUPE", "SCAN", "USAGE", "APPSCAN" };
    _Static_assert(sizeof names / sizeof *names == AFE_JOB_KIND_COUNT, "check new job kinds");
    for (int i = 0; i < AFE_JOB_KIND_COUNT; i++) {
        afe_job_info info = afe_job_describe(i);
        CHECK(info.name && !strcmp(info.name, names[i]));
        afe_queue_kind q = i == AFE_JOB_LOAD || i == AFE_JOB_INDEX ? AFE_QUEUE_NAV :
                           i == AFE_JOB_AI ? AFE_QUEUE_MODELS : i == AFE_JOB_USAGE ? AFE_QUEUE_USAGE : AFE_QUEUE_DISK;
        CHECK(info.queue == q);
        CHECK(afe_job_queue_limit(i) == (q == AFE_QUEUE_DISK ? 4 : q == AFE_QUEUE_USAGE ? 1 : 2));
    }
    CHECK(!afe_job_describe(-1).name && !afe_job_describe(AFE_JOB_KIND_COUNT).name);
    main_thread = pthread_self();
    fail_start = true;
    CHECK(!afe_job_run(&app, AFE_JOB_TRANSFER, work, done, NULL, "no worker"));
    CHECK(!app.jobs && !afe_jobs_waiting(&app));
    fail_start = false;
    afe_job *slot = afe_job_run(&app, AFE_JOB_TRANSFER, work, done, NULL, "worker");
    CHECK(slot && app.jobs == slot && afe_jobs_waiting(&app));
    CHECK(afe_jobs_next(&app, AFE_JOB_TRANSFER, NULL) == slot);
    CHECK(!afe_jobs_next(&app, AFE_JOB_PREFLIGHT, NULL));
    CHECK(!afe_jobs_next(&app, AFE_JOB_TRANSFER, slot));
    afe_job_detach(&slot);
    afe_job_detach(&slot);
    CHECK(!slot && app.jobs && !afe_jobs_waiting(&app));
    poll_until(&completions, 1);
    CHECK(!app.jobs && wakes == 0);
    CHECK(afe_job_run(&app, AFE_JOB_TRANSFER, work, done, NULL, "second"));
    poll_until(&completions, 2);
    CHECK(app.jobs && wakes > 0);
    poll_until(&completions, 3);
    CHECK(!app.jobs);

    /* 一个工作线程被占用且扩容失败时，第二项仍能排队。 */
    CHECK(afe_job_run(&app, AFE_JOB_TRANSFER, hold, count_done, NULL, "hold"));
    fail_start = true;
    CHECK(afe_job_run(&app, AFE_JOB_TRANSFER, hold, count_done, NULL, "queued"));
    fail_start = false;
    for (int i = 2; i < 64; i++)
        CHECK(afe_job_run(&app, AFE_JOB_TRANSFER, hold, count_done, NULL, "burst"));
    CHECK(created == 4);
    /* 等四个工作线程取走任务，再把等候队列填满。 */
    int submitted = 64;
    for (int i = 0; i < 5000 && submitted < 68; i++) {
        if (afe_job_run(&app, AFE_JOB_TRANSFER, hold, count_done, NULL, "fill")) submitted++;
        else nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(submitted == 68);
    CHECK(!afe_job_run(&app, AFE_JOB_TRANSFER, hold, count_done, NULL, "full"));
    CHECK(afe_job_run(&app, AFE_JOB_LOAD, navigate, count_done, NULL, "navigation"));
    poll_until(&navigated, 1);
    CHECK(drained == 0 && created == 5);
    __atomic_store_n(&gate, 1, __ATOMIC_RELEASE);
    poll_until(&drained, 68);
    CHECK(!app.jobs);

    /* 退出前取消并等待：返回时工作线程已经收手，状态进入 DONE。 */
    pause_probe cw = {0};
    afe_job *cancel_wait_job = afe_job_run(&app, AFE_JOB_TRANSFER, probe_work, probe_done,
                                           &cw, "cancel wait");
    CHECK(cancel_wait_job);
    wait_state(cancel_wait_job, AFE_JOB_STATE_RUNNING);
    afe_job_cancel_and_wait(cancel_wait_job);
    CHECK(afe_job_state_of(cancel_wait_job) == AFE_JOB_STATE_DONE);
    CHECK(afe_job_cancelled(cancel_wait_job));
    CHECK(cw.finished == 1);
    poll_until((int *)&cw.done, 1);
    CHECK(!app.jobs);
    afe_job_cancel_and_wait(NULL);

    /* 暂停：到检查点停住，进度不再走；继续后接着跑。暂停中的任务不再申请唤醒。*/
    afe_jobs_set_recorder(record);
    pause_probe p1 = {0}, p2 = {0}, p3 = {0};
    afe_job *j1 = afe_job_run(&app, AFE_JOB_TRANSFER, probe_work, probe_done, &p1, "pause");
    CHECK(j1);
    wait_state(j1, AFE_JOB_STATE_RUNNING);
    /* RUNNING 在 work 之前就置上了：等第一项进度真的产生，暂停后的 frozen 才有意义。*/
    for (int i = 0; i < 5000 && !__atomic_load_n(&p1.steps, __ATOMIC_ACQUIRE); i++)
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    CHECK(__atomic_load_n(&p1.steps, __ATOMIC_ACQUIRE) > 0);
    CHECK(afe_job_pause(j1));
    wait_state(j1, AFE_JOB_STATE_PAUSED);
    int frozen = __atomic_load_n(&p1.steps, __ATOMIC_ACQUIRE);
    CHECK(frozen > 0);
    int wakes_before = wakes;
    for (int i = 0; i < 20; i++) {
        afe_jobs_poll(NULL, &app);
        nanosleep(&(struct timespec){0, 2000000}, NULL);
    }
    CHECK(p1.steps == frozen);                 /* 工作线程真的睡在检查点上 */
    CHECK(!afe_jobs_waiting(&app));            /* 暂停任务不参与 60fps 唤醒 */
    CHECK(wakes == wakes_before);

    /* 同一队列第二个暂停请求被拒绝；第二个任务本身照常运行。*/
    afe_job *j2 = afe_job_run(&app, AFE_JOB_TRANSFER, probe_work, probe_done, &p2, "second pause");
    CHECK(j2);
    wait_state(j2, AFE_JOB_STATE_RUNNING);
    CHECK(!afe_job_pause(j2));
    p2.stop = 1;
    poll_until((int *)&p2.done, 1);
    CHECK(!app.jobs || j1);

    int before_resume = p1.steps;
    int wakes_before_resume = wakes;
    app.ui = (cui_ctx *)&app;                 /* resume 会补一次唤醒：给一个非空 UI 让桩函数看到这次调用 */
    afe_job_resume(j1);
    CHECK(wakes == wakes_before_resume + 1);   /* 继续时补一次唤醒 */
    app.ui = NULL;
    for (int i = 0; i < 5000 && p1.steps <= before_resume + 1; i++) {
        afe_jobs_poll(NULL, &app);
        nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(p1.steps > before_resume + 1);        /* 从原位置继续 */
    p1.stop = 1;
    poll_until((int *)&p1.done, 1);
    CHECK(records == 2 && last_outcome == AFE_JOB_OK);   /* 第二个任务和继续后的第一个都完成了 */

    /* 暂停中取消：工作线程立刻收手，done 照常执行，历史记成已停止。*/
    afe_job *j3 = afe_job_run(&app, AFE_JOB_TRANSFER, probe_work, probe_done, &p3, "cancel paused");
    CHECK(j3);
    wait_state(j3, AFE_JOB_STATE_RUNNING);
    CHECK(afe_job_pause(j3));
    wait_state(j3, AFE_JOB_STATE_PAUSED);
    int steps3 = p3.steps;
    afe_job_cancel(j3);
    poll_until((int *)&p3.done, 1);
    CHECK(p3.steps == steps3);                  /* 取消以后没有再多走一步 */
    CHECK(records == 3 && last_outcome == AFE_JOB_CANCELLED);
    CHECK(!app.jobs && !afe_jobs_waiting(&app));

    /* 有上限的任务池：单线程时队列满了由调用方就地跑；多线程时辅助线程不超过上限减一；
     * 队列跑空后进程内不再留工作线程。 */
    pool_probe pp = {0};
    pool_item items[16];
    for (int i = 0; i < 16; i++) items[i].id = i;
    CHECK(!afe_pool_new(NULL, NULL, 2, 2));
    CHECK(!afe_pool_new(&pp, pool_task, 0, 2));
    CHECK(!afe_pool_new(&pp, pool_task, 2, 0));
    CHECK(!afe_pool_submit(NULL, &items[0]));
    afe_pool *pool = afe_pool_new(&pp, pool_task, 1, 2);
    CHECK(pool);
    int created_before = created;
    CHECK(afe_pool_submit(pool, &items[0]));
    CHECK(afe_pool_submit(pool, &items[1]));
    CHECK(!afe_pool_submit(pool, &items[2]));
    CHECK(created == created_before);
    afe_pool_run(pool, &items[3]);
    CHECK(created == created_before);
    CHECK(__atomic_load_n(&pp.done, __ATOMIC_RELAXED) == 3);
    CHECK(pp.seen[0] == 1 && pp.seen[1] == 1 && pp.seen[3] == 1);
    CHECK(pp.seen[2] == 0 && pp.seen[4] == 0);
    CHECK(!afe_pool_submit(pool, &items[0]));
    afe_pool_free(pool);

    memset(&pp, 0, sizeof pp);
    pp.delay_ms = 2;
    pool = afe_pool_new(&pp, pool_task, 3, 32);
    CHECK(pool);
    created_before = created;
    for (int i = 0; i < 16; i++) CHECK(afe_pool_submit(pool, &items[i]));
    afe_pool_run(pool, NULL);
    int spawned = created - created_before;
    CHECK(spawned >= 1 && spawned <= 2);
    CHECK(__atomic_load_n(&pp.done, __ATOMIC_RELAXED) == 16);
    CHECK(__atomic_load_n(&pp.peak, __ATOMIC_RELAXED) <= 3);
    CHECK(__atomic_load_n(&pp.peak, __ATOMIC_RELAXED) >= 1);
    for (int i = 0; i < 16; i++) CHECK(pp.seen[i] == 1);
    afe_pool_free(pool);

    /* 按号并行：每个号恰好跑一次，并发不超过上限；workers=1 时不另起线程。 */
    parallel_probe mp = {0};
    mp.delay_ms = 1;
    int before_parallel = created;
    afe_parallel_for(4, 64, parallel_task, &mp);
    CHECK(created - before_parallel >= 1 && created - before_parallel <= 3);
    CHECK(__atomic_load_n(&mp.done, __ATOMIC_RELAXED) == 64);
    CHECK(__atomic_load_n(&mp.peak, __ATOMIC_RELAXED) <= 4);
    for (int i = 0; i < 64; i++) CHECK(mp.seen[i] == 1);

    memset(&mp, 0, sizeof mp);
    before_parallel = created;
    afe_parallel_for(1, 32, parallel_task, &mp);
    CHECK(created == before_parallel);
    CHECK(__atomic_load_n(&mp.done, __ATOMIC_RELAXED) == 32);
    for (int i = 0; i < 32; i++) CHECK(mp.seen[i] == 1);

    puts("jobs: OK");
    return 0;
}
