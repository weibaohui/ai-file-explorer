/*
 * view_list.c —— 列表视图
 *
 * 结构（每行）：
 *   stack
 *     ├ 选中底色（仅选中/光标行）
 *     ├ 隐形 ghost 按钮：整行可点、可右键，交给 CUI 做命中与弹层遮挡
 *     └ 内容行：图标 + 名称，其余列按 list.columns 的顺序渲染
 *
 * 只有可见行会被构建（虚拟列表），所以十万级目录也只付可见行的代价。
 * 表头可拖动换序（名称固定第一），用上一帧矩形手动命中（只在没有弹层时生效）。
 * 窗口窄了放不下六列：从最不要紧的那一列起收起来（见 list_cols），最后至少留下名称和修改时间。
 * 整个区域包在 afe_ui_file_area_begin / afe_ui_file_area_end 里：底下垫着空白处右键的落点，
 * 收尾时画那儿的右键菜单（file_area.c）。
 * 框选（在空白处按下左键拖动）在 marquee.c：每帧开头 afe_marquee_frame 先更新选择（这一帧画出来
 * 的行就是对的），结尾 afe_file_area_mouse 接住鼠标按下。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "internal.h"

#include <stdio.h>
#include <string.h>

#define AFE_HEADER_DRAG_THRESHOLD 4.0f

static const char *const k_titles[AFE_SORT_COUNT] = {"名称", "大小", "修改时间", "种类", "权限", "所在子目录"};

/* 画哪几列（名称一直在，不算在内）：位号同 afe_sort_key */
#define COL_SIZE (1u << AFE_SORT_SIZE)
#define COL_DATE (1u << AFE_SORT_MTIME)
#define COL_KIND (1u << AFE_SORT_KIND)
#define COL_MODE (1u << AFE_SORT_MODE)
#define COL_SUBDIR (1u << AFE_SORT_SUBDIR)
#define COLS_ALL ((1u << AFE_SORT_COUNT) - 1u)

/* 这一帧画哪几列。名称那一列是弹性的，别的几列宽度固定；名称被挤到 AFE_NAME_MIN 以下时，
 * 从最不要紧的那一列起收起来：先是所在子目录，再是权限（属性和“显示更多列”里还能看到），
 * 再是种类，最后是大小；最后至少留下名称和修改时间。按上一帧文件区域的宽度算
 * （同图标视图算每行几个格子的办法），
 * 表头和行用同一份结果，列才对得齐 */
static unsigned list_cols(cui_ctx *ui) {
    static const float width[AFE_SORT_COUNT] = {
        0, AFE_COL_SIZE_W, AFE_COL_DATE_W, AFE_COL_KIND_W, AFE_COL_MODE_W, AFE_COL_SUBDIR_W
    };
    cui_rect area = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    unsigned cols = COLS_ALL;
    int n = AFE_SORT_COUNT;                     /* 现在画着几列 */
    static const int drop[] = { AFE_SORT_SUBDIR, AFE_SORT_MODE, AFE_SORT_KIND, AFE_SORT_SIZE };
    while (n > 2) {
        /* 名称那一列还剩多少：文件区域的宽度，去掉四周的留白（外面那块 6、行自己 10）、图标、
         * 别的列和列间的间距（图标和名称之间也算一个间距）。收起优先级不看用户把列拖到哪儿。 */
        float rest = (area.w > 0 ? area.w : 800.0f) - 32.0f - AFE_COL_ICON_W - 8.0f * n;
        for (int k = 1; k < AFE_SORT_COUNT; k++) if (cols & (1u << k)) rest -= width[k];
        if (rest >= AFE_NAME_MIN) break;
        for (size_t i = 0; i < sizeof drop / sizeof drop[0]; i++) {
            unsigned bit = 1u << drop[i];
            if (cols & bit) { cols &= ~bit; break; }
        }
        n--;
    }
    return cols;
}

