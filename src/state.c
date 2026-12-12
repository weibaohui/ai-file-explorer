/*
 * state.c —— 应用状态、动作、快捷键、根布局
 *
 * 约定：所有"改状态"的动作都走这里，UI 只负责把动作调起来。
 * 磁盘只在读目录时碰：小目录当场读完（有 8 ms 预算），大目录转后台线程；
 * 拷贝、移动、删除一律在后台任务里跑，做完由 afe_jobs_poll 在一帧的开头同步现场。
 * 所以界面线程上的任何动作都只花常数时间，不会卡住。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "ai/ai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <errno.h>

static void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p && n) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    return p;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

/* ------------------------------------------------------------------ */
/* 选择                                                                */
/* ------------------------------------------------------------------ */

static void sel_reserve(afe_sel *s, int n) {
    if (s->cap < n) {
        s->cap = n + 64;
        s->flags = realloc(s->flags, (size_t)s->cap * sizeof *s->flags);
        if (!s->flags && s->cap) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    }
}

static void sel_recount(afe_pane *p) {
    afe_sel *s = &p->sel;
    s->count = 0;
    s->bytes = 0;
    for (int i = 0; i < p->dir.count; i++) {
        if (!s->flags[i]) continue;
        s->count++;
        s->bytes += p->dir.items[i].size;
    }
}

static void sel_clear(afe_pane *p) {
    afe_sel *s = &p->sel;
    sel_reserve(s, p->dir.count);
    memset(s->flags, 0, (size_t)p->dir.count * sizeof *s->flags);
    s->cursor = s->anchor = -1;
    s->count = 0;
    s->bytes = 0;
}

void afe_clear_selection(afe_app *a) { sel_clear(afe_active(a)); }

void afe_select_only(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) { sel_clear(p); return; }
    sel_reserve(&p->sel, p->dir.count);
    memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    p->sel.flags[item] = true;
    p->sel.cursor = p->sel.anchor = item;
    sel_recount(p);
}

void afe_select_toggle(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) return;
    sel_reserve(&p->sel, p->dir.count);
    p->sel.flags[item] = !p->sel.flags[item];
    p->sel.cursor = p->sel.anchor = item;
    sel_recount(p);
}

void afe_select_range(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) return;
    int r1 = afe_view_row_of_item(&p->dir, item);
    int r0 = p->sel.anchor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.anchor) : r1;
    if (r0 < 0) r0 = r1;
    if (r1 < 0) return;
    if (r0 > r1) { int t = r0; r0 = r1; r1 = t; }
    sel_reserve(&p->sel, p->dir.count);
    memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    for (int r = r0; r <= r1; r++) p->sel.flags[p->dir.view[r]] = true;
    p->sel.cursor = item;
    sel_recount(p);
}

/* 左键点了一下某个项目（列表的一行、图标视图的一个格子，两个视图共用）：
 *   按着 ⌘ 或 ⌃ 点  加选，再点一下把它去掉（⌘ 是访达的规矩，⌃ 是 Windows 那边的，两个都认）
 *   按着 ⇧ 点      从原来选的那一项连选到点的这一项
 *   不按修饰键     只选它
 * 连着两下点的是同一个项目就是双击，打开它。加选的时候刚加上又点一下是把它去掉，不算双击。
 * ⌃ 点在 macOS 上通常算右键，native_mac.m 先把它截成了普通的左键，这里才收得到 */
void afe_click_item(cui_ctx *ui, afe_app *a, afe_pane *p, int item) {
    int mods = cui_key_mods(ui);
    bool toggle = (mods & (CUI_MOD_PRIMARY | CUI_MOD_CTRL)) != 0;
    double now = cui_time(ui);
    bool again = !toggle && p->last_click_item == item && now - p->last_click_t < 0.4;
    p->last_click_item = item;
    p->last_click_t = now;
    if (again) afe_defer_open_item(a, item);
    else if (toggle) afe_select_toggle(a, item);
    else if (mods & CUI_MOD_SHIFT) afe_select_range(a, item);
    else afe_select_only(a, item);
}

void afe_select_all(afe_app *a) {
    afe_pane *p = afe_active(a);
    sel_reserve(&p->sel, p->dir.count);
    memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    for (int r = 0; r < p->dir.view_count; r++) p->sel.flags[p->dir.view[r]] = true;
    p->sel.cursor = p->dir.view_count ? p->dir.view[p->dir.view_count - 1] : -1;
    p->sel.anchor = p->dir.view_count ? p->dir.view[0] : -1;
    sel_recount(p);
}

void afe_select_marquee(afe_app *a, const uint8_t *base, int first, int last, afe_view_hit_fn hit, void *user) {
    afe_pane *p = afe_active(a);
    sel_reserve(&p->sel, p->dir.count);
    if (base) memcpy(p->sel.flags, base, (size_t)p->dir.count * sizeof *p->sel.flags);
    else memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    p->sel.cursor = p->sel.anchor = -1;
    if (first < 0) first = 0;
    if (last > p->dir.view_count) last = p->dir.view_count;
    for (int r = first; r < last; r++) {
        if (!hit(r, user)) continue;
        int i = p->dir.view[r];
        p->sel.flags[i] = true;
        if (p->sel.cursor < 0) p->sel.cursor = i;
        p->sel.anchor = i;
    }
    sel_recount(p);
}

void afe_restore_selection(afe_app *a, afe_pane *p, const uint8_t *flags, int cursor, int anchor) {
    if (!flags) return;
    sel_reserve(&p->sel, p->dir.count);
    memcpy(p->sel.flags, flags, (size_t)p->dir.count * sizeof *p->sel.flags);
    p->sel.cursor = cursor < p->dir.count ? cursor : -1;
    p->sel.anchor = anchor < p->dir.count ? anchor : -1;
    sel_recount(p);
}

void afe_select_by_name(afe_app *a, const char *name) {
    afe_pane *p = afe_active(a);
    for (int i = 0; i < p->dir.count; i++) {
        if (!strcmp(afe_entry_name(&p->dir, i), name)) {
            afe_select_only(a, i);
            p->scroll_to_cursor = true;
            return;
        }
    }
}

void afe_cursor_to(afe_app *a, int item, bool extend) {
    if (extend) afe_select_range(a, item);
    else afe_select_only(a, item);
    afe_active(a)->scroll_to_cursor = true;
}

void afe_move_cursor(afe_app *a, int delta_rows, bool extend) {
    afe_pane *p = afe_active(a);
    int n = p->dir.view_count;
    if (n <= 0) return;
    int row = p->sel.cursor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
    int next;
    if (row < 0) next = delta_rows > 0 ? 0 : n - 1;
    else next = row + delta_rows;
    if (next < 0) next = 0;
    if (next >= n) next = n - 1;
    afe_cursor_to(a, p->dir.view[next], extend);
}

/* ------------------------------------------------------------------ */
/* 一组名字：刷新前记下选中项，刷新后按名字找回                         */
/* ------------------------------------------------------------------ */

void afe_names_add(afe_name_list *l, const char *name) {
    char **arr = realloc(l->names, (size_t)(l->count + 1) * sizeof *arr);
    if (!arr) return;
    l->names = arr;
    l->names[l->count++] = xstrdup(name);
}

void afe_names_free(afe_name_list *l) {
    if (!l) return;
    for (int i = 0; i < l->count; i++) free(l->names[i]);
    free(l->names);
    free(l->cursor);
    memset(l, 0, sizeof *l);
}

/* 记下现在选中的项目：按视图顺序的名字、最后一行的位置、光标所在的名字 */
static void names_capture(afe_name_list *l, const afe_pane *p) {
    memset(l, 0, sizeof *l);
    l->last_row = -1;
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (!p->sel.flags[i]) continue;
        afe_names_add(l, afe_entry_name(&p->dir, i));
        l->last_row = r;
    }
    if (p->sel.cursor >= 0 && p->sel.cursor < p->dir.count && p->sel.flags[p->sel.cursor])
        l->cursor = xstrdup(afe_entry_name(&p->dir, p->sel.cursor));
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* 读完目录后按名字找回选中项并释放 l。原来选的都没了（比如刚被删掉）就选中
 * 同一位置上的那一项，同访达。条目可能上十万，所以先把名字排好再二分查找 */
static void names_restore(afe_pane *p, afe_name_list *l) {
    if (!l) return;
    afe_dir *d = &p->dir;
    if (l->count > 0 && d->view_count > 0) {
        qsort(l->names, (size_t)l->count, sizeof *l->names, cmp_str);
        sel_reserve(&p->sel, d->count);
        int found = 0;
        for (int r = 0; r < d->view_count; r++) {
            int i = d->view[r];
            const char *name = afe_entry_name(d, i);
            if (bsearch(&name, l->names, (size_t)l->count, sizeof *l->names, cmp_str)) { p->sel.flags[i] = true; found++; }
        }
        if (!found) {
            int row = l->last_row >= 0 && l->last_row < d->view_count ? l->last_row : d->view_count - 1;
            p->sel.flags[d->view[row]] = true;
        }
        /* 光标：按名字找，找不到就落在第一个选中的上 */
        int cursor = -1;
        if (l->cursor) for (int i = 0; i < d->count && cursor < 0; i++)
            if (p->sel.flags[i] && !strcmp(afe_entry_name(d, i), l->cursor)) cursor = i;
        for (int r = 0; r < d->view_count && cursor < 0; r++) if (p->sel.flags[d->view[r]]) cursor = d->view[r];
        p->sel.cursor = p->sel.anchor = cursor;
        sel_recount(p);
        p->scroll_to_cursor = true;
    }
    afe_names_free(l);
}

