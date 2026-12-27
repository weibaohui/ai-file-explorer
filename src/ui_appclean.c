/*
 * ui_appclean.c —— 应用清理的状态、后台任务和对话框。
 *
 * 分析、大小统计、清理执行都在后台任务里跑；界面线程只收结果、画控件。
 * 清理只走 afe_op_trash（移到废纸篓），不做永久删除、不提权。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "appclean/appclean.h"
#include "global_search.h"
#include "usage.h"
#include "monotonic.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

static bool ui_path_within(const char *path, const char *root) {
    if (!path || !root || path[0] != '/' || root[0] != '/') return false;
    size_t rn = strlen(root);
    while (rn > 1 && root[rn - 1] == '/') rn--;
    if (rn == 1 && root[0] == '/') return path[0] == '/';
    if (strncmp(path, root, rn) != 0) return false;
    return path[rn] == 0 || path[rn] == '/';
}

static void ui_path_parent(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!path || !*path) return;
    if (!afe_path_parent(path, out, cap)) snprintf(out, cap, "/");
}

static bool appclean_trash_op(const char *path, char *err, size_t cap) {
    return afe_op_trash(path, err, cap);
}

static void appclean_recount(afe_appclean_result *r) {
    if (!r) return;
    r->selected_count = 0;
    r->shared_count = 0;
    r->locked_count = 0;
    r->selected_bytes = 0;
    for (int i = 0; i < r->count; i++) {
        afe_appclean_item *it = &r->items[i];
        if (it->shared || it->confidence == AFE_APPCLEAN_CONF_SHARED) r->shared_count++;
        if (it->locked || it->shared || it->needs_admin) r->locked_count++;
        if (it->selected) {
            r->selected_count++;
            if (it->size_known) r->selected_bytes += it->size;
        }
    }
}

static void appclean_update_dbg(afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    s->dbg_items = s->result.count;
    s->dbg_selected = s->result.selected_count;
    s->dbg_shared = s->result.shared_count;
    s->dbg_locked = s->result.locked_count;
    int def = 0, high = 0, spec = 0, sized = 0;
    for (int i = 0; i < s->result.count; i++) {
        const afe_appclean_item *it = &s->result.items[i];
        if (it->confidence == AFE_APPCLEAN_CONF_DEFINITE) def++;
        else if (it->confidence == AFE_APPCLEAN_CONF_HIGH) high++;
        else if (it->confidence == AFE_APPCLEAN_CONF_SPECULATIVE) spec++;
        if (it->size_known) sized++;
    }
    s->dbg_definite = def;
    s->dbg_high = high;
    s->dbg_speculative = spec;
    s->dbg_size_done = sized;
}

/* ------------------------------------------------------------------ */
/* 后台任务                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    afe_job *j;
    int last;
} job_progress_ctx;

static bool job_cancelled_cb(void *ctx) {
    return afe_job_cancelled((afe_job *)ctx);
}

static bool progress_cancelled_cb(void *ctx) {
    job_progress_ctx *p = ctx;
    return !p || afe_job_cancelled(p->j);
}

static void size_progress_cb(void *ctx, int done, int total) {
    job_progress_ctx *p = ctx;
    if (!p || !p->j) return;
    if (total > 0) afe_job_set_total(p->j, 0, total);
    if (done > p->last) {
        afe_job_add(p->j, 0, done - p->last);
        p->last = done;
    }
}

typedef struct {
    afe_app *a;
    afe_appclean_env env;
    char path[AFE_PATH_MAX];
    afe_appclean_result result;
    bool ok;
} appclean_analyze_req;

static void analyze_work(afe_job *j) {
    appclean_analyze_req *r = j->user;
    afe_appclean_env env = r->env;
    env.cancelled = job_cancelled_cb;
    env.progress_ctx = j;
    env.progress = NULL;
    r->ok = afe_appclean_analyze(&env, r->path, &r->result);
}

static void appclean_start_size_job(afe_app *a);
static void appclean_start_icon_job(afe_app *a);

static void analyze_done(afe_job *j) {
    appclean_analyze_req *r = j->user;
    afe_app *a = r->a;
    if (a->appclean.job != j) {
        afe_appclean_result_free(&r->result);
        free(r);
        return;
    }
    a->appclean.job = NULL;
    a->appclean.analyzing = false;
    bool cancelled = afe_job_cancelled(j);
    if (!cancelled) {
        afe_appclean_result_free(&a->appclean.result);
        a->appclean.result = r->result;
        memset(&r->result, 0, sizeof r->result);
        if (!r->ok && !a->appclean.result.app_rejected) {
            a->appclean.result.app_rejected = true;
            snprintf(a->appclean.result.app_reject_reason,
                     sizeof a->appclean.result.app_reject_reason, "无法分析应用");
        }
        a->appclean.has_result = true;
        a->appclean.has_exec_result = false;
        appclean_update_dbg(a);
        if (!a->appclean.result.app_rejected && a->appclean.open) {
            appclean_start_size_job(a);
            appclean_start_icon_job(a);
        }
    } else {
        afe_appclean_result_free(&r->result);
    }
    free(r);
}

typedef struct {
    afe_app *a;
    afe_appclean_env env;
    afe_appclean_result result;
    job_progress_ctx prog;
    bool ok;
} appclean_size_req;

static void size_work(afe_job *j) {
    appclean_size_req *r = j->user;
    r->prog.j = j;
    r->prog.last = 0;
    afe_appclean_env env = r->env;
    env.cancelled = progress_cancelled_cb;
    env.progress = size_progress_cb;
    env.progress_ctx = &r->prog;
    r->ok = afe_appclean_measure_sizes(&env, &r->result);
}

static void size_done(afe_job *j) {
    appclean_size_req *r = j->user;
    afe_app *a = r->a;
    if (a->appclean.size_job != j) {
        afe_appclean_result_free(&r->result);
        free(r);
        return;
    }
    a->appclean.size_job = NULL;
    a->appclean.sizes_running = false;
    if (r->ok && !afe_job_cancelled(j)) {
        afe_appclean_result *dst = &a->appclean.result;
        for (int i = 0; i < r->result.count; i++) {
            afe_appclean_item *src = &r->result.items[i];
            if (!src->size_known) continue;
            for (int k = 0; k < dst->count; k++) {
                if (!strcmp(dst->items[k].path, src->path)) {
                    dst->items[k].size = src->size;
                    dst->items[k].size_known = true;
                    break;
                }
            }
        }
        if (r->result.incomplete && !dst->incomplete) {
            dst->incomplete = true;
            snprintf(dst->incomplete_reason, sizeof dst->incomplete_reason, "%s",
                     r->result.incomplete_reason);
        }
        afe_appclean_relock_incomplete(dst);
        appclean_recount(dst);
    }
    afe_appclean_result_free(&r->result);
    free(r);
    appclean_update_dbg(a);
}

typedef struct {
    afe_app *a;
    char path[AFE_PATH_MAX];
    afe_bitmap bitmap;
    bool ok;
} appclean_icon_req;

static void icon_work(afe_job *j) {
    appclean_icon_req *r = j->user;
    r->ok = afe_native_app_icon(r->path, 128, &r->bitmap);
}

static void icon_done(afe_job *j) {
    appclean_icon_req *r = j->user;
    afe_app *a = r->a;
    if (a->appclean.icon_job != j) {
        free(r->bitmap.pixels);
        free(r);
        return;
    }
    a->appclean.icon_job = NULL;
    if (r->ok && r->bitmap.pixels && a->ui && a->appclean.open && !a->appclean.icon_tex) {
        a->appclean.icon_tex = cui_image_create(a->ui, r->bitmap.w, r->bitmap.h, r->bitmap.pixels);
        a->appclean.icon_loaded = a->appclean.icon_tex != 0;
    }
    free(r->bitmap.pixels);
    free(r);
}

typedef struct {
    afe_app *a;
    afe_appclean_env env;
    afe_appclean_result work;
    bool *selected;
    int count;
    job_progress_ctx prog;
    char summary[256];
    char err[256];
    bool ok;
} appclean_exec_req;

static void exec_work(afe_job *j) {
    appclean_exec_req *r = j->user;
    r->prog.j = j;
    r->prog.last = 0;
    afe_appclean_env env = r->env;
    env.cancelled = progress_cancelled_cb;
    env.progress = size_progress_cb;
    env.progress_ctx = &r->prog;
    r->ok = afe_appclean_execute(&env, &r->work, r->selected, r->summary, sizeof r->summary,
                                 r->err, sizeof r->err);
}

static void appclean_refresh_removed(afe_app *a, const char *removed) {
    char parent[AFE_PATH_MAX], parent_real[AFE_PATH_MAX];
    ui_path_parent(removed, parent, sizeof parent);
    const char *parent_check = parent;
    if (realpath(parent, parent_real)) parent_check = parent_real;
    for (int i = 0; i < a->browser.count; i++) {
        afe_pane *p = &a->browser.tabs[i];
        char pane_real[AFE_PATH_MAX];
        const char *pane_check = p->dir.path;
        if (realpath(p->dir.path, pane_real)) pane_check = pane_real;
        if (!strcmp(pane_check, parent_check) || ui_path_within(pane_check, removed) ||
            ui_path_within(p->dir.path, removed))
            afe_pane_reload(a, p, NULL);
    }
}

static void appclean_note_moved(afe_app *a, const afe_appclean_item *item) {
    afe_global_search_note_event(a, item->path, item->is_dir);
    afe_usage_note_removed(a, item->path);
}

static void exec_done(afe_job *j) {
    appclean_exec_req *r = j->user;
    afe_app *a = r->a;
    afe_appclean_state *s = &a->appclean;
    if (!r->ok) afe_job_fail(j);
    if (s->exec_job != j) {
        afe_appclean_result_free(&r->work);
        free(r->selected);
        free(r);
        return;
    }
    s->exec_job = NULL;
    s->executing = false;
    s->confirm_open = false;
    s->has_exec_result = true;
    s->exec_cancelled = afe_job_cancelled(j) != 0;
    s->exec_ok = s->exec_failed = s->exec_skipped = 0;
    snprintf(s->exec_summary, sizeof s->exec_summary, "%s", r->summary);
    snprintf(s->exec_error, sizeof s->exec_error, "%s", r->err);

    bool any_ok = false;
    if (s->result.items && r->work.items && s->result.count == r->work.count) {
        for (int i = 0; i < r->work.count; i++) {
            afe_appclean_item *dst = &s->result.items[i];
            afe_appclean_item *src = &r->work.items[i];
            dst->result_status = src->result_status;
            snprintf(dst->result_error, sizeof dst->result_error, "%s", src->result_error);
            if (src->result_status == AFE_APPCLEAN_STATUS_OK) {
                s->exec_ok++;
                dst->selected = false;
                any_ok = true;
                appclean_note_moved(a, src);
                appclean_refresh_removed(a, src->path);
            } else if (src->result_status == AFE_APPCLEAN_STATUS_FAILED) {
                s->exec_failed++;
            } else if (src->result_status == AFE_APPCLEAN_STATUS_SKIPPED) {
                s->exec_skipped++;
            }
        }
        appclean_recount(&s->result);
    }
    if (any_ok) {
        afe_note(a, s->exec_summary,
                 s->exec_failed > 0 ? CUI_TONE_WARNING : CUI_TONE_SUCCESS);
    } else if (s->exec_error[0]) {
        afe_note(a, s->exec_error, CUI_TONE_WARNING);
    }
    afe_appclean_result_free(&r->work);
    free(r->selected);
    free(r);
    appclean_update_dbg(a);
}

static void appclean_start_size_job(afe_app *a) {
    if (a->appclean.size_job) afe_job_detach(&a->appclean.size_job);
    afe_appclean_result *res = &a->appclean.result;
    if (res->app_rejected || res->count <= 0) {
        a->appclean.sizes_running = false;
        return;
    }
    appclean_size_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->env = a->appclean.env;
    if (!afe_appclean_result_copy(res, &r->result)) {
        free(r);
        return;
    }
    char title[160];
    snprintf(title, sizeof title, "统计大小：%s",
             res->app.name[0] ? res->app.name : res->app.bundle_id);
    a->appclean.size_job = afe_job_run(a, AFE_JOB_APPSCAN, size_work, size_done, r, title);
    if (!a->appclean.size_job) {
        afe_appclean_result_free(&r->result);
        free(r);
        a->appclean.sizes_running = false;
        return;
    }
    a->appclean.sizes_running = true;
}

static void appclean_start_icon_job(afe_app *a) {
    if (a->appclean.icon_loaded || a->appclean.icon_job) return;
    const char *path = a->appclean.result.app.path[0] ? a->appclean.result.app.path : a->appclean.path;
    if (!path || !*path) return;
    appclean_icon_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    snprintf(r->path, sizeof r->path, "%s", path);
    a->appclean.icon_job = afe_job_run(a, AFE_JOB_APPSCAN, icon_work, icon_done, r, "读取应用图标");
    if (!a->appclean.icon_job) free(r);
}

/* ------------------------------------------------------------------ */
/* 状态接口                                                            */
/* ------------------------------------------------------------------ */