static float col_width(afe_sort_key k) {
    switch (k) {
    case AFE_SORT_SIZE:  return AFE_COL_SIZE_W;
    case AFE_SORT_MTIME: return AFE_COL_DATE_W;
    case AFE_SORT_KIND:  return AFE_COL_KIND_W;
    case AFE_SORT_MODE:  return AFE_COL_MODE_W;
    case AFE_SORT_SUBDIR: return AFE_COL_SUBDIR_W;
    default:             return 0;   /* 名称列弹性 */
    }
}

static bool col_right(afe_sort_key k) { return k == AFE_SORT_SIZE || k == AFE_SORT_MTIME || k == AFE_SORT_MODE; }

static int display_of(const afe_app *a, afe_sort_key key) {
    for (int i = 0; i < AFE_SORT_COUNT; i++)
        if (a->list_columns.order[i] == (int)key) return i;
    return -1;
}

static void list_columns_apply(afe_app *a) {
    int from = display_of(a, (afe_sort_key)a->list_columns.drag_key);
    int target = a->list_columns.insert;
    a->list_columns.pending = a->list_columns.active = false;
    a->list_columns.insert = -1;
    if (from < 1) return;
    target = target < 1 ? 1 : target > AFE_SORT_COUNT ? AFE_SORT_COUNT : target;
    if (target == from || target == from + 1) return;
    int key = a->list_columns.order[from];
    if (target > from) target--;
    memmove(a->list_columns.order + from, a->list_columns.order + from + 1,
            (size_t)(AFE_SORT_COUNT - from - 1) * sizeof(int));
    memmove(a->list_columns.order + target + 1, a->list_columns.order + target,
            (size_t)(AFE_SORT_COUNT - target - 1) * sizeof(int));
    a->list_columns.order[target] = key;
    afe_list_columns_save(a);
}

static void list_columns_update(cui_ctx *ui, afe_app *a, const cui_rect *rects, int count) {
    afe_list_columns *d = &a->list_columns;
    if (afe_any_dialog(a)) {
        d->pending = d->active = false;
        d->insert = -1;
        return;
    }
    if (d->pending && !cui_mouse_down(ui, CUI_MOUSE_LEFT)) {
        if (!d->active) {
            if (d->drag_key >= 0) afe_defer_sort(a, (afe_sort_key)d->drag_key);
        } else {
            list_columns_apply(a);
        }
        d->pending = d->active = false;
        d->insert = -1;
        return;
    }
    if (!d->pending || !d->active) return;

    float x = cui_mouse_pos(ui).x;
    int gap = 1;
    for (int i = 1; i < count; i++) {
        if (rects[i].w <= 0) continue;
        if (x >= rects[i].x + rects[i].w * 0.5f) gap = i + 1;
    }
    if (gap >= count) gap = count;
    d->insert = gap;
}

/* ------------------------------------------------------------------ */
/* 表头                                                                */
/* ------------------------------------------------------------------ */