/* ------------------------------------------------------------------ */
/* 读目录：小目录当场读完，大目录转后台线程                            */
/* ------------------------------------------------------------------ */

static void pane_refresh_title(afe_pane *p, int index) {
    const char *last = afe_path_last(p->dir.path);
    snprintf(p->title, sizeof p->title, "%s##%d", strcmp(last, "/") ? last : "Macintosh HD", index);
}

static void pane_rebuild(afe_pane *p) {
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
    afe_dir_load(&r->dir, r->dir.path, -1.0);
    if (!r->dir.err) afe_dir_rebuild_view(&r->dir, r->sort, r->desc, r->query, r->show_hidden, &r->filter);
}

static void photo_dims_alloc(afe_pane *p);    /* 照片视图的尺寸数组按条目数分配（定义在 pane_free 旁边） */

static void load_done(afe_job *j) {
    afe_load_req *r = j->user;
    afe_app *a = r->a;
    afe_pane *p = afe_pane_by_uid(a, r->pane_uid);
    if (p && p->loading && p->load_gen == r->gen) {
        afe_dir_free(&p->dir);
        p->dir = r->dir;
        memset(&r->dir, 0, sizeof r->dir);         /* 目录的所有权交给了页签 */
        p->loading = false;
        sel_clear(p);
        photo_dims_alloc(p);
        /* 等待期间用户改过排序或过滤：按现在的设置重排一遍 */
        if (p->sort != r->sort || p->sort_desc != r->desc || p->show_hidden != r->show_hidden ||
            strcmp(p->query, r->query) || p->filter_revision != r->filter_revision)
            pane_rebuild(p);
        names_restore(p, &r->select);
        pane_refresh_title(p, afe_pane_index(a, p));
        load_notes(a, p);
    }
    afe_dir_free(&r->dir);
    afe_names_free(&r->select);
    free(r);
    free(j);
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
    sel_clear(p);
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在读取 %s", afe_path_last(p->dir.path));
    afe_job *job = afe_job_run(a, load_work, load_done, r, title);
    job->kind = AFE_JOB_LOAD;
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
    p->ctx_row = -1;
    p->scroll_to_cursor = false;
    p->load_gen++;
    afe_thumb_queue_clear(a);                     /* 换了文件夹：排着还没解的缩略图不要了 */
    afe_load_status st = afe_dir_load(&p->dir, path, AFE_SYNC_BUDGET_MS);
    if (st == AFE_LOAD_SLOW) { load_async(a, p, select); a->session_dirty |= moved; return; }
    photo_dims_alloc(p);
    sel_clear(p);
    pane_rebuild(p);
    names_restore(p, select);
    pane_refresh_title(p, index);
    load_notes(a, p);
    a->session_dirty |= moved;
}

void afe_pane_init(afe_pane *p, const char *path, int index) {
    memset(p, 0, sizeof *p);
    p->sort = AFE_SORT_NAME;
    p->view = AFE_VIEW_LIST;
    p->ctx_row = -1;
    p->sel.cursor = p->sel.anchor = -1;
    p->grid_cols = 1;
    p->page_rows = 20;
    snprintf(p->dir.path, sizeof p->dir.path, "%s", path && *path ? path : "/");
    pane_refresh_title(p, index);
}

