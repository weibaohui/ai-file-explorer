#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"
#include "../monotonic.h"

#include <math.h>
#include <errno.h>
#include <stdlib.h>

/* ------------------------------------------------------------------ */
/* 读目录：读取和排序全部放在后台线程                            */
/* ------------------------------------------------------------------ */

void afe_pane_refresh_title(afe_pane *p, int index) {
    const char *last = afe_path_last(p->dir.path);
    char root_name[96];
    if (!strcmp(last, "/")) afe_path_volume_name("/", root_name, sizeof root_name);
    snprintf(p->title, sizeof p->title, "%s##%d", strcmp(last, "/") ? last : root_name, index);
}

static void load_notes(afe_app *a, const afe_pane *p) {
    if (p->dir.err) {
        char msg[AFE_PATH_MAX + 64];
        snprintf(msg, sizeof msg, "无法打开 %s：%s", p->dir.path, strerror(p->dir.err));
        afe_note(a, msg, CUI_TONE_DANGER);
    } else if (p->dir.truncated) {
        afe_note(a, "项目太多，只显示了前 20 万项", CUI_TONE_WARNING);
    }
}

typedef enum {
    LOAD_CURRENT, LOAD_START, LOAD_NAVIGATE, LOAD_HISTORY, LOAD_ROOT
} load_mode;

typedef struct afe_load_req {
    afe_app *a;
    uint64_t pane_uid, gen;        /* 结果属于哪个页签的哪一次读取 */
    char watch_path[AFE_PATH_MAX];
    load_mode mode;
    int history_pos;
    bool moved;                    /* 发起时目标是不是换了目录 */
    bool columns_nav;              /* 这次读取是多栏视图里点开某一栏 */
    int column_from;               /* -1 当前目录；>= 0 左边第几栏 */
    int column_item;               /* 来源目录里的条目 */
    bool columns_file;             /* 从左栏文件回到它所在的目录，读完后按名字选中它 */
    afe_dir dir;                   /* 工作线程填好的目录 */
    afe_sort_key sort;  bool desc; /* 发起时的视图参数：等的时候用户可能改了排序或过滤 */
    char query[128];  bool show_hidden;
    afe_filter filter;
    unsigned filter_revision;
    afe_name_list select;          /* 读完要恢复或改选的名字 */
} afe_load_req;

static void load_work(afe_job *j) {
    afe_load_req *r = j->user;
    if (!afe_job_cancelled(j)) afe_watch_resolve(r->dir.path, r->watch_path, sizeof r->watch_path);
    bool diag = afe_diagnostics();
    double t0 = diag ? afe_now_ms() : 0;
    afe_load_status loaded = afe_dir_load_cancelable(&r->dir, r->dir.path, -1.0, &j->cancel);
    if (diag && loaded == AFE_LOAD_OK)
        afe_diag_io_dir(r->dir.count, r->dir.read_bytes, r->dir.stat_calls,
                        afe_now_ms() - t0);
    if (loaded == AFE_LOAD_OK)
        afe_dir_rebuild_cancelable(&r->dir, r->sort, r->desc, r->query, r->show_hidden, &r->filter, &j->cancel);
}

static void photo_dims_alloc(afe_pane *p);    /* 照片视图的尺寸数组按条目数分配（定义在 pane_free 旁边） */
static void columns_push_current(afe_app *a, afe_pane *p, int lead_item);

static void columns_clear(afe_pane *p) {
    for (int i = 0; i < p->col_count; i++) {
        afe_dir_free(&p->cols[i].dir);
        memset(&p->cols[i], 0, sizeof p->cols[i]);
    }
    p->col_count = 0;
    p->column_resize = -1;
    p->columns_pending = false;
    p->column_from = -1;
    p->column_item = -1;
    p->column_target[0] = 0;
}

static void columns_sync_after_load(afe_pane *p, const char *path) {
    int found = -1;
    for (int i = 0; i < p->col_count; i++)
        if (!strcmp(p->cols[i].dir.path, path)) { found = i; break; }
    if (found < 0) { columns_clear(p); return; }
    for (int i = found; i < p->col_count; i++) {
        afe_dir_free(&p->cols[i].dir);
        memset(&p->cols[i], 0, sizeof p->cols[i]);
    }
    p->col_count = found;
}