static void list_header(cui_ctx *ui, afe_app *a, afe_pane *p, unsigned cols) {
    bool free_input = afe_input_free(ui, a);
    cui_rect rects[AFE_SORT_COUNT] = {0};
    int shown = 0;
    cui_row(ui, .width = CUI_FILL, .height = CUI_PX(28), .align = CUI_ALIGN_CENTER,
            .pad_x = 10, .gap = 8) {
        for (int i = 0; i < AFE_SORT_COUNT; i++) {
            int k = a->list_columns.order[i];
            if (k < 0 || k >= AFE_SORT_COUNT || !(cols & (1u << k))) continue;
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
            rects[shown++] = cui_get_rect(ui, cui_make_id(ui, id));
            afe_hit h = afe_hit_rect(ui, id);
            if (free_input && h.clicked && !a->list_columns.pending && !a->list_columns.active) {
                a->list_columns.pending = true;
                a->list_columns.active = false;
                a->list_columns.drag_key = k;
                a->list_columns.insert = -1;
                a->list_columns.x0 = cui_mouse_pos(ui).x;
                a->list_columns.y0 = cui_mouse_pos(ui).y;
            }
        }
    }

    for (int i = 0; i < AFE_SORT_COUNT; i++) a->test.list_hdr[i] = (cui_rect){0};
    for (int i = 0; i < AFE_SORT_COUNT; i++)
        a->test.list_hdr[a->list_columns.order[i]] = rects[i];
    list_columns_update(ui, a, rects, shown);

    if (a->list_columns.pending && !a->list_columns.active) {
        float dx = cui_mouse_pos(ui).x - a->list_columns.x0;
        float dy = cui_mouse_pos(ui).y - a->list_columns.y0;
        if (dx * dx + dy * dy >= AFE_HEADER_DRAG_THRESHOLD * AFE_HEADER_DRAG_THRESHOLD) {
            if (a->list_columns.drag_key == AFE_SORT_NAME) {
                a->list_columns.pending = false;
                a->list_columns.insert = -1;
                a->list_columns.drag_key = -1;
            } else {
                a->list_columns.active = true;
                if (a->pending.kind == AFE_PEND_SORT && a->pending.key == (afe_sort_key)a->list_columns.drag_key)
                    a->pending.kind = AFE_PEND_NONE;
                a->list_columns.insert = display_of(a, (afe_sort_key)a->list_columns.drag_key);
            }
        }
    }
    if (a->list_columns.active && a->list_columns.insert >= 1 && a->list_columns.insert < shown) {
        cui_rect anchor = rects[a->list_columns.insert];
        cui_rect line = { anchor.x - 4.0f, anchor.y + 2.0f, 2.0f, anchor.h - 4.0f };
        if (a->list_columns.insert == shown) {
            cui_rect last = rects[shown - 1];
            line.x = last.x + last.w + 2.0f;
        }
        cui_draw_rect(ui, line, CUI_CORNERS(1), cui_color_of(ui, CUI_COLOR_ACCENT));
    }

    for (int i = 0; i < AFE_SORT_COUNT; i++) a->test.list_order[i] = a->list_columns.order[i];
    a->test.list_insert = a->list_columns.active ? a->list_columns.insert : -1;
    a->test.list_drag = a->list_columns.active ? a->list_columns.drag_key : -1;
}

/* ------------------------------------------------------------------ */
/* 行                                                                  */
/* ------------------------------------------------------------------ */

