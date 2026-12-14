/*
 * view_style.c —— 图标、缩略图、照片三个视图共用的格子外观
 *
 * 访达的图标和画廊视图里，项目直接排在文件区背景上：项目之间只留空白，
 * 选中的那个才有一圈强调色。这里照这个做法画，不再给每个格子画一张带
 * 1px 边框的卡片——两张卡片挨在一起就是两条边线，看起来像 2px 的双线。
 * 选中底色和强调色描边都只画一层；格子本身的留白、缝隙由 views.h 里的
 * AFE_VIEW_MARGIN / AFE_GRID_GAP 统一给出。
 */
#include "internal.h"

afe_view_cell afe_view_cell_begin(cui_ctx *ui, float w, float h, bool selected) {
    cui_color bg = CUI_TRANSPARENT;
    if (selected) bg = cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), 0.16f);

    /* 叠层的最底下是整格的空白画布：它就是格子的点击面，内容画在它上面。
     * 内容里的图标和文字不是交互控件，不会把这一下抢走 */
    cui_box_begin(ui, &(cui_box){
        .id = "cell", .dir = CUI_STACK, .width = CUI_PX(w), .height = CUI_PX(h),
        .radius = 6, .bg = bg,
    });
    cui_canvas_result hit = cui_canvas(ui, "hit", CUI_FILL, CUI_FILL, NULL, NULL, 0);
    return (afe_view_cell){ .rect = hit.rect, .clicked = hit.clicked, .selected = selected };
}

void afe_view_cell_end(cui_ctx *ui, afe_view_cell cell) {
    /* 选中的项目在内容上面再描一圈单线。照片铺满格子时底下的选中底色看不见，
     * 这圈线就是它的选中提示（和访达画廊视图里选中的缩略图一样） */
    if (cell.selected && cell.rect.w > 1 && cell.rect.h > 1) {
        cui_rect r = { cell.rect.x + 0.75f, cell.rect.y + 0.75f,
                       cell.rect.w - 1.5f, cell.rect.h - 1.5f };
        cui_draw_rect_border(ui, r, CUI_CORNERS(6), CUI_TRANSPARENT,
                             cui_color_of(ui, CUI_COLOR_ACCENT), 1.5f);
    }
    cui_box_end(ui);
}
