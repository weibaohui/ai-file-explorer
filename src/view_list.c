/*
 * view_list.c —— 列表视图
 *
 * 结构（每行）：
 *   stack
 *     ├ 选中底色（仅选中/光标行）
 *     ├ 隐形 ghost 按钮：整行可点、可右键，交给 CUI 做命中与弹层遮挡
 *     └ 内容行：图标 + 名称 + 大小 + 修改时间 + 种类
 *
 * 只有可见行会被构建（虚拟列表），所以十万级目录也只付可见行的代价。
 * 表头没有交互控件，用上一帧矩形手动命中（只在没有弹层时生效）。
 * 整个区域包在 afe_ui_file_area_begin / afe_ui_file_area_end 里：底下垫着空白处右键的落点，
 * 收尾时画那儿的右键菜单（ui_dialogs.c）。
 * 框选（在空白处按下左键拖动）在 marquee.c：每帧开头 afe_marquee_frame 先更新选择（这一帧画出来
 * 的行就是对的），结尾 afe_file_area_mouse 接住鼠标按下。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <string.h>

static const char *const k_titles[AFE_SORT_COUNT] = {"名称", "大小", "修改时间", "种类"};

static float col_width(afe_sort_key k) {
    switch (k) {
    case AFE_SORT_SIZE:  return AFE_COL_SIZE_W;
    case AFE_SORT_MTIME: return AFE_COL_DATE_W;
    case AFE_SORT_KIND:  return AFE_COL_KIND_W;
    default:             return 0;   /* 名称列弹性 */
    }
}

static bool col_right(afe_sort_key k) { return k == AFE_SORT_SIZE || k == AFE_SORT_MTIME; }

/* ------------------------------------------------------------------ */
/* 表头                                                                */
/* ------------------------------------------------------------------ */

static void list_header(cui_ctx *ui, afe_app *a, afe_pane *p) {
    bool free_input = afe_input_free(ui, a);
    cui_row(ui, .width = CUI_FILL, .height = CUI_PX(28), .align = CUI_ALIGN_CENTER,
            .pad_x = 10, .gap = 8) {
        for (int k = 0; k < AFE_SORT_COUNT; k++) {
            char id[16];
            snprintf(id, sizeof id, "hdr%d", k);
            float w = col_width((afe_sort_key)k);
            bool sorted = p->sort == (afe_sort_key)k;
            bool right = col_right((afe_sort_key)k);

            cui_box(ui, .id = id, .dir = CUI_ROW, .align = CUI_ALIGN_CENTER,
                    .justify = right ? CUI_JUSTIFY_END : CUI_JUSTIFY_START,
                    .gap = 4, .width = w > 0 ? CUI_PX(w) : CUI_FILL, .height = CUI_FILL) {
                if (k == 0) cui_box(ui, .width = CUI_PX(16), .height = CUI_PX(16));   /* 与图标列对齐 */
                cui_text(ui, k_titles[k], .size = 12,
                         .color = sorted ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY);
                if (sorted)
                    cui_icon(ui, p->sort_desc ? CUI_ICON_ARROW_DOWN : CUI_ICON_ARROW_UP, 12,
                             CUI_COLOR_FOREGROUND);
            }
            afe_hit h = afe_hit_rect(ui, id);
            if (free_input && h.clicked) afe_defer_sort(a, (afe_sort_key)k);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 行                                                                  */
/* ------------------------------------------------------------------ */

static void list_row(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, int first_visible) {
    int item = p->dir.view[view_row];
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    bool cursor = p->sel.cursor == item;
    /* 等着被剪切走的项目画淡一点（同访达），粘贴或刷新后恢复 */
    bool cut = afe_clip_cut_item(a, p, name);

    char size[64], date[64];
    afe_fmt_size(e->size, size, sizeof size);
    afe_fmt_time(e->mtime, date, sizeof date);
    if (e->is_dir) snprintf(size, sizeof size, "—");

    cui_push_id_int(ui, view_row);
    cui_box(ui, .id = "row", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_PX(AFE_ROW_H)) {
        if (selected || cursor) {
            float alpha = selected ? (cursor ? 0.22f : 0.14f) : 0.07f;
            cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .radius = 6,
                    .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), alpha));
        }

        bool clicked = cui_button(ui, "", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                                  .full_width = true);
        bool hovered = cui_last_hovered(ui);
        bool rclick = hovered && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);

        if (clicked) {
            p->row_clicked = true;
            int mods = cui_key_mods(ui);
            double now = cui_time(ui);
            bool again = (p->last_click_item == item && now - p->last_click_t < 0.4);
            p->last_click_item = item;
            p->last_click_t = now;
            if (again) afe_defer_open_item(a, item);
            else if (mods & CUI_MOD_PRIMARY) afe_select_toggle(a, item);
            else if (mods & CUI_MOD_SHIFT) afe_select_range(a, item);
            else afe_select_only(a, item);
        }
        if (rclick) {
            p->ctx_row = view_row;
            if (!selected) afe_select_only(a, item);
        }
        /* 按下这一帧记一下：之后挪开够远就是拖动，可以拖到侧栏上（见 drag.c）*/
        if (hovered && !clicked && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && !afe_any_dialog(a))
            afe_drag_press(ui, a, item);
        if (p->ctx_row == view_row) afe_ui_item_menu(ui, a, p, item, true);

        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                .pad_x = 10, .gap = 8) {
            cui_color tint = afe_kind_color(ui, (afe_kind)e->kind);
            cui_color fg = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                        : cui_color_of(ui, CUI_COLOR_FOREGROUND);
            if (cut) { tint = cui_alpha(tint, 0.45f); fg = cui_alpha(fg, 0.45f); }
            cui_icon(ui, afe_kind_icon((afe_kind)e->kind), 16, tint);
            cui_text(ui, name, .size = 13, .nowrap = true, .width = CUI_FILL, .color = fg);
            cui_text(ui, size, .size = 12, .tabular = true, .width = CUI_PX(AFE_COL_SIZE_W),
                     .align = CUI_TEXT_RIGHT, .color = CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, date, .size = 12, .width = CUI_PX(AFE_COL_DATE_W),
                     .align = CUI_TEXT_RIGHT, .color = CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, afe_kind_label((afe_kind)e->kind), .size = 12,
                     .width = CUI_PX(AFE_COL_KIND_W), .color = CUI_COLOR_TEXT_SECONDARY);
        }
    }
    /* 只记前两行：dbg_row 后面几格另有用处（见 afe.h）*/
    if (a->selftest && view_row - first_visible < 2 && view_row - first_visible >= 0) {
        int slot = view_row - first_visible;
        a->dbg_row[slot] = cui_get_rect(ui, cui_make_id(ui, "row"));
        if (slot + 1 > a->dbg_row_count) a->dbg_row_count = slot + 1;
    }
    cui_pop_id(ui);
}

