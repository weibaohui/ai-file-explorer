/* 普通选择和快速预览共用的废纸篓和永久删除流程。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "monotonic.h"
#include "ops.h"
#include "alloc.h"
#include "test_hooks.h"
#include <pthread.h>

#define DELETE_WORKERS 4

/* 一次彻底删除：paths 是完整路径。在后台任务里跑 */
typedef struct afe_delete_req {
    afe_app *a;
    char **paths;  int count;
    bool trash;
    char dir[AFE_PATH_MAX];
    uint64_t ql_gen;
    uint64_t pane_uid;            /* 完成后要刷新的页签 */
    afe_name_list select;         /* 删完按它恢复选中项（都找不到了就选中同一位置上的那一项）*/
    bool ql;                      /* 快速预览里发起的：删完让面板接着预览挨着的那一项，提示条里写上名字 */
    int ok, failed;
    char error[512];
    pthread_mutex_t error_lock;
} afe_delete_req;

/* ------------------------------------------------------------------ */
/* 彻底删除：确认之后放到后台去删                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    afe_delete_req *r;
    afe_job *j;
} delete_worker_ctx;

static void delete_one(void *arg, int i) {
    delete_worker_ctx *w = arg;
    afe_delete_req *r = w->r;
    if (!afe_job_pause_point(w->j)) return;
    char err[512] = "";
    bool ok = r->trash ? afe_op_trash(r->paths[i], err, sizeof err)
                       : afe_op_delete(r->paths[i], w->j, err, sizeof err);
    if (r->trash) afe_job_add(w->j, 0, 1);
    if (ok) {
        __atomic_add_fetch(&r->ok, 1, __ATOMIC_RELAXED);
        return;
    }
    if (afe_job_cancelled(w->j)) return;
    __atomic_add_fetch(&r->failed, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&r->error_lock);
    if (!r->error[0]) snprintf(r->error, sizeof r->error, "%s", err[0] ? err : "删除没有完成");
    pthread_mutex_unlock(&r->error_lock);
}

static void delete_work(afe_job *j) {
    afe_delete_req *r = j->user;
    uint64_t bytes = 0;
    int items = r->trash ? r->count : 0;
    double task_t0 = afe_diagnostics() ? afe_now_ms() : 0;
    for (int i = 0; !r->trash && i < r->count; i++) {
        if (!afe_job_pause_point(j)) break;
        /* 统计只为进度条：测不出来的项由后面删除阶段自己报错，不占用删除失败的错误槽位 */
        (void)afe_op_measure(r->paths[i], j, &bytes, &items, NULL, 0);
    }
    afe_job_set_total(j, bytes, items);
    if (afe_job_pause_point(j)) {
        delete_worker_ctx w = { r, j };
        int workers = r->count < DELETE_WORKERS ? r->count : DELETE_WORKERS;
        if (workers < 1) workers = 1;
        afe_parallel_for(workers, r->count, delete_one, &w);
    }
    if (task_t0)
        afe_diag_batch(r->trash ? "trash" : "delete", j->started_at - j->queued_at,
                       afe_now_ms() - task_t0, r->ok, bytes, afe_job_cancelled(j));
}

