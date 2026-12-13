/*
 * ui_tabs.c —— 标签栏
 *
 * 标签页本体（点选、拖着排序、关闭按钮、超出宽度时横向滚动）交给 CUI 的文档标签控件，
 * 这里补上这个应用要的几样：右键菜单、颜色、拖放的落点。
 *
 * CUI 的标签控件只管标题、图标、提示，也不说右键点的是哪个标签。好在它给每个标签的
 * 编号是能从外面算出来的：标签栏这个作用域里按标题算的哈希（CUI 自己的分栏代码也这么
 * 反查）。于是每个标签上一帧的矩形都查得到，右键落在哪个标签上、文件夹拖到哪个标签上，
 * 都靠这个判断。
 *
 * 右键菜单有两个坎（都在 afe_ui_tab_menu 里过）：
 *   - CUI 的右键菜单只认"鼠标正压着的那个控件"当锚点，而标签控件最后登记的是整条标签栏。
 *     所以右键按下的那一帧放一个和那个标签同编号的零尺寸画布，把锚点改回标签本身。
 *   - 菜单会拿锚点上一帧的宽度当自己的最小宽度，整条标签栏那么宽会把菜单撑满一行。
 *     菜单开着的时候锚点换成一个固定的零尺寸画布，就不会了。
 *
 * 颜色画在标签栏正下方的一条细色条上：有颜色的标签页下面各有一段。
 *
 * 菜单里的「跳转到收藏的文件夹 ›」和它的级联菜单在 ui_favorites.c。级联菜单跟着鼠标停不停在
 * 那一项上开关；鼠标挪到别的菜单项上要收起，这件事在这里数帧数。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <stdio.h>
#include <string.h>

#define SWATCH      22.0f     /* 颜色选择里每个色块的大小 */
#define SWATCH_GAP   8.0f
#define SWATCH_STEP (SWATCH + SWATCH_GAP)
#define SWATCH_PAD   3.0f     /* 选中的那个外面要描一圈，留出地方 */
#define SWATCH_ROW_W (SWATCH_PAD * 2 + (AFE_TAB_COLORS + 1) * SWATCH_STEP - SWATCH_GAP)   /* 一排色块的宽度 */
#define POCKET_PAD   8.0f     /* 弹出框四边留的空白 */

/* 标签页颜色的调色板：挑的是深浅两种主题里都看得清的中等明度 */
static const unsigned char k_tab_rgb[AFE_TAB_COLORS][3] = {
    {224, 82, 82},    /* 红 */
    {238, 148, 60},   /* 橙 */
    {232, 196, 70},   /* 黄 */
    {96, 186, 106},   /* 绿 */
    {84, 148, 232},   /* 蓝 */
    {156, 122, 216},  /* 紫 */
    {226, 116, 160},  /* 粉 */
    {140, 144, 156},  /* 灰 */
};

static cui_color tab_color(int index) {
    const unsigned char *rgb = k_tab_rgb[index - 1];
    return (cui_color){ rgb[0], rgb[1], rgb[2], 255 };
}

static bool in_rect(cui_rect r, cui_vec2 m) {
    return r.w > 0 && r.h > 0 && m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
}

/* 这个标签页上一帧的矩形 */
static cui_rect tab_rect(cui_ctx *ui, const afe_pane *p) {
    cui_push_id(ui, "tabs");
    cui_rect r = cui_get_rect(ui, cui_make_id(ui, p->title));
    cui_pop_id(ui);
    return r;
}

int afe_tab_strip_at(const afe_app *a, cui_vec2 m) {
    for (int i = 0; i < a->browser.count; i++)
        if (in_rect(a->tabbar.rects[i], m)) return i;
    cui_rect s = a->tabbar.strip;
    if (s.w > 0 && m.x >= s.x && m.x < s.x + s.w && m.y >= s.y - AFE_TAB_ZONE_H && m.y <= s.y + s.h)
        return AFE_TAB_STRIP_EMPTY;
    return AFE_TAB_STRIP_NONE;
}

