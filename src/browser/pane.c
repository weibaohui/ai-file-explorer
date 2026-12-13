#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"
#include <sys/stat.h>

/* ------------------------------------------------------------------ */
/* 读目录：小目录当场读完，大目录转后台线程                            */
/* ------------------------------------------------------------------ */

void afe_pane_refresh_title(afe_pane *p, int index) {
    const char *last = afe_path_last(p->dir.path);
    snprintf(p->title, sizeof p->title, "%s##%d", strcmp(last, "/") ? last : "Macintosh HD", index);
}

void afe_pane_rebuild(afe_pane *p) {
    afe_dir_rebuild_view(&p->dir, p->sort, p->sort_desc, p->query, p->show_hidden, &p->filter);
    /* 光标被过滤掉了就落回第一行 */
    if (p->sel.cursor >= 0 && afe_view_row_of_item(&p->dir, p->sel.cursor) < 0)
        p->sel.cursor = p->dir.view_count ? p->dir.view[0] : -1;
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

typedef struct afe_load_req {
    afe_app *a;
    uint64_t pane_uid, gen;        /* 结果属于哪个页签的哪一次读取 */
    afe_dir dir;                   /* 工作线程填好的目录 */
    afe_sort_key sort;  bool desc; /* 发起时的视图参数：等的时候用户可能改了排序或过滤 */
    char query[128];  bool show_hidden;
    afe_filter filter;
    unsigned filter_revision;
    afe_name_list select;          /* 读完要恢复或改选的名字 */
} afe_load_req;

static void load_work(afe_job *j) {
    afe_load_req *r = j->user;
    if (afe_dir_load_cancelable(&r->dir, r->dir.path, -1.0, &j->cancel) == AFE_LOAD_OK)
        afe_dir_rebuild_cancelable(&r->dir, r->sort, r->desc, r->query, r->show_hidden, &r->filter, &j->cancel);
}

static void photo_dims_alloc(afe_pane *p);    /* 照片视图的尺寸数组按条目数分配（定义在 pane_free 旁边） */

/* 不论同步或后台读取，都要完成相同的状态切换。新目录可能已取代尚未返回的旧请求。 */
static void finish_load(afe_app *a, afe_pane *p, int index, afe_name_list *select, bool rebuild) {
    p->loading = false;
    afe_selection_reset(p);
    photo_dims_alloc(p);
    if (rebuild) afe_pane_rebuild(p);
    afe_selection_restore_names(p, select);
    afe_pane_refresh_title(p, index);
    load_notes(a, p);
}

static void load_done(afe_job *j) {
    afe_load_req *r = j->user;
    afe_app *a = r->a;
    afe_pane *p = afe_pane_by_uid(a, r->pane_uid);
    bool current = p && p->load_job == j && p->load_gen == r->gen;
    if (current) {
        p->load_job = NULL;
        p->loading = false;
    }
    if (current && !afe_job_cancelled(j)) {
        afe_dir_free(&p->dir);
        p->dir = r->dir;
        memset(&r->dir, 0, sizeof r->dir);         /* 目录的所有权交给了页签 */
        /* 等待期间用户改过排序或过滤：按现在的设置重排一遍 */
        bool changed = p->sort != r->sort || p->sort_desc != r->desc || p->show_hidden != r->show_hidden ||
                       strcmp(p->query, r->query) || p->filter_revision != r->filter_revision;
        finish_load(a, p, afe_pane_index(a, p), &r->select, changed);
    }
    afe_dir_free(&r->dir);
    afe_names_free(&r->select);
    free(r);
}

/* 同步读取超了预算：页签先清空，目录交给后台线程从头读，读完再回来装上 */
static void load_async(afe_app *a, afe_pane *p, afe_name_list *select) {
    afe_load_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    r->a = a;
    r->pane_uid = p->uid;
    r->gen = p->load_gen;
    snprintf(r->dir.path, sizeof r->dir.path, "%s", p->dir.path);
    r->sort = p->sort;
    r->desc = p->sort_desc;
    r->show_hidden = p->show_hidden;
    r->filter = p->filter;
    r->filter_revision = p->filter_revision;
    snprintf(r->query, sizeof r->query, "%s", p->query);
    if (select) r->select = *select;              /* 名单的内存从这里起归读取流程所有 */

    p->loading = true;
    afe_selection_reset(p);
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在读取 %s", afe_path_last(p->dir.path));
    p->load_job = afe_job_run(a, AFE_JOB_LOAD, load_work, load_done, r, title);
}

/* 读一个目录进页签。select 为 NULL 时清空选中项（去别的地方）；
 * 不为 NULL 时读完按名字恢复或改选（留在原地刷新），内存由本函数接管 */
static void pane_load(afe_app *a, afe_pane *p, const char *path, int index, afe_name_list *select) {
    bool moved = strcmp(p->dir.path, path) != 0;  /* 换了文件夹：开着的标签页要重新存盘 */
    if (moved) {
        p->view = afe_folder_view_get(a, path);
        p->filter = (afe_filter){0};
        p->filter_revision++;
    }
    afe_job_detach(&p->load_job);
    p->ctx_row = -1;
    p->scroll_to_cursor = false;
    p->load_gen++;
    afe_thumb_queue_clear(a);                     /* 换了文件夹：排着还没解的缩略图不要了 */
    afe_load_status st = afe_dir_load(&p->dir, path, AFE_SYNC_BUDGET_MS);
    if (st == AFE_LOAD_SLOW) load_async(a, p, select);
    else finish_load(a, p, index, select, true);
    a->browser.session_dirty |= moved;
}

static void afe_pane_init(afe_pane *p, const char *path, int index) {
    memset(p, 0, sizeof *p);
    p->sort = AFE_SORT_NAME;
    p->view = AFE_VIEW_LIST;
    p->ctx_row = -1;
    p->sel.cursor = p->sel.anchor = -1;
    p->grid_cols = 1;
    p->page_rows = 20;
    snprintf(p->dir.path, sizeof p->dir.path, "%s", path && *path ? path : "/");
    afe_pane_refresh_title(p, index);
}

void afe_pane_free(afe_pane *p) {
    afe_job_detach(&p->load_job);
    p->loading = false;
    afe_dir_free(&p->dir);
    free(p->sel.flags);
    p->sel.flags = NULL;
    p->sel.cap = 0;
    free(p->photo_w);
    free(p->photo_h);
    p->photo_w = p->photo_h = NULL;
    p->photo_dims_n = 0;
}

/* 照片视图的尺寸数组按条目数分配（读目录后调；里面的值从 0 起，后台扫出来再填） */
static void photo_dims_alloc(afe_pane *p) {
    if (p->photo_dims_n == p->dir.count) return;
    free(p->photo_w);
    free(p->photo_h);
    p->photo_w = p->dir.count ? calloc((size_t)p->dir.count, sizeof *p->photo_w) : NULL;
    p->photo_h = p->dir.count ? calloc((size_t)p->dir.count, sizeof *p->photo_h) : NULL;
    p->photo_dims_n = p->dir.count;
}

/* 新建一个页签：发一个稳定身份，读入目录，压入历史。select：读完要选中的名字（可以为 NULL） */
void afe_pane_create(afe_app *a, afe_pane *p, const char *path, afe_name_list *select, bool show_hidden) {
    int index = afe_pane_index(a, p);
    afe_pane_init(p, path, index);
    p->view = afe_folder_view_get(a, path);
    p->uid = ++a->browser.next_uid;
    p->show_hidden = show_hidden;
    pane_load(a, p, p->dir.path, index, select);
    afe_hist_push(p, p->dir.path);
}

void afe_pane_create_async(afe_app *a, afe_pane *p, const char *path) {
    afe_pane_init(p, path, afe_pane_index(a, p));
    p->view = afe_folder_view_get(a, path);
    p->uid = ++a->browser.next_uid;
    p->load_gen++;
    load_async(a, p, NULL);                     /* 页签先写着"正在读取" */
    afe_hist_push(p, p->dir.path);
}

/* ------------------------------------------------------------------ */
/* 导航                                                                */
/* ------------------------------------------------------------------ */

void afe_go(afe_app *a, const char *path, bool push_history) {
    afe_pane *p = afe_active(a);
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    struct stat st;
    if (stat(norm, &st) != 0 || !S_ISDIR(st.st_mode)) {
        char msg[AFE_PATH_MAX + 64];
        snprintf(msg, sizeof msg, "不是文件夹：%s", norm);
        afe_note(a, msg, CUI_TONE_WARNING);
        return;
    }
    /* 锁定的标签页不离开自己的文件夹：要去的地方在它右边新开一个标签页 */
    if (p->locked && strcmp(norm, p->dir.path) != 0) { afe_tab_insert(a, norm, a->browser.active + 1); return; }
    pane_load(a, p, norm, a->browser.active, NULL);
    if (push_history) afe_hist_push(p, p->dir.path);
}

void afe_back(afe_app *a) {
    afe_pane *p = afe_active(a);
    char path[AFE_PATH_MAX];
    if (afe_hist_back(p, path, sizeof path)) afe_go(a, path, false);
}

void afe_forward(afe_app *a) {
    afe_pane *p = afe_active(a);
    char path[AFE_PATH_MAX];
    if (afe_hist_forward(p, path, sizeof path)) afe_go(a, path, false);
}

void afe_up(afe_app *a) {
    afe_pane *p = afe_active(a);
    char parent[AFE_PATH_MAX];
    if (afe_path_parent(p->dir.path, parent, sizeof parent)) afe_go(a, parent, true);
}

void afe_pane_reload(afe_app *a, afe_pane *p, int index, afe_name_list *select) {
    afe_name_list keep;
    if (!select) { afe_selection_capture(&keep, p); select = &keep; }
    pane_load(a, p, p->dir.path, index, select);
}

void afe_reload(afe_app *a) { afe_pane_reload(a, afe_active(a), a->browser.active, NULL); }

void afe_reload_select(afe_app *a, const char *name) {
    afe_name_list l;
    memset(&l, 0, sizeof l);
    afe_names_add(&l, name);
    l.last_row = 0;
    if (l.count) l.cursor = xstrdup(l.names[0]);
    afe_pane_reload(a, afe_active(a), a->browser.active, &l);
}

void afe_pane_reload_uid(afe_app *a, uint64_t uid) {
    afe_pane *p = afe_pane_by_uid(a, uid);
    if (p) afe_pane_reload(a, p, afe_pane_index(a, p), NULL);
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
        tab->view = v;
        tab->scroll_to_cursor = true;
    }
    afe_folder_view_save(a, p->dir.path, v);
}