/* 新目录可能已取代尚未返回的旧请求。 */
static void finish_load(afe_app *a, afe_pane *p, int index, afe_name_list *select, bool rebuild) {
    p->loading = false;
    afe_selection_reset(p);
    photo_dims_alloc(p);
    if (rebuild) afe_pane_rebuild(a, p);
    afe_selection_restore_names(p, select);
    afe_pane_refresh_title(p, index);
    if (p->dir.err) {
        if (p->dir.err == EACCES || p->dir.err == EPERM)
            afe_disk_access_request(a, p->dir.path, p->dir.err, AFE_DISK_AUTH_DIR);
        else
            afe_disk_access_failed(a, p->dir.path, p->dir.err);
    } else {
        char wait[AFE_PATH_MAX];
        snprintf(wait, sizeof wait, "%s", a->dialogs.disk_auth_after_load);
        afe_disk_access_granted(a, p->dir.path);
        if (wait[0]) {
            char norm[AFE_PATH_MAX];
            afe_path_normalize(p->dir.path, norm, sizeof norm);
            if (!strcmp(norm, wait)) afe_disk_access_granted(a, a->dialogs.disk_auth_path);
        }
    }
    load_notes(a, p);
}

static bool load_async(afe_app *a, afe_pane *p, const char *path, afe_name_list *select,
                       load_mode mode);
static bool load_async_ex(afe_app *a, afe_pane *p, const char *path, afe_name_list *select,
                          load_mode mode, int column_from, int column_item, bool columns_file);

static void load_done(afe_job *j) {
    afe_load_req *r = j->user;
    afe_app *a = r->a;
    afe_pane *p = afe_pane_by_uid(a, r->pane_uid);
    bool current = p && p->load_job == j && p->load_gen == r->gen;
    if (current) {
        p->load_job = NULL;
        p->loading = false;
        p->columns_pending = false;
        p->column_target[0] = 0;
    }
    if (current && !afe_job_cancelled(j) && r->mode == LOAD_START && r->dir.err && strcmp(r->dir.path, "/")) {
        if (r->dir.err == EACCES || r->dir.err == EPERM)
            afe_disk_access_request(a, r->dir.path, r->dir.err, AFE_DISK_AUTH_DIR);
        else
            afe_disk_access_failed(a, r->dir.path, r->dir.err);
        load_async(a, p, "/", NULL, LOAD_ROOT);
    } else if (current && !afe_job_cancelled(j) && r->dir.err && p->dir.loaded &&
               (r->mode == LOAD_NAVIGATE || r->mode == LOAD_HISTORY)) {
        char msg[AFE_PATH_MAX + 64];
        if (r->dir.err == EACCES || r->dir.err == EPERM)
            afe_disk_access_request(a, r->dir.path, r->dir.err, AFE_DISK_AUTH_DIR);
        else
            afe_disk_access_failed(a, r->dir.path, r->dir.err);
        snprintf(msg, sizeof msg, "无法打开 %s：%s", r->dir.path, strerror(r->dir.err));
        afe_note(a, msg, CUI_TONE_WARNING);
        p->column_from = -1;
        p->column_item = -1;
    } else if (current && !afe_job_cancelled(j)) {
        bool moved = r->moved;
        bool columns_filter_dirty = moved && p->view == AFE_VIEW_COLUMNS && afe_filter_active(&p->filter);
        if (moved) {
            p->view = p->view == AFE_VIEW_COLUMNS ? AFE_VIEW_COLUMNS : afe_folder_view_get(a, r->dir.path);
            p->filter = (afe_filter){0};
            p->filter_revision++;
            p->watch_dirty = false;
            afe_pane_watch_clear(p);
            a->browser.session_dirty = true;
        }
        if (r->mode == LOAD_ROOT) {
            p->hist_n = 0;
            p->hist_pos = -1;
        }
        if (r->mode == LOAD_HISTORY) p->hist_pos = r->history_pos;
        if (r->mode == LOAD_NAVIGATE || r->mode == LOAD_ROOT) afe_hist_push(p, r->dir.path);
        snprintf(p->watch_path, sizeof p->watch_path, "%s", r->watch_path);
        afe_job_detach(&p->index_job);
        p->index_due = 0;
        if (p->view == AFE_VIEW_COLUMNS) {
            if (r->columns_nav) {
                if (r->columns_file) {
                    int at = r->column_from;
                    if (at >= 0 && at < p->col_count && !strcmp(p->cols[at].dir.path, r->dir.path)) {
                        /* 点中的左栏成为新的最右栏；它右边和它自己的旧快照都不要了。 */
                        for (int i = at; i < p->col_count; i++) {
                            afe_dir_free(&p->cols[i].dir);
                            memset(&p->cols[i], 0, sizeof p->cols[i]);
                        }
                        p->col_count = at;
                    } else {
                        columns_clear(p);
                    }
                } else if (r->column_from < 0) {
                    int lead = r->column_item >= 0 && r->column_item < p->dir.count ? r->column_item : -1;
                    columns_push_current(a, p, lead);
                } else if (r->column_from < p->col_count) {
                    int from = r->column_from;
                    for (int i = from + 1; i < p->col_count; i++) {
                        afe_dir_free(&p->cols[i].dir);
                        memset(&p->cols[i], 0, sizeof p->cols[i]);
                    }
                    p->col_count = from + 1;
                    p->cols[from].lead_item =
                        r->column_item >= 0 && r->column_item < p->cols[from].dir.count ? r->column_item : -1;
                    p->cols[from].reveal = true;
                }
                p->last_click_item = -1;
                p->column_from = -1;
                p->column_item = -1;
            } else if (moved) {
                columns_sync_after_load(p, r->dir.path);
            }
        } else {
            columns_clear(p);
        }
        afe_dir_free(&p->dir);
        p->dir = r->dir;
        memset(&r->dir, 0, sizeof r->dir);         /* 目录的所有权交给了页签 */
        /* 等待期间用户改过排序或过滤：按现在的设置重排一遍 */
        bool changed = p->sort != r->sort || p->sort_desc != r->desc || p->show_hidden != r->show_hidden ||
                       strcmp(p->query, r->query) || p->filter_revision != r->filter_revision;
        if (columns_filter_dirty) changed = true;
        finish_load(a, p, afe_pane_index(a, p), &r->select, changed);
    }
    afe_dir_free(&r->dir);
    afe_names_free(&r->select);
    free(r);
}