/* ------------------------------------------------------------------ */
/* 视图                                                                */
/* ------------------------------------------------------------------ */

void afe_ui_list(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);                /* 框选进行中的话，先更新选择，这一帧画出来的行就是对的 */
    list_header(ui, a, p);
    cui_separator(ui);

    /* 打不开、正在读、空文件夹：整块都是空白，右键照样有菜单（新建文件夹用得最多的就是空文件夹）*/
    if (p->dir.err) {
        afe_ui_file_area_begin(ui, a);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                   .justify = CUI_JUSTIFY_CENTER) {
            if (cui_empty_state(ui, "这个文件夹打不开", .icon = CUI_ICON_TRIANGLE_ALERT,
                                .description = strerror(p->dir.err), .action = "重试"))
                afe_reload(a);
        }
        afe_ui_file_area_end(ui, a, p);
        return;
    }
    if (p->loading) {
        /* 后台线程正在读：只放一句静态提示，不转圈（转圈就要一直出帧）*/
        afe_ui_file_area_begin(ui, a);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                   .justify = CUI_JUSTIFY_CENTER) {
            cui_empty_state(ui, "正在读取这个文件夹…", .icon = CUI_ICON_FOLDER,
                            .description = "项目很多，或者是网络磁盘；读完会自动出现");
        }
        afe_ui_file_area_end(ui, a, p);
        return;
    }
    if (p->dir.view_count == 0) {
        afe_ui_file_area_begin(ui, a);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                   .justify = CUI_JUSTIFY_CENTER) {
            if (p->query[0])
                cui_empty_state(ui, "没有匹配的项目", .icon = CUI_ICON_SEARCH,
                                .description = "换个关键词，或清空过滤框");
            else if (p->show_hidden)
                cui_empty_state(ui, "这个文件夹是空的", .icon = CUI_ICON_FOLDER);
            else
                cui_empty_state(ui, "这个文件夹是空的", .icon = CUI_ICON_FOLDER,
                                .description = "隐藏文件没有显示");
        }
        afe_ui_file_area_end(ui, a, p);
        return;
    }

    /* 让键盘光标留在可见范围内（用上一帧的可见区间推算） */
    if (p->scroll_to_cursor && p->sel.cursor >= 0 && p->vis_last > p->vis_first) {
        int row = afe_view_row_of_item(&p->dir, p->sel.cursor);
        if (row >= 0) {
            float vh = (float)(p->vis_last - p->vis_first) * AFE_ROW_H;
            if (row < p->vis_first) cui_scroll_to(ui, "rows", (float)row * AFE_ROW_H);
            else if (row >= p->vis_last) cui_scroll_to(ui, "rows", (float)(row + 1) * AFE_ROW_H - vh);
        }
        p->scroll_to_cursor = false;
    }

    afe_ui_file_area_begin(ui, a);
    /* 四周的留白放在里面：外面垫底的那块画布连留白也算，贴着边缘右键也有菜单 */
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad_x = 6, .pad_y = 4) {
        int first, last;
        cui_virtual_list(ui, "rows", p->dir.view_count, AFE_ROW_H, CUI_FILL, &first, &last) {
            for (int k = first; k < last; k++) list_row(ui, a, p, k, first);
        }
        p->vis_first = first;
        p->vis_last = last;
        p->page_rows = last - first;
    }
    afe_ui_file_area_end(ui, a, p);
    afe_file_area_mouse(ui, a, p);              /* 左键按在空白处：取消选择，或者开始框选 */
}