void afe_toggle_hidden(afe_app *a) {
    afe_pane *p = afe_active(a);
    p->show_hidden = !p->show_hidden;
    afe_pane_rebuild(p);
}

void afe_set_sort(afe_app *a, afe_sort_key key) {
    afe_pane *p = afe_active(a);
    p->sort = key;
    p->sort_desc = false;
    afe_pane_rebuild(p);
}

void afe_sort_click(afe_app *a, afe_sort_key key) {
    afe_pane *p = afe_active(a);
    if (p->sort == key) p->sort_desc = !p->sort_desc;
    else { p->sort = key; p->sort_desc = false; }
    afe_pane_rebuild(p);
    p->scroll_to_cursor = true;
}

void afe_set_query(afe_app *a, const char *q) {
    afe_pane *p = afe_active(a);
    if (q != p->query) snprintf(p->query, sizeof p->query, "%s", q ? q : "");
    afe_pane_rebuild(p);
}

void afe_set_filter(afe_app *a, const afe_filter *filter) {
    afe_pane *p = afe_active(a);
    p->filter = *filter;
    p->filter_revision++;
    afe_selection_reset(p);
    p->last_click_item = -1;
    afe_pane_rebuild(p);
}

void afe_refresh_view(afe_app *a) {
    afe_pane *p = afe_active(a);
    afe_pane_rebuild(p);
    p->scroll_to_cursor = true;
}


/* 卷已经被推出，锁定页签也必须离开，且不新增历史记录。 */
void afe_pane_leave_volume(afe_app *a, int index) {
    pane_load(a, &a->browser.tabs[index], "/", index, NULL);
}
