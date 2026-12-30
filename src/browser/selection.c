#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"
#include <sys/stat.h>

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

/* 改一项的选中状态，顺带增量维护选中数和字节数（O(1)，不用每次全量重算）*/
static void sel_set(afe_pane *p, int item, bool on) {
    afe_sel *s = &p->sel;
    if (item < 0 || item >= p->dir.count || s->flags[item] == on) return;
    s->flags[item] = on;
    if (on) { s->count++; s->bytes += p->dir.items[item].size; }
    else { s->count--; s->bytes -= p->dir.items[item].size; }
}

void afe_selection_reset(afe_pane *p) {
    afe_sel *s = &p->sel;
    sel_reserve(s, p->dir.count);
    memset(s->flags, 0, (size_t)p->dir.count * sizeof *s->flags);
    s->cursor = s->anchor = -1;
    s->count = 0;
    s->bytes = 0;
}

/* 监听增量改条目表时，选中标记也按下标跟着挪，不整份重来。 */
void afe_selection_item_added(afe_pane *p, int item) {
    if (item < 0 || item >= p->dir.count) return;
    sel_reserve(&p->sel, p->dir.count);
    p->sel.flags[item] = false;
}

void afe_selection_item_removed(afe_pane *p, int item, uint64_t old_size) {
    afe_sel *s = &p->sel;
    if (item < 0 || item > p->dir.count) return;
    bool selected = s->flags && item < s->cap && s->flags[item];
    if (s->flags && s->cap > item)
        memmove(s->flags + item, s->flags + item + 1,
                (size_t)(p->dir.count - item) * sizeof *s->flags);
    if (s->flags && p->dir.count < s->cap) s->flags[p->dir.count] = false;
    if (selected) {
        s->count--;
        s->bytes -= old_size;
    }
    if (s->cursor == item) s->cursor = -1;
    else if (s->cursor > item) s->cursor--;
    if (s->anchor == item) s->anchor = -1;
    else if (s->anchor > item) s->anchor--;
}

void afe_selection_item_replaced(afe_pane *p, int item, uint64_t old_size) {
    afe_sel *s = &p->sel;
    if (item < 0 || item >= p->dir.count) return;
    if (!s->flags || item >= s->cap || !s->flags[item]) return;
    s->bytes = s->bytes - old_size + p->dir.items[item].size;
}

/* 批量补丁后一次挪好选中标记、光标、锚点和选中字节数，不再逐项 memmove。 */
void afe_selection_patch_batch(afe_pane *p, int old_count, const int *remap,
                               const afe_patch_plan *plans, int n) {
    afe_sel *s = &p->sel;
    int new_count = p->dir.count;
    bool had_flags = s->flags != NULL;
    int old_cap = s->cap;
    bool has_removes = false;
    int count_delta = 0;
    int64_t bytes_delta = 0;
    for (int i = 0; i < n; i++) {
        const afe_patch_plan *plan = &plans[i];
        if (plan->status == AFE_PATCH_REMOVED) has_removes = true;
        if (plan->status != AFE_PATCH_REMOVED && plan->status != AFE_PATCH_REPLACED) continue;
        int old_item = plan->item;
        if (!had_flags || old_item < 0 || old_item >= old_cap || !s->flags[old_item]) continue;
        if (plan->status == AFE_PATCH_REMOVED) {
            count_delta--;
            bytes_delta -= (int64_t)plan->old_size;
        } else {
            int item = old_item < old_count ? remap[old_item] : -1;
            if (item >= 0 && item < new_count)
                bytes_delta += (int64_t)p->dir.items[item].size - (int64_t)plan->old_size;
        }
    }
    if (!has_removes) {
        /* 新增/替换不挪旧下标：选中标记原地不动，只补新条目和选中字节数。 */
        sel_reserve(s, new_count);
        if (!had_flags) {
            if (new_count > 0) memset(s->flags, 0, (size_t)new_count * sizeof *s->flags);
        } else {
            if (old_cap < old_count)
                memset(s->flags + old_cap, 0, (size_t)(old_count - old_cap) * sizeof *s->flags);
            if (new_count > old_count)
                memset(s->flags + old_count, 0,
                       (size_t)(new_count - old_count) * sizeof *s->flags);
        }
        s->count += count_delta;
        if (s->count < 0) s->count = 0;
        int64_t bytes = (int64_t)s->bytes + bytes_delta;
        s->bytes = bytes > 0 ? (uint64_t)bytes : 0;
        return;
    }
    int old_cursor = s->cursor, old_anchor = s->anchor;
    sel_reserve(s, new_count);
    if (!had_flags && new_count > 0) memset(s->flags, 0, (size_t)new_count * sizeof *s->flags);
    int last = 0;
    for (int old = 0; old < old_count; old++) {
        int item = remap[old];
        if (item < 0) continue;
        bool selected = had_flags && old < old_cap && s->flags[old];
        s->flags[item] = selected;
        if (item + 1 > last) last = item + 1;
    }
    if (new_count > last)
        memset(s->flags + last, 0, (size_t)(new_count - last) * sizeof *s->flags);
    s->count += count_delta;
    if (s->count < 0) s->count = 0;
    int64_t bytes = (int64_t)s->bytes + bytes_delta;
    s->bytes = bytes > 0 ? (uint64_t)bytes : 0;
    s->cursor = old_cursor >= 0 ? (old_cursor < old_count ? remap[old_cursor] : -1) : -1;
    s->anchor = old_anchor >= 0 ? (old_anchor < old_count ? remap[old_anchor] : -1) : -1;
}