void afe_pane_free(afe_pane *p) {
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

afe_pane *afe_active(afe_app *a) { return &a->tabs[a->tab_active]; }

afe_pane *afe_pane_by_uid(afe_app *a, uint64_t uid) {
    for (int i = 0; i < a->tab_count; i++) if (a->tabs[i].uid == uid) return &a->tabs[i];
    return NULL;
}

int afe_pane_index(const afe_app *a, const afe_pane *p) { return (int)(p - a->tabs); }

/* 新建一个页签：发一个稳定身份，读入目录，压入历史。select：读完要选中的名字（可以为 NULL） */
static void pane_create(afe_app *a, afe_pane *p, const char *path, afe_name_list *select, bool show_hidden) {
    int index = afe_pane_index(a, p);
    afe_pane_init(p, path, index);
    p->view = afe_folder_view_get(a, path);
    p->uid = ++a->next_uid;
    p->show_hidden = show_hidden;
    pane_load(a, p, p->dir.path, index, select);
    afe_hist_push(p, p->dir.path);
}

void afe_pane_create_async(afe_app *a, afe_pane *p, const char *path) {
    afe_pane_init(p, path, afe_pane_index(a, p));
    p->view = afe_folder_view_get(a, path);
    p->uid = ++a->next_uid;
    p->load_gen++;
    load_async(a, p, NULL);                     /* 页签先写着"正在读取" */
    afe_hist_push(p, p->dir.path);
}

/* 启动时要打开的那个文件夹：已经开着（上次的标签页里有它）就切过去，不然开在最后 */
static void open_start_tab(afe_app *a, const char *path) {
    for (int i = 0; i < a->tab_count; i++)
        if (!strcmp(a->tabs[i].dir.path, path)) { a->tab_active = i; return; }
    if (a->tab_count >= AFE_MAX_TABS) {
        char msg[96];
        snprintf(msg, sizeof msg, "标签页已满（最多 %d 个），没地方再打开 %s", AFE_MAX_TABS, afe_path_last(path));
        afe_note(a, msg, CUI_TONE_WARNING);
        return;
    }
    int at = a->tab_count;
    a->tab_count++;
    a->tab_active = at;
    pane_create(a, &a->tabs[at], path, NULL, false);
    a->session_dirty = true;
}

void afe_app_init(afe_app *a, const char *start_path) {
    memset(a, 0, sizeof *a);
    char start[AFE_PATH_MAX];
    afe_path_normalize(start_path && *start_path ? start_path : getenv("HOME"), start, sizeof start);
    struct stat st;
    if (stat(start, &st) != 0 || !S_ISDIR(st.st_mode)) snprintf(start, sizeof start, "/");

    afe_user_data_upgrade();          /* 存放的位置换过：先把旧位置的文件挪过来，再去读 */
    afe_settings_load(a);             /* 上次的设置；没有的那几项按默认值 */
    afe_theme_palette_load(a);
    a->sidebar_hidden = !strcmp(afe_settings_get(a, "sidebar_hidden"), "1");
    a->thumb_size = afe_settings_thumb_size(a);
    a->photo_size = afe_settings_photo_size(a);
    afe_ai_init(a);                   /* AI 文件管理（不带 AI 的构建里什么都不做）*/
    a->show_perf = strcmp(afe_settings_get(a, "show_perf"), "0") != 0;
    a->self_cpu = -1.0f;             /* 小窗里的 CPU 占用还没量过（量满一个整秒才有数）*/
    a->tab_menu = -1;
    a->tab_color_uid = 0;
    a->tab_color_open = false;
    a->ow.sel = -1;                 /* 设置框里打开方式的下拉框：还没选 */
    a->ow.last_count = -1;
    afe_places_rebuild(a);
    afe_folder_views_load(a);
    afe_bookmarks_load(a);           /* 上次拖到侧栏里的文件夹 */

    /* 上次开着的标签页原样恢复。启动时指定了要打开哪个文件夹的话，再在后面给它开一个
     * （和访达一样：原来开着的都留着，不然从终端打开一次，上次的标签页就被冲掉了）*/
    if (afe_session_restore_on(a)) afe_session_restore(a);
    if (start_path && !*start_path) start_path = NULL;
    if (!start_path && a->tab_count > 0) return;   /* 没指定文件夹，上次的标签页就是全部 */
    open_start_tab(a, start);
}

void afe_app_free(afe_app *a) {
    afe_watch_release(a);            /* 文件监听先停：别在收尾的时候还回调进来 */
    afe_session_flush(a);            /* 退出之前把开着的标签页记下来 */
    for (int i = 0; i < a->tab_count; i++) afe_pane_free(&a->tabs[i]);
    a->tab_count = 0;
    afe_folder_views_free(a);
    afe_clip_clear(a);
    afe_marquee_abort(a);            /* 拖到一半就退出：记下的那份选择放掉 */
    afe_openwith_release(a);         /* 问回来的应用列表 */
    afe_props_release(a);            /* 属性面板的后台任务 */
    afe_bmgr_release(a);             /* 收藏夹管理窗口里还在看的那个后台任务 */
    afe_ai_release(a);               /* AI：正在跑的请求、任务 */
}

/* ------------------------------------------------------------------ */
/* 侧栏的「个人收藏」                                                  */
/* ------------------------------------------------------------------ */

const afe_favorite afe_favorites[] = {
    {"home",         "个人",     "",             CUI_ICON_HOUSE},
    {"desktop",      "桌面",     "/Desktop",     CUI_ICON_MONITOR},
    {"documents",    "文稿",     "/Documents",   CUI_ICON_FILE_TEXT},
    {"downloads",    "下载",     "/Downloads",   CUI_ICON_DOWNLOAD},
    {"applications", "应用程序", "/Applications", CUI_ICON_PACKAGE},
    {"pictures",     "图片",     "/Pictures",    CUI_ICON_IMAGE},
    {"music",        "音乐",     "/Music",       CUI_ICON_MUSIC},
    {"movies",       "影片",     "/Movies",      CUI_ICON_VIDEO},
};
const int afe_favorite_count = (int)(sizeof afe_favorites / sizeof *afe_favorites);

#define PLACES_KEY "places_hidden"   /* 设置里：个人收藏中不在侧栏显示的那几项，逗号分隔；没有这一项就全显示 */

/* 第 index 项的文件夹：在不在；在的话把路径写出来 */
static bool favorite_path(int index, char *path, size_t cap) {
    const afe_favorite *f = &afe_favorites[index];
    const char *home = getenv("HOME");
    if (cap) path[0] = 0;
    if (!home) return false;
    if (f->rel[0]) snprintf(path, cap, "%s%s", home, f->rel);
    else snprintf(path, cap, "%s", home);
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* 隐藏名单（逗号分隔的 id）里有没有它。分隔符认半角逗号、全角逗号和空白：这个文件是给人手动改的 */
static bool hidden_list_has(const char *list, const char *id) {
    size_t n = strlen(id);
    for (const char *s = list; *s; ) {
        while (*s == ' ' || *s == '\t' || *s == ',' || !strncmp(s, "，", 3)) s += !strncmp(s, "，", 3) ? 3 : 1;
        if (!*s) break;
        const char *e = s;
        while (*e && *e != ' ' && *e != '\t' && *e != ',' && strncmp(e, "，", 3)) e++;
        if ((size_t)(e - s) == n && !strncmp(s, id, n)) return true;
        s = e;
    }
    return false;
}

static bool place_hidden(const afe_app *a, int index) {
    return hidden_list_has(afe_settings_get(a, PLACES_KEY), afe_favorites[index].id);
}

bool afe_favorite_shown(const afe_app *a, int index) {
    return index >= 0 && index < afe_favorite_count && (a->favorite_exists & (1u << index)) != 0 && !place_hidden(a, index);
}

void afe_set_place_hidden(afe_app *a, int index, bool hidden) {
    if (index < 0 || index >= afe_favorite_count) return;
    /* 名单整个重写：这一项按新说的，别的保持原样（包括这个机器上已经没有的那些项）。
     * 一项都不隐藏时是空名单，等于把这一项设置删掉 */
    char list[AFE_SET_VALUE_MAX];
    size_t used = 0;
    list[0] = 0;
    for (int i = 0; i < afe_favorite_count; i++) {
        bool h = i == index ? hidden : place_hidden(a, i);
        if (!h) continue;
        int w = snprintf(list + used, sizeof list - used, "%s%s", used ? "," : "", afe_favorites[i].id);
        if (w < 0 || (size_t)w >= sizeof list - used) break;
        used += (size_t)w;
    }
    if (afe_settings_set(a, PLACES_KEY, list)) afe_places_rebuild(a);
}

void afe_places_rebuild(afe_app *a) {
    a->favorite_exists = 0;
    a->place_count = 0;
    for (int i = 0; i < afe_favorite_count && a->place_count < 32; i++) {
        char path[AFE_PATH_MAX];
        if (!favorite_path(i, path, sizeof path)) continue;   /* 这个机器上没有这个文件夹 */
        a->favorite_exists |= 1u << i;
        if (place_hidden(a, i)) continue;                     /* 设置里关掉了 */
        afe_place *pl = &a->places[a->place_count++];
        snprintf(pl->label, sizeof pl->label, "%s", afe_favorites[i].label);
        snprintf(pl->path, sizeof pl->path, "%s", path);
        pl->icon = afe_favorites[i].icon;
        pl->is_volume = false;
    }
    /* 根目录与挂载卷 */
    if (a->place_count < 48) {
        afe_place *pl = &a->places[a->place_count++];
        snprintf(pl->label, sizeof pl->label, "Macintosh HD");
        snprintf(pl->path, sizeof pl->path, "/");
        pl->icon = CUI_ICON_SERVER;
        pl->is_volume = true;
    }
    /* /Volumes 下的外置卷 */
    a->place_count += afe_list_volumes(a->places + a->place_count, 48 - a->place_count);
}

/* ------------------------------------------------------------------ */
/* 侧栏卷的推出                                                        */
/* ------------------------------------------------------------------ */

/* 卸载并弹出是一个可能卡住一两秒的系统调用（卷上有文件在用还要先问用户），放到后台任务里做。
 * 完事：开在这个卷上的页签挪回本地磁盘，位置列表重读一遍，提示条报结果 */
typedef struct {
    afe_app *a;
    char path[AFE_PATH_MAX];          /* 要推出的卷，比如 /Volumes/安装盘 */
    char label[AFE_NAME_MAX];         /* 卷名：提示条里报给用户 */
    char err[256];                    /* 推不出来时系统给的原因 */
    bool ok;
} afe_eject_req;

static void eject_work(afe_job *j) {
    afe_eject_req *r = j->user;
    if (!afe_job_cancelled(j)) r->ok = afe_native_eject_volume(r->path, r->err, sizeof r->err);
}

/* 这个路径在卷上吗（就是这个卷自己，或在它的下层） */
static bool path_on_volume(const char *path, const char *volume) {
    size_t n = strlen(volume);
    if (!strcmp(path, volume)) return true;
    return strncmp(path, volume, n) == 0 && path[n] == '/';
}

static void eject_done(afe_job *j) {
    afe_eject_req *r = j->user;
    afe_app *a = r->a;
    a->volume_ejecting = false;
    a->volume_eject_job = NULL;
    if (r->ok) {
        char msg[AFE_NAME_MAX + 32];
        snprintf(msg, sizeof msg, "已推出：%s", r->label);
        afe_note(a, msg, CUI_TONE_SUCCESS);
        for (int i = 0; i < a->tab_count; i++)          /* 开在这个卷上的页签：挪回本地磁盘 */
            if (path_on_volume(a->tabs[i].dir.path, r->path))
                pane_load(a, &a->tabs[i], "/", i, NULL);
    } else {
        afe_note(a, r->err[0] ? r->err : "推不出来：卷还在被使用", CUI_TONE_WARNING);
    }
    afe_places_rebuild(a);                              /* 侧栏的「位置」重读一遍：卷走了就不列了 */
    free(r);
    free(j);
}

void afe_volume_eject(afe_app *a, const char *path) {
    if (!path || !*path || a->volume_ejecting) return;  /* 已经有一个在推：先不接第二次 */
    if (!strcmp(path, "/")) return;                     /* 本地磁盘推不得，本来也不给按钮 */
    afe_eject_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    snprintf(r->path, sizeof r->path, "%s", path);
    for (int i = 0; i < a->place_count; i++)            /* 卷名从位置列表上抄：提示条里报给用户 */
        if (a->places[i].is_volume && !strcmp(a->places[i].path, path)) {
            snprintf(r->label, sizeof r->label, "%s", a->places[i].label);
            break;
        }
    if (!r->label[0]) snprintf(r->label, sizeof r->label, "%s", afe_path_last(path));
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在推出 %s", r->label);
    a->volume_eject_job = afe_job_run(a, eject_work, eject_done, r, title);
    a->volume_ejecting = true;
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
    if (p->locked && strcmp(norm, p->dir.path) != 0) { afe_tab_insert(a, norm, a->tab_active + 1); return; }
    pane_load(a, p, norm, a->tab_active, NULL);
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
    if (!select) { names_capture(&keep, p); select = &keep; }
    pane_load(a, p, p->dir.path, index, select);
}

void afe_reload(afe_app *a) { afe_pane_reload(a, afe_active(a), a->tab_active, NULL); }

void afe_reload_select(afe_app *a, const char *name) {
    afe_name_list l;
    memset(&l, 0, sizeof l);
    afe_names_add(&l, name);
    l.last_row = 0;
    if (l.count) l.cursor = xstrdup(l.names[0]);
    afe_pane_reload(a, afe_active(a), a->tab_active, &l);
}

void afe_pane_reload_uid(afe_app *a, uint64_t uid) {
    afe_pane *p = afe_pane_by_uid(a, uid);
    if (p) afe_pane_reload(a, p, afe_pane_index(a, p), NULL);
}

void afe_open_item(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) return;
    char full[AFE_PATH_MAX];
    afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, item));
    afe_open_path(a, full);
}

void afe_open_selected(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) return;
    if (p->sel.count == 1) { afe_open_item(a, p->sel.cursor); return; }
    /* 选了好几项（视图顺序）：文件交给应用打开——设过打开方式的按各自的规则，其余的交给系统默认的，
     * 用同一个应用的几项合成一条命令（编辑器一次就把它们都打开）；文件夹各开一个标签页——第一个开在
     * 当前标签页里，其余的开在它右边。路径要先收下来：一进文件夹，这里的目录就换了。
     * 打开失败由那条后台任务用提示条说，这里不用等 */
    static char dirs[AFE_MAX_TABS][AFE_PATH_MAX];
    static char files[AFE_OPEN_MAX][AFE_PATH_MAX];
    static const char *apps[AFE_OPEN_MAX];
    static bool done[AFE_OPEN_MAX];
    int nd = 0, nf = 0, skipped = 0;
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (!p->sel.flags[i]) continue;
        const char *name = afe_entry_name(&p->dir, i);
        if (p->dir.items[i].is_dir) {
            if (nd < AFE_MAX_TABS) afe_path_join(dirs[nd++], AFE_PATH_MAX, p->dir.path, name);
        } else if (nf < AFE_OPEN_MAX) {
            char ext[40];
            apps[nf] = afe_open_ext(name, ext, sizeof ext) ? afe_open_rule(a, ext) : NULL;
            done[nf] = false;
            afe_path_join(files[nf++], AFE_PATH_MAX, p->dir.path, name);
        } else {
            skipped++;
        }
    }
    for (int i = 0; i < nf; i++) {                 /* 同一个应用的从前往后各合成一条命令 */
        if (done[i]) continue;
        const char *list[AFE_OPEN_MAX];
        int n = 0;
        for (int j = i; j < nf; j++) {
            bool same = apps[j] == apps[i] || (apps[j] && apps[i] && !strcmp(apps[j], apps[i]));
            if (!same) continue;
            list[n++] = files[j];
            done[j] = true;
        }
        afe_open_with(a, apps[i], list, n);
    }
    for (int k = 0; k < nd; k++) {
        if (k == 0) afe_open_path(a, dirs[k]);
        else if (afe_tab_insert(a, dirs[k], a->tab_active + k) < 0) break;
    }
    if (skipped) {
        char msg[160];
        snprintf(msg, sizeof msg, "一次最多打开 %d 个文件，其余 %d 个没有打开", AFE_OPEN_MAX, skipped);
        afe_note(a, msg, CUI_TONE_WARNING);
    }
}

