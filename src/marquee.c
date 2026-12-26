/*
 * marquee.c —— 框选：在文件区域的空白处按下左键、拖出一个矩形，矩形碰到的项目都被选中
 *
 * 同访达的做法：
 *   - 只有从空白处开始拖才是框选。从项目上开始拖是把项目拖走（drag.c），两件事不打架。
 *   - 不按修饰键：选中的就是矩形碰到的那些，按下的那一瞬原来的选择就没了（同点一下空白处）；
 *     按着 ⌘、⌃ 或 ⇧：原来选着的留着，矩形碰到的并进去。
 *   - 鼠标拖出可见范围的上面或下面，列表自己往上或往下滚，矩形停在边缘上；滚轮照常能用。
 *     矩形按下的那个角记在"内容"上，跟着行一起滚，所以滚过去的项目都留在选择里。
 *   - 拖的时候按 Esc 取消：还原成按下那一刻的选择。
 *
 * 行和格子的矩形用的是上一帧的（cui_get_rect），和别的手动命中一样；照片跨屏框选按行首索引还原内容坐标。
 * 矩形画在文件区域最上面的一张画布上（afe_marquee_draw），
 * 框选期间行不再显示悬停底色，也不会被当成"按下项目"而起了一次拖动。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "photos/photos.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MQ_THRESHOLD  4.0f      /* 从按下的点挪开这么远才算框选，不然只是点了一下 */
#define MQ_TAU        0.14f     /* CUI 的滚动是平滑的：每一帧走掉"再过这么多秒能走完的"那一部分 */
#define MQ_SCROLL_MIN 30.0f     /* 拖出可见范围时每秒滚多少点：刚出界这么多 */
#define MQ_SCROLL_MAX 300.0f    /* 出界 100 点以上就这么快（列表一行 30 点，也就是一秒十行）*/

/* 两个矩形碰没碰到。边界算碰到：竖着直着拖出来的矩形宽是 0，也要能框到行 */
static bool overlaps(cui_rect a, cui_rect b) {
    return a.x <= b.x + b.w && a.x + a.w >= b.x && a.y <= b.y + b.h && a.y + a.h >= b.y;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

/* 图标和缩略图按行虚拟化，其他视图的可见范围已经是条目序号。 */
static int items_per_row(const afe_pane *p) {
    return p->view == AFE_VIEW_GRID || p->view == AFE_VIEW_THUMB ? p->grid_cols : 1;
}

static float row_height(const afe_app *a, const afe_pane *p) {
    if (p->view == AFE_VIEW_LIST) return AFE_ROW_H;
    if (p->view == AFE_VIEW_THUMB) return a->images.thumb_size + AFE_THUMB_SLOT_PAD;   /* 同 view_thumb.c 的格子高 */
    return AFE_GRID_ROW_H;
}

static const char *list_id(const afe_pane *p) {
    if (p->view == AFE_VIEW_LIST) return "rows";
    if (p->view == AFE_VIEW_THUMB) return "thumbrows";
    if (p->view == AFE_VIEW_PHOTOS) return "photorows";
    return "gridrows";
}

/* 滚动区域上一帧的矩形（矩形要裁在它里面）*/
static cui_rect viewport(cui_ctx *ui, const afe_pane *p) {
    cui_rect v = cui_get_rect(ui, cui_make_id(ui, list_id(p)));
    if (v.w <= 0 || v.h <= 0) v = cui_get_rect(ui, cui_make_id(ui, "filearea"));
    return v;
}

/* 视图里第 view_index 项上一帧的矩形：列表是第几行，图标视图是第几个格子 */
static cui_rect item_rect(cui_ctx *ui, const afe_pane *p, int view_index) {
    cui_push_id_int(ui, view_index);
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, p->view == AFE_VIEW_LIST ? "row" : "cell"));
    cui_pop_id(ui);
    return r;
}

