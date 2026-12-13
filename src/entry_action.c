#include "app.h"
#include "ops.h"
#include "alloc.h"

typedef struct {
    afe_app *app;
    uint64_t uid;
    afe_entry_action action;
    char dir[AFE_PATH_MAX], target[AFE_PATH_MAX], name[AFE_NAME_MAX], error[256];
    bool ok;
} entry_request;

static void entry_work(afe_job *j) {
    entry_request *r = j->user;
    if (r->action == AFE_ENTRY_RENAME)
        r->ok = afe_op_rename(r->target, r->name, r->error, sizeof r->error);
    else if (r->action == AFE_ENTRY_FILE)
        r->ok = afe_op_touch(r->dir, r->name, r->error, sizeof r->error);
    else
        r->ok = afe_op_mkdir(r->dir, r->name, r->error, sizeof r->error);
}

static void entry_done(afe_job *j) {
    entry_request *r = j->user;
    afe_app *a = r->app;
    afe_pane *p = afe_pane_by_uid(a, r->uid);
    a->dialogs.entry_job = NULL;
    if (!r->ok) afe_note(a, r->error, CUI_TONE_DANGER);
    else {
        if (r->action == AFE_ENTRY_RENAME) a->dialogs.rename = false;
        else if (r->action == AFE_ENTRY_FILE) a->dialogs.new_file = false;
        else a->dialogs.new_folder = false;
        if (p && !strcmp(p->dir.path, r->dir)) {
            afe_name_list select = {0};
            afe_names_add(&select, r->name);
            select.cursor = xstrdup(r->name);
            afe_pane_reload(a, p, &select);
        }
    }
    free(r);
}

void afe_entry_submit(afe_app *a, afe_entry_action action) {
    if (a->dialogs.entry_job || !afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    entry_request *r = xmalloc(sizeof *r);
    *r = (entry_request){ .app = a, .uid = p->uid, .action = action };
    snprintf(r->dir, sizeof r->dir, "%s", p->dir.path);
    snprintf(r->target, sizeof r->target, "%s", a->dialogs.target);
    snprintf(r->name, sizeof r->name, "%s", a->dialogs.text);
    a->dialogs.entry_job = afe_job_run(a, AFE_JOB_LAUNCH, entry_work, entry_done, r, "更新文件");
    if (!a->dialogs.entry_job) { free(r); afe_note(a, "无法启动文件操作，请稍后重试", CUI_TONE_WARNING); }
}
