/* 大目录的搜索、排序和筛选共享不可变条目，每次只生成一份新索引。 */
#include "internal.h"
#include "../monotonic.h"

/* 1-4k 排序 0.4-1.8ms 可留在 UI；8k 约 4ms、16k 约 9ms，4096 以上交给后台。 */
#define BACKGROUND_THRESHOLD 4096
#define SEARCH_DELAY_MS 120

typedef struct {
    afe_app *app;
    uint64_t uid, gen;
    afe_dir dir;
    afe_dir cols[AFE_COLUMN_MAX];
    int col_count;
    afe_sort_key sort;
    bool desc, hidden;
    afe_filter filter;
    char query[128];
} index_request;

static void fix_cursor(afe_pane *p) {
    if (p->sel.cursor >= 0 && afe_view_row_of_item(&p->dir, p->sel.cursor) < 0)
        p->sel.cursor = p->dir.view_count ? p->dir.view[0] : -1;
    afe_selection_prune_to_view(p);
}

static void publish_query_cache(afe_dir *dst, const afe_dir *src) {
    snprintf(dst->cache_query, sizeof dst->cache_query, "%s", src->cache_query);
    dst->cache_count = src->cache_count;
    dst->cache_since = src->cache_since;
    dst->cache_before = src->cache_before;
    dst->cache_sort = src->cache_sort;
    dst->cache_desc = src->cache_desc;
    dst->cache_hidden = src->cache_hidden;
    dst->cache_filter = src->cache_filter;
    dst->cache_valid = src->cache_valid;
}

static void share_cached_entries(afe_dir *dst, const afe_dir *source) {
    afe_dir_share_entries(dst, (afe_dir *)source);
    if (!source->cache_valid || !source->view || source->cache_count < 0 ||
        source->cache_count > source->count) return;
    dst->view = xmalloc(((size_t)source->count + 1) * sizeof *dst->view);
    memcpy(dst->view, source->view, (size_t)source->cache_count * sizeof *dst->view);
    dst->view_tmp = xmalloc(((size_t)source->count + 1) * sizeof *dst->view_tmp);
    dst->view_count = source->cache_count;
    dst->view_cap = source->count + 1;
    publish_query_cache(dst, source);
}

static void columns_rebuild_views(afe_pane *p, afe_sort_key sort, bool desc, const char *query,
                                  bool hidden, const afe_filter *filter) {
    if (p->view != AFE_VIEW_COLUMNS) return;
    for (int i = 0; i < p->col_count; i++)
        afe_dir_rebuild_view(&p->cols[i].dir, sort, desc, query, hidden, filter);
}

static bool columns_need_background(const afe_pane *p) {
    /* 左栏是静态快照，但排序/筛选变化时也得重排；大栏和当前目录一起交给后台。 */
    if (p->view != AFE_VIEW_COLUMNS) return false;
    for (int i = 0; i < p->col_count; i++)
        if (p->cols[i].dir.count >= BACKGROUND_THRESHOLD) return true;
    return false;
}

static void index_request_free(index_request *r) {
    for (int i = 0; i < r->col_count; i++) afe_dir_free(&r->cols[i]);
    afe_dir_free(&r->dir);
    free(r);
}

static void index_work(afe_job *j) {
    index_request *r = j->user;
    if (afe_job_cancelled(j)) return;
    if (!afe_dir_rebuild_cancelable(&r->dir, r->sort, r->desc, r->query, r->hidden, &r->filter, &j->cancel))
        return;
    for (int i = 0; i < r->col_count; i++) {
        if (afe_job_cancelled(j)) return;
        if (!afe_dir_rebuild_cancelable(&r->cols[i], r->sort, r->desc, r->query, r->hidden, &r->filter, &j->cancel))
            return;
    }
}