/* ------------------------------------------------------------------ */
/* 色条                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    cui_rect rects[AFE_MAX_TABS];
    uint8_t colors[AFE_MAX_TABS];
    int count, active;
    float center;
    bool show_active;
} afe_strip_paint;

static void paint_active_tab(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_strip_paint *d = user;
    if (!d->show_active) return;
    cui_rect mark = { d->center - 20, rect.y, 40, rect.h };
    cui_corners corners = CUI_CORNERS(rect.h * 0.5f);
    int color = d->colors[d->active];
    if (color)
        cui_draw_rect_border(ui, mark, corners, tab_color(color), cui_color_of(ui, CUI_COLOR_FOREGROUND), 1);
    else
        cui_draw_rect(ui, mark, corners, cui_color_of(ui, CUI_COLOR_ACCENT));
}

static void paint_strip(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_strip_paint *d = user;
    for (int i = 0; i < d->count; i++) {
        if (!d->colors[i] || d->rects[i].w <= 0) continue;
        cui_rect r = { d->rects[i].x + 12, rect.y, d->rects[i].w - 24, rect.h };
        if (r.w < 8) { r.x = d->rects[i].x + 2; r.w = d->rects[i].w - 4; }   /* 窄标签页少留一点 */
        cui_corners corners = CUI_CORNERS(rect.h * 0.5f);
        cui_color color = tab_color(d->colors[i]);
        cui_draw_rect(ui, r, corners, cui_alpha(color, i == d->active ? 1.0f : 0.5f));
    }
    paint_active_tab(ui, rect, user);
}

/* ------------------------------------------------------------------ */
/* 颜色选择：从色条下面弹出来的一排色块                                 */
/* ------------------------------------------------------------------ */

typedef struct { int current, hover; } afe_swatch_paint;

/* 鼠标落在第几块上（0 是"无颜色"）；没落在色块上返回 -1 */
static int swatch_at(float x) {
    x -= SWATCH_PAD;
    int i = (int)(x / SWATCH_STEP);
    return x >= 0 && i <= AFE_TAB_COLORS && x - i * SWATCH_STEP <= SWATCH ? i : -1;
}

static void paint_swatches(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_swatch_paint *d = user;
    (void)rect;
    cui_color fg = cui_color_of(ui, CUI_COLOR_FOREGROUND);
    for (int i = 0; i <= AFE_TAB_COLORS; i++) {
        cui_rect r = { rect.x + SWATCH_PAD + i * SWATCH_STEP, rect.y + 3, SWATCH, SWATCH };   /* 坐标是窗口坐标 */
        if (i == 0) {                           /* 无颜色：空心的，画一道斜线 */
            cui_draw_rect(ui, r, CUI_CORNERS(6), cui_color_of(ui, CUI_COLOR_BACKGROUND));
            cui_draw_rect_border(ui, r, CUI_CORNERS(6), CUI_TRANSPARENT, cui_color_of(ui, CUI_COLOR_BORDER), 1);
            cui_draw_line(ui, (cui_vec2){ r.x + 6, r.y + SWATCH - 6 }, (cui_vec2){ r.x + SWATCH - 6, r.y + 6 },
                          1.5f, cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY));
        } else {
            cui_draw_rect(ui, r, CUI_CORNERS(6), tab_color(i));
        }
        if (i == d->current)
            cui_draw_rect_border(ui, (cui_rect){ r.x - 3, r.y, r.w + 6, r.h }, CUI_CORNERS(9), CUI_TRANSPARENT, fg, 1.5f);
        else if (i == d->hover)
            cui_draw_rect_border(ui, (cui_rect){ r.x - 2, r.y + 1, r.w + 4, r.h - 2 }, CUI_CORNERS(8), CUI_TRANSPARENT,
                                 cui_alpha(fg, 0.45f), 1);
    }
}