static void delete_done(afe_job *j) {
    afe_delete_req *r = j->user;
    afe_app *a = r->a;
    afe_pane *p = afe_pane_by_uid(a, r->pane_uid);
    if (a->test.delete_req == r) a->test.delete_req = NULL;
    if (r->trash && p) p->trash_busy = false;
    bool current = p && !strcmp(p->dir.path, r->dir);
    if (current && (!r->trash || r->ok) && !p->dbg_no_reload) afe_pane_reload(a, p, &r->select);
    else afe_names_free(&r->select);
    if (r->ql) a->ql.removing = false;
    if (r->ql && current && a->ql.open && a->ql.gen == r->ql_gen && r->ok) a->ql.resync = true;   /* 快速预览还开着：面板接着预览挨着的那一项（下一帧 ql_resync 去换）*/

    char msg[640];
    if (afe_job_cancelled(j)) snprintf(msg, sizeof msg, "已取消：删除了 %d 项", r->ok);
    else if (r->trash && r->failed) snprintf(msg, sizeof msg, "%d 项没能移到废纸篓：%s", r->failed, r->error);
    else if (r->trash && r->ql) snprintf(msg, sizeof msg, "已移到废纸篓：%s", afe_path_last(r->paths[0]));
    else if (r->trash) snprintf(msg, sizeof msg, "已移到废纸篓 %d 项", r->ok);
    else if (r->failed) snprintf(msg, sizeof msg, "%d 项没能删除：%s", r->failed, r->error);
    else if (r->ql) snprintf(msg, sizeof msg, "已彻底删除：%s", afe_path_last(r->paths[0]));
    else snprintf(msg, sizeof msg, "已删除 %d 项", r->ok);
    afe_note(a, msg, r->failed ? CUI_TONE_DANGER : afe_job_cancelled(j) ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
    if (r->failed) afe_job_fail(j);

    for (int i = 0; i < r->count; i++) free(r->paths[i]);
    free(r->paths);
    pthread_mutex_destroy(&r->error_lock);
    free(r);
}

static void submit_delete(afe_app *a, afe_delete_req *r, const char *title) {
    snprintf(r->dir, sizeof r->dir, "%s", afe_active(a)->dir.path);
    r->ql_gen = a->ql.gen;
    if (afe_test_scenario_active() && !r->trash) a->test.delete_req = r;
    afe_job *job = afe_job_run(a, AFE_JOB_DELETE, delete_work, delete_done, r, title);
    if (job) {
        char detail[192];
        snprintf(detail, sizeof detail, "%s：%s", r->trash ? "移到废纸篓" : "彻底删除",
                 r->count == 1 ? r->paths[0] : r->dir);
        afe_job_set_detail(job, detail);
        afe_job_set_target(job, 0, r->count == 1 ? r->paths[0] : NULL);
        if (a->transfers.clip.valid && !strcmp(a->transfers.clip.dir, r->dir)) afe_clip_clear(a);
        return;
    }
    r->failed = r->count;
    snprintf(r->error, sizeof r->error, "无法启动删除任务");
    delete_done(&(afe_job){ .user = r });
}

void afe_delete(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    a->dialogs.delete = true;
}

static void remove_selection(afe_app *a, bool trash) {
    afe_pane *p = afe_active(a);
    if (!trash) a->dialogs.delete = false;
    if (!afe_directory_ready(a) || !p->sel.count) return;
    if (trash && p->trash_busy) return;
    afe_delete_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->error_lock, NULL);
    r->a = a;
    r->trash = trash;
    r->pane_uid = p->uid;
    r->count = p->sel.count;
    r->paths = xmalloc((size_t)r->count * sizeof *r->paths);
    int n = 0;
    for (int view_row = 0; view_row < p->dir.view_count; view_row++) {
        int i = p->dir.view[view_row];
        if (!p->sel.flags[i]) continue;
        char full[AFE_PATH_MAX];
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
        r->paths[n++] = xstrdup(full);
    }
    r->count = n;
    if (trash) p->trash_busy = true;
    afe_selection_capture(&r->select, p);
    char title[96];
    snprintf(title, sizeof title, trash ? "正在移到废纸篓 %d 项" : "正在删除 %d 项", n);
    submit_delete(a, r, title);
}

/* ------------------------------------------------------------------ */
/* 快速预览里的彻底删除（⌥⌘⌫）：删的是正在预览的这一项，不是选中的那些——
 * 同 delete 键只挪正在看的这一项一样。先弹确认框，点过「删除」才放到后台去删 */
/* ------------------------------------------------------------------ */

void afe_quicklook_delete(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    if (!q->open || !p || q->tab != a->browser.active || p->loading || q->removing || q->resync || !q->path[0]) return;
    a->dialogs.ql_delete = true;
}

static void remove_preview(afe_app *a, bool trash) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    a->dialogs.ql_delete = false;
    if (!q->open || !p || q->tab != a->browser.active || p->loading || q->removing || q->resync || !q->path[0]) return;
    char full[AFE_PATH_MAX];
    const char *name = afe_ql_name(q);
    if (!afe_path_join_checked(full, sizeof full, p->dir.path, name) || strcmp(full, q->path)) return;
    int item = 0;
    while (item < p->dir.count && strcmp(afe_entry_name(&p->dir, item), name)) item++;
    if (item == p->dir.count) return;

    afe_delete_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    pthread_mutex_init(&r->error_lock, NULL);
    r->a = a;
    r->trash = trash;
    r->pane_uid = p->uid;
    r->ql = true;
    q->removing = true;
    r->count = 1;
    r->paths = xmalloc(sizeof *r->paths);
    r->paths[0] = xstrdup(q->path);

    /* 删完选中挨着的那一项（原来那一行上的下一项，预览的是最后一项就是上一项），面板 resync
     * 以后接着预览它。同 delete 键挪走之后的走法；keep 列表的所有权在 delete_done 的 reload */
    afe_name_list *keep = &r->select;
    int row = afe_view_row_of_item(&p->dir, item);
    if (row >= 0) {
        int next_row = row + 1 < p->dir.view_count ? row + 1 : row - 1;
        if (next_row >= 0) {
            const char *next = afe_entry_name(&p->dir, p->dir.view[next_row]);
            afe_names_add(keep, next);
            if (keep->count) keep->cursor = strdup(next);
        }
        keep->last_row = row;
    }

    submit_delete(a, r, trash ? "正在移到废纸篓" : "正在删除 1 项");
}

void afe_delete_confirm(afe_app *a) {
    if (a->dialogs.delete) a->dialogs.delete = false;
    remove_selection(a, false);
}
void afe_delete_start(afe_app *a) { remove_selection(a, false); }
void afe_trash_confirm(afe_app *a) { remove_selection(a, true); }
void afe_quicklook_delete_confirm(afe_app *a) { remove_preview(a, false); }
void afe_quicklook_trash(afe_app *a) { remove_preview(a, true); }