static void list_row(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, int first_visible, unsigned cols) {
    int item = p->dir.view[view_row];
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    bool selected = p->sel.flags[item];
    bool cursor = p->sel.cursor == item;
    /* 等着被剪切走的项目画淡一点（同访达），粘贴或刷新后恢复 */
    bool cut = afe_clip_cut_item(a, p, name);

    char size[64], date[64], mode[16];
    afe_fmt_size(e->size, size, sizeof size);
    afe_fmt_time(e->mtime, date, sizeof date);
    afe_fmt_mode(e->mode, mode, sizeof mode);
    if (e->is_dir) snprintf(size, sizeof size, "—");

    cui_push_id_int(ui, view_row);
    float bg_alpha = (selected || cursor) ? (selected ? (cursor ? 0.22f : 0.14f) : 0.07f) : 0.0f;
    bool clicked = afe_view_row_begin(ui, bg_alpha);
    {
        afe_ui_item_input(ui, a, p, view_row, clicked, cui_get_rect(ui, cui_last_id(ui)));

        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
                .pad_x = 10, .gap = 8) {
            for (int i = 0; i < AFE_SORT_COUNT; i++) {
                afe_sort_key k = (afe_sort_key)a->list_columns.order[i];
                if (!(cols & (1u << k))) continue;
                if (k == AFE_SORT_NAME) afe_view_row_name(ui, a, e, name, cut);
                else if (k == AFE_SORT_SIZE)
                    cui_text(ui, size, .size = 12, .tabular = true, .width = CUI_PX(AFE_COL_SIZE_W),
                             .align = CUI_TEXT_RIGHT, .color = CUI_COLOR_TEXT_SECONDARY);
                else if (k == AFE_SORT_MTIME)
                    cui_text(ui, date, .size = 12, .width = CUI_PX(AFE_COL_DATE_W),
                             .align = CUI_TEXT_RIGHT, .color = CUI_COLOR_TEXT_SECONDARY);
                else if (k == AFE_SORT_KIND) {
                    cui_row(ui, .width = CUI_PX(AFE_COL_KIND_W), .gap = 6, .align = CUI_ALIGN_CENTER) {
                        cui_text(ui, afe_kind_label((afe_kind)e->kind), .size = 12,
                                 .color = CUI_COLOR_TEXT_SECONDARY);
                        if (e->is_exec) {
                            cui_box(ui, .id = "exec") {
                                cui_badge(ui, "可执行", .size = CUI_SIZE_SM,
                                          .tone = cut ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
                            }
                            if (a->test.enabled && a->test.exec.h == 0)
                                a->test.exec = cui_get_rect(ui, cui_make_id(ui, "exec"));
                        }
                    }
                }
                else if (k == AFE_SORT_MODE) {
                    /* 权限：chmod 的写法（755、644）。等宽字体，上下行对得齐；可执行文件的写成绿色的，
                     * 和徽标一个颜色（等着被剪切走的也跟着变淡）*/
                    cui_color mc = e->is_exec ? cui_color_of(ui, CUI_COLOR_SUCCESS) : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
                    if (cut) mc = cui_alpha(mc, 0.45f);
                    cui_text(ui, mode, .size = 12, .font = CUI_FONT_MONO, .width = CUI_PX(AFE_COL_MODE_W),
                             .align = CUI_TEXT_RIGHT, .color = mc);
                } else if (k == AFE_SORT_SUBDIR) {
                    cui_color sc = e->is_hidden ? cui_color_of(ui, CUI_COLOR_TEXT_MUTED)
                                                : cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
                    if (cut) sc = cui_alpha(sc, 0.45f);
                    cui_text(ui, afe_entry_subdir(&p->dir, item), .size = 12, .nowrap = true,
                             .width = CUI_PX(AFE_COL_SUBDIR_W), .color = sc);
                }
            }
        }
    }
    afe_view_row_end(ui);
    /* 只记前两行：test.row 后面几格另有用处（见 selftest.h）*/
    if (a->test.enabled && view_row - first_visible < 2 && view_row - first_visible >= 0) {
        int slot = view_row - first_visible;
        a->test.row[slot] = cui_get_rect(ui, cui_make_id(ui, "row"));
        if (slot + 1 > a->test.row_count) a->test.row_count = slot + 1;
    }
    cui_pop_id(ui);
}

/* ------------------------------------------------------------------ */
/* 视图                                                                */
/* ------------------------------------------------------------------ */

void afe_ui_list(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee_frame(ui, a, p);                /* 框选进行中的话，先更新选择，这一帧画出来的行就是对的 */
    unsigned cols = list_cols(ui);              /* 表头和行用同一份，列才对得齐 */
    a->test.list_cols = cols;
    a->test.exec = (cui_rect){0};                /* 每帧重新记：看得见的头一个可执行文件的徽标（自测用）*/
    list_header(ui, a, p, cols);
    cui_separator(ui);

    if (afe_ui_directory_placeholder(ui, a, p)) return;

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
            for (int k = first; k < last; k++) list_row(ui, a, p, k, first, cols);
        }
        p->vis_first = first;
        p->vis_last = last;
        p->page_rows = last - first;
    }
    afe_ui_file_area_end(ui, a, p);
    afe_file_area_mouse(ui, a, p);              /* 左键按在空白处：取消选择，或者开始框选 */
}