/* ------------------------------------------------------------------ */
/* 标签栏                                                              */
/* ------------------------------------------------------------------ */

void afe_ui_tabs(cui_ctx *ui, afe_app *a) {
    cui_doc_tab tabs[AFE_MAX_TABS];
    for (int i = 0; i < a->browser.count; i++) {
        tabs[i].title = a->browser.tabs[i].title;
        tabs[i].icon = a->browser.tabs[i].locked ? CUI_ICON_LOCK : CUI_ICON_FOLDER;
        tabs[i].tooltip = a->browser.tabs[i].dir.path;
        tabs[i].dirty = false;
    }
    /* 矩形要在动数组之前记：它是按"上一帧的标题"存的，一挪位置，标题里的序号就变了。
     * 色条这一帧要用的颜色也一起先记下来 */
    afe_strip_paint d;
    memset(&d, 0, sizeof d);
    d.count = a->browser.count;
    d.active = a->browser.active;
    bool any = false;
    for (int i = 0; i < a->browser.count; i++) {
        a->tabbar.rects[i] = tab_rect(ui, &a->browser.tabs[i]);
        d.rects[i] = a->tabbar.rects[i];
        d.colors[i] = a->browser.tabs[i].color;
        any |= a->browser.tabs[i].color != 0;
    }

    int sel = a->browser.active;
    cui_rect active = d.rects[sel];
    d.show_active = active.w > 0;
    if (d.show_active)
        d.center = cui_animate_spring(ui, cui_make_id(ui, "active-tab-center"),
                                      active.x + active.w * 0.5f, 0.22f, 0);
    cui_doc_tabs_result r;
    cui_box(ui, .dir = CUI_STACK, .width = CUI_FILL, .justify = CUI_JUSTIFY_END) {
        r = cui_doc_tabs(ui, "tabs", tabs, a->browser.count, &sel, .shortcuts = false);
        /* 没有自定义色条时，把标记贴在标签底边，不占布局空间。 */
        if (!any && d.show_active) {
            cui_push_disabled(ui, true);
            cui_canvas(ui, "active-tab-mark", CUI_FILL, CUI_PX(3), paint_active_tab, &d, sizeof d);
            cui_pop_disabled(ui);
        }
    }

    if (r.changed) afe_switch_tab(a, sel);
    if (r.move_from >= 0 && r.move_to >= 0) afe_move_tab(a, r.move_from, r.move_to);
    if (r.close >= 0) afe_close_tab(a, r.close);

    /* 右键按下：记下点的是哪个标签页。菜单本身等到这一帧的最后再画（afe_ui_tab_menu）*/
    if (a->tabbar.menu < 0 && !afe_any_dialog(a) && cui_frame_count(ui) > a->menu.open_frame + 2 &&
        cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
        cui_vec2 m = cui_mouse_pos(ui);
        for (int i = 0; i < a->browser.count; i++)
            if (in_rect(a->tabbar.rects[i], m)) {
                a->tabbar.menu = i;
                a->tabbar.menu_frame = cui_frame_count(ui);
                a->tabbar.jump = false;                        /* 级联菜单等鼠标停到「跳转到」上再开 */
                a->tabbar.jump_wait = 0;
                a->tabbar.fav_btn = cui_mouse_down(ui, CUI_MOUSE_LEFT);
            }
    }

    /* 色条。没有带颜色的标签页时高度是 0，看不出多了一条；它同时是颜色选择的锚点 */
    cui_canvas(ui, "tabstrip", CUI_FILL, CUI_PX(any ? 3 : 0), any ? paint_strip : NULL, &d, sizeof d);
    a->tabbar.strip = cui_get_rect(ui, cui_make_id(ui, "tabstrip"));

    /* 颜色选择（从右键菜单的"颜色…"打开）：贴着色条的左端弹出来。点一块就选上并收起。
     *
     * 选择框只在这里开、这里画，右键菜单的回调里开不了：CUI 按编号认弹出层，编号是"当时所在的
     * 编号作用域 + 名字"算出来的，菜单里开的那个和这里画的那个不是同一个，开了也画不出来。
     * 所以菜单项只记下要给哪个标签页选（tabbar.color_open），下一帧到了这里再开 */
    afe_pane *ct = a->tabbar.color_uid ? afe_pane_by_uid(a, a->tabbar.color_uid) : NULL;
    if (!ct) a->tabbar.color_uid = 0;                 /* 要涂的那个标签页已经关掉了：这一档收掉，不涂到别的标签页身上 */
    bool picking = ct != NULL;
    if (a->tabbar.color_open) {
        a->tabbar.color_open = false;
        if (picking) cui_popover_open(ui, "tabcolor");
    }
    /* 开没开、关不关，都要在 cui_popover_begin 的外面问和做：进了它的 begin/end 就换了一个编号作用域，
     * 问到的、关掉的都不是它 */
    bool open = cui_popover_is_open(ui, "tabcolor");
    if (open && !picking) cui_popover_close(ui, "tabcolor");
    /* 宽度要指定：不说的话它至少有锚点（整条标签栏）那么宽。
     * 收起的那几帧（选了一块，或者点外面、按 Esc）也接着画，让它淡出去；淡完了才把这一档收掉 */
    bool chosen = false;
    if (picking && cui_popover_begin(ui, "tabcolor", &(cui_popover_opts){ .placement = CUI_PLACE_BOTTOM_START,
                                                           .width = SWATCH_ROW_W + POCKET_PAD * 2, .pad = POCKET_PAD })) {
        float mx = cui_mouse_pos(ui).x - cui_get_rect(ui, cui_make_id(ui, "tabswatches")).x;
        afe_swatch_paint sd = { ct->color, open ? swatch_at(mx) : -1 };
        if (a->test.enabled) a->test.row[3] = cui_get_rect(ui, cui_make_id(ui, "tabswatches"));   /* 自测要去点色块 */
        cui_canvas_result c = cui_canvas(ui, "tabswatches", CUI_PX(SWATCH_ROW_W),
                                         CUI_PX(SWATCH + 6), paint_swatches, &sd, sizeof sd);
        if (open && c.clicked && sd.hover >= 0) {
            afe_set_tab_color(a, afe_pane_index(a, ct), sd.hover);
            chosen = true;
        }
        cui_popover_end(ui);
    } else if (picking) {
        a->tabbar.color_uid = 0;                      /* cui_popover_begin 等到淡出淡完了才返回 false */
    }
    if (chosen) cui_popover_close(ui, "tabcolor");
    if (a->test.enabled) {
        bool now = picking && cui_popover_is_open(ui, "tabcolor");
        if (now) a->test.tabcolor |= 4;             /* 这次运行里它真开出来过 */
        a->test.tabcolor = (a->tabbar.color_uid ? 1 : 0) | (now ? 2 : 0) | (a->test.tabcolor & 4);
    }
}

