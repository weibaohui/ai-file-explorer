/*
 * view_columns.c —— 多栏视图（访达的列视图）
 *
 * 左边各栏是上层目录的快照（p->cols），最右一栏就是当前目录 p->dir。
 * 单击右栏的文件夹，把当前目录压进左栏，新目录在后台读完后成为最右栏；
 * 单击左栏的文件夹，截断它右边的栏并展开它；单击左栏的文件，把那一栏的
 * 目录重新读取后移回最右栏并选中该文件。读取期间左栏的点击不排队，
 * 免得到时候栏位已经移动、点到了另一个目录项。
 *
 * 读取新的一栏期间，p->dir 和 cols 保持原样，成功后才统一提交；失败时
 * 原来的栏都还在。栏数超过 AFE_COLUMN_MAX 时淘汰最旧的一栏；窗口宽度
 * 放不下所有栏时，只画最后几栏（最右栏占满剩下的宽度）。栏间的分隔条可以
 * 左右拖动来改变左栏宽度；拖动期间固定当前可见范围，松手后再按新宽度重排。
 * 每栏只构建可见行（cui_virtual_list），栏里的滚动位置按目录路径做身份。
 * 多栏视图不框选，点空白只取消选择。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"

#include <stdio.h>
#include <string.h>

#define COL_BG_ALPHA_LEAD 0.16f

static int page_rows_for(cui_rect area) {
    float h = area.h > 0 ? area.h - 8.0f : 600.0f;
    int n = (int)(h / AFE_ROW_H);
    return n > 0 ? n : 1;
}

static float column_width(const afe_column *c) {
    return c->width > 0 ? AFE_MAX(c->width, AFE_COLUMN_MIN_W) : AFE_COLUMN_W;
}

/* 从最右栏往左装：每栏按自己的宽度算，最右栏至少留出 AFE_COLUMN_MIN_W。 */
static int columns_first_visible(const afe_pane *p, float area_w) {
    int first = p->col_count;
    float used = AFE_COLUMN_MIN_W;
    while (first > 0) {
        float next = used + AFE_COLUMN_HANDLE_W + column_width(&p->cols[first - 1]);
        if (next > area_w) break;
        used = next;
        first--;
    }
    return first;
}

/* 拖动 column 右边的分隔条时，column 最多能到多宽：其他可见栏和分隔条都不缩，最右栏留最小值。 */
static float columns_resize_max(const afe_pane *p, int column, int first, float area_w) {
    int logical = p->col_count + 1;
    float used = (float)(logical - first - 1) * AFE_COLUMN_HANDLE_W + AFE_COLUMN_MIN_W;
    for (int k = first; k < p->col_count; k++)
        if (k != column) used += column_width(&p->cols[k]);
    float max_w = area_w - used;
    return max_w > AFE_COLUMN_MIN_W ? max_w : AFE_COLUMN_MIN_W;
}

static void columns_resize_tick(cui_ctx *ui, afe_app *a, afe_pane *p, float area_w, int *first) {
    if (p->column_resize < 0) return;
    int column = p->column_resize;
    if (column < 0 || column >= p->col_count) {
        p->column_resize = -1;
        return;
    }
    int frozen = p->column_resize_first;
    if (frozen < 0 || frozen > column) frozen = column;
    *first = frozen;
    float max_w = columns_resize_max(p, column, frozen, area_w);
    float width = p->column_resize_w0 + (cui_mouse_pos(ui).x - p->column_resize_x0);
    p->cols[column].width = AFE_MIN(AFE_MAX(width, AFE_COLUMN_MIN_W), max_w);
    if (!cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
        p->column_resize = -1;
        if (!afe_columns_save_widths(a, p)) p->cols[column].width = p->column_resize_w0;
    }
}

static void center_row(cui_ctx *ui, int row, int page) {
    float y = (float)row * AFE_ROW_H - (float)(page / 2) * AFE_ROW_H;
    cui_scroll_to(ui, "rows", y < 0 ? 0 : y);
}