/* 保留旧目录到结果提交，失败时用户仍可操作原目录。 */
static bool load_async(afe_app *a, afe_pane *p, const char *path, afe_name_list *select,
                       load_mode mode) {
    return load_async_ex(a, p, path, select, mode, -2, -1, false);
}

static bool load_async_ex(afe_app *a, afe_pane *p, const char *path, afe_name_list *select,
                          load_mode mode, int column_from, int column_item, bool columns_file) {
    afe_job_detach(&p->index_job);
    afe_job_detach(&p->patch_job);
    p->index_due = 0;
    afe_job_detach(&p->load_job);
    p->load_gen++;
    afe_pane_watch_clear(p);
    afe_thumb_queue_clear(a);
    afe_load_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    r->a = a;
    r->pane_uid = p->uid;
    r->gen = p->load_gen;
    snprintf(r->dir.path, sizeof r->dir.path, "%s", path);
    r->mode = mode;
    r->history_pos = p->hist_pos;
    r->sort = p->sort;
    r->desc = p->sort_desc;
    r->show_hidden = p->show_hidden;
    r->columns_nav = column_from != -2;
    r->column_from = column_from;
    r->column_item = column_item;
    r->columns_file = columns_file;
    bool moved = r->columns_nav || strcmp(path, p->dir.path) != 0;
    r->moved = moved;
    p->columns_pending = r->columns_nav;
    p->column_from = r->columns_nav ? column_from : -1;
    p->column_item = r->columns_nav ? column_item : -1;
    if (r->columns_nav) snprintf(p->column_target, sizeof p->column_target, "%s", path);
    else p->column_target[0] = 0;
    if (!moved) r->filter = p->filter;
    r->filter_revision = p->filter_revision + moved;
    snprintf(r->query, sizeof r->query, "%s", p->query);
    if (select) r->select = *select;              /* 名单的内存从这里起归读取流程所有 */

    p->ctx_row = -1;
    p->scroll_to_cursor = false;
    p->loading = true;
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在读取 %s", afe_path_last(path));
    if (a->test.enabled && a->test.fail_load_jobs > 0) {
        a->test.fail_load_jobs--;
        p->loading = false;
        p->columns_pending = false;
        p->column_from = -1;
        p->column_item = -1;
        p->column_target[0] = 0;
        afe_names_free(&r->select);
        free(r);
        afe_note(a, "无法启动目录读取任务", CUI_TONE_DANGER);
        return false;
    }
    p->load_job = afe_job_run(a, AFE_JOB_LOAD, load_work, load_done, r, title);
    if (!p->load_job) {
        p->loading = false;
        p->columns_pending = false;
        p->column_from = -1;
        p->column_item = -1;
        p->column_target[0] = 0;
        afe_names_free(&r->select);
        free(r);
        afe_note(a, "无法启动目录读取任务", CUI_TONE_DANGER);
        return false;
    } else {
        afe_job_set_detail(p->load_job, path);
        afe_job_set_target(p->load_job, p->uid, path);
        return true;
    }
}