/* ------------------------------------------------------------------ */
/* 右键菜单                                                            */
/* ------------------------------------------------------------------ */

/* 鼠标是不是停在右键菜单里「跳转到收藏的文件夹」以外的某一项上。
 * 菜单项不登记成"上一个控件"，没法问 CUI，只能按上一帧的矩形算。要在菜单的作用域里调用 */
static bool on_other_item(cui_ctx *ui, const afe_pane *t) {
    static const char *const labels[] = {
        "新建标签页", "复制标签页", "颜色…", "关闭标签页", "关闭其他标签页", "关闭左侧标签页", "关闭右侧标签页",
    };
    cui_vec2 m = cui_mouse_pos(ui);
    for (size_t i = 0; i < sizeof labels / sizeof labels[0]; i++)
        if (in_rect(cui_get_rect(ui, cui_make_id(ui, labels[i])), m)) return true;
    return in_rect(cui_get_rect(ui, cui_make_id(ui, t->locked ? "解除锁定" : "锁定标签页")), m);
}

void afe_ui_tab_menu(cui_ctx *ui, afe_app *a) {
    int k = a->tabbar.menu;
    if (k < 0) return;
    if (k >= a->browser.count) { a->tabbar.menu = -1; return; }   /* 它说的那个标签页已经不在了 */

    if (cui_frame_count(ui) == a->tabbar.menu_frame) {
        /* 右键按下的这一帧：放一个和那个标签同编号的零尺寸画布，锚点就变回了正被鼠标压着的它 */
        cui_push_id(ui, "tabs");
        cui_canvas(ui, a->browser.tabs[k].title, CUI_PX(0), CUI_PX(0), NULL, NULL, 0);
        cui_pop_id(ui);
    } else {
        cui_canvas(ui, "tabmenuanchor", CUI_PX(0), CUI_PX(0), NULL, NULL, 0);
    }
    if (!cui_context_menu_begin(ui, "tabctx")) { a->tabbar.menu = -1; return; }
    if (a->test.enabled) a->test.fg[0] = 1;             /* 自测用：菜单确实弹出来了 */

    afe_pane *t = &a->browser.tabs[k];      /* 下面的动作可能挪动数组：读过它的地方都排在会动数组的前面 */
    if (cui_menu_item(ui, "新建标签页", .icon = CUI_ICON_PLUS, .shortcut = K_CMD "T")) afe_new_tab(a);
    cui_menu_separator(ui);
    afe_ui_tab_jump(ui, a, k);      /* 「跳转到收藏的文件夹 ›」：鼠标停上去，右边展开收藏了的文件夹 */
    if (cui_menu_item(ui, t->locked ? "解除锁定" : "锁定标签页", .icon = t->locked ? CUI_ICON_UNLOCK : CUI_ICON_LOCK))
        afe_set_tab_locked(a, k, !t->locked);
    if (cui_menu_item(ui, "复制标签页", .icon = CUI_ICON_COPY)) afe_duplicate_tab(a, k);
    if (cui_menu_item(ui, "颜色…", .icon = CUI_ICON_PALETTE)) {
        a->tabbar.color_uid = t->uid;                 /* 选择框下一帧在 afe_ui_tabs 里开（那里说了为什么）*/
        a->tabbar.color_open = true;
    }
    cui_menu_separator(ui);
    if (cui_menu_item(ui, "关闭标签页", .icon = CUI_ICON_X, .shortcut = K_CMD "W", .disabled = a->browser.count <= 1))
        afe_close_tab(a, k);
    if (cui_menu_item(ui, "关闭其他标签页", .disabled = afe_closable_count(a, k, AFE_CLOSE_OTHERS) == 0))
        afe_close_tabs(a, k, AFE_CLOSE_OTHERS);
    if (cui_menu_item(ui, "关闭左侧标签页", .disabled = afe_closable_count(a, k, AFE_CLOSE_LEFT) == 0))
        afe_close_tabs(a, k, AFE_CLOSE_LEFT);
    if (cui_menu_item(ui, "关闭右侧标签页", .disabled = afe_closable_count(a, k, AFE_CLOSE_RIGHT) == 0))
        afe_close_tabs(a, k, AFE_CLOSE_RIGHT);
    if (a->test.enabled) a->test.row[3] = cui_get_rect(ui, cui_make_id(ui, "关闭其他标签页"));   /* 自测要去点它 */
    if (a->test.enabled) a->test.tabcolor_item = cui_get_rect(ui, cui_make_id(ui, "颜色…"));    /* 同上 */
    /* 鼠标挪到别的菜单项上了：数着帧数，满两帧下一帧开头就把级联菜单收起来 */
    if (a->tabbar.jump) a->tabbar.jump_wait = on_other_item(ui, t) ? a->tabbar.jump_wait + 1 : 0;
    cui_context_menu_end(ui);
    a->menu.open_frame = cui_frame_count(ui);
}