static void row_content(cui_ctx *ui, afe_app *a, const afe_dir *d, int item, bool cut) {
    const afe_entry *e = &d->items[item];
    afe_view_row_name(ui, a, e, afe_entry_name(d, item), cut);
    if (e->is_dir)
        cui_icon(ui, CUI_ICON_CHEVRON_RIGHT, 12, CUI_COLOR_TEXT_MUTED);
}

static void column_row_left(cui_ctx *ui, afe_app *a, afe_pane *p, int column, int view_row) {
    afe_column *c = &p->cols[column];
    afe_dir *d = &c->dir;
    if (view_row < 0 || view_row >= d->view_count) return;
    int item = d->view[view_row];
    bool lead = c->lead_item == item;

    cui_push_id_int(ui, view_row);
    {
        bool clicked = afe_view_row_begin(ui, lead ? COL_BG_ALPHA_LEAD : 0.0f);
        if (clicked) {
            p->row_clicked = true;
            if (!p->loading) afe_defer_column_activate(a, column, item);
        }
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                .pad_x = 10, .gap = 8) {
            row_content(ui, a, d, item, false);
        }
    }
    afe_view_row_end(ui);
    cui_pop_id(ui);
}

static void column_row_right(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, int first_visible) {
    int item = p->dir.view[view_row];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    bool cursor = p->sel.cursor == item;
    bool cut = afe_clip_cut_item(a, p, name);

    cui_push_id_int(ui, view_row);
    {
        float bg_alpha = (selected || cursor) ? (selected ? (cursor ? 0.22f : 0.14f) : 0.07f) : 0.0f;
        bool clicked = afe_view_row_begin(ui, bg_alpha);
        afe_ui_item_input(ui, a, p, view_row, clicked, cui_get_rect(ui, cui_last_id(ui)));
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                .pad_x = 10, .gap = 8) {
            row_content(ui, a, &p->dir, item, cut);
        }
    }
    afe_view_row_end(ui);
    if (a->test.enabled && view_row - first_visible >= 0 && view_row - first_visible < 2) {
        int slot = view_row - first_visible;
        a->test.row[slot] = cui_get_rect(ui, cui_make_id(ui, "row"));
        if (slot + 1 > a->test.row_count) a->test.row_count = slot + 1;
    }
    cui_pop_id(ui);
}

static void column_left(cui_ctx *ui, afe_app *a, afe_pane *p, int column, int page) {
    afe_column *c = &p->cols[column];
    afe_dir *d = &c->dir;
    cui_push_id(ui, d->path[0] ? d->path : "?");
    if (c->reveal) {
        int row = c->lead_item >= 0 ? afe_view_row_of_item(d, c->lead_item) : -1;
        if (row >= 0) center_row(ui, row, page);
        c->reveal = false;
    }
    cui_box(ui, .id = "col", .width = CUI_PX(column_width(c)), .height = CUI_FILL,
            .pad_y = 4, .clip = true) {
        int first, last;
        cui_virtual_list(ui, "rows", d->view_count, AFE_ROW_H, CUI_FILL, &first, &last) {
            for (int k = first; k < last; k++) column_row_left(ui, a, p, column, k);
        }
    }
    cui_pop_id(ui);
}