void afe_selection_prune_to_view(afe_pane *p) {
    for (int i = 0; i < p->dir.count; i++)
        if (p->sel.flags[i] && afe_view_row_of_item(&p->dir, i) < 0)
            sel_set(p, i, false);

    if (p->dir.view_count <= 0) {
        if (p->sel.cursor >= 0) p->sel.cursor = -1;
        if (p->sel.anchor >= 0) p->sel.anchor = -1;
        return;
    }
    if (p->sel.cursor >= 0 && afe_view_row_of_item(&p->dir, p->sel.cursor) < 0)
        p->sel.cursor = p->dir.view[0];
    if (p->sel.anchor >= 0 && afe_view_row_of_item(&p->dir, p->sel.anchor) < 0)
        p->sel.anchor = p->dir.view[0];
}

void afe_clear_selection(afe_app *a) { afe_selection_reset(afe_active(a)); }

void afe_select_only(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) { afe_selection_reset(p); return; }
    sel_reserve(&p->sel, p->dir.count);
    memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    p->sel.flags[item] = true;
    p->sel.cursor = p->sel.anchor = item;
    p->sel.count = 1;
    p->sel.bytes = p->dir.items[item].size;
}

void afe_select_toggle(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) return;
    sel_reserve(&p->sel, p->dir.count);
    sel_set(p, item, !p->sel.flags[item]);
    p->sel.cursor = p->sel.anchor = item;
}

void afe_select_range(afe_app *a, int item) {
    afe_pane *p = afe_active(a);
    if (item < 0 || item >= p->dir.count) return;
    int r1 = afe_view_row_of_item(&p->dir, item);
    if (r1 < 0) return;
    int anchor = p->sel.anchor;
    int r0 = anchor >= 0 ? afe_view_row_of_item(&p->dir, anchor) : -1;
    if (r0 < 0) {
        /* 还没有有效锚点时，以第一个已选中的项作锚点；一项都没选就以这次的目标作锚点 */
        anchor = -1;
        for (int r = 0; r < p->dir.view_count; r++) {
            int i = p->dir.view[r];
            if (p->sel.flags && p->sel.flags[i]) {
                anchor = i;
                r0 = r;
                break;
            }
        }
        if (r0 < 0) {
            anchor = item;
            r0 = r1;
        }
    }
    if (r0 > r1) { int t = r0; r0 = r1; r1 = t; }
    sel_reserve(&p->sel, p->dir.count);
    memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    p->sel.count = 0;
    p->sel.bytes = 0;
    for (int r = r0; r <= r1; r++) sel_set(p, p->dir.view[r], true);
    p->sel.cursor = item;
    p->sel.anchor = anchor;
}