void afe_appclean_init(afe_app *a) {
    if (!a) return;
    memset(&a->appclean, 0, sizeof a->appclean);
    afe_appclean_default_env(&a->appclean.env);
    a->appclean.env.ops.trash = appclean_trash_op;
    appclean_update_dbg(a);
}

void afe_appclean_release(afe_app *a) {
    if (!a) return;
    if (a->appclean.exec_job) {
        afe_jobs_cancel_all(a);
        afe_job_cancel_and_wait(a->appclean.exec_job);
        appclean_exec_req *r = a->appclean.exec_job->user;
        if (r && r->work.items) {
            for (int i = 0; i < r->work.count; i++)
                if (r->work.items[i].result_status == AFE_APPCLEAN_STATUS_OK)
                    appclean_note_moved(a, &r->work.items[i]);
        }
    }
    if (a->appclean.icon_job) afe_job_detach(&a->appclean.icon_job);
    if (a->appclean.size_job) afe_job_detach(&a->appclean.size_job);
    if (a->appclean.job) afe_job_detach(&a->appclean.job);
    if (a->appclean.exec_job) afe_job_detach(&a->appclean.exec_job);
    if (a->appclean.icon_tex && a->ui) cui_image_destroy(a->ui, a->appclean.icon_tex);
    a->appclean.icon_tex = 0;
    afe_appclean_result_free(&a->appclean.result);
    memset(&a->appclean, 0, sizeof a->appclean);
}

