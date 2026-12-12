/*
 * view_photos.c —— 照片视图
 *
 * 图片按原本的长宽比排成一行行贴满宽度的「瀑布」：一行里每张图同高，行高由这一行的图凑出来
 * （Google 相册那一类的排法），不是缩略图视图那种方格子。布局要知道每张图的像素宽高——后台
 * 扫文件头（thumbnails.c 的 afe_dim_tick），没扫到的先当正方形，扫到了下一帧自己重排。
 * 非图片的文件也占一格（画种类图标）：文件不藏起来，光标和框选的规矩跟图标视图一致。
 * 目标行高跟着设置里的 photo_size 走（工具栏上的滑块调，96–400）。
 *
 * 行高有起伏，虚拟列表按「行槽」取齐（槽比目标行高高 AFE_PHOTO_SLOT_PAD），行画在槽的正中。
 * 框选的条目定位用的是「平铺序号」（dir.view 的顺序，瀑布就是把这个顺序分行），所以
 * grid_cols 记成 1、vis_first/vis_last 记条目序号：marquee 的首末换算直接对上。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"

#include <stdio.h>
#include <string.h>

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

/* 从 start 开始凑一行：图按目标行高往右排，排满一行就把行高压到正好贴满宽度；
 * 压出来比目标矮一半（最后一张是大宽幅）就把最后一张挪去下一行；最后一行不拉伸，右边留空。
 * 行高夹在槽里（单张全景图自己占一行时压到槽高，右边留空）。返回这行结束在哪个条目 */
static int photo_row_split(const afe_pane *p, int start, int view_count, float target, float inner_w,
                           photo_row *out) {
    int i = start;
    float sum = 0;                    /* 这一行宽高比的和 */
    int cnt = 0;
    while (i < view_count && sum * target + AFE_PHOTO_GAP * (float)cnt < inner_w) {
        sum += photo_aspect(p, i);
        cnt++;
        i++;
    }
    /* 行高把照片之间的缝隙也扣掉，一行正好贴满宽度 */
    float h = sum > 0 ? (inner_w - AFE_PHOTO_GAP * (float)(cnt - 1)) / sum : target;
    bool last = i >= view_count;
    /* 行高聚在目标的九成上下：矮了就把最后一张挪去下一行（一行一张例外——单张全景图再矮也只能这样） */
    while (h < target * 0.9f && cnt > 1) {
        i--;
        sum -= photo_aspect(p, i);
        cnt--;
        h = sum > 0 ? (inner_w - AFE_PHOTO_GAP * (float)(cnt - 1)) / sum : target;
        last = i >= view_count;
    }
    if (last && h > target) h = target;           /* 最后一行不拉伸：按目标行高排，右边留空 */
    if (h > target * 1.3f) h = target * 1.3f;     /* 单张全景图自己一行：压到不会溢出为止，右边留空 */
    out->start = start;
    out->count = cnt;
    out->h = h;
    return i;
}

