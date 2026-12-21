#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"
#include <sys/stat.h>

afe_pane *afe_active(afe_app *a) { return &a->browser.tabs[a->browser.active]; }

afe_pane *afe_pane_by_uid(afe_app *a, uint64_t uid) {
    for (int i = 0; i < a->browser.count; i++) if (a->browser.tabs[i].uid == uid) return &a->browser.tabs[i];
    return NULL;
}

afe_pane *afe_pane_by_path(afe_app *a, const char *path) {
    for (int i = 0; i < a->browser.count; i++)
        if (!strcmp(a->browser.tabs[i].dir.path, path)) return &a->browser.tabs[i];
    return NULL;
}

int afe_pane_index(const afe_app *a, const afe_pane *p) { return (int)(p - a->browser.tabs); }

/* 启动时要打开的那个文件夹：已经开着（上次的标签页里有它）就切过去，不然开在最后 */
void afe_open_start_tab(afe_app *a, const char *path) {
    afe_pane *existing = afe_pane_by_path(a, path);
    if (existing) { a->browser.active = afe_pane_index(a, existing); return; }
    if (a->browser.count >= AFE_MAX_TABS) {
        char msg[96];
        snprintf(msg, sizeof msg, "标签页已满（最多 %d 个），没地方再打开 %s", AFE_MAX_TABS, afe_path_last(path));
        afe_note(a, msg, CUI_TONE_WARNING);
        return;
    }
    int at = a->browser.count;
    a->browser.count++;
    a->browser.active = at;
    afe_pane_create(a, &a->browser.tabs[at], path, NULL, false, true);
    a->browser.session_dirty = true;
}

/* ------------------------------------------------------------------ */
/* 标签页                                                              */
/* ------------------------------------------------------------------ */

static int tab_insert(afe_app *a, const char *path, int at, afe_name_list *select, bool show_hidden);

int afe_tab_insert(afe_app *a, const char *path, int at) { return tab_insert(a, path, at, NULL, false); }

/* 同 afe_tab_insert，另外可以指定读完以后选中的名字（内存交给这里）和新标签页要不要显示隐藏文件 */
static int tab_insert(afe_app *a, const char *path, int at, afe_name_list *select, bool show_hidden) {
    if (a->browser.count >= AFE_MAX_TABS) {
        char msg[64];
        snprintf(msg, sizeof msg, "标签页已满（最多 %d 个）", AFE_MAX_TABS);
        afe_note(a, msg, CUI_TONE_WARNING);
        return -1;
    }
    if (at < 0) at = 0;
    if (at > a->browser.count) at = a->browser.count;
    for (int i = a->browser.count; i > at; i--) a->browser.tabs[i] = a->browser.tabs[i - 1];   /* 后面的往后挪一格 */
    a->browser.count++;
    if (a->browser.active >= at) a->browser.active++;
    a->browser.active = at;
    afe_pane_create(a, &a->browser.tabs[at], path, select, show_hidden, false);
    afe_tabs_retitle(a);
    a->browser.session_dirty = true;
    return at;
}

void afe_new_tab(afe_app *a) {
    const char *home = getenv("HOME");
    char start[AFE_PATH_MAX];
    afe_path_normalize(home ? home : "/", start, sizeof start);
    afe_tab_insert(a, start, a->browser.count);
}

void afe_close_tab(afe_app *a, int index) {
    if (index < 0 || index >= a->browser.count) return;
    if (a->browser.count == 1) { afe_note(a, "至少保留一个标签页", CUI_TONE_WARNING); return; }
    afe_pane_free(&a->browser.tabs[index]);
    for (int i = index; i < a->browser.count - 1; i++) a->browser.tabs[i] = a->browser.tabs[i + 1];
    a->browser.count--;
    if (a->browser.active > index) a->browser.active--;
    if (a->browser.active >= a->browser.count) a->browser.active = a->browser.count - 1;
    afe_tabs_retitle(a);
    a->browser.session_dirty = true;
}

void afe_tabs_retitle(afe_app *a) {
    /* 页签身份后缀要跟新位置走，否则同名的两个页签会撞身份 */
    for (int i = 0; i < a->browser.count; i++) afe_pane_refresh_title(&a->browser.tabs[i], i);
}

/* index 这一页旁边的一批里，第 i 页关不关：它自己和锁定的都不关 */
static bool tab_closes(const afe_app *a, int index, int i, afe_close_which which) {
    if (i == index || a->browser.tabs[i].locked) return false;
    if (which == AFE_CLOSE_LEFT) return i < index;
    if (which == AFE_CLOSE_RIGHT) return i > index;
    return true;
}

int afe_closable_count(const afe_app *a, int index, afe_close_which which) {
    int n = 0;
    for (int i = 0; i < a->browser.count; i++) n += tab_closes(a, index, i, which);
    return n;
}

