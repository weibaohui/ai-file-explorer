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

#include "afe.h"

#include <stdio.h>
#include <string.h>

static float thumb_cell_w(const afe_app *a) { return a->thumb_size + 16.0f; }
static float thumb_cell_h(const afe_app *a) { return a->thumb_size + 40.0f; }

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
    afe_path_join(path, sizeof path, p->dir.path, name);

    cui_push_id_int(ui, view_row);
    /* 卡片是作用域控件，要拿返回值就显式用 begin/end */
    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = "cell", .hoverable = true, .selected = selected,
        .width = CUI_PX(cw), .height = CUI_PX(ch),
        .pad = 8, .gap = 6, .align = CUI_ALIGN_CENTER,
    });
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 6,
               .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        int tw = 0, th = 0;
        cui_texture tex = afe_thumb_find(a, e, path, &tw, &th);
        if (tex) {
            afe_thumb_pic pic = { tex, tw, th, dim, 6.0f };
            cui_canvas(ui, "img", CUI_PX(a->thumb_size), CUI_PX(a->thumb_size), afe_draw_thumb_pic, &pic, sizeof pic);
        } else {
            /* 还在解码（或者解不出来）：先画种类图标顶着，解好了下一帧自己换上来 */
            cui_color tint = afe_entry_color(ui, e);
            if (dim) tint = cui_alpha(tint, 0.45f);
            cui_icon(ui, afe_entry_icon(e), 36, tint);
        }
        cui_color fg = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                    : cui_color_of(ui, CUI_COLOR_FOREGROUND);
        if (cut) fg = cui_alpha(fg, 0.45f);
        cui_text(ui, name, .size = 12, .nowrap = true, .align = CUI_TEXT_CENTER,
                 .width = CUI_FILL, .line_height = 1.3f, .color = fg);
        /* 外面套一层是为了自测：记下徽标上一帧的矩形（同列表视图和图标视图）*/
        if (e->is_exec) {
            cui_box(ui, .id = "exec") {
                cui_badge(ui, "可执行", .size = CUI_SIZE_SM, .tone = cut ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
            }
            if (a->selftest && a->dbg_exec.h == 0) a->dbg_exec = cui_get_rect(ui, cui_make_id(ui, "exec"));
        }
    }
    cui_card_end(ui);

    if (a->selftest && a->dbg_thumb.w == 0) a->dbg_thumb = cui_get_rect(ui, cui_make_id(ui, "cell"));

    bool hovered = cui_last_hovered(ui);
    bool rclick = hovered && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);
    if (clicked) {
        p->row_clicked = true;
        afe_click_item(ui, a, p, item);          /* ⌘ / ⌃ 点加选，⇧ 点连选，连点两下打开（state.c）*/
    }
    if (rclick) {
        p->ctx_row = view_row;
        if (!selected) afe_select_only(a, item);
    }
    /* 按下这一帧记一下：之后挪开够远就是拖动，可以拖到侧栏上（见 drag.c）*/
    if (hovered && !clicked && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && !afe_any_dialog(a))
        afe_drag_press(ui, a, item);
    if (p->ctx_row == view_row) afe_ui_item_menu(ui, a, p, item, false);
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
    cui_pop_id(ui);
}

void afe_ui_thumb(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);                /* 框选进行中的话，先更新选择，这一帧画出来的格子就是对的 */
    a->dbg_exec = (cui_rect){0};                /* 每帧重新记：看得见的头一个可执行文件的徽标（自测用）*/
    a->dbg_thumb = (cui_rect){0};               /* 头一个格子的矩形也从零开始记 */
    if (p->dir.err || p->loading || p->dir.view_count == 0) {
        /* 后台线程正在读时只放一句静态提示，不转圈（转圈就要一直出帧）*/
        bool retry = false;
        afe_ui_file_area_begin(ui, a);
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                   .justify = CUI_JUSTIFY_CENTER) {
            if (p->dir.err)
                retry = afe_ui_directory_error(ui, a, p->dir.err);
            else if (p->loading)
                cui_empty_state(ui, "正在读取这个文件夹…", .icon = CUI_ICON_FOLDER,
                                .description = "项目很多，或者是网络磁盘；读完会自动出现");
            else if (p->query[0] || afe_filter_active(&p->filter))
                cui_empty_state(ui, "没有匹配的项目", .icon = CUI_ICON_SEARCH,
                                .description = "调整筛选条件或清空文件名过滤");
            else
                cui_empty_state(ui, "这个文件夹是空的", .icon = CUI_ICON_FOLDER);
        }
        afe_ui_file_area_end(ui, a, p);
        if (retry) afe_reload(a);
        return;
    }

    float cw = thumb_cell_w(a), ch = thumb_cell_h(a);
    /* 用上一帧的区域宽度定每行列数 */
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    float w = area.w > 0 ? area.w : 800.0f;
    int cols = (int)((w - 20.0f) / (cw + AFE_GRID_GAP));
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
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .pad = 10) {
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