void afe_pane_bench_load_gate(afe_pane *p, bool enabled) {
    p->dbg_no_reload = enabled ? 1 : 0;
}

static void afe_pane_init(afe_pane *p, const char *path, int index) {
    memset(p, 0, sizeof *p);
    p->hist_pos = -1;
    p->sort = AFE_SORT_NAME;
    p->view = AFE_VIEW_LIST;
    p->ctx_row = -1;
    p->column_from = -1;
    p->column_item = -1;
    p->column_resize = -1;
    p->sel.cursor = p->sel.anchor = -1;
    p->grid_cols = 1;
    p->page_rows = 20;
    snprintf(p->dir.path, sizeof p->dir.path, "%s", path && *path ? path : "/");
    afe_pane_refresh_title(p, index);
}

void afe_pane_free(afe_pane *p) {
    afe_job_detach(&p->index_job);
    afe_job_detach(&p->patch_job);
    p->index_due = 0;
    afe_job_detach(&p->load_job);
    p->loading = false;
    columns_clear(p);
    afe_dir_free(&p->dir);
    free(p->sel.flags);
    p->sel.flags = NULL;
    p->sel.cap = 0;
    free(p->photo_w);
    free(p->photo_h);
    p->photo_w = p->photo_h = NULL;
    p->photo_dims_n = 0;
    afe_pane_watch_clear(p);
}

void afe_pane_watch_clear(afe_pane *p) {
    for (int i = 0; i < p->watch_n; i++) free(p->watch_names[i]);
    free(p->watch_names);
    free(p->watch_flags);
    p->watch_names = NULL;
    p->watch_flags = NULL;
    p->watch_n = p->watch_cap = 0;
    p->watch_fallback = false;
    p->watch_fallback_reason = 0;
}

/* 照片视图的尺寸数组按条目数分配（读目录后调；里面的值从 0 起，后台扫出来再填） */
static void photo_dims_alloc(afe_pane *p) {
    /* 即使项目数没变，排序和文件身份也可能已经变化。 */
    free(p->photo_w);
    free(p->photo_h);
    p->photo_w = p->dir.count ? calloc((size_t)p->dir.count, sizeof *p->photo_w) : NULL;
    p->photo_h = p->dir.count ? calloc((size_t)p->dir.count, sizeof *p->photo_h) : NULL;
    p->photo_scan = 0;
    p->photo_stopped = false;
    p->photo_dims_n = p->dir.count;
}

static void photo_dims_insert(afe_pane *p, int item) {
    int n = p->dir.count, old = p->photo_dims_n;
    if (item < 0 || item >= n || old != n - 1) { photo_dims_alloc(p); return; }
    p->photo_w = realloc(p->photo_w, (size_t)n * sizeof *p->photo_w);
    p->photo_h = realloc(p->photo_h, (size_t)n * sizeof *p->photo_h);
    if (n && (!p->photo_w || !p->photo_h)) {
        fprintf(stderr, "afe: out of memory\n");
        abort();
    }
    memmove(p->photo_w + item + 1, p->photo_w + item,
            (size_t)(old - item) * sizeof *p->photo_w);
    memmove(p->photo_h + item + 1, p->photo_h + item,
            (size_t)(old - item) * sizeof *p->photo_h);
    p->photo_w[item] = p->photo_h[item] = 0;
    /* 扫描已经完成时，新追加的这一项还等着量，进度停在它身上。 */
    if (item < p->photo_scan) p->photo_scan++;
    p->photo_dims_n = n;
}

static void photo_dims_remove(afe_pane *p, int item) {
    int n = p->dir.count, old = p->photo_dims_n;
    if (item < 0 || item >= old || old != n + 1) { photo_dims_alloc(p); return; }
    memmove(p->photo_w + item, p->photo_w + item + 1,
            (size_t)(old - item - 1) * sizeof *p->photo_w);
    memmove(p->photo_h + item, p->photo_h + item + 1,
            (size_t)(old - item - 1) * sizeof *p->photo_h);
    if (item < p->photo_scan) p->photo_scan--;
    p->photo_dims_n = n;
}

