/* 普通选择和快速预览共用的永久删除流程。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "ops.h"
#include "alloc.h"

/* 一次彻底删除：paths 是完整路径。在后台任务里跑 */
typedef struct afe_delete_req {
    afe_app *a;
    char **paths;  int count;
    uint64_t pane_uid;            /* 完成后要刷新的页签 */
    afe_name_list select;         /* 删完按它恢复选中项（都找不到了就选中同一位置上的那一项）*/
    bool ql;                      /* 快速预览里发起的：删完让面板接着预览挨着的那一项，提示条里写上名字 */
    int ok, failed;
    char error[512];
} afe_delete_req;

/* ------------------------------------------------------------------ */
/* 彻底删除：确认之后放到后台去删                                      */
/* ------------------------------------------------------------------ */

static void delete_work(afe_job *j) {
    afe_delete_req *r = j->user;
    uint64_t bytes = 0;
    int items = 0;
    for (int i = 0; i < r->count; i++) {
        if (afe_job_cancelled(j)) break;
        afe_op_measure(r->paths[i], j, &bytes, &items);
    }
    afe_job_set_total(j, bytes, items);
    char err[512];
    for (int i = 0; i < r->count; i++) {
        if (afe_job_cancelled(j)) break;
        err[0] = 0;
        if (afe_op_delete(r->paths[i], j, err, sizeof err)) r->ok++;
        else {
            if (afe_job_cancelled(j)) break;
            r->failed++;
            if (!r->error[0]) snprintf(r->error, sizeof r->error, "%s", err);
        }
    }
}

static void delete_done(afe_job *j) {
    afe_delete_req *r = j->user;
    afe_app *a = r->a;
    afe_pane *p = afe_pane_by_uid(a, r->pane_uid);
    if (p) afe_pane_reload(a, p, &r->select);
    else afe_names_free(&r->select);
    if (r->ql) a->ql.resync = true;   /* 快速预览还开着：面板接着预览挨着的那一项（下一帧 ql_resync 去换）*/

    char msg[640];
    if (afe_job_cancelled(j)) snprintf(msg, sizeof msg, "已取消：删除了 %d 项", r->ok);
    else if (r->failed) snprintf(msg, sizeof msg, "%d 项没能删除：%s", r->failed, r->error);
    else if (r->ql) snprintf(msg, sizeof msg, "已彻底删除：%s", afe_path_last(r->paths[0]));
    else snprintf(msg, sizeof msg, "已删除 %d 项", r->ok);
    afe_note(a, msg, r->failed ? CUI_TONE_DANGER : afe_job_cancelled(j) ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);

    for (int i = 0; i < r->count; i++) free(r->paths[i]);
    free(r->paths);
    free(r);
}

static void submit_delete(afe_app *a, afe_delete_req *r, const char *title) {
    if (afe_job_run(a, AFE_JOB_DELETE, delete_work, delete_done, r, title)) return;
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

void afe_delete_confirm(afe_app *a) {
    afe_pane *p = afe_active(a);
    a->dialogs.delete = false;
    afe_delete_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    r->a = a;
    r->pane_uid = p->uid;
    r->count = p->sel.count;
    r->paths = xmalloc((size_t)r->count * sizeof *r->paths);
    int n = 0;
    for (int i = 0; i < p->dir.count; i++) {
        if (!p->sel.flags[i]) continue;
        char full[AFE_PATH_MAX];
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
        r->paths[n++] = xstrdup(full);
    }
    r->count = n;
    afe_selection_capture(&r->select, p);
    /* 被删的项目可能还在剪贴板里 */
    if (a->transfers.clip.valid && !strcmp(a->transfers.clip.dir, p->dir.path)) afe_clip_clear(a);
    char title[96];
    snprintf(title, sizeof title, "正在删除 %d 项", n);
    submit_delete(a, r, title);
}

/* ------------------------------------------------------------------ */
/* 快速预览里的彻底删除（⌥⌘⌫）：删的是正在预览的这一项，不是选中的那些——
 * 同 delete 键只挪正在看的这一项一样。先弹确认框，点过「删除」才放到后台去删 */
/* ------------------------------------------------------------------ */

void afe_quicklook_delete(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    if (!q->open || p->loading || q->resync || !q->name[0]) return;
    a->dialogs.ql_delete = true;
}

void afe_quicklook_delete_confirm(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    a->dialogs.ql_delete = false;
    if (!q->open || !q->name[0]) return;
    char full[AFE_PATH_MAX];
    afe_path_join(full, sizeof full, p->dir.path, q->name);

    afe_delete_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    r->a = a;
    r->pane_uid = p->uid;
    r->ql = true;
    r->count = 1;
    r->paths = xmalloc(sizeof *r->paths);
    r->paths[0] = xstrdup(full);

    /* 删完选中挨着的那一项（原来那一行上的下一项，预览的是最后一项就是上一项），面板 resync
     * 以后接着预览它。同 delete 键挪走之后的走法；keep 列表的所有权在 delete_done 的 reload */
    afe_name_list *keep = &r->select;
    int item = -1;
    for (int i = 0; i < p->dir.count && item < 0; i++)
        if (!strcmp(afe_entry_name(&p->dir, i), q->name)) item = i;
    int row = item >= 0 ? afe_view_row_of_item(&p->dir, item) : -1;
    if (row >= 0) {
        int next_row = row + 1 < p->dir.view_count ? row + 1 : row - 1;
        if (next_row >= 0) {
            const char *next = afe_entry_name(&p->dir, p->dir.view[next_row]);
            afe_names_add(keep, next);
            if (keep->count) keep->cursor = strdup(next);
        }
        keep->last_row = row;
    }

    /* 被删的项目可能还在剪贴板里 */
    if (a->transfers.clip.valid && !strcmp(a->transfers.clip.dir, p->dir.path)) afe_clip_clear(a);
    submit_delete(a, r, "正在删除 1 项");
}
