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
 * 放不下所有栏时，只画最后几栏（最右栏占满剩下的宽度）。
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

static void center_row(cui_ctx *ui, int row, int page) {
    float y = (float)row * AFE_ROW_H - (float)(page / 2) * AFE_ROW_H;
    cui_scroll_to(ui, "rows", y < 0 ? 0 : y);
}

static void row_content(cui_ctx *ui, const afe_dir *d, int item, bool cut) {
    const afe_entry *e = &d->items[item];
    const char *name = afe_entry_name(d, item);
    cui_color tint = afe_entry_color(ui, e);
    cui_color fg = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                : cui_color_of(ui, CUI_COLOR_FOREGROUND);
    if (cut) { tint = cui_alpha(tint, 0.45f); fg = cui_alpha(fg, 0.45f); }
    cui_icon(ui, afe_entry_icon(e), 16, tint);
    cui_text(ui, name, .size = 13, .nowrap = true, .width = CUI_FILL, .color = fg);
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
    cui_box(ui, .id = "row", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_PX(AFE_ROW_H)) {
        if (lead) {
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .radius = 6,
                    .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), COL_BG_ALPHA_LEAD));
        }
        bool clicked = cui_button(ui, "", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                  .full_width = true);
        if (clicked) {
            p->row_clicked = true;
            if (!p->loading) afe_defer_column_activate(a, column, item);
        }
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                .pad_x = 10, .gap = 8) {
            row_content(ui, d, item, false);
        }
    }
    cui_pop_id(ui);
}

static void column_row_right(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, int first_visible) {
    int item = p->dir.view[view_row];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    bool cursor = p->sel.cursor == item;
    bool cut = afe_clip_cut_item(a, p, name);

    cui_push_id_int(ui, view_row);
    cui_box(ui, .id = "row", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_PX(AFE_ROW_H)) {
        if (selected || cursor) {
            float alpha = selected ? (cursor ? 0.22f : 0.14f) : 0.07f;
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .radius = 6,
                    .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), alpha));
        }
        bool clicked = cui_button(ui, "", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                  .full_width = true);
        afe_ui_item_input(ui, a, p, view_row, clicked, cui_get_rect(ui, cui_last_id(ui)));
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                .pad_x = 10, .gap = 8) {
            row_content(ui, &p->dir, item, cut);
        }
    }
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
    cui_box(ui, .id = "col", .width = CUI_PX(AFE_COLUMN_W), .height = CUI_FILL,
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

void afe_ui_columns(cui_ctx *ui, afe_app *a, afe_pane *p) {
    a->test.row_count = 0;
    a->test.exec = (cui_rect){0};

    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float w = area.w > 0 ? area.w : 800.0f;
    int page = page_rows_for(area);
    int logical = p->col_count + 1;
    int fit = (int)((w + 1.0f) / (AFE_COLUMN_W + 1.0f));
    if (fit < 1) fit = 1;
    int show = logical < fit ? logical : fit;
    int first = logical - show;
    if (first < 0) first = 0;

    bool retry = false;
    int action = 0;
    afe_ui_file_area_begin(ui, a);
    cui_row(ui, .id = "columns", .width = CUI_FILL, .height = CUI_FILL, .clip = true) {
        for (int k = first; k < logical; k++) {
            if (k > first) cui_separator(ui);
            if (k < p->col_count) column_left(ui, a, p, k, page);
            else column_right(ui, a, p, page, &retry, &action);
        }
    }
    afe_ui_file_area_end(ui, a, p);
    if (retry) afe_reload(a);
    else if (action) afe_ui_placeholder_resolve(a, action);
    else afe_file_area_mouse(ui, a, p);
}
