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
static int completions, wakes;

int afe_test_create(pthread_t *thread, const pthread_attr_t *attr, void *(*work)(void *), void *arg) {
    return fail_start ? EAGAIN : pthread_create(thread, attr, work, arg);
}

/* 记录调度请求，不需要启动窗口或事件循环。 */
void cui_request_wakeup(cui_ctx *ui, float seconds) {
    CHECK(!ui && seconds > 0);
    wakes++;
}

static void work(afe_job *j) {
    CHECK(j->kind == AFE_JOB_TRANSFER);
    CHECK(!!pthread_equal(main_thread, pthread_self()) == fail_start);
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

int main(void) {
    main_thread = pthread_self();
    afe_job *slot = afe_job_run_async(&app, AFE_JOB_TRANSFER, work, done, NULL, "worker");
    CHECK(slot && app.jobs == slot && afe_jobs_waiting(&app));
    CHECK(afe_jobs_next(&app, AFE_JOB_TRANSFER, NULL) == slot);
    CHECK(!afe_jobs_next(&app, AFE_JOB_PREFLIGHT, NULL));
    CHECK(!afe_jobs_next(&app, AFE_JOB_TRANSFER, slot));
    afe_job_detach(&slot);
    afe_job_detach(&slot);
    CHECK(!slot && app.jobs && !afe_jobs_waiting(&app));
    for (int i = 0; i < 5000 && app.jobs; i++) {
        afe_jobs_poll(NULL, &app);
        if (app.jobs) nanosleep(&(struct timespec){0, 1000000}, NULL);
    }
    CHECK(!app.jobs && completions == 1 && wakes == 0);

    fail_start = true;
    CHECK(!afe_job_run_async(&app, AFE_JOB_TRANSFER, work, done, NULL, "async only"));
    CHECK(!app.jobs && !afe_jobs_waiting(&app));
    CHECK(afe_job_run(&app, AFE_JOB_TRANSFER, work, done, NULL, "fallback"));
    CHECK(completions == 1 && app.jobs);
    afe_jobs_poll(NULL, &app);
    CHECK(completions == 2 && app.jobs && wakes == 1);
    afe_jobs_poll(NULL, &app);
    afe_jobs_poll(NULL, &app);
    CHECK(completions == 3 && !app.jobs && wakes == 1);
    puts("jobs: OK");
    return 0;
}
