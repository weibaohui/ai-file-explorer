/*
 * view_thumb.c —— 缩略图视图
 *
 * 和图标视图一个骨架（虚拟列表、hoverable 卡片、框选、右键、拖到侧栏、悬停提示），区别是
 * 格子里画的不是种类图标，而是解码好的贴图：图片和 PDF 的第一页。贴图从缓存里要
 * （thumbnails.c），没有就先画种类图标，后台解好了下一帧自己换上来。格子大小跟着设置里的
 * thumb_size 走（工具栏上的滑块调，64–256），所以列数、行高都是按现在的尺寸算的，不是常量。
 * 非图片的文件画大一点儿的种类图标——名字和图标的关系一目了然，跟访达一个意思。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"

#include <stdio.h>
#include <string.h>

static float thumb_cell_w(const afe_app *a) { return a->images.thumb_size + 16.0f; }
static float thumb_cell_h(const afe_app *a) { return a->images.thumb_size + AFE_THUMB_SLOT_PAD; }

static void thumb_cell(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row) {
    int item = p->dir.view[view_row];
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    /* 等着被剪切走的格子画淡一点（同访达），粘贴或刷新后恢复 */
    bool cut = afe_clip_cut_item(a, p, name);
    float cw = thumb_cell_w(a), ch = thumb_cell_h(a);
    bool dim = cut || e->is_hidden;

    char path[AFE_PATH_MAX];
    bool have_path = afe_path_join_checked(path, sizeof path, p->dir.path, name);

    cui_push_id_int(ui, view_row);
    afe_view_cell cell = afe_view_cell_begin(ui, cw, ch, selected, false);
    cui_canvas_result img = {0};
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 6,
               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        int tw = 0, th = 0;
        cui_texture tex = have_path ? afe_thumb_find(a, e, path, &tw, &th) : 0;
        if (tex) {
            afe_thumb_pic pic = { tex, tw, th, dim, 6.0f };
            img = cui_canvas(ui, "img", CUI_PX(a->images.thumb_size), CUI_PX(a->images.thumb_size), afe_draw_thumb_pic, &pic, sizeof pic);
            if (a->test.enabled && a->test.thumb_img.w == 0) a->test.thumb_img = img.rect;   /* 解出贴图的头一个格子：记下画布矩形（自测等它就绪）*/
        } else {
            /* 还在解码（或者解不出来）：先画种类图标顶着，解好了下一帧自己换上来 */
            cui_texture pack = afe_entry_pack_texture(a, e);
            cui_color tint = afe_entry_color(ui, e);
            if (dim) tint = cui_alpha(tint, 0.45f);
            if (pack) cui_image(ui, pack, .width = CUI_PX(36), .height = CUI_PX(36),
                                .tint = dim ? (cui_color){ 255, 255, 255, 115 } : (cui_color){ 255, 255, 255, 255 });
            else cui_icon(ui, afe_entry_icon(e), 36, tint);
        }
        afe_view_cell_name(ui, a, e, name, cut);
    }
    afe_view_cell_end(ui, cell);

    if (a->test.enabled && a->test.thumb.w == 0) a->test.thumb = cui_get_rect(ui, cui_make_id(ui, "cell"));

    /* 解出贴图的格子，图片那块画的是 canvas：它也是交互控件，压在格子上面，点在图片上的
     * 那一下是它收的，格子收不到。它的点击算到格子上，单点选中、双击打开才跟别的视图一样 */
    afe_view_cell_input(ui, a, p, view_row, e, name, cell.clicked || img.clicked, cell.rect);
    cui_pop_id(ui);
}

void afe_ui_thumb(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);                /* 框选进行中的话，先更新选择，这一帧画出来的格子就是对的 */
    a->test.exec = (cui_rect){0};                /* 每帧重新记：看得见的头一个可执行文件的徽标（自测用）*/
    a->test.thumb = (cui_rect){0};               /* 头一个格子的矩形也从零开始记 */
    a->test.thumb_img = (cui_rect){0};           /* 头一个解出贴图的画布矩形一样（w 为 0 是这一帧还没就绪）*/
    if (afe_ui_directory_placeholder(ui, a, p)) return;

    float cw = thumb_cell_w(a), ch = thumb_cell_h(a);
    /* 用上一帧的区域宽度定每行列数 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float w = area.w > 0 ? area.w : 800.0f;
    int cols = (int)((w - AFE_VIEW_MARGIN * 2.0f) / (cw + AFE_GRID_GAP));
    if (cols < 1) cols = 1;
    p->grid_cols = cols;
    int row_count = (p->dir.view_count + cols - 1) / cols;

    if (p->scroll_to_cursor && p->sel.cursor >= 0 && p->vis_last > p->vis_first) {
        int view_row = afe_view_row_of_item(&p->dir, p->sel.cursor);
        int grow = view_row >= 0 ? view_row / cols : -1;
        if (grow >= 0) {
            float vh = (float)(p->vis_last - p->vis_first) * ch;
            if (grow < p->vis_first) cui_scroll_to(ui, "thumbrows", (float)grow * ch);
            else if (grow >= p->vis_last) cui_scroll_to(ui, "thumbrows", (float)(grow + 1) * ch - vh);
        }
        p->scroll_to_cursor = false;
    }

    afe_ui_file_area_begin(ui, a);
    /* 四周的留白放在里面：外面垫底的那块画布连留白也算，贴着边缘右键也有菜单 */
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = AFE_VIEW_MARGIN) {
        int first, last;
        cui_virtual_list(ui, "thumbrows", row_count, ch, CUI_FILL, &first, &last) {
            for (int r = first; r < last; r++) {
                cui_row(ui, .width = CUI_FILL, .height = CUI_PX(ch),
                        .gap = AFE_GRID_GAP, .align = CUI_ALIGN_START) {
                    for (int c = 0; c < cols; c++) {
                        int idx = r * cols + c;
                        if (idx < p->dir.view_count) thumb_cell(ui, a, p, idx);
                        else cui_box(ui, .width = CUI_PX(cw), .height = CUI_PX(1));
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