void afe_select_all(afe_app *a) {
    afe_pane *p = afe_active(a);
    sel_reserve(&p->sel, p->dir.count);
    memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
    p->sel.count = 0;
    p->sel.bytes = 0;
    for (int r = 0; r < p->dir.view_count; r++) sel_set(p, p->dir.view[r], true);
    p->sel.cursor = p->dir.view_count ? p->dir.view[p->dir.view_count - 1] : -1;
    p->sel.anchor = p->dir.view_count ? p->dir.view[0] : -1;
}

void afe_select_marquee(afe_app *a, const uint8_t *base, int first, int last,
                        bool reset, int prev_first, int prev_last, afe_view_hit_fn hit, void *user) {
    afe_pane *p = afe_active(a);
    sel_reserve(&p->sel, p->dir.count);
    if (first < 0) first = 0;
    if (last > p->dir.view_count) last = p->dir.view_count;
    if (last < first) last = first;
    if (reset) {
        if (base) memcpy(p->sel.flags, base, (size_t)p->dir.count * sizeof *p->sel.flags);
        else memset(p->sel.flags, 0, (size_t)p->dir.count * sizeof *p->sel.flags);
        sel_recount(p);
    } else {
        if (prev_first < 0) prev_first = 0;
        if (prev_last > p->dir.view_count) prev_last = p->dir.view_count;
        for (int r = prev_first; r < prev_last; r++) {
            int i = p->dir.view[r];
            sel_set(p, i, base && base[i]);
        }
    }
    p->sel.cursor = p->sel.anchor = -1;
    for (int r = first; r < last; r++) {
        if (!hit(r, user)) continue;
        int i = p->dir.view[r];
        sel_set(p, i, true);
        if (p->sel.cursor < 0) p->sel.cursor = i;
        p->sel.anchor = i;
    }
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

/* 方向键按行列移动：只有图标和缩略图视图按格子排，用 grid_cols 换算行列。
 * 列表、多栏、照片视图保持原来的行为（照片是变高瀑布，不属于格子布局）。 */
void afe_move_cursor_spatial(afe_app *a, int dx, int dy, bool extend) {
    afe_pane *p = afe_active(a);
    if (p->view != AFE_VIEW_GRID && p->view != AFE_VIEW_THUMB) {
        if (dy != 0) afe_move_cursor(a, dy, extend);
        return;
    }
    int n = p->dir.view_count;
    if (n <= 0) return;
    int cols = p->grid_cols;
    if (cols < 1) {                        /* 首帧布局还没算出来：退回按序号挪 */
        int delta = dx != 0 ? dx : dy;
        if (delta != 0) afe_move_cursor(a, delta, extend);
        return;
    }
    int view_row = p->sel.cursor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
    if (view_row < 0) {
        int next = (dx > 0 || dy > 0) ? 0 : n - 1;
        afe_cursor_to(a, p->dir.view[next], extend);
        return;
    }
    int row = view_row / cols, col = view_row % cols;
    int next;
    if (dx != 0) {
        int next_col = col + dx;
        if (next_col < 0 || next_col >= cols) return;     /* 行首/行尾：留在原处 */
        next = row * cols + next_col;
    } else if (dy != 0) {
        int next_row = row + dy;
        if (next_row < 0) return;                          /* 第一行再往上：留在原处 */
        next = next_row * cols + col;
    } else {
        return;
    }
    if (next < 0 || next >= n) return;                     /* 下一行没有这一列：留在原处 */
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
void afe_selection_capture(afe_name_list *l, const afe_pane *p) {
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
void afe_selection_restore_names(afe_pane *p, afe_name_list *l) {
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
