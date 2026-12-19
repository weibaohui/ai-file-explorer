#include "app.h"
#include "conflict.h"
#include "ops.h"
#include "alloc.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>


static void commit_work(afe_job *j);
static void commit_done(afe_job *j);

typedef struct {
    afe_app *app;
    uint64_t uid;
    afe_fp source, target;
    bool have_target;
    afe_check_kind check_kind;
    bool replaceable;
    afe_conflict_policy policy;
    afe_entry_action action;
    char dir[AFE_PATH_MAX], target_path[AFE_PATH_MAX], name[AFE_NAME_MAX], error[256];
    bool ok;
} entry_request;

static void rename_conflict_open(afe_app *a, const entry_request *r, afe_check_kind kind, bool replaceable) {
    a->dialogs.rename = false;
    a->dialogs.rename_conflict = true;
    a->dialogs.rename_check = (afe_rename_preflight){ kind, replaceable, r->source, r->target };
}

static bool rename_destination(const entry_request *r, char *dst, size_t cap) {
    char parent[AFE_PATH_MAX];
    if (!afe_path_parent(r->target_path, parent, sizeof parent)) return false;
    return afe_path_join_checked(dst, cap, parent, r->name);
}

static void commit_work(afe_job *j) {
    entry_request *r = j->user;
    if (r->action == AFE_ENTRY_RENAME) {
        if (!afe_op_name_ok(r->name, r->error, sizeof r->error)) {
            r->check_kind = AFE_CHECK_ERROR;
            return;
        }
        if (r->policy == AFE_CONFLICT_KEEP_BOTH) {
            if (!afe_op_unique_name(r->dir, r->name, r->name, sizeof r->name)) {
                r->check_kind = AFE_CHECK_ERROR;
                snprintf(r->error, sizeof r->error, "找不到可用的新名字");
                return;
            }
            r->have_target = false;
        }
        struct stat src;
        if (lstat(r->target_path, &src) != 0) {
            r->check_kind = AFE_CHECK_SOURCE_MISSING;
            snprintf(r->error, sizeof r->error, "要改名的项目不在了");
            return;
        }
        if (!afe_fp_matches_item(&src, &r->source)) {
            r->check_kind = AFE_CHECK_SOURCE_CHANGED;
            snprintf(r->error, sizeof r->error, "要改名的项目变过了");
            return;
        }
        if (r->have_target) {
            char dst[AFE_PATH_MAX];
            struct stat expected;
            if (!rename_destination(r, dst, sizeof dst) ||
                lstat(dst, &expected) != 0 || !afe_fp_matches_item(&expected, &r->target)) {
                r->check_kind = AFE_CHECK_TARGET_EXISTS;
                snprintf(r->error, sizeof r->error, "目标在确认后变化了，未替换");
                return;
            }
            r->ok = afe_op_replace(r->target_path, dst, true, &expected, j, r->error, sizeof r->error);
        } else {
            r->ok = afe_op_rename(r->target_path, r->name, r->error, sizeof r->error);
        }
        if (!r->ok) r->check_kind = AFE_CHECK_ERROR;
    } else if (r->action == AFE_ENTRY_FILE) {
        r->ok = afe_op_touch(r->dir, r->name, r->error, sizeof r->error);
    } else {
        r->ok = afe_op_mkdir(r->dir, r->name, r->error, sizeof r->error);
    }
}