/* 一张照片（或非图片的图标格）：点选、右键、拖动、悬停提示都同图标视图 */
static void photo_cell(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, float h, bool image) {
    int item = p->dir.view[view_row];
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    bool cut = afe_clip_cut_item(a, p, name);
    bool dim = cut || e->is_hidden;

    char path[AFE_PATH_MAX];
    afe_path_join(path, sizeof path, p->dir.path, name);

    cui_push_id_int(ui, view_row);
    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = "cell", .hoverable = true, .selected = selected,
        .width = CUI_PX(image ? photo_aspect(p, view_row) * h : h * 0.8f),
        .height = CUI_PX(h),
        /* card 把 pad 的 0 当作"用默认的 24"：照片要贴边，给个极小值才是真的零 */
        .pad = 0, .pad_x = 0.001f, .pad_y = 0.001f, .gap = 0.001f,
        .align = CUI_ALIGN_CENTER,
    });
    int tw = 0, th = 0;
    cui_texture tex = image ? afe_thumb_find(a, e, path, &tw, &th) : 0;
    if (tex) {
        afe_thumb_pic pic = { tex, tw, th, dim, 10.0f };   /* 格子就是按图的比排的：贴图铺满格子 */
        cui_canvas(ui, "img", CUI_FILL, CUI_FILL, afe_draw_thumb_pic, &pic, sizeof pic);
    } else {
        cui_color tint = afe_entry_color(ui, e);
        if (dim) tint = cui_alpha(tint, 0.45f);
        cui_icon(ui, afe_entry_icon(e), 36, tint);
    }
    cui_card_end(ui);

    if (a->selftest && a->dbg_photo.w == 0) a->dbg_photo = cui_get_rect(ui, cui_make_id(ui, "cell"));

    bool hovered = cui_last_hovered(ui);
    bool rclick = hovered && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);
    if (clicked) {
        p->row_clicked = true;
        afe_click_item(ui, a, p, item);
    }
    if (rclick) {
        p->ctx_row = view_row;
        if (!selected) afe_select_only(a, item);
    }
    if (hovered && !clicked && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && !afe_any_dialog(a))
        afe_drag_press(ui, a, item);
    if (p->ctx_row == view_row) afe_ui_item_menu(ui, a, p, item, false);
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
    a->dbg_photo = (cui_rect){0};               /* 头一张照片的矩形每帧重新记 */
    if (p->dir.err || p->loading || p->dir.view_count == 0) {
        bool retry = false;
        afe_ui_file_area_begin(ui, a);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                   .justify = CUI_JUSTIFY_CENTER) {
            if (p->dir.err)
                retry = afe_ui_directory_error(ui, a, p->dir.err);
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

    float target = a->photo_size;
    int view_count = p->dir.view_count;

    /* 行高有起伏（跟着图片的长宽比走），CUI 的虚拟列表只会等高行：照片视图自己管虚拟滚动。
     * 分区一遍定行数和内容总高；滚过多少从内容顶上的哨兵反推（上一帧的矩形，marquee 同一个套路）。
     * 行的节点高 = 行高 + 底下的缝，所以行与行的纵向间距和照片之间的横向间距严格相等，
     * 四周的留空也是同一个值 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float inner_w = (area.w > 0 ? area.w : 800.0f) - AFE_PHOTO_GAP * 2.0f;
    if (inner_w < 60.0f) inner_w = 60.0f;
    p->grid_cols = 1;                           /* 框选的首末换算直接用条目序号 */

    float content_h = 0;
    float cursor_y = -1, cursor_h = 0;
    int view_row_cursor = p->sel.cursor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
    float y = 1;
    for (int i = 0; i < view_count;) {
        photo_row row;
        i = photo_row_split(p, i, view_count, target, inner_w, &row);
        if (view_row_cursor >= row.start && view_row_cursor < row.start + row.count) { cursor_y = (float)y; cursor_h = row.h; }
        y += row.h + AFE_PHOTO_GAP;
    }
    content_h = y;                               /* 哨兵占的 1px 也算在内容里 */

    if (p->scroll_to_cursor && cursor_y >= 0) {
        float view_h = area.h > 0 ? area.h - AFE_PHOTO_GAP * 2.0f : 600.0f;
        if (cursor_y < p->vis_y || p->vis_y <= 0) cui_scroll_to(ui, "photorows", cursor_y - AFE_PHOTO_GAP);
        else if (cursor_y + cursor_h + AFE_PHOTO_GAP > p->vis_y + view_h)
            cui_scroll_to(ui, "photorows", cursor_y + cursor_h + AFE_PHOTO_GAP - view_h);
        p->scroll_to_cursor = false;
    }

    afe_ui_file_area_begin(ui, a);
    cui_scroll(ui, .id = "photorows", .width = CUI_FILL, .height = CUI_FILL,
               .pad = AFE_PHOTO_GAP, .gap = 0) {
        /* 内容顶上的哨兵（1px，永远画）：上一帧它的窗口 y 和容器的差，就是滚过了多少 */
        cui_box(ui, .id = "sentinel", .width = CUI_FILL, .height = CUI_PX(1)) { }
        cui_rect sc = cui_get_rect(ui, cui_make_id(ui, "photorows"));
        cui_rect sent = cui_get_rect(ui, cui_make_id(ui, "sentinel"));
        float offset = 0, view_h = 600.0f;
        if (sc.h > 0 && sent.w > 0) offset = (sc.y + AFE_PHOTO_GAP) - sent.y;
        if (offset < 0) offset = 0;
        if (sc.h > 0) view_h = sc.h - AFE_PHOTO_GAP * 2.0f;

        int i = 0, row_at = 0;
        float y = 1;                              /* 哨兵占的 1px */
        int vis_first = -1, vis_last = -1;
        float vis_y = 0, drawn_after = 0;
        while (i < view_count) {
            photo_row row;
            int next = photo_row_split(p, i, view_count, target, inner_w, &row);
            bool visible = (y + row.h + AFE_PHOTO_GAP > offset) && (y < offset + view_h);
            if (!visible && vis_first >= 0) break;             /* 已经滚过可视区底：后面的不用画 */
            if (visible) {
                if (vis_first < 0) {
                    vis_first = row.start;
                    vis_y = (float)y;
                    if (y > 1) cui_box(ui, .id = "top", .width = CUI_FILL, .height = CUI_PX(y - 1.0f)) { }
                }
                cui_push_id_int(ui, row_at);
                cui_row(ui, .id = "row", .width = CUI_FILL, .height = CUI_PX(row.h + AFE_PHOTO_GAP),
                        .gap = AFE_PHOTO_GAP, .align = CUI_ALIGN_START) {
                    for (int k = 0; k < row.count; k++) {
                        int view_row = row.start + k;
                        photo_cell(ui, a, p, view_row, row.h,
                                   p->dir.items[p->dir.view[view_row]].kind == AFE_KIND_IMAGE);
                    }
                }
                cui_pop_id(ui);
                vis_last = row.start + row.count;
                drawn_after = y + row.h + AFE_PHOTO_GAP;
            }
            y += row.h + AFE_PHOTO_GAP;
            i = next;
            row_at++;
        }
        if (vis_first < 0) { vis_first = 0; vis_last = 0; vis_y = 0; }
        p->vis_first = vis_first;                   /* 框选的条目序号 */
        p->vis_last = vis_last;
        p->vis_y = vis_y;
        p->page_rows = vis_last - vis_first;
        float bottom = content_h - drawn_after;
        if (vis_first < 0) bottom = content_h - 1.0f;   /* 一行都没画（偏移还没量准的一帧）：垫块兜住行程 */
        if (bottom > 0) cui_box(ui, .id = "bottompad", .width = CUI_FILL, .height = CUI_PX(bottom)) { }
    }
    afe_ui_file_area_end(ui, a, p);
}