static void appclean_start_analysis(afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    if (s->job) afe_job_detach(&s->job);
    if (s->size_job) afe_job_detach(&s->size_job);
    s->sizes_running = false;
    appclean_analyze_req *r = calloc(1, sizeof *r);
    if (!r) {
        s->analyzing = false;
        s->has_result = true;
        s->result.app_rejected = true;
        snprintf(s->result.app_reject_reason, sizeof s->result.app_reject_reason, "内存不足");
        return;
    }
    r->a = a;
    r->env = s->env;
    snprintf(r->path, sizeof r->path, "%s", s->path);
    const char *base = strrchr(s->path, '/');
    char title[160];
    snprintf(title, sizeof title, "分析应用：%s", base ? base + 1 : s->path);
    s->analyzing = true;
    s->job = afe_job_run(a, AFE_JOB_APPSCAN, analyze_work, analyze_done, r, title);
    if (!s->job) {
        free(r);
        s->analyzing = false;
        s->has_result = true;
        s->result.app_rejected = true;
        snprintf(s->result.app_reject_reason, sizeof s->result.app_reject_reason, "无法启动分析任务");
    }
}

void afe_appclean_open(afe_app *a, const char *app_path) {
    if (!a || !app_path || !*app_path) return;
    afe_appclean_state *s = &a->appclean;
    if (s->executing) return;
    if (s->job) afe_job_detach(&s->job);
    if (s->size_job) afe_job_detach(&s->size_job);
    if (s->icon_job) afe_job_detach(&s->icon_job);
    if (s->icon_tex && a->ui) cui_image_destroy(a->ui, s->icon_tex);
    if (s->confirm_open) s->confirm_open = false;
    s->icon_tex = 0;
    s->icon_loaded = false;
    s->sizes_running = false;
    s->has_result = false;
    s->has_exec_result = false;
    s->exec_cancelled = false;
    s->exec_ok = s->exec_failed = s->exec_skipped = 0;
    s->exec_error[0] = 0;
    s->exec_summary[0] = 0;
    afe_appclean_result_free(&s->result);
    afe_appclean_result_init(&s->result);
    afe_path_normalize(app_path, s->path, sizeof s->path);
    size_t n = strlen(s->path);
    while (n > 1 && s->path[n - 1] == '/') s->path[--n] = 0;
    s->open = true;
    appclean_start_analysis(a);
}