void afe_open_path(afe_app *a, const char *path) {
    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) { afe_go(a, path, true); return; }
    /* 文件：这种扩展名设过打开方式（设置里 open.<扩展名>）就用那个应用，没设过交给系统默认的 */
    char ext[40];
    const char *rule = afe_open_ext(afe_path_last(path), ext, sizeof ext) ? afe_open_rule(a, ext) : NULL;
    afe_open_with(a, rule, &path, 1);
}

/* ------------------------------------------------------------------ */
/* 视图、排序、过滤                                                    */
/* ------------------------------------------------------------------ */

void afe_set_view(afe_app *a, afe_view_mode v) {
    afe_pane *p = afe_active(a);
    if (p->view == v) return;
    for (int i = 0; i < a->tab_count; i++) {
        afe_pane *tab = &a->tabs[i];
        if (strcmp(tab->dir.path, p->dir.path)) continue;
        tab->view = v;
        tab->scroll_to_cursor = true;
    }
    afe_folder_view_save(a, p->dir.path, v);
}

void afe_toggle_hidden(afe_app *a) {
    afe_pane *p = afe_active(a);
    p->show_hidden = !p->show_hidden;
    pane_rebuild(p);
}

void afe_set_sort(afe_app *a, afe_sort_key key) {
    afe_pane *p = afe_active(a);
    p->sort = key;
    p->sort_desc = false;
    pane_rebuild(p);
}

void afe_sort_click(afe_app *a, afe_sort_key key) {
    afe_pane *p = afe_active(a);
    if (p->sort == key) p->sort_desc = !p->sort_desc;
    else { p->sort = key; p->sort_desc = false; }
    pane_rebuild(p);
    p->scroll_to_cursor = true;
}

void afe_set_query(afe_app *a, const char *q) {
    afe_pane *p = afe_active(a);
    if (q != p->query) snprintf(p->query, sizeof p->query, "%s", q ? q : "");
    pane_rebuild(p);
}

void afe_set_filter(afe_app *a, const afe_filter *filter) {
    afe_pane *p = afe_active(a);
    p->filter = *filter;
    p->filter_revision++;
    sel_clear(p);
    p->last_click_item = -1;
    pane_rebuild(p);
}

/* ------------------------------------------------------------------ */
/* 标签页                                                              */
/* ------------------------------------------------------------------ */

static int tab_insert(afe_app *a, const char *path, int at, afe_name_list *select, bool show_hidden);

int afe_tab_insert(afe_app *a, const char *path, int at) { return tab_insert(a, path, at, NULL, false); }

/* 同 afe_tab_insert，另外可以指定读完以后选中的名字（内存交给这里）和新标签页要不要显示隐藏文件 */
static int tab_insert(afe_app *a, const char *path, int at, afe_name_list *select, bool show_hidden) {
    if (a->tab_count >= AFE_MAX_TABS) {
        char msg[64];
        snprintf(msg, sizeof msg, "标签页已满（最多 %d 个）", AFE_MAX_TABS);
        afe_note(a, msg, CUI_TONE_WARNING);
        return -1;
    }
    if (at < 0) at = 0;
    if (at > a->tab_count) at = a->tab_count;
    for (int i = a->tab_count; i > at; i--) a->tabs[i] = a->tabs[i - 1];   /* 后面的往后挪一格 */
    a->tab_count++;
    if (a->tab_active >= at) a->tab_active++;
    a->tab_active = at;
    pane_create(a, &a->tabs[at], path, select, show_hidden);
    afe_tabs_retitle(a);
    a->session_dirty = true;
    return at;
}

void afe_new_tab(afe_app *a) {
    const char *home = getenv("HOME");
    char start[AFE_PATH_MAX];
    afe_path_normalize(home ? home : "/", start, sizeof start);
    afe_tab_insert(a, start, a->tab_count);
}

void afe_close_tab(afe_app *a, int index) {
    if (index < 0 || index >= a->tab_count) return;
    if (a->tab_count == 1) { afe_note(a, "至少保留一个标签页", CUI_TONE_WARNING); return; }
    afe_pane_free(&a->tabs[index]);
    for (int i = index; i < a->tab_count - 1; i++) a->tabs[i] = a->tabs[i + 1];
    a->tab_count--;
    if (a->tab_active > index) a->tab_active--;
    if (a->tab_active >= a->tab_count) a->tab_active = a->tab_count - 1;
    afe_tabs_retitle(a);
    a->session_dirty = true;
}

void afe_tabs_retitle(afe_app *a) {
    /* 页签身份后缀要跟新位置走，否则同名的两个页签会撞身份 */
    for (int i = 0; i < a->tab_count; i++) pane_refresh_title(&a->tabs[i], i);
}

/* index 这一页旁边的一批里，第 i 页关不关：它自己和锁定的都不关 */
static bool tab_closes(const afe_app *a, int index, int i, afe_close_which which) {
    if (i == index || a->tabs[i].locked) return false;
    if (which == AFE_CLOSE_LEFT) return i < index;
    if (which == AFE_CLOSE_RIGHT) return i > index;
    return true;
}

int afe_closable_count(const afe_app *a, int index, afe_close_which which) {
    int n = 0;
    for (int i = 0; i < a->tab_count; i++) n += tab_closes(a, index, i, which);
    return n;
}

int afe_close_tabs(afe_app *a, int index, afe_close_which which) {
    if (index < 0 || index >= a->tab_count) return 0;
    int closed = 0, locked = 0;
    int n = 0, active = -1, kept = -1;          /* 留下来的往前 compact：新位置 */
    for (int i = 0; i < a->tab_count; i++) {
        if (tab_closes(a, index, i, which)) { afe_pane_free(&a->tabs[i]); closed++; continue; }
        if (i != index && a->tabs[i].locked) locked++;
        if (n != i) a->tabs[n] = a->tabs[i];    /* n 这个槽位里的已经释放过了 */
        if (i == a->tab_active) active = n;
        if (i == index) kept = n;
        n++;
    }
    if (!closed) return 0;
    a->tab_count = n;
    a->tab_active = active >= 0 ? active : kept;   /* 原来开着的那页被关了，就切到留下来的这一页 */
    afe_tabs_retitle(a);
    a->session_dirty = true;
    if (locked) {
        char msg[96];
        snprintf(msg, sizeof msg, "关掉了 %d 个标签页，锁定的 %d 个留着", closed, locked);
        afe_note(a, msg, CUI_TONE_INFO);
    }
    return closed;
}

void afe_duplicate_tab(afe_app *a, int index) {
    if (index < 0 || index >= a->tab_count) return;
    afe_pane *src = &a->tabs[index];
    afe_sort_key sort = src->sort;
    bool desc = src->sort_desc, hidden = src->show_hidden;
    afe_view_mode view = src->view;
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s", src->dir.path);
    int at = afe_tab_insert(a, path, index + 1);   /* 插入会让数组挪位，所以先把要带的记下来 */
    if (at < 0) return;
    afe_pane *p = &a->tabs[at];
    p->sort = sort;
    p->sort_desc = desc;
    p->show_hidden = hidden;
    p->view = view;
    pane_rebuild(p);
}

void afe_set_tab_locked(afe_app *a, int index, bool locked) {
    if (index < 0 || index >= a->tab_count) return;
    a->tabs[index].locked = locked;
    a->session_dirty = true;
    afe_note(a, locked ? "已锁定：在这个标签页里打开别的文件夹，会新开一个标签页" : "已解除锁定", CUI_TONE_INFO);
}

void afe_set_tab_color(afe_app *a, int index, int color) {
    if (index < 0 || index >= a->tab_count) return;
    if (color < 0 || color > AFE_TAB_COLORS) color = 0;
    a->tabs[index].color = (uint8_t)color;
    a->session_dirty = true;
}

void afe_move_tab(afe_app *a, int from, int to) {
    if (from < 0 || from >= a->tab_count || to < 0 || to >= a->tab_count || from == to) return;
    afe_pane moved = a->tabs[from];
    if (from < to) for (int i = from; i < to; i++) a->tabs[i] = a->tabs[i + 1];
    else          for (int i = from; i > to; i--) a->tabs[i] = a->tabs[i - 1];
    a->tabs[to] = moved;
    /* 开着的那一页跟着走：拖的就是它，或者被它挤了一下。不管的话拖完一看，开着的换成别的文件夹了 */
    if (a->tab_active == from) a->tab_active = to;
    else if (from < a->tab_active && to >= a->tab_active) a->tab_active--;
    else if (from > a->tab_active && to <= a->tab_active) a->tab_active++;
    afe_tabs_retitle(a);
    a->session_dirty = true;
}