typedef struct { cui_ctx *ui; const afe_pane *p; cui_rect rect; } mq_hit;

static bool hit_item(int view_index, void *user) {
    mq_hit *h = user;
    cui_rect r = item_rect(h->ui, h->p, view_index);
    return r.w > 0 && r.h > 0 && overlaps(h->rect, r);
}

/* 选择回调按条目顺序遍历。照片滚出虚拟列表后不再有控件矩形，
 * 从框选覆盖的第一行起按同一套宽度规则重建，反向拖回时同步缩小范围。 */
typedef struct {
    const afe_pane *pane;
    const afe_photo_layout *layout;
    cui_rect rect;
    int row;
    float x, slot;
} photo_hit;

static bool hit_photo(int index, void *user) {
    photo_hit *h = user;
    const afe_photo_layout *l = h->layout;
    if (index == l->starts[h->row + 1]) {
        h->row++;
        h->x = 0;
    }
    float width = afe_photo_width(h->pane, index, l->height, l->width);
    cui_rect cell = {h->x, h->row * h->slot, width, h->slot - AFE_PHOTO_GAP};
    h->x += width + AFE_PHOTO_GAP;
    return overlaps(h->rect, cell);
}

/* 列表现在滚到了哪。CUI 不对外说，从第一条看得见的行（上一帧的矩形）反推：第 k 行的顶边在内容里
 * 是 k * 行高，它在窗口里比这少了多少，就是滚过去的量。还没量到返回 -1 */
static float scroll_pos(cui_ctx *ui, const afe_app *a, const afe_pane *p, cui_rect v) {
    if (p->vis_first < 0 || v.h <= 0) return -1.0f;
    int cols = items_per_row(p);
    if (cols <= 0) return -1.0f;
    int first = p->vis_first * cols;
    if (first >= p->dir.view_count) return -1.0f;
    cui_rect r0 = item_rect(ui, p, first);
    if (r0.h <= 0) return -1.0f;
    /* 照片的 vis_first 是条目序号，一行的条目数不固定。 */
    float top = p->view == AFE_VIEW_PHOTOS ? p->vis_y : p->vis_first * row_height(a, p);
    return top - (r0.y - v.y);
}

void afe_marquee_abort(afe_app *a) {              /* 结束框选：记下的东西都不要了，选择就这样留着 */
    free(a->mq.base);
    memset(&a->mq, 0, sizeof a->mq);
}

/* 在文件区域的空白处按下了左键：记下这一刻，拖开了才算框选 */
static void marquee_start(cui_ctx *ui, afe_app *a, afe_pane *p, bool additive) {
    afe_marquee_abort(a);                            /* 上一次不知怎么没结束：先清掉 */
    if (p->view == AFE_VIEW_COLUMNS) return;          /* 多栏视图只点空白清选，不框选 */
    if (p->dir.view_count <= 0 || p->dir.count <= 0) return;
    uint8_t *base = malloc((size_t)p->dir.count);
    if (!base) return;
    memcpy(base, p->sel.flags, (size_t)p->dir.count);
    cui_vec2 m = cui_mouse_pos(ui);
    a->mq.base = base;
    a->mq.count = p->dir.count;
    a->mq.cursor = p->sel.cursor;
    a->mq.anchor = p->sel.anchor;
    a->mq.gen = p->load_gen;
    a->mq.pane = p->uid;
    a->mq.additive = additive;
    a->mq.x0 = m.x;
    a->mq.y0 = m.y;
    a->mq.pending = true;
}

void afe_marquee_cancel(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (a->mq.base && a->mq.count == p->dir.count && a->mq.pane == p->uid && a->mq.gen == p->load_gen)
        afe_restore_selection(a, p, a->mq.base, a->mq.cursor, a->mq.anchor);
    afe_marquee_abort(a);
}