void afe_appclean_close(afe_app *a) {
    if (!a) return;
    afe_appclean_state *s = &a->appclean;
    if (s->executing) return;          /* 执行中不能关（对话框是 persistent 的） */
    if (s->job) afe_job_detach(&s->job);
    if (s->size_job) afe_job_detach(&s->size_job);
    if (s->icon_job) afe_job_detach(&s->icon_job);
    if (s->icon_tex && a->ui) cui_image_destroy(a->ui, s->icon_tex);
    s->icon_tex = 0;
    s->icon_loaded = false;
    afe_appclean_result_free(&s->result);
    afe_appclean_result_init(&s->result);
    s->open = false;
    s->analyzing = false;
    s->executing = false;
    s->confirm_open = false;
    s->has_result = false;
    s->has_exec_result = false;
    s->sizes_running = false;
    appclean_update_dbg(a);
}

void afe_appclean_reanalyze(afe_app *a) {
    if (!a) return;
    afe_appclean_state *s = &a->appclean;
    if (s->executing || !s->open) return;
    if (s->job) afe_job_detach(&s->job);
    if (s->size_job) afe_job_detach(&s->size_job);
    if (s->icon_job) afe_job_detach(&s->icon_job);
    if (s->icon_tex && a->ui) cui_image_destroy(a->ui, s->icon_tex);
    s->icon_tex = 0;
    s->icon_loaded = false;
    s->sizes_running = false;
    s->confirm_open = false;
    s->has_result = false;
    s->has_exec_result = false;
    s->exec_cancelled = false;
    s->exec_error[0] = 0;
    s->exec_summary[0] = 0;
    afe_appclean_result_free(&s->result);
    afe_appclean_result_init(&s->result);
    appclean_update_dbg(a);
    appclean_start_analysis(a);
}

