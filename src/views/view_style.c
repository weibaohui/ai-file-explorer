/*
 * view_style.c —— 图标、缩略图、照片三个视图共用的格子外观
 *
 * 访达的图标和画廊视图里，项目直接排在文件区背景上：项目之间只留空白，
 * 只有选中的那个铺一层强调色。这里照这个做法画，不再给每个格子画一张带
 * 1px 边框的卡片——两张卡片挨在一起就是两条边线，看起来像 2px 的双线。
 * 选中底色只画一层；照片视图的底色被贴图盖住，才再补一圈强调色描边。
 * 格子本身的留白、缝隙由 views.h 里的 AFE_VIEW_MARGIN / AFE_GRID_GAP
 * （照片视图用 AFE_PHOTO_GAP）统一给出。
 */
#include "internal.h"

afe_view_cell afe_view_cell_begin(cui_ctx *ui, float w, float h, bool selected, bool outline) {
    cui_color bg = CUI_TRANSPARENT;
    if (selected) bg = cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), 0.16f);

    /* 叠层的最底下是整格的空白画布：它就是格子的点击面，内容画在它上面。
     * 内容里的图标和文字不是交互控件，不会把这一下抢走 */
    cui_box_begin(ui, &(cui_box){
        .id = "cell", .dir = CUI_STACK, .width = CUI_PX(w), .height = CUI_PX(h),
        .radius = 6, .bg = bg,
    });
    cui_canvas_result hit = cui_canvas(ui, "hit", CUI_FILL, CUI_FILL, NULL, NULL, 0);
    return (afe_view_cell){ .clicked = hit.clicked, .selected = selected, .outline = outline,
                            .rect = cui_get_rect(ui, cui_make_id(ui, "cell")) };
}

void afe_view_cell_end(cui_ctx *ui, afe_view_cell cell) {
    /* 照片铺满格子时底下的选中底色看不见，最后在内容上面盖一圈单线；
     * 图标和缩略图视图只留底色（和访达图标视图的选中效果一样） */
    if (cell.selected && cell.outline)
        cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .radius = 6,
                .border = 1.5f, .border_color = CUI_COLOR_ACCENT) {}
    cui_box_end(ui);
}

/* ------------------------------------------------------------------ */
/* 格子、行里重复的部分                                                */
/* ------------------------------------------------------------------ */

void afe_view_cell_name(cui_ctx *ui, afe_app *a, const afe_entry *e, const char *name, bool cut) {
    cui_color fg = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                : cui_color_of(ui, CUI_COLOR_FOREGROUND);
    if (cut) fg = cui_alpha(fg, 0.45f);
    cui_text(ui, name, .size = 12, .nowrap = true, .align = CUI_TEXT_CENTER,
             .width = CUI_FILL, .line_height = 1.3f, .color = fg);
    /* 外面套一层是为了自测：记下徽标上一帧的矩形（同列表视图）*/
    if (e->is_exec) {
        cui_box(ui, .id = "exec") {
            cui_badge(ui, "可执行", .size = CUI_SIZE_SM, .tone = cut ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
        }
        if (a->test.enabled && a->test.exec.h == 0) a->test.exec = cui_get_rect(ui, cui_make_id(ui, "exec"));
    }
}

bool afe_view_cell_input(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, const afe_entry *e,
                         const char *name, bool clicked, cui_rect rect) {
    bool hovered = afe_ui_item_input(ui, a, p, view_row, clicked, rect);
    /* 鼠标停在上面时的提示：名字（格子里放不下长的名字），再加上种类和权限——格子小，权限只在这儿显示。
     * 文字只在真停在上面时才拼：每帧给几十个格子各拼一遍是白费 */
    if (hovered) {
        char mode[16], rwx[12], tip[AFE_NAME_MAX + 96];
        afe_fmt_mode(e->mode, mode, sizeof mode);
        afe_mode_string(e->mode, rwx);
        if (e->mode) snprintf(tip, sizeof tip, "%s · %s · 权限 %s（%s）", name, afe_kind_label((afe_kind)e->kind), mode, rwx);
        else snprintf(tip, sizeof tip, "%s · %s", name, afe_kind_label((afe_kind)e->kind));
        cui_tooltip(ui, tip);
    } else {
        cui_tooltip(ui, name);     /* 没停在上面：它只拿这一下认出"鼠标已经离开" */
    }
    return hovered;
}

bool afe_view_row_begin(cui_ctx *ui, float bg_alpha) {
    cui_box_begin(ui, &(cui_box){
        .id = "row", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_PX(AFE_ROW_H),
    });
    if (bg_alpha > 0)
        cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .radius = 6,
                .bg = cui_alpha(cui_color_of(ui, CUI_COLOR_ACCENT), bg_alpha));
    return cui_button(ui, "", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM, .full_width = true);
}

void afe_view_row_end(cui_ctx *ui) { cui_box_end(ui); }

void afe_view_row_name(cui_ctx *ui, afe_app *a, const afe_entry *e, const char *name, bool cut) {
    cui_texture pack = afe_entry_pack_texture(a, e);
    cui_color tint = afe_entry_color(ui, e);
    cui_color fg = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                : cui_color_of(ui, CUI_COLOR_FOREGROUND);
    if (cut) { tint = cui_alpha(tint, 0.45f); fg = cui_alpha(fg, 0.45f); }
    if (pack) cui_image(ui, pack, .width = CUI_PX(16), .height = CUI_PX(16),
                        .tint = cut ? (cui_color){ 255, 255, 255, 115 } : (cui_color){ 255, 255, 255, 255 });
    else cui_icon(ui, afe_entry_icon(e), 16, tint);
    cui_text(ui, name, .size = 13, .nowrap = true, .width = CUI_FILL, .color = fg);
}