int afe_close_tabs(afe_app *a, int index, afe_close_which which) {
    if (index < 0 || index >= a->browser.count) return 0;
    int closed = 0, locked = 0;
    int n = 0, active = -1, kept = -1;          /* 留下来的往前 compact：新位置 */
    for (int i = 0; i < a->browser.count; i++) {
        if (tab_closes(a, index, i, which)) { afe_pane_free(&a->browser.tabs[i]); closed++; continue; }
        if (i != index && a->browser.tabs[i].locked) locked++;
        if (n != i) a->browser.tabs[n] = a->browser.tabs[i];    /* n 这个槽位里的已经释放过了 */
        if (i == a->browser.active) active = n;
        if (i == index) kept = n;
        n++;
    }
    if (!closed) return 0;
    a->browser.count = n;
    a->browser.active = active >= 0 ? active : kept;   /* 原来开着的那页被关了，就切到留下来的这一页 */
    afe_tabs_retitle(a);
    a->browser.session_dirty = true;
    if (locked) {
        char msg[96];
        snprintf(msg, sizeof msg, "关掉了 %d 个标签页，锁定的 %d 个留着", closed, locked);
        afe_note(a, msg, CUI_TONE_INFO);
    }
    return closed;
}

void afe_duplicate_tab(afe_app *a, int index) {
    if (index < 0 || index >= a->browser.count) return;
    afe_pane *src = &a->browser.tabs[index];
    afe_sort_key sort = src->sort;
    bool desc = src->sort_desc, hidden = src->show_hidden;
    afe_view_mode view = src->view;
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s", src->dir.path);
    int at = afe_tab_insert(a, path, index + 1);   /* 插入会让数组挪位，所以先把要带的记下来 */
    if (at < 0) return;
    afe_pane *p = &a->browser.tabs[at];
    p->sort = sort;
    p->sort_desc = desc;
    p->show_hidden = hidden;
    p->view = view;
    afe_pane_rebuild(a, p);
}

void afe_set_tab_locked(afe_app *a, int index, bool locked) {
    if (index < 0 || index >= a->browser.count) return;
    a->browser.tabs[index].locked = locked;
    a->browser.session_dirty = true;
    afe_note(a, locked ? "已锁定：在这个标签页里打开别的文件夹，会新开一个标签页" : "已解除锁定", CUI_TONE_INFO);
}

void afe_set_tab_color(afe_app *a, int index, int color) {
    if (index < 0 || index >= a->browser.count) return;
    if (color < 0 || color > AFE_TAB_COLORS) color = 0;
    a->browser.tabs[index].color = (uint8_t)color;
    a->browser.session_dirty = true;
}

void afe_move_tab(afe_app *a, int from, int to) {
    if (from < 0 || from >= a->browser.count || to < 0 || to >= a->browser.count || from == to) return;
    afe_pane moved = a->browser.tabs[from];
    if (from < to) for (int i = from; i < to; i++) a->browser.tabs[i] = a->browser.tabs[i + 1];
    else          for (int i = from; i > to; i--) a->browser.tabs[i] = a->browser.tabs[i - 1];
    a->browser.tabs[to] = moved;
    /* 开着的那一页跟着走：拖的就是它，或者被它挤了一下。不管的话拖完一看，开着的换成别的文件夹了 */
    if (a->browser.active == from) a->browser.active = to;
    else if (from < a->browser.active && to >= a->browser.active) a->browser.active--;
    else if (from > a->browser.active && to <= a->browser.active) a->browser.active++;
    afe_tabs_retitle(a);
    a->browser.session_dirty = true;
}

void afe_switch_tab(afe_app *a, int index) {
    if (index < 0 || index >= a->browser.count) return;
    if (index != a->browser.active) afe_thumb_queue_clear(a);
    if (a->ql.open && index != a->ql.tab) afe_quicklook_close(a);   /* 预览的是原来那一页的目录：换页就收起来 */
    a->browser.session_dirty |= a->browser.active != index;
    a->browser.active = index;
}

void afe_tabs_drop(afe_app *a, const afe_name_list *folders, int skipped, int after_tab) {
    int at = after_tab >= 0 && after_tab < a->browser.count ? after_tab + 1 : a->browser.count;
    int opened = 0;
    for (int i = 0; i < folders->count; i++) {
        if (afe_tab_insert(a, folders->names[i], at) < 0) break;
        at++;
        opened++;
    }
    char msg[160];
    if (opened) {
        if (skipped) snprintf(msg, sizeof msg, "已在新标签页中打开 %d 个文件夹，%d 个不是文件夹的跳过了", opened, skipped);
        else snprintf(msg, sizeof msg, "已在新标签页中打开 %d 个文件夹", opened);
        afe_note(a, msg, CUI_TONE_SUCCESS);
    } else if (a->browser.count < AFE_MAX_TABS) {
        afe_note(a, "只能把文件夹拖到标签栏上", CUI_TONE_WARNING);   /* 开满了的那种 afe_tab_insert 已经说过 */
    }
}

/* 新开一个标签页显示 path，放在最后（同 ⌘T）。select_name 不为空时读完选中这一项；
 * 它是以点开头的隐藏文件，就给这个标签页打开「显示隐藏文件」，不然选中也看不见 */
bool afe_tab_open(afe_app *a, const char *path, const char *select_name) {
    if (a->browser.count >= AFE_MAX_TABS) return false;    /* 该说的 afe_goto_submit 已经说过了 */
    afe_name_list select;
    memset(&select, 0, sizeof select);
    bool pick = select_name && *select_name;
    if (pick) {
        select.last_row = -1;
        afe_names_add(&select, select_name);
        select.cursor = xstrdup(select_name);
    }
    int at = tab_insert(a, path, a->browser.count, pick ? &select : NULL, pick && select_name[0] == '.');
    return at >= 0 && at < a->browser.count && a->browser.tabs[at].load_job != NULL;
}