static void photo_dims_replace(afe_pane *p, int item) {
    if (item >= 0 && item < p->photo_dims_n) {
        p->photo_w[item] = p->photo_h[item] = 0;
        if (item < p->photo_scan) p->photo_scan = item;
    }
}

typedef struct {
    int plan;
    int item;
} afe_remove_ref;

/* 删除必须按条目下标从大到小做：先删小的会让后面计划里的下标全部错位。 */
static int remove_ref_desc(const void *pa, const void *pb) {
    const afe_remove_ref *a = pa, *b = pb;
    if (a->item != b->item) return a->item < b->item ? 1 : -1;
    return a->plan - b->plan;
}

bool afe_pane_apply_children(afe_app *a, afe_pane *p, const char *const *names,
                             const uint32_t *flags, const afe_child_stat *stats, int n) {
    if (p->loading || n <= 0) return false;
    if (p->load_job) {
        const afe_load_req *pending = p->load_job->user;
        if (strcmp(pending->dir.path, p->dir.path)) return false;
    }
    /* 视图索引任务共享着条目表，原地补条目会跟它抢同一份内存。 */
    if (p->index_job) return false;
    /* 照片尺寸任务按条目下标回填；下标要挪了，旧结果不能再用。 */
    afe_job_detach(&a->images.dim_job);

    if (!afe_dir_patch_apply_begin(&p->dir)) return false;
    afe_patch_plan *plans = xmalloc((size_t)n * sizeof *plans);

    for (int i = 0; i < n; i++) {
        bool removed_hint = (flags[i] & AFE_WATCH_CHILD_REMOVE) != 0;
        afe_patch_status status = afe_dir_patch_plan_child(&p->dir, names[i], &stats[i],
                                                           removed_hint, &plans[i]);
        if (status == AFE_PATCH_FALLBACK) {
            free(plans);
            return false;
        }
    }

    /* 新增/替换只追加或原地改，按计划顺序即可；删除按条目下标降序。 */
    int *order = xmalloc((size_t)n * sizeof *order);
    afe_remove_ref *removes = xmalloc((size_t)n * sizeof *removes);
    int on = 0, rn = 0;
    for (int i = 0; i < n; i++) {
        if (plans[i].status == AFE_PATCH_REMOVED) {
            removes[rn].plan = i;
            removes[rn].item = plans[i].item;
            rn++;
        } else {
            order[on++] = i;
        }
    }
    qsort(removes, (size_t)rn, sizeof *removes, remove_ref_desc);
    for (int i = 0; i < rn; i++) order[on++] = removes[i].plan;
    free(removes);

    /* 条目下标要挪了，这个页签上框选记的旧下标不能再用来恢复选择。 */
    if (a->mq.base && a->mq.pane == p->uid) afe_marquee_abort(a);
    afe_dir_name_index_drop(&p->dir);
    /* 小批量逐项挪视图；上百个变更时整份重排一次更快，也不占后台索引。 */
    bool rebuild_view = n >= 32 && p->dir.count <= 4096;
    int cursor_item0 = p->sel.cursor;
    int cursor_row0 = cursor_item0 >= 0 ? afe_view_row_of_item(&p->dir, cursor_item0) : -1;
    bool changed = false;
    for (int oi = 0; oi < on; oi++) {
        int i = order[oi];
        const afe_patch_plan *plan = &plans[i];
        int cursor = p->sel.cursor;
        int cursor_row = -1;
        if (!rebuild_view && plan->status == AFE_PATCH_REMOVED && cursor == plan->item)
            cursor_row = afe_view_row_of_item(&p->dir, cursor);

        afe_patch_status status = afe_dir_patch_apply_plan(&p->dir, names[i],
                                                           &stats[i], plan);
        if (status == AFE_PATCH_FALLBACK) {
            free(order);
            free(plans);
            return false;
        }
        if (status == AFE_PATCH_UNCHANGED) continue;
        changed = true;
        int item = status == AFE_PATCH_ADDED ? p->dir.count - 1 : plan->item;
        if (status == AFE_PATCH_ADDED) {
            afe_selection_item_added(p, item);
            photo_dims_insert(p, item);
        } else if (status == AFE_PATCH_REMOVED) {
            afe_selection_item_removed(p, item, plan->old_size);
            photo_dims_remove(p, item);
            if (!rebuild_view) {
                if (!afe_dir_view_patch(&p->dir, status, item, p->sort, p->sort_desc, p->query,
                                        p->show_hidden, &p->filter)) {
                    free(order);
                    free(plans);
                    return false;
                }
                if (cursor == item && cursor_row >= 0) {
                    if (cursor_row >= p->dir.view_count) cursor_row = p->dir.view_count - 1;
                    p->sel.cursor = cursor_row >= 0 ? p->dir.view[cursor_row] : -1;
                    p->sel.anchor = p->sel.cursor;
                }
            }
            continue;
        } else {
            afe_selection_item_replaced(p, item, plan->old_size);
            photo_dims_replace(p, item);
        }
        if (!rebuild_view &&
            !afe_dir_view_patch(&p->dir, status, item, p->sort, p->sort_desc, p->query,
                                p->show_hidden, &p->filter)) {
            free(order);
            free(plans);
            return false;
        }
    }
    free(order);
    free(plans);
    if (!changed) return true;

    if (rebuild_view) {
        afe_dir_rebuild_view(&p->dir, p->sort, p->sort_desc, p->query,
                             p->show_hidden, &p->filter);
        if (p->sel.cursor < 0 && cursor_row0 >= 0 && p->dir.view_count > 0) {
            if (cursor_row0 >= p->dir.view_count) cursor_row0 = p->dir.view_count - 1;
            p->sel.cursor = p->dir.view[cursor_row0];
            p->sel.anchor = p->sel.cursor;
        }
    }
    afe_pane_fix_cursor(p);
    p->ctx_row = -1;
    p->scroll_to_cursor = true;
    return true;
}

