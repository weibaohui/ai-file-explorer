/*
 * view_photos.c —— 照片视图
 *
 * 图片按原本的长宽比展示，所有行统一行高，一张一张往右放，下一张贴不下就整张挪到下一行
 * （右边留空——每一张都完整展现，绝不裁边）。布局要知道每张图的像素宽高——后台扫文件头
 * （thumbnails.c 的 afe_dim_tick），没扫到的先当正方形，扫到了下一帧自己重排。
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

#include <stdio.h>
#include <string.h>

#define AFE_PHOTO_CAPTION_H 18.0f

/* 第 view_row 个条目占的宽度和行高的比：图片是像素宽高比（扫出来用真的，没扫到当 1）；
 * 非图片的图标格画出来就是 0.8 倍行高宽，按 0.8 参与分行 */
static float photo_aspect(const afe_pane *p, int view_row) {
    int item = p->dir.view[view_row];
    if (p->dir.items[item].kind != AFE_KIND_IMAGE) return 0.8f;
    if (p->photo_w && item < p->photo_dims_n && p->photo_w[item] > 0 && p->photo_h[item] > 0)
        return (float)p->photo_w[item] / (float)p->photo_h[item];
    return 1.0f;
}

/* 一行的参数：从第几个条目开始、几张、行高 */
typedef struct { int start, count; float h; } photo_row;

/* 从 start 开始凑一行：所有照片统一按目标行高展示（完整展现，不缩放），
 * 一张一张往右放，下一张贴不下了就换行（右边留空）；单张比容器还宽的全景图
 * 缩到容器宽完整展现。返回这行结束在哪个条目 */
static int photo_row_split(const afe_pane *p, int start, int view_count, float target, float inner_w,
                           photo_row *out) {
    int i = start;
    float sum = 0;                    /* 这一行宽高比的和 */
    int cnt = 0;
    while (i < view_count) {
        float a = photo_aspect(p, i);
        if (cnt > 0 && (sum + a) * target + AFE_PHOTO_GAP * (float)cnt > inner_w) break;   /* 这张贴放不下：换行 */
        sum += a;
        cnt++;
        i++;
    }
    if (cnt == 0) { sum = photo_aspect(p, i); cnt = 1; i++; }   /* 单张全景图：缩着也要完整展现 */
    out->start = start;
    out->count = cnt;
    out->h = target;
    return i;
}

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
    float cw = image ? photo_aspect(p, view_row) * h : h * 0.8f;
    if (cw > inner_w) cw = inner_w;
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
    afe_dim_tick(a);                            /* 尺寸没扫到的交给后台；扫到了下一帧自己重排 */
    a->test.photo = (cui_rect){0};               /* 头一张照片的矩形每帧重新记 */
    a->test.photo_img = (cui_rect){0};           /* 头一张解出贴图的画布矩形一样（w 为 0 是这一帧还没就绪）*/
    if (afe_ui_directory_placeholder(ui, a, p)) return;

    float target = a->images.photo_size;
    float slot = target + AFE_PHOTO_CAPTION_H + AFE_PHOTO_GAP;
    int view_count = p->dir.view_count;

    /* 分区一遍：行数、内容总高、光标那一行的位置 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float inner_w = (area.w > 0 ? area.w : 800.0f) - AFE_VIEW_MARGIN * 2.0f;
    if (inner_w < 60.0f) inner_w = 60.0f;
    p->grid_cols = 1;                           /* 框选的首末换算直接用条目序号 */

    int rows = 0;
    float content_h = 0;
    float cursor_y = -1;
    int view_row_cursor = p->sel.cursor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
    float y = 1;                                 /* 哨兵占的 1px 也算在内容里 */
    for (int i = 0; i < view_count;) {
        photo_row row;
        i = photo_row_split(p, i, view_count, target, inner_w, &row);
        if (view_row_cursor >= row.start && view_row_cursor < row.start + row.count) cursor_y = (float)y;
        y += slot;
        rows++;
    }
    content_h = y;
    p->photo_content_h = content_h;

    if (p->scroll_to_cursor && cursor_y >= 0) {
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
            /* 从头顺着分行走到可见的那几行（分区确定，行号对得上） */
            int i = 0, row_at = 0;
            int vis_first = -1, vis_last = -1;
            while (i < view_count && row_at < last) {
                photo_row row;
                int next = photo_row_split(p, i, view_count, target, inner_w, &row);
                if (row_at >= first) {
                    if (vis_first < 0) { vis_first = row.start; p->vis_y = (float)(row_at * slot); }
                    cui_push_id_int(ui, row_at);
                    cui_row(ui, .id = "row", .width = CUI_FILL, .height = CUI_PX(target + AFE_PHOTO_CAPTION_H),
                            .gap = AFE_PHOTO_GAP, .align = CUI_ALIGN_START) {
                        for (int k = 0; k < row.count; k++) {
                            int view_row = row.start + k;
                            photo_cell(ui, a, p, view_row, target, inner_w,
                                       p->dir.items[p->dir.view[view_row]].kind == AFE_KIND_IMAGE);
                        }
                    }
                    cui_pop_id(ui);
                    vis_last = row.start + row.count;
                }
                i = next;
                row_at++;
            }
            if (vis_first < 0) { vis_first = 0; vis_last = 0; p->vis_y = 0; }
            p->vis_first = vis_first;           /* 框选的条目序号 */
            p->vis_last = vis_last;
            p->page_rows = vis_last - vis_first;
        }
    }
    afe_ui_file_area_end(ui, a, p);
}