static void index_done(afe_job *j) {
    index_request *r = j->user;
    afe_pane *p = afe_pane_by_uid(r->app, r->uid);
    if (p && p->index_job == j) {
        p->index_job = NULL;
        if (p->load_gen == r->gen && !afe_job_cancelled(j)) {
            free(p->dir.view);
            free(p->dir.view_tmp);
            free(p->dir.row_of);
            p->dir.view = r->dir.view;
            p->dir.view_tmp = r->dir.view_tmp;
            p->dir.row_of = r->dir.row_of;
            p->dir.view_count = r->dir.view_count;
            p->dir.view_cap = r->dir.view_cap;
            p->dir.view_revision = r->dir.view_revision;
            publish_query_cache(&p->dir, &r->dir);
            r->dir.view = r->dir.view_tmp = NULL;
            r->dir.row_of = NULL;
            p->ctx_row = -1;
            p->scroll_to_cursor = true;
            fix_cursor(p);
            if (p->view == AFE_VIEW_COLUMNS) {
                int n = r->col_count < p->col_count ? r->col_count : p->col_count;
                for (int i = 0; i < n; i++) {
                    afe_dir *dst = &p->cols[i].dir;
                    afe_dir *src = &r->cols[i];
                    /* 路径和条目快照都对得上才发布，等待期间栏位变了就放弃这一栏。 */
                    if (strcmp(dst->path, src->path) || dst->items != src->items) continue;
                    free(dst->view);
                    free(dst->view_tmp);
                    free(dst->row_of);
                    dst->view = src->view;
                    dst->view_tmp = src->view_tmp;
                    dst->row_of = src->row_of;
                    dst->view_count = src->view_count;
                    dst->view_cap = src->view_cap;
                    dst->view_revision = src->view_revision;
                    publish_query_cache(dst, src);
                    src->view = src->view_tmp = NULL;
                    src->row_of = NULL;
                }
            }
        }
    }
    index_request_free(r);
}

static void index_submit(afe_app *a, afe_pane *p) {
    index_request *r = xmalloc(sizeof *r);
    *r = (index_request){ .app = a, .uid = p->uid, .gen = p->load_gen, .sort = p->sort,
                          .desc = p->sort_desc, .hidden = p->show_hidden, .filter = p->filter };
    snprintf(r->query, sizeof r->query, "%s", p->query);
    share_cached_entries(&r->dir, &p->dir);
    if (p->view == AFE_VIEW_COLUMNS) {
        r->col_count = p->col_count;
        for (int i = 0; i < r->col_count; i++)
            afe_dir_share_entries(&r->cols[i], &p->cols[i].dir);
    }
    p->index_job = afe_job_run(a, AFE_JOB_INDEX, index_work, index_done, r, "更新目录视图");
    if (!p->index_job) {
        index_request_free(r);
        afe_note(a, "无法更新目录视图，请稍后重试", CUI_TONE_WARNING);
    } else {
        afe_job_set_detail(p->index_job, p->dir.path);
        afe_job_set_target(p->index_job, p->uid, p->dir.path);
    }
}

void afe_pane_rebuild(afe_app *a, afe_pane *p) {
    afe_job_detach(&p->index_job);
    p->index_due = 0;
    if (p->dir.count < BACKGROUND_THRESHOLD && !columns_need_background(p)) {
        afe_dir_rebuild_view(&p->dir, p->sort, p->sort_desc, p->query, p->show_hidden, &p->filter);
        columns_rebuild_views(p, p->sort, p->sort_desc, p->query, p->show_hidden, &p->filter);
        fix_cursor(p);
        return;
    }
    index_submit(a, p);
}

void afe_pane_rebuild_background(afe_app *a, afe_pane *p) {
    afe_job_detach(&p->index_job);
    p->index_due = 0;
    index_submit(a, p);
}

void afe_set_query(afe_app *a, const char *q) {
    afe_pane *p = afe_active(a);
    if (q != p->query) snprintf(p->query, sizeof p->query, "%s", q ? q : "");
    if (p->dir.count < BACKGROUND_THRESHOLD && !columns_need_background(p)) { afe_pane_rebuild(a, p); return; }
    afe_job_detach(&p->index_job);
    p->index_due = afe_now_ms() + SEARCH_DELAY_MS;
    if (a->ui) cui_request_wakeup(a->ui, SEARCH_DELAY_MS / 1000.0f);
}

void afe_pane_rebuild_uid(afe_app *a, uint64_t uid) {
    afe_pane *p = afe_pane_by_uid(a, uid);
    if (p) afe_pane_rebuild(a, p);
}

void afe_index_tick(afe_app *a) {
    for (int i = 0; i < a->browser.count; i++) {
        afe_pane *p = &a->browser.tabs[i];
        if (!p->index_due) continue;
        double left = p->index_due - afe_now_ms();
        if (left > 0) { if (a->ui) cui_request_wakeup(a->ui, (float)(left / 1000)); }
        else afe_pane_rebuild(a, p);
    }
}