void afe_appclean_toggle(afe_app *a, int index) {
    if (!a) return;
    afe_appclean_state *s = &a->appclean;
    if (index < 0 || index >= s->result.count || s->executing) return;
    afe_appclean_item *it = &s->result.items[index];
    if (it->locked || it->shared || it->needs_admin ||
        it->confidence == AFE_APPCLEAN_CONF_SHARED)
        return;
    it->selected = !it->selected;
    appclean_recount(&s->result);
    appclean_update_dbg(a);
}

void afe_appclean_request_trash(afe_app *a) {
    if (!a) return;
    afe_appclean_state *s = &a->appclean;
    if (!s->open || !s->has_result || s->executing || s->analyzing) return;
    if (s->result.app_rejected || s->result.selected_count <= 0) return;
    s->confirm_open = true;
}

void afe_appclean_confirm_trash(afe_app *a) {
    if (!a) return;
    afe_appclean_state *s = &a->appclean;
    if (!s->open || !s->has_result || s->executing || s->result.selected_count <= 0) return;
    appclean_exec_req *r = calloc(1, sizeof *r);
    if (!r) {
        s->has_exec_result = true;
        snprintf(s->exec_error, sizeof s->exec_error, "内存不足");
        return;
    }
    r->a = a;
    r->env = s->env;
    if (!afe_appclean_result_copy(&s->result, &r->work)) {
        free(r);
        s->has_exec_result = true;
        snprintf(s->exec_error, sizeof s->exec_error, "内存不足");
        return;
    }
    r->selected = calloc((size_t)(r->work.count > 0 ? r->work.count : 1), sizeof *r->selected);
    if (!r->selected) {
        afe_appclean_result_free(&r->work);
        free(r);
        s->has_exec_result = true;
        snprintf(s->exec_error, sizeof s->exec_error, "内存不足");
        return;
    }
    r->count = r->work.count;
    for (int i = 0; i < r->work.count; i++) {
        afe_appclean_item *it = &r->work.items[i];
        bool selectable = !it->locked && !it->shared && !it->needs_admin &&
                          it->confidence != AFE_APPCLEAN_CONF_SHARED;
        r->selected[i] = it->selected && selectable;
    }
    if (s->size_job) afe_job_detach(&s->size_job);
    s->sizes_running = false;
    s->has_exec_result = false;
    s->exec_cancelled = false;
    s->exec_error[0] = 0;
    s->exec_summary[0] = 0;
    s->exec_ok = s->exec_failed = s->exec_skipped = 0;
    s->executing = true;
    s->confirm_open = false;
    char title[160];
    snprintf(title, sizeof title, "清理应用：%s",
             s->result.app.name[0] ? s->result.app.name : s->result.app.bundle_id);
    s->exec_job = afe_job_run(a, AFE_JOB_APPSCAN, exec_work, exec_done, r, title);
    if (!s->exec_job) {
        s->executing = false;
        s->has_exec_result = true;
        snprintf(s->exec_error, sizeof s->exec_error, "无法启动清理任务");
        afe_appclean_result_free(&r->work);
        free(r->selected);
        free(r);
    }
}

void afe_appclean_cancel_job(afe_app *a) {
    if (!a) return;
    afe_appclean_state *s = &a->appclean;
    if (s->executing && s->exec_job) {
        afe_job_cancel(s->exec_job);
        return;
    }
    if (s->job) afe_job_detach(&s->job);
    s->analyzing = false;
    if (s->size_job) afe_job_detach(&s->size_job);
    s->sizes_running = false;
}

/* ------------------------------------------------------------------ */
/* 对话框                                                              */
/* ------------------------------------------------------------------ */

static cui_tone confidence_tone(int confidence) {
    switch (confidence) {
    case AFE_APPCLEAN_CONF_DEFINITE: return CUI_TONE_SUCCESS;
    case AFE_APPCLEAN_CONF_HIGH: return CUI_TONE_INFO;
    case AFE_APPCLEAN_CONF_SPECULATIVE: return CUI_TONE_WARNING;
    case AFE_APPCLEAN_CONF_SHARED: return CUI_TONE_DANGER;
    default: return CUI_TONE_NEUTRAL;
    }
}