/* 自动滚动：鼠标出界多远，列表就滚多快。
 * CUI 的滚动是平滑过去的，所以每一帧把目标定在"现在再往前一点点"，滚动的快慢就是恒定的
 * （每秒走掉的量 = 这一点点 / MQ_TAU）。系统设了"减少动效"的话滚动是一步到位的，这一点点就得
 * 按这一帧的时间来算，不然每帧都跳一大截。是哪一种事先不知道：头一帧先按这一帧的时间算一个
 * 小目标，下一帧看它是不是一步就到了 */
static void autoscroll(cui_ctx *ui, afe_app *a, afe_pane *p, cui_rect v, float y_now, cui_vec2 mouse) {
    afe_marquee *m = &a->mq;
    if (y_now < 0) return;
    float over = 0;                                  /* 出界多远：正数是在下面，负数是在上面 */
    if (mouse.y < v.y) over = mouse.y - v.y;
    else if (mouse.y > v.y + v.h) over = mouse.y - (v.y + v.h);
    if (over == 0) return;

    float lines = (p->view == AFE_VIEW_LIST || p->grid_cols <= 0)
                      ? (float)p->dir.view_count
                      : ceilf((float)p->dir.view_count / (float)p->grid_cols);
    float content_h = p->view == AFE_VIEW_PHOTOS ? p->photo_content_h : lines * row_height(a, p);
    float max_y = content_h - v.h;       /* 最多能滚到这 */
    if (max_y < 0) max_y = 0;
    if ((over > 0 && y_now >= max_y - 0.5f) || (over < 0 && y_now <= 0.5f)) return;   /* 已经到头了 */

    if (m->probe_set) {                              /* 上一帧让它滚到 probe：一步就到了就是一步到位的那种 */
        if (fabsf(y_now - m->probe) < 0.5f) m->instant = true;
        m->probe_set = false;
    }
    float speed = clampf(fabsf(over), MQ_SCROLL_MIN, MQ_SCROLL_MAX) * (over > 0 ? 1.0f : -1.0f);
    float step = m->probed && !m->instant ? speed * MQ_TAU : speed * cui_delta_time(ui);
    m->probe = y_now + step;
    m->probe_set = m->probe > 1.0f && m->probe < max_y - 1.0f;   /* 到了头会被截住，看不出是哪一种，这种不记 */
    m->probed = true;
    cui_scroll_to(ui, list_id(p), m->probe);
    cui_request_wakeup(ui, 1.0f / 60.0f);            /* 鼠标不动的时候也要接着滚 */
}

