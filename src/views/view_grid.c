/*
 * view_grid.c —— 图标视图
 *
 * 每行放 N 个格子，N 由区域宽度算出来；行本身走虚拟列表，所以只构建可见的
 * 那些行。格子用 hoverable 卡片当点击面：高度自由、能右键、选中时描强调色边。
 * 可执行文件和列表视图里一样认得出来：终端的图标、绿色的，名字底下带一个「可执行」徽标。
 * 整个区域包在 afe_ui_file_area_begin / afe_ui_file_area_end 里：底下垫着空白处右键的落点
 * （格子右边的空当、最后一排下面的空白都算），收尾时画那儿的右键菜单（file_area.c）。
 * 框选（在空白处按下左键拖动）在 marquee.c，列表视图和图标视图共用一套。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"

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
    afe_view_cell cell = afe_view_cell_begin(ui, AFE_GRID_CELL_W, AFE_GRID_CELL_H, selected, false);
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 6,
               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_color tint = afe_entry_color(ui, e);
        cui_texture pack = afe_entry_pack_texture(a, e);
        if (cut) tint = cui_alpha(tint, 0.45f);
        if (pack) cui_image(ui, pack, .width = CUI_PX(32), .height = CUI_PX(32),
                            .tint = cut ? (cui_color){ 255, 255, 255, 115 } : (cui_color){ 255, 255, 255, 255 });
        else cui_icon(ui, afe_entry_icon(e), 32, tint);
        afe_view_cell_name(ui, a, e, name, cut);
    }
    afe_view_cell_end(ui, cell);

    afe_view_cell_input(ui, a, p, view_row, e, name, cell.clicked, cell.rect);
    cui_pop_id(ui);
}

void afe_ui_grid(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);                /* 框选进行中的话，先更新选择，这一帧画出来的格子就是对的 */
    a->test.exec = (cui_rect){0};                /* 每帧重新记：看得见的头一个可执行文件的徽标（自测用，同列表视图）*/
    if (afe_ui_directory_placeholder(ui, a, p)) return;

    /* 用上一帧的区域宽度定每行列数 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float w = area.w > 0 ? area.w : 800.0f;
    int cols = (int)((w - AFE_VIEW_MARGIN * 2.0f) / (AFE_GRID_CELL_W + AFE_GRID_GAP));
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
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = AFE_VIEW_MARGIN) {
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
