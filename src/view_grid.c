/*
 * view_grid.c —— 图标视图
 *
 * 每行放 N 个格子，N 由区域宽度算出来；行本身走虚拟列表，所以只构建可见的
 * 那些行。格子用 hoverable 卡片当点击面：高度自由、能右键、选中时描强调色边。
 * 整个区域包在 afe_ui_file_area_begin / afe_ui_file_area_end 里：底下垫着空白处右键的落点
 * （格子右边的空当、最后一排下面的空白都算），收尾时画那儿的右键菜单（ui_dialogs.c）。
 * 框选（在空白处按下左键拖动）在 marquee.c，列表视图和图标视图共用一套。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <string.h>

static void grid_cell(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row) {
    int item = p->dir.view[view_row];
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    /* 等着被剪切走的格子画淡一点（同访达），粘贴或刷新后恢复 */
    bool cut = afe_clip_cut_item(a, p, name);

    cui_push_id_int(ui, view_row);
    /* 卡片是作用域控件，要拿返回值就显式用 begin/end */
    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = "cell", .hoverable = true, .selected = selected,
        .width = CUI_PX(AFE_GRID_CELL_W), .height = CUI_PX(AFE_GRID_CELL_H),
        .pad = 8, .gap = 6, .align = CUI_ALIGN_CENTER,
    });
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 6,
               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_color tint = afe_kind_color(ui, (afe_kind)e->kind);
        cui_color fg = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                    : cui_color_of(ui, CUI_COLOR_FOREGROUND);
        if (cut) { tint = cui_alpha(tint, 0.45f); fg = cui_alpha(fg, 0.45f); }
        cui_icon(ui, afe_kind_icon((afe_kind)e->kind), 32, tint);
        cui_text(ui, name, .size = 12, .nowrap = true, .align = CUI_TEXT_CENTER,
                 .width = CUI_FILL, .line_height = 1.3f, .color = fg);
    }
    cui_card_end(ui);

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
    if (p->ctx_row == view_row) afe_ui_item_menu(ui, a, p, item, false);
    cui_tooltip(ui, name);
    cui_pop_id(ui);
}

void afe_ui_grid(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);                /* 框选进行中的话，先更新选择，这一帧画出来的格子就是对的 */
    if (p->dir.err || p->loading || p->dir.view_count == 0) {
        /* 后台线程正在读时只放一句静态提示，不转圈（转圈就要一直出帧）*/
        bool retry = false;
        afe_ui_file_area_begin(ui, a);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                   .justify = CUI_JUSTIFY_CENTER) {
            if (p->dir.err)
                retry = cui_empty_state(ui, "这个文件夹打不开", .icon = CUI_ICON_TRIANGLE_ALERT,
                                         .description = strerror(p->dir.err), .action = "重试");
            else if (p->loading)
                cui_empty_state(ui, "正在读取这个文件夹…", .icon = CUI_ICON_FOLDER,
                                .description = "项目很多，或者是网络磁盘；读完会自动出现");
            else if (p->query[0])
                cui_empty_state(ui, "没有匹配的项目", .icon = CUI_ICON_SEARCH,
                                .description = "换个关键词，或清空过滤框");
            else
                cui_empty_state(ui, "这个文件夹是空的", .icon = CUI_ICON_FOLDER);
        }
        afe_ui_file_area_end(ui, a, p);
        if (retry) afe_reload(a);
        return;
    }

    /* 用上一帧的区域宽度定每行列数 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float w = area.w > 0 ? area.w : 800.0f;
    int cols = (int)((w - 20.0f) / (AFE_GRID_CELL_W + AFE_GRID_GAP));
    if (cols < 1) cols = 1;
    p->grid_cols = cols;
    int row_count = (p->dir.view_count + cols - 1) / cols;

    if (p->scroll_to_cursor && p->sel.cursor >= 0 && p->vis_last > p->vis_first) {
        int view_row = afe_view_row_of_item(&p->dir, p->sel.cursor);
        int grow = view_row >= 0 ? view_row / cols : -1;
        if (grow >= 0) {
            float vh = (float)(p->vis_last - p->vis_first) * AFE_GRID_ROW_H;
            if (grow < p->vis_first) cui_scroll_to(ui, "gridrows", (float)grow * AFE_GRID_ROW_H);
            else if (grow >= p->vis_last) cui_scroll_to(ui, "gridrows", (float)(grow + 1) * AFE_GRID_ROW_H - vh);
        }
        p->scroll_to_cursor = false;
    }

    afe_ui_file_area_begin(ui, a);
    /* 四周的留白放在里面：外面垫底的那块画布连留白也算，贴着边缘右键也有菜单 */
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 10) {
        int first, last;
        cui_virtual_list(ui, "gridrows", row_count, AFE_GRID_ROW_H, CUI_FILL, &first, &last) {
            for (int r = first; r < last; r++) {
                cui_row(ui, .width = CUI_FILL, .height = CUI_PX(AFE_GRID_CELL_H),
                        .gap = AFE_GRID_GAP, .align = CUI_ALIGN_START) {
                    for (int c = 0; c < cols; c++) {
                        int idx = r * cols + c;
                        if (idx < p->dir.view_count) grid_cell(ui, a, p, idx);
                        else cui_box(ui, .width = CUI_PX(AFE_GRID_CELL_W), .height = CUI_PX(1));
                    }
                }
            }
        }
        p->vis_first = first;
        p->vis_last = last;
        p->page_rows = (last - first) * cols;
    }
    afe_ui_file_area_end(ui, a, p);
    afe_file_area_mouse(ui, a, p);              /* 左键按在空白处：取消选择，或者开始框选 */
}
