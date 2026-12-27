/* 工作线程只写请求。正常完成交给主线程，退出时由 detach 后的调用者接管。 */
#include "internal.h"
#include <stdlib.h>

static void usage_job_work(afe_job *j) {
    usage_req *r = j->user;
    switch (r->kind) {
    case AFE_USAGE_JOB_SCAN: usage_scan_run(r, j); break;
    case AFE_USAGE_JOB_COMPACT: usage_compact_run(r, j); break;
    case AFE_USAGE_JOB_VIEW: usage_view_run(r, j); break;
    case AFE_USAGE_JOB_NONE: break;
    }
    __atomic_store_n(&r->worker_done, true, __ATOMIC_RELEASE);
}

void usage_request_free(usage_req *r) {
    if (r->db_owned) usage_db_free(r->db);
    free(r->tree);
    free(r);
}

static void usage_done(afe_job *j) {
    usage_req *r = j->user;
    afe_usage *u = &r->a->usage;
    if (u->job == j) {
        u->job = NULL;
        u->job_kind = AFE_USAGE_JOB_NONE;
        u->active_job_root[0] = 0;
    }
    if (!r->orphaned) usage_apply_result(r, j);
    usage_request_free(r);
}

bool usage_submit(afe_app *a, usage_req *r, const char *title) {
    r->a = a;
    a->usage.job = afe_job_run(a, AFE_JOB_USAGE, usage_job_work, usage_done, r, title);
    if (!a->usage.job) {
        usage_request_free(r);
        return false;
    }
    a->usage.job->wake_ms = 2000;
    afe_job_set_detail(a->usage.job, r->kind == AFE_USAGE_JOB_VIEW ? r->path : r->root);
    a->usage.job_kind = r->kind;
    snprintf(a->usage.active_job_root, sizeof a->usage.active_job_root, "%s", r->root);
    return true;
}