static cui_tone status_tone(int status) {
    switch (status) {
    case AFE_APPCLEAN_STATUS_OK: return CUI_TONE_SUCCESS;
    case AFE_APPCLEAN_STATUS_FAILED: return CUI_TONE_DANGER;
    case AFE_APPCLEAN_STATUS_SKIPPED: return CUI_TONE_NEUTRAL;
    default: return CUI_TONE_NEUTRAL;
    }
}

static void appclean_size_text(const afe_appclean_state *s, const afe_appclean_item *it,
                               char *out, size_t cap) {
    if (it->size_known) afe_fmt_size(it->size, out, cap);
    else snprintf(out, cap, "%s", s->sizes_running ? "…" : "—");
}

static void appclean_progress_bar(cui_ctx *ui, const afe_job *j, cui_size width) {
    uint64_t done_bytes = 0, total_bytes = 0;
    int done_items = 0, total_items = 0;
    bool measured = false;
    if (j)
        afe_job_read(j, &done_bytes, &total_bytes, &done_items, &total_items, &measured);
    float frac = 0.0f;
    if (measured && total_items > 0)
        frac = (float)done_items / (float)total_items;
    cui_progress(ui, frac, .width = width, .height = 4, .tone = CUI_TONE_ACCENT,
                 .indeterminate = !(measured && total_items > 0));
}

static void appclean_header(cui_ctx *ui, afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    const afe_appclean_identity *id = &s->result.app;
    cui_row(ui, .width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_CENTER) {
        if (s->icon_tex)
            cui_image(ui, s->icon_tex, .width = CUI_PX(56), .height = CUI_PX(56), .radius = 10);
        else
            cui_icon(ui, CUI_ICON_PACKAGE, 40, CUI_COLOR_ACCENT);
        cui_column(ui, .width = CUI_FILL, .gap = 2) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, id->name, .size = 16, .font = CUI_FONT_MEDIUM,
                         .width = CUI_FILL, .nowrap = true);
                if (id->version[0])
                    cui_badge(ui, id->version, .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);
                if (id->sandboxed)
                    cui_badge(ui, "沙盒", .size = CUI_SIZE_SM, .tone = CUI_TONE_INFO);
            }
            if (id->bundle_id[0])
                cui_text(ui, id->bundle_id, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY,
                         .width = CUI_FILL, .nowrap = true);
            cui_text(ui, id->path, .size = 11, .color = CUI_COLOR_TEXT_MUTED,
                     .width = CUI_FILL, .nowrap = true);
            if (id->signing_id[0] || id->team_id[0] || id->adhoc) {
                char sign[384];
                if (id->signing_id[0] && id->team_id[0])
                    snprintf(sign, sizeof sign, "签名 %s · Team %s", id->signing_id, id->team_id);
                else if (id->signing_id[0] && id->adhoc)
                    snprintf(sign, sizeof sign, "签名 %s · ad-hoc", id->signing_id);
                else if (id->signing_id[0])
                    snprintf(sign, sizeof sign, "签名 %s", id->signing_id);
                else if (id->team_id[0] && id->adhoc)
                    snprintf(sign, sizeof sign, "Team %s · ad-hoc", id->team_id);
                else if (id->adhoc)
                    snprintf(sign, sizeof sign, "ad-hoc");
                else
                    snprintf(sign, sizeof sign, "Team %s", id->team_id);
                cui_text(ui, sign, .size = 10, .color = CUI_COLOR_TEXT_MUTED,
                         .width = CUI_FILL, .nowrap = true);
            } else {
                cui_text(ui, "无签名", .size = 10, .color = CUI_COLOR_TEXT_MUTED,
                         .width = CUI_FILL, .nowrap = true);
            }
        }
    }
    if (s->result.incomplete) {
        cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
            cui_badge(ui, "扫描不完整", .size = CUI_SIZE_SM, .tone = CUI_TONE_WARNING);
            cui_text(ui, s->result.incomplete_reason, .size = 10,
                     .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
        }
    }
}

static void appclean_summary(cui_ctx *ui, afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    const afe_appclean_result *r = &s->result;
    char size[32], summary[128];
    afe_fmt_size(r->selected_bytes, size, sizeof size);
    snprintf(summary, sizeof summary, "已选 %d / %d 项 · %s", r->selected_count, r->count, size);
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_text(ui, summary, .size = 12, .font = CUI_FONT_MEDIUM, .tabular = true,
                 .width = CUI_FILL, .nowrap = true);
        if (r->shared_count > 0)
            cui_badge(ui, "共享风险", .size = CUI_SIZE_SM, .tone = CUI_TONE_DANGER);
        if (r->locked_count > 0)
            cui_badge(ui, "已锁定", .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);
        if (s->sizes_running) {
            cui_spinner(ui, 12);
            if (s->size_job) appclean_progress_bar(ui, s->size_job, CUI_PX(72));
            cui_text(ui, "统计大小…", .size = 10, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
        }
    }
}