static void commit_done(afe_job *j) {
    entry_request *r = j->user;
    afe_app *a = r->app;
    afe_pane *p = afe_pane_by_uid(a, r->uid);
    a->dialogs.entry_job = NULL;
    if (!r->ok) {
        struct stat now;
        bool reopened = false;
        if (r->action == AFE_ENTRY_RENAME && r->have_target &&
            r->check_kind != AFE_CHECK_SOURCE_CHANGED && r->check_kind != AFE_CHECK_SOURCE_MISSING &&
            a->dialogs.text[0] && !strcmp(a->dialogs.text, r->name)) {
            char dst[AFE_PATH_MAX];
            if (rename_destination(r, dst, sizeof dst) && lstat(dst, &now) == 0) {
                if (!afe_fp_matches_item(&now, &r->target)) afe_fp_of(&now, &r->target);
                bool replaceable = now.st_dev != r->source.dev || now.st_ino != r->source.ino;
                rename_conflict_open(a, r, AFE_CHECK_TARGET_EXISTS, replaceable);
                reopened = true;
            }
        }
        if (r->action == AFE_ENTRY_RENAME && !reopened) a->dialogs.rename = true;
        afe_note(a, r->error[0] ? r->error : "更新失败", CUI_TONE_DANGER);
    } else {
        if (r->action == AFE_ENTRY_RENAME) { a->dialogs.rename = false; a->dialogs.rename_conflict = false; }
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

static void check_work(afe_job *j) {
    entry_request *r = j->user;
    char parent[AFE_PATH_MAX], to[AFE_NAME_MAX];
    if (!afe_path_parent(r->target_path, parent, sizeof parent)) {
        r->check_kind = AFE_CHECK_ERROR;
        snprintf(r->error, sizeof r->error, "无法重命名根目录");
        return;
    }
    snprintf(to, sizeof to, "%s", r->name);
    int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        r->check_kind = AFE_CHECK_ERROR;
        snprintf(r->error, sizeof r->error, "无法打开文件夹：%s", strerror(errno));
        return;
    }
    afe_check c = afe_conflict_check_at(fd, afe_path_last(r->target_path), to, NULL, false, false, NULL);
    close(fd);
    if (c.kind == AFE_CHECK_TARGET_EXISTS && !c.replaceable) c.kind = AFE_CHECK_NONE;
    r->check_kind = c.kind;
    r->replaceable = c.replaceable;
    if (c.kind == AFE_CHECK_NONE || c.kind == AFE_CHECK_TARGET_EXISTS) afe_fp_of(&c.source, &r->source);
    if (c.kind == AFE_CHECK_TARGET_EXISTS) {
        afe_fp_of(&c.target, &r->target);
        r->have_target = true;
    }
    if (c.kind != AFE_CHECK_NONE) snprintf(r->error, sizeof r->error, "%s", afe_check_text(c.kind));
    r->ok = c.kind == AFE_CHECK_NONE;
}

static void check_done(afe_job *j) {
    entry_request *r = j->user;
    afe_app *a = r->app;
    a->dialogs.entry_job = NULL;
    if (afe_job_cancelled(j)) {
        a->dialogs.rename = false;
        free(r);
        return;
    }
    if (r->check_kind == AFE_CHECK_TARGET_EXISTS) {
        rename_conflict_open(a, r, AFE_CHECK_TARGET_EXISTS, r->replaceable);
        free(r);
        return;
    }
    if (r->check_kind == AFE_CHECK_ERROR) {
        afe_note(a, r->error[0] ? r->error : "无法检查目标", CUI_TONE_DANGER);
        a->dialogs.rename = true;
        free(r);
        return;
    }
    if (r->check_kind != AFE_CHECK_NONE) {
        rename_conflict_open(a, r, r->check_kind, false);
        free(r);
        return;
    }
    if (r->ok) {
        entry_request *commit = xmalloc(sizeof *commit);
        *commit = *r;
        snprintf(commit->error, sizeof commit->error, "");
        commit->ok = false;
        a->dialogs.entry_job = afe_job_run(a, AFE_JOB_LAUNCH, commit_work, commit_done, commit, "更新文件");
        if (!a->dialogs.entry_job) {
            free(commit);
            afe_note(a, "无法启动文件操作，请稍后重试", CUI_TONE_WARNING);
        }
        free(r);
        return;
    }
    free(r);
}

void afe_entry_release(afe_app *a) {
    a->dialogs.entry_job = NULL;
    a->dialogs.rename = false;
    a->dialogs.rename_conflict = false;
    a->dialogs.text[0] = '\0';
}

void afe_entry_submit(afe_app *a, afe_entry_action action) {
    if (a->dialogs.entry_job || !afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    entry_request *r = xmalloc(sizeof *r);
    *r = (entry_request){ .app = a, .uid = p->uid, .action = action };
    snprintf(r->dir, sizeof r->dir, "%s", p->dir.path);
    snprintf(r->target_path, sizeof r->target_path, "%s", a->dialogs.target);
    snprintf(r->name, sizeof r->name, "%s", a->dialogs.text);
    if (action != AFE_ENTRY_RENAME) {
        a->dialogs.entry_job = afe_job_run(a, AFE_JOB_LAUNCH, commit_work, commit_done, r, "更新文件");
        if (!a->dialogs.entry_job) {
            free(r);
            afe_note(a, "无法启动文件操作，请稍后重试", CUI_TONE_WARNING);
        }
        return;
    }
    r->check_kind = AFE_CHECK_NONE;
    char name_err[128];
    if (!afe_op_name_ok(r->name, name_err, sizeof name_err)) {
        free(r);
        afe_note(a, name_err, CUI_TONE_DANGER);
        return;
    }
    a->dialogs.entry_job = afe_job_run(a, AFE_JOB_PREFLIGHT, check_work, check_done, r, "正在检查同名项目");
    if (!a->dialogs.entry_job) {
        free(r);
        afe_note(a, "无法检查同名项目，请稍后重试", CUI_TONE_WARNING);
        return;
    }
    afe_job_set_detail(a->dialogs.entry_job, r->dir);
}

void afe_entry_rename_resolve(afe_app *a, afe_conflict_policy policy) {
    a->dialogs.rename_conflict = false;
    if (a->dialogs.entry_job) return;
    if (policy == AFE_CONFLICT_ASK) {
        a->dialogs.rename = true;
        return;
    }
    if (policy == AFE_CONFLICT_SKIP) {
        a->dialogs.rename = false;
        return;
    }
    if (a->dialogs.rename_check.kind != AFE_CHECK_TARGET_EXISTS ||
        (policy == AFE_CONFLICT_REPLACE && !a->dialogs.rename_check.replaceable)) {
        a->dialogs.rename = true;
        return;
    }
    afe_pane *p = afe_active(a);
    entry_request *r = xmalloc(sizeof *r);
    *r = (entry_request){ .app = a, .uid = p->uid, .action = AFE_ENTRY_RENAME,
                          .check_kind = AFE_CHECK_NONE, .policy = policy };
    snprintf(r->dir, sizeof r->dir, "%s", p->dir.path);
    snprintf(r->target_path, sizeof r->target_path, "%s", a->dialogs.target);
    snprintf(r->name, sizeof r->name, "%s", a->dialogs.text);
    r->source = a->dialogs.rename_check.source;
    r->target = a->dialogs.rename_check.target;
    r->have_target = a->dialogs.rename_check.kind == AFE_CHECK_TARGET_EXISTS;
    a->dialogs.entry_job = afe_job_run(a, AFE_JOB_LAUNCH, commit_work, commit_done, r, "更新文件");
    if (!a->dialogs.entry_job) {
        free(r);
        a->dialogs.rename = true;
        afe_note(a, "无法启动文件操作，请稍后重试", CUI_TONE_WARNING);
    }
}