void afe_refresh_view(afe_app *a) {
    afe_pane *p = afe_active(a);
    pane_rebuild(p);
    p->scroll_to_cursor = true;
}

void afe_switch_tab(afe_app *a, int index) {
    if (index < 0 || index >= a->tab_count) return;
    if (a->ql.open && index != a->ql.tab) afe_quicklook_close(a);   /* 预览的是原来那一页的目录：换页就收起来 */
    a->session_dirty |= a->tab_active != index;
    a->tab_active = index;
}

void afe_tabs_drop(afe_app *a, const char *const *paths, int count, int after_tab) {
    int at = after_tab >= 0 && after_tab < a->tab_count ? after_tab + 1 : a->tab_count;
    int opened = 0, skipped = 0;
    for (int i = 0; i < count && paths && paths[i]; i++) {
        if (!afe_op_is_dir(paths[i])) { skipped++; continue; }
        if (afe_tab_insert(a, paths[i], at) < 0) break;
        at++;
        opened++;
    }
    char msg[160];
    if (opened) {
        if (skipped) snprintf(msg, sizeof msg, "已在新标签页中打开 %d 个文件夹，%d 个不是文件夹的跳过了", opened, skipped);
        else snprintf(msg, sizeof msg, "已在新标签页中打开 %d 个文件夹", opened);
        afe_note(a, msg, CUI_TONE_SUCCESS);
    } else if (a->tab_count < AFE_MAX_TABS) {
        afe_note(a, "只能把文件夹拖到标签栏上", CUI_TONE_WARNING);   /* 开满了的那种 afe_tab_insert 已经说过 */
    }
}

/* ------------------------------------------------------------------ */
/* 文件操作入口                                                        */
/* ------------------------------------------------------------------ */

void afe_new_folder(afe_app *a) {
    snprintf(a->dlg_text, sizeof a->dlg_text, "未命名文件夹");
    a->dlg_new_folder = true;
}

void afe_new_file(afe_app *a) {
    snprintf(a->dlg_text, sizeof a->dlg_text, "未命名.txt");
    a->dlg_new_file = true;
}

void afe_goto_open(afe_app *a) {
    a->goto_text[0] = 0;
    a->goto_err[0] = 0;
    a->dlg_goto = true;
}

/* 「前往文件夹」里回车：先看这个路径在不在，有问题就写在对话框里、不关 */
void afe_goto_submit(afe_app *a) {
    char path[AFE_PATH_MAX];
    a->goto_err[0] = 0;
    if (!afe_path_resolve(afe_active(a)->dir.path, a->goto_text, path, sizeof path)) {
        snprintf(a->goto_err, sizeof a->goto_err, "请输入一个路径");
        return;
    }
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) snprintf(a->goto_err, sizeof a->goto_err, "找不到这个路径：%s", path);
        else snprintf(a->goto_err, sizeof a->goto_err, "打不开这个路径（%s）：%s", strerror(errno), path);
        return;
    }
    bool dir = S_ISDIR(st.st_mode);
    if (!dir && !S_ISREG(st.st_mode)) {
        snprintf(a->goto_err, sizeof a->goto_err, "它不是文件夹，也不是文件：%s", path);
        return;
    }
    if (a->tab_count >= AFE_MAX_TABS) {
        snprintf(a->goto_err, sizeof a->goto_err, "标签页已满（最多 %d 个），先关掉一个再打开", AFE_MAX_TABS);
        return;
    }
    a->dlg_goto = false;
    if (dir) {
        afe_defer_tab_open(a, path, NULL);
        return;
    }
    /* 输入的是文件：打开它所在的文件夹，选中它（同访达）*/
    char parent[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) snprintf(parent, sizeof parent, "/");
    afe_defer_tab_open(a, parent, afe_path_last(path));
}

/* 新开一个标签页显示 path，放在最后（同 ⌘T）。select_name 不为空时读完选中这一项；
 * 它是以点开头的隐藏文件，就给这个标签页打开「显示隐藏文件」，不然选中也看不见 */
void afe_tab_open(afe_app *a, const char *path, const char *select_name) {
    if (a->tab_count >= AFE_MAX_TABS) return;    /* 该说的 afe_goto_submit 已经说过了 */
    afe_name_list select;
    memset(&select, 0, sizeof select);
    bool pick = select_name && *select_name;
    if (pick) {
        select.last_row = -1;
        afe_names_add(&select, select_name);
        select.cursor = xstrdup(select_name);
    }
    tab_insert(a, path, a->tab_count, pick ? &select : NULL, pick && select_name[0] == '.');
}

void afe_rename(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (p->sel.count != 1 || p->sel.cursor < 0) {
        afe_note(a, "先选中一个项目再重命名", CUI_TONE_WARNING);
        return;
    }
    afe_path_join(a->dlg_target, sizeof a->dlg_target, p->dir.path, afe_entry_name(&p->dir, p->sel.cursor));
    snprintf(a->dlg_text, sizeof a->dlg_text, "%s", afe_entry_name(&p->dir, p->sel.cursor));
    a->dlg_rename = true;
}

void afe_trash(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    a->dlg_trash = true;
}

/* 移到废纸篓只是一个 rename，再多的项目也是一瞬间的事，直接在界面线程上做 */
void afe_trash_confirm(afe_app *a) {
    afe_pane *p = afe_active(a);
    a->dlg_trash = false;
    int ok = 0, fail = 0;
    char err[256] = "";
    for (int i = 0; i < p->dir.count; i++) {
        if (!p->sel.flags[i]) continue;
        char full[AFE_PATH_MAX], one[256];
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
        if (afe_op_trash(full, one, sizeof one)) ok++;
        else { fail++; if (!err[0]) snprintf(err, sizeof err, "%s", one); }
    }
    /* 剪贴板里的项目可能刚被挪走了，别再留着 */
    if (a->clip.valid && !strcmp(a->clip.dir, p->dir.path)) afe_clip_clear(a);
    afe_reload(a);
    char msg[400];
    if (fail) {
        snprintf(msg, sizeof msg, "%d 项没能移到废纸篓：%s", fail, err);
        afe_note(a, msg, CUI_TONE_DANGER);
    } else {
        snprintf(msg, sizeof msg, "已移到废纸篓 %d 项", ok);
        afe_note(a, msg, CUI_TONE_SUCCESS);
    }
}

void afe_copy_path(afe_app *a) {
    afe_pane *p = afe_active(a);
    char buf[AFE_PATH_MAX * 2];
    buf[0] = 0;
    if (p->sel.count < 1) {
        snprintf(buf, sizeof buf, "%s", p->dir.path);
    } else {
        size_t used = 0;
        for (int i = 0; i < p->dir.count; i++) {
            if (!p->sel.flags[i]) continue;
            char full[AFE_PATH_MAX];
            afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
            int n = snprintf(buf + used, sizeof buf - used, "%s%s", used ? "\n" : "", full);
            if (n < 0 || (size_t)n >= sizeof buf - used) break;
            used += (size_t)n;
        }
    }
    cui_set_clipboard_text(a->ui, buf);
    afe_note(a, "路径已拷贝", CUI_TONE_SUCCESS);
}

/* 在访达中显示这个路径。侧栏书签的右键菜单也用它 */
void afe_reveal_path(afe_app *a, const char *path) {
    afe_launch_command(a, "/usr/bin/open -R {path}", path, "在访达中显示", NULL, false);
}

#define AFE_REVEAL_MAX 60        /* 一次最多在访达里显示这么多项（参数表的长度有限）*/

void afe_reveal(afe_app *a) {
    afe_pane *p = afe_active(a);
    const char *target = p->dir.path;
    char full[AFE_PATH_MAX];
    if (p->sel.cursor >= 0) {
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, p->sel.cursor));
        target = full;
    }
    /* 选了好几项：一条 open -R 带上全部路径，访达里一次都选中 */
    if (p->sel.count > 1) {
        int n = p->sel.count > AFE_REVEAL_MAX ? AFE_REVEAL_MAX : p->sel.count;
        char (*paths)[AFE_PATH_MAX] = malloc((size_t)n * sizeof *paths);
        if (paths) {
            const char *argv[AFE_REVEAL_MAX + 3];
            int argc = 0;
            argv[argc++] = "/usr/bin/open";
            argv[argc++] = "-R";
            for (int r = 0; r < p->dir.view_count && argc - 2 < n; r++) {
                int i = p->dir.view[r];
                if (!p->sel.flags[i]) continue;
                int k = argc++ - 2;
                afe_path_join(paths[k], AFE_PATH_MAX, p->dir.path, afe_entry_name(&p->dir, i));
                argv[k + 2] = paths[k];
            }
            argv[argc] = NULL;
            afe_launch_argv(a, argv, argc, "在访达中显示", NULL, false);
            free(paths);
            if (p->sel.count > n) {
                char msg[96];
                snprintf(msg, sizeof msg, "选中的项目太多，访达里只显示了前 %d 个", n);
                afe_note(a, msg, CUI_TONE_WARNING);
            }
            return;
        }
    }
    afe_reveal_path(a, target);
}

void afe_terminal(afe_app *a) {
    afe_pane *p = afe_active(a);
    /* 只选了一个文件夹：就在那个文件夹里开终端 */
    const char *target = p->dir.path;
    char full[AFE_PATH_MAX];
    if (p->sel.count == 1 && p->sel.cursor >= 0 && p->dir.items[p->sel.cursor].is_dir) {
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, p->sel.cursor));
        target = full;
    }
    afe_terminal_open(a, target);
}