static void appclean_item_row(cui_ctx *ui, afe_app *a, int index, bool checkable) {
    afe_appclean_state *s = &a->appclean;
    afe_appclean_item *it = &s->result.items[index];
    bool selectable = !it->locked && !it->shared && !it->needs_admin &&
                      it->confidence != AFE_APPCLEAN_CONF_SHARED;
    char size[32];
    appclean_size_text(s, it, size, sizeof size);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER, .pad_y = 4,
            .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 5) {
        if (checkable) {
            bool sel = it->selected;
            if (cui_checkbox(ui, "", &sel, .disabled = !selectable || s->executing) &&
                sel != it->selected)
                afe_appclean_toggle(a, index);
        } else {
            cui_icon(ui, it->is_app ? CUI_ICON_PACKAGE :
                     it->is_dir ? CUI_ICON_FOLDER : CUI_ICON_FILE,
                     15, CUI_COLOR_TEXT_SECONDARY);
        }
        cui_column(ui, .width = CUI_FILL, .gap = 1) {
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, it->name, .size = 12, .font = CUI_FONT_MEDIUM,
                         .width = CUI_FILL, .nowrap = true);
                cui_badge(ui, afe_appclean_confidence_label(it->confidence),
                          .size = CUI_SIZE_SM, .tone = confidence_tone(it->confidence));
                if (it->personal_data)
                    cui_badge(ui, "个人数据", .size = CUI_SIZE_SM, .tone = CUI_TONE_WARNING);
                if (it->needs_admin)
                    cui_badge(ui, "需管理员", .size = CUI_SIZE_SM, .tone = CUI_TONE_WARNING);
                if (it->running)
                    cui_badge(ui, "运行中", .size = CUI_SIZE_SM, .tone = CUI_TONE_WARNING);
                if (it->needs_bootout && it->launch_label[0])
                    cui_badge(ui, "LaunchAgent", .size = CUI_SIZE_SM, .tone = CUI_TONE_INFO);
                if (s->has_exec_result && it->result_status != AFE_APPCLEAN_STATUS_PENDING)
                    cui_badge(ui, afe_appclean_result_status_label(it->result_status),
                              .size = CUI_SIZE_SM, .tone = status_tone(it->result_status));
                cui_text(ui, size, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY,
                         .tabular = true, .nowrap = true);
            }
            cui_text(ui, it->path, .size = 10, .color = CUI_COLOR_TEXT_MUTED,
                     .width = CUI_FILL, .nowrap = true);
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, it->category, .size = 10, .color = CUI_COLOR_TEXT_SECONDARY,
                         .nowrap = true);
                cui_text(ui, it->evidence, .size = 10, .color = CUI_COLOR_TEXT_MUTED,
                         .width = CUI_FILL, .nowrap = true);
                if (it->locked && !it->shared && !it->needs_admin && !it->running)
                    cui_badge(ui, "已锁定", .size = CUI_SIZE_SM, .tone = CUI_TONE_NEUTRAL);
            }
            if (s->has_exec_result && it->result_error[0])
                cui_text(ui, it->result_error, .size = 10, .color = CUI_COLOR_TEXT_MUTED,
                         .width = CUI_FILL, .nowrap = true);
        }
    }
}

static void appclean_list(cui_ctx *ui, afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    if (s->result.count <= 0) {
        cui_text(ui, "无关联项", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        return;
    }
    cui_vec2 vp = cui_viewport_size(ui);
    float h = AFE_MAX(180.0f, AFE_MIN(440.0f, vp.y - 390.0f));
    cui_scroll(ui, .id = "appclean-list", .width = CUI_FILL, .height = CUI_PX(h),
               .pad = 2, .fade_edges = true) {
        cui_column(ui, .width = CUI_FILL, .gap = 4) {
            for (int i = 0; i < s->result.count; i++) {
                cui_push_id_int(ui, i);
                appclean_item_row(ui, a, i, true);
                cui_pop_id(ui);
            }
        }
    }
}

static void appclean_exec_result(cui_ctx *ui, afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    if (!s->exec_summary[0] && !s->exec_error[0]) return;
    cui_separator(ui);
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, s->exec_failed > 0 || s->exec_error[0] ? CUI_ICON_CIRCLE_ALERT
                                                            : CUI_ICON_CIRCLE_CHECK,
                 15, s->exec_failed > 0 || s->exec_error[0] ? CUI_COLOR_WARNING : CUI_COLOR_SUCCESS);
        cui_text(ui, s->exec_summary[0] ? s->exec_summary : s->exec_error,
                 .size = 12, .font = CUI_FONT_MEDIUM, .width = CUI_FILL, .nowrap = true);
        if (s->exec_cancelled)
            cui_badge(ui, "已取消", .size = CUI_SIZE_SM, .tone = CUI_TONE_WARNING);
    }
    if (s->exec_summary[0] && s->exec_error[0])
        cui_text(ui, s->exec_error, .size = 10, .color = CUI_COLOR_TEXT_MUTED,
                 .width = CUI_FILL, .nowrap = true);
}