/* 新建一个页签：发一个稳定身份，读入目录，压入历史。select：读完要选中的名字（可以为 NULL） */
void afe_pane_create(afe_app *a, afe_pane *p, const char *path, afe_name_list *select, bool show_hidden, bool fallback) {
    int index = afe_pane_index(a, p);
    afe_pane_init(p, path, index);
    p->view = afe_folder_view_get(a, path);
    p->uid = ++a->browser.next_uid;
    p->show_hidden = show_hidden;
    load_async(a, p, p->dir.path, select, fallback ? LOAD_START : LOAD_CURRENT);
    afe_hist_push(p, p->dir.path);
}

void afe_pane_create_async(afe_app *a, afe_pane *p, const char *path) {
    afe_pane_create(a, p, path, NULL, false, false);
}

/* ------------------------------------------------------------------ */
/* 导航                                                                */
/* ------------------------------------------------------------------ */

bool afe_directory_ready(afe_app *a) {
    if (!afe_active(a)->loading) return true;
    afe_note(a, "正在读取文件夹，请稍后再操作", CUI_TONE_WARNING);
    return false;
}

bool afe_go(afe_app *a, const char *path, bool push_history) {
    afe_pane *p = afe_active(a);
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    /* 锁定的标签页不离开自己的文件夹：要去的地方在它右边新开一个标签页 */
    if (p->locked && strcmp(norm, p->dir.path) != 0) {
        int at = afe_tab_insert(a, norm, a->browser.active + 1);
        return at >= 0 && at < a->browser.count && a->browser.tabs[at].load_job != NULL;
    }
    return load_async(a, p, norm, NULL, push_history ? LOAD_NAVIGATE : LOAD_HISTORY);
}

void afe_back(afe_app *a) {
    afe_pane *p = afe_active(a);
    char path[AFE_PATH_MAX];
    int pos = p->hist_pos;
    if (afe_hist_back(p, path, sizeof path)) {
        afe_go(a, path, false);
        p->hist_pos = pos;  /* 目标读取成功后再提交历史位置 */
    }
}

void afe_forward(afe_app *a) {
    afe_pane *p = afe_active(a);
    char path[AFE_PATH_MAX];
    int pos = p->hist_pos;
    if (afe_hist_forward(p, path, sizeof path)) {
        afe_go(a, path, false);
        p->hist_pos = pos;  /* 目标读取成功后再提交历史位置 */
    }
}

void afe_up(afe_app *a) {
    afe_pane *p = afe_active(a);
    char parent[AFE_PATH_MAX];
    if (afe_path_parent(p->dir.path, parent, sizeof parent)) afe_go(a, parent, true);
}