static void column_right(cui_ctx *ui, afe_app *a, afe_pane *p, int page, bool *retry, int *action) {
    cui_push_id(ui, p->dir.path[0] ? p->dir.path : "?");
    if (p->dir.err || p->dir.view_count == 0) {
        cui_box(ui, .id = "col", .width = CUI_FILL, .height = CUI_FILL, .pad_y = 4, .clip = true) {
            afe_ui_directory_placeholder_content(ui, a, p, retry, action);
        }
        p->vis_first = p->vis_last = 0;
        p->page_rows = 0;
    } else {
        if (p->scroll_to_cursor) {
            int row = p->sel.cursor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
            if (row >= 0) center_row(ui, row, page);
            p->scroll_to_cursor = false;
        }
        cui_box(ui, .id = "col", .width = CUI_FILL, .height = CUI_FILL, .pad_y = 4, .clip = true) {
            int first, last;
            cui_virtual_list(ui, "rows", p->dir.view_count, AFE_ROW_H, CUI_FILL, &first, &last) {
                for (int k = first; k < last; k++) column_row_right(ui, a, p, k, first);
            }
            p->vis_first = first;
            p->vis_last = last;
            p->page_rows = last - first;
        }
    }
    cui_pop_id(ui);
}

typedef struct {
    afe_pane *p;
    int column;
} column_split_paint;

static void paint_column_split(cui_ctx *ui, cui_rect rect, void *user) {
    const column_split_paint *s = user;
    cui_vec2 m = cui_mouse_pos(ui);
    bool hovered = m.x >= rect.x && m.x < rect.x + rect.w && m.y >= rect.y && m.y < rect.y + rect.h;
    bool active = s->p->column_resize == s->column;
    float thickness = active || hovered ? 2.0f : 1.0f;
    cui_color color = active ? cui_color_of(ui, CUI_COLOR_ACCENT)
                            : hovered ? cui_color_of(ui, CUI_COLOR_BORDER_STRONG)
                                      : cui_color_of(ui, CUI_COLOR_BORDER);
    cui_rect line = { rect.x + (rect.w - thickness) * 0.5f, rect.y, thickness, rect.h };
    cui_draw_rect(ui, line, CUI_CORNERS(thickness * 0.5f), color);
}

static bool column_splitter(cui_ctx *ui, afe_pane *p, int column, int first) {
    cui_push_id(ui, "colsplit");
    cui_push_id_int(ui, column);
    column_split_paint paint = { p, column };
    cui_canvas_result r = cui_canvas(ui, "handle", CUI_PX(AFE_COLUMN_HANDLE_W), CUI_FILL,
                                     paint_column_split, &paint, sizeof paint);
    cui_pop_id(ui);
    cui_pop_id(ui);
    bool active = p->column_resize == column;
    if (r.hovered || r.pressed || active) cui_set_cursor(ui, CUI_CURSOR_RESIZE_EW);
    bool hit = r.hovered || r.pressed || active;
    if (r.hovered && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && p->column_resize < 0 &&
        column >= 0 && column < p->col_count) {
        p->column_resize = column;
        p->column_resize_first = first;
        p->column_resize_x0 = cui_mouse_pos(ui).x;
        p->column_resize_w0 = column_width(&p->cols[column]);
    }
    return hit;
}

void afe_ui_columns(cui_ctx *ui, afe_app *a, afe_pane *p) {
    a->test.row_count = 0;
    a->test.exec = (cui_rect){0};

    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float w = area.w > 0 ? area.w : 800.0f;
    int page = page_rows_for(area);
    int logical = p->col_count + 1;
    int first = columns_first_visible(p, w);
    columns_resize_tick(ui, a, p, w, &first);

    bool retry = false;
    int action = 0;
    bool split_hit = p->column_resize >= 0;
    afe_ui_file_area_begin(ui, a);
    cui_row(ui, .id = "columns", .width = CUI_FILL, .height = CUI_FILL, .clip = true) {
        for (int k = first; k < logical; k++) {
            if (k > first && column_splitter(ui, p, k - 1, first)) split_hit = true;
            if (k < p->col_count) column_left(ui, a, p, k, page);
            else column_right(ui, a, p, page, &retry, &action);
        }
    }
    afe_ui_file_area_end(ui, a, p);
    if (retry) afe_reload(a);
    else if (action) afe_ui_placeholder_resolve(a, action);
    else if (!split_hit) afe_file_area_mouse(ui, a, p);
}