void afe_marquee_frame(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_marquee *m = &a->mq;
    if (!m->pending && !m->active) return;
    /* 按下之后目录重读过了，或者换了标签页：记下的旧选择对不上号，这次框选作废 */
    if (!m->base || m->pane != p->uid || m->gen != p->load_gen || m->count != p->dir.count) { afe_marquee_abort(a); return; }
    /* 松手了，或者中途冒出了对话框：结束，选择就这样了 */
    if (!cui_mouse_down(ui, CUI_MOUSE_LEFT) || afe_any_dialog(a)) { afe_marquee_abort(a); return; }

    cui_vec2 mouse = cui_mouse_pos(ui);
    if (m->pending) {
        float dx = mouse.x - m->x0, dy = mouse.y - m->y0;
        if (dx * dx + dy * dy < MQ_THRESHOLD * MQ_THRESHOLD) return;   /* 还只是点着，没拖 */
        m->active = true;
        m->pending = false;
    }
    cui_rect v = viewport(ui, p);
    float y_now = scroll_pos(ui, a, p, v);
    if (!m->have_scroll && y_now >= 0) { m->y_press = y_now; m->have_scroll = true; }

    /* 矩形：从按下的那个角（记在内容上，跟着滚）到鼠标，裁在可见范围里 */
    float ay = y_now >= 0 ? m->y0 + (m->y_press - y_now) : m->y0;
    float x1 = clampf(fminf(m->x0, mouse.x), v.x, v.x + v.w), x2 = clampf(fmaxf(m->x0, mouse.x), v.x, v.x + v.w);
    float y1 = clampf(fminf(ay, mouse.y), v.y, v.y + v.h), y2 = clampf(fmaxf(ay, mouse.y), v.y, v.y + v.h);
    m->rect = (cui_rect){ x1, y1, x2 - x1, y2 - y1 };

    mq_hit h = { ui, p, m->rect };
    int cols = items_per_row(p);
    int first = p->vis_first * cols, last = p->vis_last * cols;
    bool same_view = m->sel_applied && m->sel_view_rev == p->dir.view_revision;
    const afe_photo_layout *layout = p->view == AFE_VIEW_PHOTOS && p->photos ? &p->photos->layout : NULL;
    photo_hit photo = {0};
    bool use_layout = layout && layout->valid && layout->revision == p->dir.view_revision &&
                      layout->starts[layout->rows] == p->dir.view_count && y_now >= 0;
    if (use_layout) {
        float slot = layout->height + AFE_PHOTO_CAPTION_H + AFE_PHOTO_GAP;
        float anchor = m->y0 + m->y_press - v.y;
        float end = clampf(mouse.y - v.y, 0, v.h) + y_now;
        float top = fminf(anchor, end), bottom = fmaxf(anchor, end);
        int row = (int)clampf(floorf(top / slot), 0, layout->rows - 1);
        int final = (int)clampf(floorf(bottom / slot), row, layout->rows - 1);
        photo = (photo_hit){p, layout, {x1 - v.x, top, x2 - x1, bottom - top}, row, 0, slot};
        first = layout->starts[row];
        last = layout->starts[final + 1];
    }
    afe_select_marquee(a, m->additive ? m->base : NULL, first, last,
                       !same_view, m->sel_first, m->sel_last,
                       use_layout ? hit_photo : hit_item, use_layout ? (void *)&photo : (void *)&h);
    m->sel_applied = true;
    m->sel_first = first;
    m->sel_last = last;
    m->sel_view_rev = p->dir.view_revision;

    autoscroll(ui, a, p, v, y_now, mouse);
}

void afe_file_area_mouse(cui_ctx *ui, afe_app *a, afe_pane *p) {
    /* 点空白处取消选择（行已经消费过点击时不重复处理）。按着 ⌘、⌃ 或 ⇧ 点，选择留着 */
    afe_hit h = afe_hit_rect(ui, "filearea");
    if (!afe_input_free(ui, a) || !h.clicked || p->row_clicked) return;
    bool additive = (cui_key_mods(ui) & (CUI_MOD_PRIMARY | CUI_MOD_CTRL | CUI_MOD_SHIFT)) != 0;
    /* 压着的是空白处（不是滚动条）：先记下这一刻的选择，拖开了就是框选 */
    if (a->blank_hover) marquee_start(ui, a, p, additive);
    if (!additive) afe_clear_selection(a);
}

/* ------------------------------------------------------------------ */
/* 画那个矩形                                                          */
/* ------------------------------------------------------------------ */

static void paint_marquee(cui_ctx *ui, cui_rect rect, void *user) {
    const cui_rect *r = user;
    (void)rect;
    cui_color accent = cui_color_of(ui, CUI_COLOR_ACCENT);
    cui_draw_rect(ui, *r, CUI_CORNERS(3), cui_alpha(accent, 0.14f));
    cui_draw_rect_border(ui, *r, CUI_CORNERS(3), CUI_TRANSPARENT, cui_alpha(accent, 0.75f), 1.0f);
}

void afe_marquee_draw(cui_ctx *ui, afe_app *a) {
    if (!a->mq.active) return;
    cui_canvas(ui, "marquee", CUI_FILL, CUI_FILL, paint_marquee, &a->mq.rect, sizeof a->mq.rect);
}