void afe_pane_reload(afe_app *a, afe_pane *p, afe_name_list *select) {
    /* 旧目录的文件操作刚完成时，不能让刷新覆盖用户刚发起的导航。 */
    if (p->load_job) {
        const afe_load_req *pending = p->load_job->user;
        if (strcmp(pending->dir.path, p->dir.path)) {
            afe_names_free(select);
            p->watch_dirty = true;
            p->watch_first = p->watch_last = 0;
            return;
        }
    }
    afe_name_list keep;
    if (!select) { afe_selection_capture(&keep, p); select = &keep; }
    if (p->dbg_no_reload && afe_pane_bench_gate_match(p->dir.path)) {
        afe_names_free(select);
        p->watch_dirty = true;
        p->watch_first = p->watch_last = 0;
        return;
    }
    load_async(a, p, p->dir.path, select, LOAD_CURRENT);
}

bool afe_pane_bench_load_gate_on(const afe_pane *p) { return p->dbg_no_reload != 0; }

void afe_reload(afe_app *a) { afe_pane_reload(a, afe_active(a), NULL); }

void afe_reload_select(afe_app *a, const char *name) {
    afe_name_list l;
    memset(&l, 0, sizeof l);
    afe_names_add(&l, name);
    l.last_row = 0;
    if (l.count) l.cursor = xstrdup(l.names[0]);
    afe_pane_reload(a, afe_active(a), &l);
}

void afe_pane_reload_uid(afe_app *a, uint64_t uid) {
    afe_pane *p = afe_pane_by_uid(a, uid);
    if (p) afe_pane_reload(a, p, NULL);
}

/* ------------------------------------------------------------------ */
/* 视图、排序、过滤                                                    */
/* ------------------------------------------------------------------ */

void afe_set_view(afe_app *a, afe_view_mode v) {
    afe_pane *p = afe_active(a);
    if (p->view == v) return;
    for (int i = 0; i < a->browser.count; i++) {
        afe_pane *tab = &a->browser.tabs[i];
        if (strcmp(tab->dir.path, p->dir.path)) continue;
        if (tab->view == AFE_VIEW_COLUMNS && v != AFE_VIEW_COLUMNS) columns_clear(tab);
        tab->view = v;
        tab->scroll_to_cursor = true;
    }
    if (v == AFE_VIEW_COLUMNS) afe_marquee_abort(a);
    afe_folder_view_save(a, p->dir.path, v);
}

void afe_columns_load_widths(afe_app *a) {
    memset(a->browser.column_w, 0, sizeof a->browser.column_w);
    const char *value = afe_settings_get(a, AFE_COLUMN_W_KEY);
    for (int i = 0; i < AFE_COLUMN_MAX && *value; i++) {
        char *end = NULL;
        float w = strtof(value, &end);
        if (end == value) break;
        if (isfinite(w) && w >= AFE_COLUMN_MIN_W && w <= AFE_COLUMN_W_MAX)
            a->browser.column_w[i] = w;
        value = end;
        if (*value == ',') value++;
    }
}

bool afe_columns_save_widths(afe_app *a, const afe_pane *p) {
    char value[AFE_SET_VALUE_MAX];
    int widths[AFE_COLUMN_MAX] = {0};
    int last = -1;
    for (int i = 0; i < AFE_COLUMN_MAX; i++) {
        float width = i < p->col_count ? p->cols[i].width : a->browser.column_w[i];
        if (isfinite(width) && width >= AFE_COLUMN_MIN_W && width <= AFE_COLUMN_W_MAX) {
            widths[i] = (int)(width + 0.5f);
            last = i;
        }
    }
    size_t used = 0;
    value[0] = 0;
    for (int i = 0; i <= last && used < sizeof value; i++)
        used += (size_t)snprintf(value + used, sizeof value - used, "%s%d", i ? "," : "", widths[i]);
    bool ok = afe_settings_set_persistent(a, AFE_COLUMN_W_KEY, value);
    if (ok) {
        for (int i = 0; i < AFE_COLUMN_MAX; i++)
            a->browser.column_w[i] = widths[i] ? (float)widths[i] : 0;
    } else if (!afe_settings_get(a, AFE_COLUMN_W_KEY)[0]) {
        afe_note(a, "设置存满了，多栏宽度没有存上", CUI_TONE_WARNING);
    }
    return ok;
}