static void appclean_confirm_dialog(cui_ctx *ui, afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    afe_appclean_result *r = &s->result;
    cui_dialog(ui, "移到废纸篓", &s->confirm_open, .width = 600,
               .persistent = s->executing, .no_close_button = s->executing) {
        char size[32], summary[128];
        afe_fmt_size(r->selected_bytes, size, sizeof size);
        snprintf(summary, sizeof summary, "%d 项 · %s", r->selected_count, size);
        cui_text(ui, summary, .size = 13, .font = CUI_FONT_MEDIUM, .tabular = true,
                 .width = CUI_FILL, .nowrap = true);
        int n = 0;
        for (int i = 0; i < r->count; i++)
            if (r->items[i].selected) n++;
        if (n > 0) {
            float h = AFE_MIN((float)n, 8.0f) * 58.0f + 8;
            cui_scroll(ui, .id = "appclean-confirm-list", .width = CUI_FILL,
                       .height = CUI_PX(h), .pad = 2, .fade_edges = true) {
                cui_column(ui, .width = CUI_FILL, .gap = 4) {
                    for (int i = 0; i < r->count; i++) {
                        if (!r->items[i].selected) continue;
                        cui_push_id(ui, "appclean-confirm-item");
                        cui_push_id_int(ui, i);
                        appclean_item_row(ui, a, i, false);
                        cui_pop_id(ui);
                        cui_pop_id(ui);
                    }
                }
            }
        }
        if (s->executing) {
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 13);
                cui_text(ui, "移到废纸篓…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_SECONDARY, .disabled = s->executing))
                s->confirm_open = false;
            if (cui_button(ui, "移到废纸篓", .variant = CUI_BUTTON_DANGER,
                           .icon = CUI_ICON_TRASH_2,
                           .disabled = r->selected_count <= 0 || s->executing,
                           .loading = s->executing))
                afe_appclean_confirm_trash(a);
        }
    }
}

void afe_ui_appclean_dialog(cui_ctx *ui, afe_app *a) {
    afe_appclean_state *s = &a->appclean;
    if (!s->open) return;
    appclean_update_dbg(a);
    cui_dialog(ui, "应用清理", &s->open, .width = 760, .persistent = s->executing) {
        if (!s->has_result) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 16);
                cui_text(ui, "正在分析…", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        } else if (s->result.app_rejected) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 18, CUI_COLOR_WARNING);
                cui_text(ui, s->result.app_reject_reason[0] ? s->result.app_reject_reason : "无法分析应用",
                         .size = 13, .width = CUI_FILL, .nowrap = true);
            }
        } else {
            appclean_header(ui, a);
            appclean_summary(ui, a);
            appclean_list(ui, a);
            if (s->executing) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_spinner(ui, 14);
                    cui_text(ui, "移到废纸篓…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY,
                             .nowrap = true);
                    appclean_progress_bar(ui, s->exec_job, CUI_PX(140));
                }
            }
            appclean_exec_result(ui, a);
        }
        cui_dialog_footer(ui) {
            if (s->executing) {
                if (cui_button(ui, "取消", .variant = CUI_BUTTON_SECONDARY,
                               .disabled = s->exec_job && afe_job_cancelled(s->exec_job)))
                    afe_appclean_cancel_job(a);
            } else {
                if (cui_button(ui, "关闭", .variant = CUI_BUTTON_GHOST))
                    s->open = false;
                if (s->has_result && !s->result.app_rejected) {
                    if (cui_button(ui, "重新分析", .icon = CUI_ICON_REFRESH_CW,
                                   .disabled = s->analyzing))
                        afe_appclean_reanalyze(a);
                    if (cui_button(ui, "移到废纸篓…", .variant = CUI_BUTTON_DANGER,
                                   .icon = CUI_ICON_TRASH_2,
                                   .disabled = s->result.selected_count <= 0 || s->analyzing))
                        afe_appclean_request_trash(a);
                }
            }
        }
    }
    if (s->open && s->confirm_open) appclean_confirm_dialog(ui, a);
    if (!s->open && !s->executing) afe_appclean_close(a);
}
