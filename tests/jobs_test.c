/* 只给测试目标替换 pthread_create，稳定覆盖无法创建线程的两种处理路径。 */
#ifdef pthread_create
#undef pthread_create
#endif
#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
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
    CHECK(!ui && seconds > 0);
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

static void poll_until(int *counter, int target) {
    for (int i = 0; i < 5000 && *counter < target; i++) {
        afe_jobs_poll(NULL, &app);
        if (*counter < target) nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(*counter == target);
}

int main(void) {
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
    puts("jobs: OK");
    return 0;
}