static float cached_column_width(const afe_app *a, int column) {
    float width = a->browser.column_w[column];
    return isfinite(width) && width >= AFE_COLUMN_MIN_W && width <= AFE_COLUMN_W_MAX
        ? width : AFE_COLUMN_W;
}

static void columns_push_current(afe_app *a, afe_pane *p, int lead_item) {
    if (p->col_count >= AFE_COLUMN_MAX) {
        afe_dir_free(&p->cols[0].dir);
        memmove(p->cols, p->cols + 1, (size_t)(AFE_COLUMN_MAX - 1) * sizeof p->cols[0]);
        p->col_count = AFE_COLUMN_MAX - 1;
        for (int i = 0; i < p->col_count; i++)
            p->cols[i].width = cached_column_width(a, i);
    }
    p->cols[p->col_count].dir = p->dir;
    p->cols[p->col_count].lead_item = lead_item;
    p->cols[p->col_count].reveal = true;
    p->cols[p->col_count].width = cached_column_width(a, p->col_count);
    p->col_count++;
    memset(&p->dir, 0, sizeof p->dir);
}

void afe_columns_open_item(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (p->view != AFE_VIEW_COLUMNS || p->loading || item < 0 || item >= p->dir.count ||
        !p->dir.items[item].is_dir) return;
    char full[AFE_PATH_MAX];
    afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, item));
    if (p->locked) {
        afe_tab_insert(a, full, a->browser.active + 1);
        return;
    }
    load_async_ex(a, p, full, NULL, LOAD_NAVIGATE, -1, item, false);
}

static void columns_activate_file(afe_app *a, afe_pane *p, int column, int item) {
    afe_dir *d = &p->cols[column].dir;
    const char *name = afe_entry_name(d, item);
    afe_name_list select;
    memset(&select, 0, sizeof select);
    afe_names_add(&select, name);
    select.cursor = xstrdup(name);
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s", d->path);
    load_async_ex(a, p, path, &select, LOAD_NAVIGATE, column, item, true);
}

void afe_columns_activate(afe_app *a, int column, int item) {
    afe_pane *p = afe_active(a);
    if (p->view != AFE_VIEW_COLUMNS || p->loading || column < 0 || column >= p->col_count) return;
    afe_dir *d = &p->cols[column].dir;
    if (item < 0 || item >= d->count) return;
    char full[AFE_PATH_MAX];
    afe_path_join(full, sizeof full, d->path, afe_entry_name(d, item));
    if (!d->items[item].is_dir) {
        if (p->locked) {
            afe_tab_open(a, d->path, afe_entry_name(d, item));
            return;
        }
        columns_activate_file(a, p, column, item);
        return;
    }
    if (!strcmp(full, p->dir.path)) return;
    if (p->locked) {
        afe_tab_insert(a, full, a->browser.active + 1);
        return;
    }
    load_async_ex(a, p, full, NULL, LOAD_NAVIGATE, column, item, false);
}

void afe_toggle_hidden(afe_app *a) {
    afe_pane *p = afe_active(a);
    p->show_hidden = !p->show_hidden;
    afe_pane_rebuild(a, p);
}

void afe_set_sort(afe_app *a, afe_sort_key key) {
    afe_pane *p = afe_active(a);
    p->sort = key;
    p->sort_desc = false;
    afe_pane_rebuild(a, p);
}

void afe_sort_click(afe_app *a, afe_sort_key key) {
    afe_pane *p = afe_active(a);
    if (p->sort == key) p->sort_desc = !p->sort_desc;
    else { p->sort = key; p->sort_desc = false; }
    afe_pane_rebuild(a, p);
    p->scroll_to_cursor = true;
}

void afe_pane_set_filter(afe_app *a, afe_pane *p, const afe_filter *filter) {
    p->filter = *filter;
    p->filter_revision++;
    afe_selection_reset(p);
    p->last_click_item = -1;
    afe_pane_rebuild(a, p);
}

void afe_set_filter(afe_app *a, const afe_filter *filter) {
    afe_pane_set_filter(a, afe_active(a), filter);
}

void afe_refresh_view(afe_app *a) {
    afe_pane *p = afe_active(a);
    afe_pane_rebuild(a, p);
    p->scroll_to_cursor = true;
}


/* 卷已经被推出，锁定页签也必须离开，且不新增历史记录。 */
void afe_pane_leave_volume(afe_app *a, int index) {
    load_async(a, &a->browser.tabs[index], "/", NULL, LOAD_ROOT);
}