void afe_set_show_perf(afe_app *a, bool on) {
    a->show_perf = on;
    afe_settings_set(a, "show_perf", on ? "1" : "0");
}

/* 常驻系统状态栏：对人默认开着，存了 "0" 才算关（没存过的空值也是开）*/
bool afe_resident_on(const afe_app *a) {
    const char *v = afe_settings_get(a, "statusbar");
    return !(v && strcmp(v, "0") == 0);
}

void afe_set_resident(afe_app *a, bool on) {
    afe_settings_set(a, "statusbar", on ? "1" : "0");
    afe_native_set_resident(on);     /* 当场切换：程序坞图标、状态栏图标、关窗口的行为都跟着变 */
}

/* 动画：对人默认全关（出现、过渡一步到位），存了 "1" 才开 */
bool afe_anim_on(const afe_app *a) {
    const char *v = afe_settings_get(a, "anim");
    return v && strcmp(v, "1") == 0;
}

void afe_set_anim(afe_app *a, bool on) {
    afe_settings_set(a, "anim", on ? "1" : "0");
    cui_set_reduced_motion(a->ui, !on);   /* 当场切换：CUI 的弹簧、渐变、过渡全部一步到位 */
}

void afe_settings_open(afe_app *a) {
    /* 命令框里放当前生效的那一行：它就是设置里的值，没设过就是默认值 */
    snprintf(a->set_cmd, sizeof a->set_cmd, "%s", afe_terminal_command(a));
    a->set_tab = AFE_SET_TAB_GENERAL;
    a->set_scroll_tab = -1;
    a->dlg_settings = true;
    afe_terminal_scan(a);            /* 现在装了哪些终端，查完对话框里自动多出来 */
    afe_openwith_refresh(a);         /* 打开方式的规则各用哪个应用、还在不在 */
    afe_ai_settings_open(a);         /* AI 那一栏：把存着的值抄进输入框 */
}

void afe_note(afe_app *a, const char *msg, cui_tone tone) {
    size_t n = strlen(msg);
    if (n < sizeof a->note) {
        memcpy(a->note, msg, n + 1);
    } else {
        /* 太长就截断，但别截在半个字中间：退到最后一个完整的 UTF-8 字符 */
        n = sizeof a->note - 1;
        size_t s = n;                           /* 最后一个字符的开头在 s - 1 */
        while (s > 0 && ((unsigned char)msg[s - 1] & 0xC0) == 0x80) s--;
        if (s > 0) {
            unsigned char lead = (unsigned char)msg[s - 1];
            size_t len = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
            if (s - 1 + len > n) n = s - 1;     /* 这个字没放全，整个去掉 */
        }
        memcpy(a->note, msg, n);
        a->note[n] = 0;
    }
    a->note_tone = tone;
    a->note_pending = true;
}

/* ------------------------------------------------------------------ */
/* 文件剪贴板：拷贝、剪切、粘贴、制作副本                              */
/* ------------------------------------------------------------------ */

void afe_clip_clear(afe_app *a) {
    for (int i = 0; i < a->clip.count; i++) free(a->clip.names[i]);
    free(a->clip.names);
    memset(&a->clip, 0, sizeof a->clip);
}

static bool clip_can_paste(const afe_app *a) { return a->clip.valid && a->clip.count > 0; }

void afe_clip_copy(afe_app *a, bool cut) {
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    afe_clip_clear(a);
    a->clip.valid = true;
    a->clip.cut = cut;
    snprintf(a->clip.dir, sizeof a->clip.dir, "%s", p->dir.path);
    a->clip.names = xmalloc((size_t)p->sel.count * sizeof *a->clip.names);
    /* 按视图里的顺序收（排好序的），之后列给用户看时不会是磁盘上的乱序 */
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (p->sel.flags[i]) a->clip.names[a->clip.count++] = xstrdup(afe_entry_name(&p->dir, i));
    }
    char msg[96];
    snprintf(msg, sizeof msg, cut ? "已剪切 %d 项，粘贴后会从原处移走" : "已拷贝 %d 项", p->sel.count);
    afe_note(a, msg, CUI_TONE_NEUTRAL);
}

bool afe_clip_cut_item(const afe_app *a, const afe_pane *p, const char *name) {
    if (!a->clip.valid || !a->clip.cut || strcmp(a->clip.dir, p->dir.path)) return false;
    for (int i = 0; i < a->clip.count; i++) if (!strcmp(a->clip.names[i], name)) return true;
    return false;
}

static afe_transfer *transfer_alloc(afe_app *a, const char *src_dir, const afe_pane *dst, bool move, int count) {
    afe_transfer *t = xmalloc(sizeof *t);
    memset(t, 0, sizeof *t);
    t->a = a;
    t->move = move;
    snprintf(t->src_dir, sizeof t->src_dir, "%s", src_dir);
    snprintf(t->dst_dir, sizeof t->dst_dir, "%s", dst->dir.path);
    t->count = count;
    t->names = xmalloc((size_t)count * sizeof *t->names);
    memset(t->names, 0, (size_t)count * sizeof *t->names);
    t->final_names = xmalloc((size_t)count * sizeof *t->final_names);
    memset(t->final_names, 0, (size_t)count * sizeof *t->final_names);
    t->dst_uid = dst->uid;
    if (!strcmp(dst->dir.path, src_dir)) t->src_uid = dst->uid;
    else for (int i = 0; i < a->tab_count && !t->src_uid; i++)
        if (!strcmp(a->tabs[i].dir.path, src_dir)) t->src_uid = a->tabs[i].uid;
    return t;
}

static void transfer_free(afe_transfer *t) {
    for (int i = 0; i < t->count; i++) { free(t->names[i]); free(t->final_names[i]); }
    free(t->names);
    free(t->final_names);
    free(t);
}

/* 目标文件夹里已经有几个同名的 */
static int transfer_conflicts(const afe_transfer *t) {
    int n = 0;
    char dst[AFE_PATH_MAX];
    for (int i = 0; i < t->count; i++) {
        afe_path_join(dst, sizeof dst, t->dst_dir, t->names[i]);
        if (afe_op_exists(dst)) n++;
    }
    return n;
}

static void transfer_work(afe_job *j) {
    afe_transfer *t = j->user;
    char src[AFE_PATH_MAX], dst[AFE_PATH_MAX], name[AFE_NAME_MAX], err[512];

    /* 先数一遍总量，进度条才有头有尾。同一块卷上的移动只是改名，没有字节可数 */
    bool cross = t->move && !afe_op_same_volume(t->src_dir, t->dst_dir);
    uint64_t bytes = 0;
    int items = 0;
    for (int i = 0; i < t->count; i++) {
        if (afe_job_cancelled(j)) break;
        afe_path_join(src, sizeof src, t->src_dir, t->names[i]);
        afe_op_measure(src, j, &bytes, &items);
    }
    afe_job_set_total(j, t->move && !cross ? 0 : bytes, cross ? items * 2 : items);

    for (int i = 0; i < t->count; i++) {
        if (afe_job_cancelled(j)) break;
        afe_path_join(src, sizeof src, t->src_dir, t->names[i]);
        snprintf(name, sizeof name, "%s", t->names[i]);
        afe_path_join(dst, sizeof dst, t->dst_dir, name);

        /* 同名：跳过、先把旧的挪进废纸篓再放新的，或者给新的换个名字 */
        if (afe_op_exists(dst)) {
            if (t->policy == AFE_CONFLICT_SKIP) { t->skipped++; continue; }
            if (t->policy == AFE_CONFLICT_REPLACE) {
                char terr[256];
                if (!afe_op_trash(dst, terr, sizeof terr)) {
                    t->failed++;
                    if (!t->error[0]) snprintf(t->error, sizeof t->error, "%s", terr);
                    continue;
                }
            } else {
                afe_op_unique_name(t->dst_dir, name, name, sizeof name);
                afe_path_join(dst, sizeof dst, t->dst_dir, name);
            }
        }

        err[0] = 0;
        bool ok = t->move ? afe_op_move(src, dst, j, err, sizeof err) : afe_op_copy(src, dst, j, err, sizeof err);
        if (!ok) {
            if (afe_job_cancelled(j)) break;
            t->failed++;
            if (!t->error[0]) snprintf(t->error, sizeof t->error, "%s", err);
            continue;
        }
        free(t->final_names[i]);
        t->final_names[i] = xstrdup(name);
        t->ok++;
        __atomic_add_fetch(&t->moved_items, 1, __ATOMIC_RELAXED);
    }
}

static void transfer_done(afe_job *j) {
    afe_transfer *t = j->user;
    afe_app *a = t->a;

    /* 刷新目标，把搬过去的项目选上（"保留两者"改过名，所以用的是搬完的实际名字）*/
    afe_pane *dst = afe_pane_by_uid(a, t->dst_uid);
    if (dst) {
        afe_name_list sel;
        memset(&sel, 0, sizeof sel);
        for (int i = 0; i < t->count; i++) if (t->final_names[i]) afe_names_add(&sel, t->final_names[i]);
        sel.last_row = 0;
        if (sel.count) sel.cursor = xstrdup(sel.names[0]);
        afe_pane_reload(a, dst, afe_pane_index(a, dst), sel.count ? &sel : NULL);
    }
    /* 是移动的话，源文件夹也变了 */
    if (t->move) afe_pane_reload_uid(a, t->src_uid);

    char msg[640];
    if (afe_job_cancelled(j))
        snprintf(msg, sizeof msg, "已取消：处理了 %d / %d 项", t->ok + t->skipped, t->count);
    else if (t->failed)
        snprintf(msg, sizeof msg, "%d 项没能%s：%s", t->failed, t->move ? "移动" : "拷贝", t->error);
    else {
        char skipped[64] = "";
        if (t->skipped) snprintf(skipped, sizeof skipped, "，跳过了 %d 项同名的", t->skipped);
        snprintf(msg, sizeof msg, "已%s %d 项%s", t->move ? "移动" : "拷贝", t->ok, skipped);
    }
    afe_note(a, msg, t->failed ? CUI_TONE_DANGER : afe_job_cancelled(j) ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);

    transfer_free(t);
    free(j);
}

