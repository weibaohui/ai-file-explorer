/*
 * view_photos.c —— 照片视图
 *
 * 图片按原本的长宽比展示，所有行统一行高，一张一张往右放，下一张贴不下就整张挪到下一行
 * （右边留空——每一张都完整展现，绝不裁边）。布局要知道每张图的像素宽高——后台扫文件头
 * （photos/scan.c），没扫到的先当正方形，扫到了下一帧自己重排。
 * 非图片的文件也占一格（画种类图标）：文件不藏起来，光标和框选的规矩跟图标视图一致。
 * 目标行高跟着设置里的 photo_size 走（工具栏上的滑块调，96–400）。
 *
 * 行槽 = 目标行高 + 名称行 + 一条缝：纵缝和横缝严格相等，四周留空同值。
 * 框选的条目定位用的是「平铺序号」（dir.view 的顺序，瀑布就是把这个顺序分行），所以
 * grid_cols 记成 1、vis_first/vis_last 记条目序号：marquee 的首末换算直接对上。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"
#include "../photos/photos.h"

#include <stdio.h>
#include <string.h>

/* 一张照片（或非图片的图标格）：点选、右键、拖动、悬停提示都同图标视图 */
static void photo_cell(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, float h, float inner_w, bool image) {
    int item = p->dir.view[view_row];
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    bool cut = afe_clip_cut_item(a, p, name);
    bool dim = cut || e->is_hidden;

    char path[AFE_PATH_MAX];
    bool have_path = afe_path_join_checked(path, sizeof path, p->dir.path, name);

    cui_push_id_int(ui, view_row);
    float cw = afe_photo_width(p, view_row, h, inner_w);
    float full_h = h + AFE_PHOTO_CAPTION_H;
    afe_view_cell cell = afe_view_cell_begin(ui, cw, full_h, selected, true);
    cui_canvas_result img = {0};
    cui_rect image_rect = {0};
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 0, .align = CUI_ALIGN_CENTER) {
        cui_column(ui, .id = "photoimgarea", .width = CUI_PX(cw), .height = CUI_PX(h),
                   .align = CUI_ALIGN_CENTER) {
            int tw = 0, th = 0;
            cui_texture tex = image && have_path ? afe_thumb_find(a, e, path, &tw, &th) : 0;
            if (tex) {
                afe_thumb_pic pic = { tex, tw, th, dim, 10.0f };   /* 格子就是按图的比排的：贴图铺满格子 */
                img = cui_canvas(ui, "img", CUI_FILL, CUI_FILL, afe_draw_thumb_pic, &pic, sizeof pic);
                if (a->test.enabled && a->test.photo_img.w == 0) a->test.photo_img = img.rect;
            } else {
                cui_texture pack = afe_entry_pack_texture(a, e);
                cui_color tint = afe_entry_color(ui, e);
                if (dim) tint = cui_alpha(tint, 0.45f);
                if (pack) cui_image(ui, pack, .width = CUI_PX(36), .height = CUI_PX(36),
                                    .tint = dim ? (cui_color){ 255, 255, 255, 115 } : (cui_color){ 255, 255, 255, 255 });
                else cui_icon(ui, afe_entry_icon(e), 36, tint);
            }
        }
        image_rect = cui_get_rect(ui, cui_make_id(ui, "photoimgarea"));
        cui_text(ui, name, .size = 12, .nowrap = true, .width = CUI_PX(cw),
                 .align = CUI_TEXT_CENTER, .color = dim ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_FOREGROUND);
    }
    afe_view_cell_end(ui, cell);

    if (a->test.enabled && a->test.photo.w == 0) a->test.photo = image_rect;

    /* 解出贴图的格子，整块都是 canvas（交互控件，压在格子上面）：点在照片上的那一下是它收的，
     * 格子收不到。它的点击算到格子上，单点选中、双击打开才跟别的视图一样 */
    bool hovered = afe_ui_item_input(ui, a, p, view_row, cell.clicked || img.clicked, cell.rect);
    if (hovered) {
        char tip[AFE_NAME_MAX + 64];
        snprintf(tip, sizeof tip, "%s · %s", name, afe_kind_label((afe_kind)e->kind));
        cui_tooltip(ui, tip);
    } else {
        cui_tooltip(ui, name);
    }
    cui_pop_id(ui);
}

void afe_ui_photos(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);
    a->test.photo = (cui_rect){0};               /* 头一张照片的矩形每帧重新记 */
    a->test.photo_img = (cui_rect){0};           /* 头一张解出贴图的画布矩形一样（w 为 0 是这一帧还没就绪）*/
    if (afe_ui_directory_placeholder(ui, a, p)) return;

    float target = a->images.photo_size;
    float slot = target + AFE_PHOTO_CAPTION_H + AFE_PHOTO_GAP;
    int view_count = p->dir.view_count;

    /* 宽度、行高或内容改变时才重排。内存不足时每行一个条目。 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float inner_w = (area.w > 0 ? area.w : 800.0f) - AFE_VIEW_MARGIN * 2.0f;
    if (inner_w < 60.0f) inner_w = 60.0f;
    p->grid_cols = 1;                           /* 框选的首末换算直接用条目序号 */

    const afe_photo_layout *layout = afe_photos_layout(p, target, inner_w);
    int rows = layout ? layout->rows : view_count;
    p->photo_content_h = rows * slot;
    int cursor = p->scroll_to_cursor ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
    if (cursor >= 0) {
        float cursor_y = 1 + slot * (layout ? afe_photo_row(layout, cursor) : cursor);
        float view_h = area.h > 0 ? area.h - AFE_VIEW_MARGIN * 2.0f : 600.0f;
        if (cursor_y < p->vis_y || p->vis_y <= 0) cui_scroll_to(ui, "photorows", cursor_y - AFE_VIEW_MARGIN);
        else if (cursor_y + slot > p->vis_y + view_h) cui_scroll_to(ui, "photorows", cursor_y + slot - view_h);
        p->scroll_to_cursor = false;
    }

    afe_ui_file_area_begin(ui, a);
    /* 外面垫一圈和访达画廊视图同宽的外边距（cui_virtual_list 自己就是滚动容器：再包一层 cui_scroll
     * 会嵌套两层滚动还共用同一个 id，滚轮就被外层吃掉了） */
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = AFE_VIEW_MARGIN) {
        int first, last;
        cui_virtual_list(ui, "photorows", rows, slot, CUI_FILL, &first, &last) {
            first = AFE_MAX(0, AFE_MIN(first, rows));
            last = AFE_MAX(first, AFE_MIN(last, rows));
            p->vis_first = layout ? layout->starts[first] : first;
            p->vis_last = layout ? layout->starts[last] : last;
            p->vis_y = first * slot;
            p->page_rows = p->vis_last - p->vis_first;
            for (int row = first; row < last; row++) {
                int start = layout ? layout->starts[row] : row;
                int end = layout ? layout->starts[row + 1] : row + 1;
                cui_row(ui, .width = CUI_FILL, .height = CUI_PX(target + AFE_PHOTO_CAPTION_H),
                        .gap = AFE_PHOTO_GAP, .align = CUI_ALIGN_START) {
                    for (int i = start; i < end; i++)
                        photo_cell(ui, a, p, i, target, inner_w,
                                   p->dir.items[p->dir.view[i]].kind == AFE_KIND_IMAGE);
                }
            }
        }
    }
    afe_ui_file_area_end(ui, a, p);
    afe_file_area_mouse(ui, a, p);
}
