#include "internal.h"

/* 任务管理器：自己起三个后台任务（传输 / 属性统计 / 只读扫描），不依赖具体文件夹里有什么。
 * 走一遍暂停、同队列第二个暂停被拒绝、继续、停止进历史、按页签重跑目录读取。 */

typedef struct {
    volatile int steps, stop, done;
} task_probe;

static task_probe probes[3];
static afe_job *probe_jobs[3];
static int stage, printed;
static int rows_start, pause_ok, pause_reached, paused_stable, second_pause, resumed;
static int stopped_hist, restartable, restarted, dialog_open;
static int frozen_steps, before_resume;
static int hist_head_before;
static uint64_t paused_at;

static void probe_work(afe_job *j) {
    task_probe *p = j->user;
    afe_job_set_total(j, 200, 200);
    while (!p->stop && afe_job_pause_point(j)) {
        p->steps++;
        afe_job_add(j, 1, 1);
        usleep(10000);
    }
}

static void probe_done(afe_job *j) {
    task_probe *p = j->user;
    p->done = 1;
}

static bool any_job(const afe_app *a, afe_job_kind kind) {
    for (const afe_job *j = a->jobs; j; j = j->app_next)
        if (j->kind == kind) return true;
    return false;
}

static bool all_running(void) {
    for (int i = 0; i < 3; i++)
        if (!probe_jobs[i] || afe_job_state_of(probe_jobs[i]) != AFE_JOB_STATE_RUNNING) return false;
    return true;
}

static bool all_done(void) {
    for (int i = 0; i < 3; i++)
        if (!probes[i].done) return false;
    return true;
}

static bool hist_has(const afe_app *a, afe_job_kind kind, int outcome, bool with_target) {
    for (int k = 0; k < a->tasks.hist_count; k++) {
        const afe_task_record *r = afe_tasks_history_at(a, k);
        if (r && r->kind == kind && (outcome < 0 || r->outcome == outcome) &&
            (!with_target || r->target_uid != 0)) return true;
    }
    return false;
}

bool selftest_tasks(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    if (strcmp(what, "tasks")) return false;
    (void)paths;

    if (frame == 5) {
        stage = 0;
        printed = 0;
        rows_start = pause_ok = pause_reached = paused_stable = second_pause = resumed = 0;
        stopped_hist = restartable = restarted = dialog_open = 0;
        frozen_steps = before_resume = 0;
        paused_at = 0;
        memset(probes, 0, sizeof probes);
        memset(probe_jobs, 0, sizeof probe_jobs);
        a->test.dump_after = 1000000;
    }

    if (stage == 0) {
        /* 等启动时的读目录、检测终端这些活儿都收尾，再摆自己的三个任务。 */
        if (frame >= 5 && !a->jobs) {
            probe_jobs[0] = afe_job_run(a, AFE_JOB_TRANSFER, probe_work, probe_done, &probes[0], "tasks-probe-a");
            probe_jobs[1] = afe_job_run(a, AFE_JOB_PROPS, probe_work, probe_done, &probes[1], "tasks-probe-b");
            probe_jobs[2] = afe_job_run(a, AFE_JOB_SCAN, probe_work, probe_done, &probes[2], "tasks-probe-c");
            if (!probe_jobs[0] || !probe_jobs[1] || !probe_jobs[2]) return true;
            afe_job_set_detail(probe_jobs[0], "测试传输");
            afe_job_set_detail(probe_jobs[1], afe_active(a)->dir.path);
            afe_job_set_detail(probe_jobs[2], "测试扫描");
            afe_tasks_open(a);
            stage = 1;
        }
    } else if (stage == 1) {
        if (all_running()) {
            rows_start = afe_tasks_active_count(a);
            dialog_open = a->tasks.open ? 1 : 0;
            pause_ok = afe_tasks_pause(a, probe_jobs[0]) ? 1 : 0;
            stage = 2;
        }
    } else if (stage == 2) {
        if (afe_job_state_of(probe_jobs[0]) == AFE_JOB_STATE_PAUSED) {
            if (!pause_reached) {
                pause_reached = 1;
                frozen_steps = probes[0].steps;
                paused_at = frame;
            } else if (frame >= paused_at + 10) {
                paused_stable = probes[0].steps == frozen_steps ? 1 : 0;
                second_pause = afe_tasks_pause(a, probe_jobs[1]) ? 1 : 0;   /* 同队列第二个：必须拒绝 */
                before_resume = probes[0].steps;
                afe_tasks_resume(a, probe_jobs[0]);
                stage = 3;
            }
        }
    } else if (stage == 3) {
        if (probes[0].steps > before_resume + 2) {
            resumed = 1;
            probes[0].stop = 1;
            probes[1].stop = 1;
            afe_tasks_stop(a, probe_jobs[2]);       /* 停止一个，历史里该有「已停止」 */
            stage = 4;
        }
    } else if (stage == 4) {
        if (all_done() && !a->jobs) {
            stopped_hist = hist_has(a, AFE_JOB_SCAN, AFE_JOB_CANCELLED, false) ? 1 : 0;
            hist_head_before = a->tasks.hist_head;
            afe_reload(a);                          /* 真实任务：重读当前页签 */
            stage = 5;
        }
    } else if (stage == 5) {
        if (a->tasks.hist_head != hist_head_before) {
            for (int k = 0; k < a->tasks.hist_count; k++) {
                const afe_task_record *r = afe_tasks_history_at(a, k);
                if (!r || r->kind != AFE_JOB_LOAD || r->target_uid == 0) continue;
                restartable = afe_tasks_can_restart(a, r) ? 1 : 0;
                afe_tasks_restart(a, r);
                restarted = any_job(a, AFE_JOB_LOAD) ? 1 : 0;
                stage = 6;
                break;
            }
        }
    } else if (stage == 6) {
        if (!a->jobs) {
            stage = 7;
            a->test.dump_after = frame + 3;
        }
    }

    if (a->test.dumped && !printed) {
        printed = 1;
        printf("SET tasks_rows_start=%d\n", rows_start);
        printf("SET tasks_dialog=%d\n", dialog_open);
        printf("SET tasks_paused=%d|%d|%d\n", pause_ok, pause_reached, paused_stable);
        printf("SET tasks_second_pause=%d\n", second_pause);
        printf("SET tasks_resumed=%d\n", resumed);
        printf("SET tasks_stopped_hist=%d\n", stopped_hist);
        printf("SET tasks_restart=%d|%d\n", restartable, restarted);
    }

    /* 不用 --shot 的场景事件循环也会睡：自己约下一帧。 */
    cui_request_wakeup(ui, 0.02f);
    return true;
}