/* 同名了先问用户怎么处理；没同名（或者用户已经选过）就直接开工 */
static void transfer_launch(afe_app *a, afe_transfer *t) {
    int conflicts = transfer_conflicts(t);
    if (conflicts && t->policy == AFE_CONFLICT_ASK) {
        a->pend_transfer = t;
        a->pend_conflicts = conflicts;
        a->dlg_conflict = true;
        return;
    }
    /* 剪切的内容已经交给任务了：剪贴板就此清空。等任务跑完再清的话，大文件夹移动的
     * 这段时间里用户新拷贝的东西会被误清掉 */
    if (t->move) afe_clip_clear(a);
    char title[96];
    snprintf(title, sizeof title, "正在%s %d 项", t->move ? "移动" : "拷贝", t->count);
    afe_job *job = afe_job_run(a, transfer_work, transfer_done, t, title);
    job->kind = AFE_JOB_TRANSFER;
}

void afe_paste(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (!clip_can_paste(a)) {
        afe_note(a, "没有可粘贴的项目（先按 " K_CMD "C 拷贝或 " K_CMD "X 剪切）", CUI_TONE_WARNING);
        return;
    }
    if (a->clip.cut && !strcmp(a->clip.dir, p->dir.path)) {
        afe_note(a, "要移动的项目已经在这个文件夹里了", CUI_TONE_WARNING);
        return;
    }
    afe_transfer *t = transfer_alloc(a, a->clip.dir, p, a->clip.cut, a->clip.count);
    for (int i = 0; i < t->count; i++) t->names[i] = xstrdup(a->clip.names[i]);
    transfer_launch(a, t);
}

void afe_paste_resolve(afe_app *a, afe_conflict_policy policy) {
    a->dlg_conflict = false;
    afe_transfer *t = a->pend_transfer;
    a->pend_transfer = NULL;
    if (!t) return;
    if (policy == AFE_CONFLICT_ASK) { transfer_free(t); return; }   /* 取消 */
    t->policy = policy;
    transfer_launch(a, t);
}

void afe_duplicate(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    afe_name_list l;
    names_capture(&l, p);
    afe_transfer *t = transfer_alloc(a, p->dir.path, p, false, l.count);
    for (int i = 0; i < l.count; i++) t->names[i] = l.names[i];     /* 名字的所有权交给任务 */
    free(l.names);
    free(l.cursor);
    t->policy = AFE_CONFLICT_KEEP_BOTH;      /* 副本永远不改原名的东西 */
    transfer_launch(a, t);
}

/* 搬运还在跑的时候隔一阵刷新一次目标文件夹：文件一个个出现，而不是最后一起冒出来 */
static void transfers_tick(cui_ctx *ui, afe_app *a) {
    double now = cui_time(ui);
    for (afe_job *j = a->jobs; j; j = j->app_next) {
        if (j->done != transfer_done) continue;
        afe_transfer *t = j->user;
        int moved = __atomic_load_n(&t->moved_items, __ATOMIC_RELAXED);
        if (moved == t->shown || now - t->last_refresh < 0.5) continue;
        t->shown = moved;
        t->last_refresh = now;
        afe_pane_reload_uid(a, t->dst_uid);
    }
}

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
    if (p) afe_pane_reload(a, p, afe_pane_index(a, p), &r->select);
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
    free(j);
}

void afe_delete(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    a->dlg_delete = true;
}

void afe_delete_confirm(afe_app *a) {
    afe_pane *p = afe_active(a);
    a->dlg_delete = false;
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
    names_capture(&r->select, p);
    /* 被删的项目可能还在剪贴板里 */
    if (a->clip.valid && !strcmp(a->clip.dir, p->dir.path)) afe_clip_clear(a);
    char title[96];
    snprintf(title, sizeof title, "正在删除 %d 项", n);
    afe_job *job = afe_job_run(a, delete_work, delete_done, r, title);
    job->kind = AFE_JOB_DELETE;
}

/* ------------------------------------------------------------------ */
/* 快速预览里的彻底删除（⌥⌘⌫）：删的是正在预览的这一项，不是选中的那些——
 * 同 delete 键只挪正在看的这一项一样。先弹确认框，点过「删除」才放到后台去删 */
/* ------------------------------------------------------------------ */

void afe_quicklook_delete(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    if (!q->open || p->loading || q->resync || !q->name[0]) return;
    a->dlg_ql_delete = true;
}

void afe_quicklook_delete_confirm(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    a->dlg_ql_delete = false;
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
    if (a->clip.valid && !strcmp(a->clip.dir, p->dir.path)) afe_clip_clear(a);
    afe_job *job = afe_job_run(a, delete_work, delete_done, r, "正在删除 1 项");
    job->kind = AFE_JOB_DELETE;
}

/* ------------------------------------------------------------------ */
/* 命中测试与输入门控                                                  */
/* ------------------------------------------------------------------ */

bool afe_any_dialog(const afe_app *a) {
    return a->dlg_new_folder || a->dlg_new_file || a->dlg_rename || a->dlg_trash || a->dlg_delete ||
           a->dlg_ql_delete || a->dlg_conflict || a->dlg_shortcuts || a->dlg_about || a->dlg_settings ||
           a->dlg_goto || a->ql.open || a->dlg_props || a->bmgr.open;
}

bool afe_input_free(cui_ctx *ui, afe_app *a) {
    if (afe_any_dialog(a) || a->filter_open) return false;
    /* 右键菜单打开期间（及其后两帧的淡出）不响应底下的手动命中 */
    return cui_frame_count(ui) > a->menu_open_frame + 2;
}

/* 有右键菜单正显示着（包括收起时的淡出）。各处右键菜单只要这一帧还画着，就把
 * menu_open_frame 记成当前帧，所以"上一帧还画着"就等于"现在还开着" */
bool afe_menu_open(cui_ctx *ui, const afe_app *a) { return cui_frame_count(ui) <= a->menu_open_frame + 1; }

afe_hit afe_hit_rect(cui_ctx *ui, const char *id) {
    afe_hit h = {false, false, false};
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, id));
    if (r.w <= 0 || r.h <= 0) return h;
    cui_vec2 mp = cui_mouse_pos(ui);
    h.hovered = mp.x >= r.x && mp.x < r.x + r.w && mp.y >= r.y && mp.y < r.y + r.h;
    if (h.hovered) {
        h.clicked = cui_mouse_clicked(ui, CUI_MOUSE_LEFT);
        h.right_clicked = cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);
    }
    return h;
}

/* ------------------------------------------------------------------ */
/* 延迟动作                                                            */
/* ------------------------------------------------------------------ */

void afe_defer_open_item(afe_app *a, int item) {
    a->pend_kind = AFE_PEND_OPEN_ITEM;
    a->pend_item = item;
}

void afe_defer_go(afe_app *a, const char *path) {
    a->pend_kind = AFE_PEND_GO;
    snprintf(a->pend_path, sizeof a->pend_path, "%s", path ? path : "/");
}

void afe_defer_sort(afe_app *a, afe_sort_key key) {
    a->pend_kind = AFE_PEND_SORT;
    a->pend_key = key;
}

void afe_defer_reload(afe_app *a) { a->pend_kind = AFE_PEND_RELOAD; }
void afe_defer_open_selected(afe_app *a) { a->pend_kind = AFE_PEND_OPEN_SELECTED; }

void afe_defer_remove_bookmark(afe_app *a, int index) {
    a->pend_kind = AFE_PEND_REMOVE_BOOKMARK;
    a->pend_item = index;
}

void afe_defer_bmgr(afe_app *a, int index) {
    a->pend_kind = AFE_PEND_BMGR;
    a->pend_item = index;
}

void afe_defer_bookmark_toggle(afe_app *a, const char *path) {
    a->pend_kind = AFE_PEND_BOOKMARK_TOGGLE;
    snprintf(a->pend_path, sizeof a->pend_path, "%s", path ? path : "/");
}

void afe_defer_tab_go(afe_app *a, int tab, const char *path) {
    a->pend_kind = AFE_PEND_TAB_GO;
    a->pend_item = tab;
    snprintf(a->pend_path, sizeof a->pend_path, "%s", path ? path : "/");
}

void afe_defer_tab_open(afe_app *a, const char *path, const char *select_name) {
    a->pend_kind = AFE_PEND_TAB_OPEN;
    snprintf(a->pend_path, sizeof a->pend_path, "%s", path ? path : "/");
    snprintf(a->pend_name, sizeof a->pend_name, "%s", select_name ? select_name : "");
}

/* 在一帧开头执行：此时还没有任何控件在遍历目录数据 */
static void drain_pending(afe_app *a) {
    switch (a->pend_kind) {
    case AFE_PEND_OPEN_ITEM: afe_open_item(a, a->pend_item); break;
    case AFE_PEND_OPEN_SELECTED: afe_open_selected(a); break;
    case AFE_PEND_GO:        afe_go(a, a->pend_path, true); break;
    case AFE_PEND_SORT:      afe_sort_click(a, a->pend_key); break;
    case AFE_PEND_RELOAD:    afe_reload(a); break;
    case AFE_PEND_REMOVE_BOOKMARK: afe_bookmarks_remove(a, a->pend_item); break;
    case AFE_PEND_BOOKMARK_TOGGLE: afe_bookmark_toggle(a, a->pend_path); break;
    case AFE_PEND_TAB_GO:
        afe_switch_tab(a, a->pend_item);         /* 标签页右键菜单里选的「跳转到」：先切到那个标签页再去 */
        afe_go(a, a->pend_path, true);
        break;
    case AFE_PEND_TAB_OPEN:  afe_tab_open(a, a->pend_path, a->pend_name); break;
    case AFE_PEND_OPENWITH_SETTINGS:                 /* 右键菜单的「其他应用…」：打开设置框，切到「打开方式」，扩展名先填好 */
        afe_settings_open(a);
        a->set_tab = AFE_SET_TAB_OPENWITH;
        snprintf(a->ow.ext, sizeof a->ow.ext, "%s", a->pend_name);
        a->ow.sel = -1;
        a->ow.last_count = -1;
        break;
    case AFE_PEND_AI_SETTINGS:                      /* 右键菜单里的「AI 设置…」：打开设置框，滚到 AI 那一栏 */
        afe_settings_open(a);
        afe_ai_settings_scroll_to(a);
        break;
    case AFE_PEND_BMGR:                             /* 侧栏、级联菜单里的「管理收藏夹…」：打开管理窗口，先选中那一项 */
        afe_bmgr_open(a, a->pend_item);
        break;
    default: break;
    }
    a->pend_kind = AFE_PEND_NONE;
}

/* ------------------------------------------------------------------ */
/* 快捷键                                                              */
/* ------------------------------------------------------------------ */

void afe_handle_shortcuts(cui_ctx *ui, afe_app *a) {
    /* 快速预览的面板开着：按键都归它（空格关掉、方向键换项目……），别的快捷键先不响应 */
    if (a->ql.open) { afe_quicklook_keys(ui, a); return; }
    if (afe_any_dialog(a) || a->filter_open) return;
    /* 拖动进行中不响应别的快捷键：Esc 是取消拖动（同访达），不是取消选择 */
    if (afe_dragging(a)) {
        if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) afe_drag_cancel(a);
        return;
    }
    /* 左键在文件区域按着（框选）：Esc 是取消框选、还原成按下时的选择，别的快捷键先不响应 */
    if (a->mq.pending || a->mq.active) {
        if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) afe_marquee_cancel(a);
        return;
    }
    if (cui_wants_keyboard(ui)) return;             /* 正在输入框里打字 */
    /* 右键菜单正显示着（或正在收起）：按键归菜单——Esc 关菜单、↑↓ 换高亮、回车选中之，
     * 别再作用到列表上（不然按 Esc 关菜单会顺带取消选择，回车会把光标处的项目打开） */
    if (afe_menu_open(ui, a)) return;
    afe_pane *p = afe_active(a);
    int mods = cui_key_mods(ui);
    bool shift = (mods & CUI_MOD_SHIFT) != 0;

    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_Y))           { afe_quicklook_toggle(a); return; }

    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_UP))          { afe_up(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_DOWN))        { afe_open_item(a, p->sel.cursor); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_O))           { afe_open_item(a, p->sel.cursor); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_LEFT) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_LEFT)) { afe_back(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_RIGHT) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_RIGHT)) { afe_forward(a); return; }
    if (cui_shortcut(ui, CUI_MOD_ALT, CUI_KEY_LEFT))            { afe_back(a); return; }
    if (cui_shortcut(ui, CUI_MOD_ALT, CUI_KEY_RIGHT))           { afe_forward(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_PERIOD)) { afe_toggle_hidden(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_R) || cui_key_pressed(ui, CUI_KEY_F5)) { afe_reload(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_1))           { afe_set_view(a, AFE_VIEW_LIST); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_2))           { afe_set_view(a, AFE_VIEW_GRID); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_3))           { afe_set_view(a, AFE_VIEW_THUMB); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_4))           { afe_set_view(a, AFE_VIEW_PHOTOS); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_A))           { afe_select_all(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_T))           { afe_new_tab(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_W))           { afe_close_tab(a, a->tab_active); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_N) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_N))           { afe_new_folder(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_N)) { afe_new_file(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_C)) { afe_copy_path(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_C))           { afe_clip_copy(a, false); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_X))           { afe_clip_copy(a, true); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_V))           { afe_paste(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_D))           { afe_duplicate(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_B))           { afe_bookmark_toggle(a, p->dir.path); return; }   /* 收藏 / 取消收藏当前文件夹 */
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_G)) { afe_goto_open(a); return; }   /* 前往文件夹（同访达）*/
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_I))           { afe_set_show_perf(a, !a->show_perf); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_COMMA))       { afe_settings_open(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_F))           { a->focus_search = true; return; }
    if (cui_key_pressed(ui, CUI_KEY_F2))                        { afe_rename(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_BACKSPACE) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_DELETE)) { afe_delete(a); return; }
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_BACKSPACE) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_DELETE))      { afe_trash(a); return; }

    /* 列表键盘导航 */
    if (cui_key_pressed(ui, CUI_KEY_DOWN))       { afe_move_cursor(a, 1, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_UP))         { afe_move_cursor(a, -1, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_PAGE_DOWN))  { afe_move_cursor(a, p->page_rows > 0 ? p->page_rows : 10, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_PAGE_UP))    { afe_move_cursor(a, -(p->page_rows > 0 ? p->page_rows : 10), shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_HOME))       { afe_move_cursor(a, -1000000, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_END))        { afe_move_cursor(a, 1000000, shift); return; }
    if (cui_key_pressed(ui, CUI_KEY_ENTER))      { afe_open_item(a, p->sel.cursor); return; }
    if (cui_key_pressed(ui, CUI_KEY_BACKSPACE))  { afe_up(a); return; }
    if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        /* 「运行状态」小窗开着的时候 Esc 归它：CUI 画小窗的时候把它收起来，这里不取消选择 */
        if (a->status_open) return;
        afe_clear_selection(a);
        p->ctx_row = -1;
        return;
    }
    if (cui_key_pressed(ui, CUI_KEY_SPACE)) {                /* 空格：快速预览。⌥空格才是选中 / 取消选中 */
        if (mods & CUI_MOD_ALT) afe_select_toggle(a, p->sel.cursor);
        else afe_quicklook_toggle(a);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* 根布局                                                              */
/* ------------------------------------------------------------------ */

void afe_ui_frame(cui_ctx *ui, afe_app *a) {
    afe_jobs_poll(ui, a);                        /* 先收下跑完的后台任务（缩略图贴图、照片尺寸都在这里兑现）*/
    afe_thumb_tick(a);                           /* 缩略图：排队的交给后台解码，缓存超了放最久没用的 */
    afe_dim_tick(a);                             /* 照片视图：不知道尺寸的图片交给后台扫文件头 */
    afe_menu_run(a);                             /* 系统菜单里选中的动作（它可能还要攒一个动作，排在下面兑现）*/
    drain_pending(a);
    afe_drag_frame(ui, a);                       /* 拖动有没有起来、松手落放、访达拖进来的文件 */
    afe_handle_shortcuts(ui, a);
    transfers_tick(ui, a);
    afe_watch_update(a);                         /* 文件监听：页签集合变了重建监听流 */
    afe_watch_tick(a);                           /* 别的程序动了页签里的东西：重扫一遍 */

    /* 根是一个叠层：界面在上面照常画，拖动进行时最上面再铺一张浮层 */
    cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL) {
      cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = CUI_COLOR_BACKGROUND) {
        afe_ui_toolbar(ui, a);                  /* 标题栏那一行（红黄绿按钮 + 工具栏）*/
        cui_separator(ui);                      /* 标题栏下面的一道线 */
        afe_ui_tabs(ui, a);                      /* 这一步可能新建、关闭、切换标签页 */
        afe_pane *p = afe_active(a);             /* 所以当前页签要在它之后再取，上面任何一步都可能换页签、换目录 */
        p->row_clicked = false;
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_STRETCH) {
            if (!a->sidebar_hidden) {
                afe_ui_sidebar(ui, a);
                cui_separator(ui);
            }
            cui_column(ui, .width = CUI_FILL, .height = CUI_FILL) {
                afe_ui_path_bar(ui, a);
                cui_separator(ui);
                if (p->view == AFE_VIEW_LIST) afe_ui_list(ui, a, p);
                else if (p->view == AFE_VIEW_GRID) afe_ui_grid(ui, a, p);
                else if (p->view == AFE_VIEW_THUMB) afe_ui_thumb(ui, a, p);
                else afe_ui_photos(ui, a, p);
            }
            afe_ai_frame(ui, a);                      /* AI 面板开着的话靠在文件区域右边；没开着什么都不画 */
        }
        afe_ui_status_bar(ui, a);
      }
      afe_drag_overlay(ui, a);
      afe_ui_tab_menu(ui, a);                    /* 标签栏的右键菜单（ui_tabs.c）*/
    }
    afe_ui_dialogs(ui, a);
    afe_quicklook_frame(ui, a);                    /* 快速预览的面板（ui_quicklook.c）*/
    afe_ui_note(ui, a);
    afe_session_flush(a);                        /* 这一帧里开着的标签页变了的话，现在存盘 */
}
