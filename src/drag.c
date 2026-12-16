/*
 * drag.c —— 把列表里的项目拖走：拖到侧栏上收藏这个文件夹，拖到标签栏上开成新标签页
 *
 * CUI 没有通用的应用内拖放（各控件里的拖动都是自己实现的），所以这里自己管一个
 * 小的状态机：
 *   在项目上按下左键 → 挪开 6 点以上才算拖动（不然只是点击）→ 松手时鼠标在
 *   侧栏上或标签栏上就落放，按 Esc 取消。
 * 拖动期间在窗口最上层铺一张画布（cui_canvas）：跟着鼠标的小标签，和落点的高亮。
 * 访达拖进来的文件由 CUI 负责接收（cui_dropped_file），落在侧栏或标签栏上走同一个落放逻辑。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DRAG_THRESHOLD 6.0f     /* 挪开这么远才算拖动，否则当成点击 */

static bool in_rect(cui_rect r, cui_vec2 m) {
    return r.w > 0 && r.h > 0 && m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
}

static void drag_end(afe_app *a) {
    afe_names_free(&a->drag.names);
    a->drag.active = false;
    a->drag.pending = false;
    a->drag.over_sidebar = false;
    a->drag.over_tabs = false;
    a->drag.drop_tab = AFE_TAB_STRIP_NONE;
}

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

void afe_drag_press(cui_ctx *ui, afe_app *a, int item, cui_rect item_rect) {
    cui_vec2 m = cui_mouse_pos(ui);
    a->drag.pending = true;
    a->drag.start_item = item;
    a->drag.x0 = m.x;
    a->drag.y0 = m.y;
    a->drag.grab_x = item_rect.w > 0 ? clamp01((m.x - item_rect.x) / item_rect.w) : 0.5f;
    a->drag.grab_y = item_rect.h > 0 ? clamp01((m.y - item_rect.y) / item_rect.h) : 0.5f;
    a->drag.last_x = m.x;
    a->drag.last_y = m.y;
    a->drag.last_t = cui_time(ui);
    a->drag.vx = a->drag.vy = 0;
}

bool afe_dragging(const afe_app *a) { return a->drag.active; }

void afe_drag_cancel(afe_app *a) {
    if (a->drag.active) drag_end(a);
}

/* 拖起来了。按住的是选中项之一就整批一起拖，否则只拖这一个（并选中它）*/
static void drag_begin(afe_app *a) {
    afe_pane *p = afe_active(a);
    int item = a->drag.start_item;
    a->drag.pending = false;
    a->drag.vx = a->drag.vy = 0;
    a->drag.over_sidebar = false;
    a->drag.over_tabs = false;
    a->drag.drop_tab = AFE_TAB_STRIP_NONE;
    if (item < 0 || item >= p->dir.count) return;      /* 按下之后目录变了，对不上号 */
    if (!p->sel.flags[item]) afe_select_only(a, item);
    a->drag.has_folder = false;
    for (int i = 0; i < p->dir.count; i++) {
        if (!p->sel.flags[i]) continue;
        afe_names_add(&a->drag.names, afe_entry_name(&p->dir, i));
        if (p->dir.items[i].is_dir) a->drag.has_folder = true;
    }
    snprintf(a->drag.src_dir, sizeof a->drag.src_dir, "%s", p->dir.path);
    a->drag.active = a->drag.names.count > 0;
}

/* stats：[0] 加上了几个，[1] 侧栏里已经有几个，[2] 不是文件夹几个 */
static bool sidebar_drop_one(afe_app *a, const char *path, int stats[3]) {
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    if (afe_sidebar_has(a, norm)) { stats[1]++; return false; }
    if (!afe_bookmarks_add(a, norm)) return false;      /* 满了 */
    stats[0]++;
    return true;
}

static void sidebar_drop_done(afe_app *a, const int stats[3], bool changed) {
    if (changed) afe_bookmarks_save(a);
    char msg[200];
    cui_tone tone = CUI_TONE_WARNING;
    if (stats[0]) {
        if (stats[2]) snprintf(msg, sizeof msg, "已收藏 %d 项，跳过 %d 个文件（在侧栏里右键可以取消收藏）", stats[0], stats[2]);
        else snprintf(msg, sizeof msg, "已收藏 %d 项（在侧栏里右键可以取消收藏）", stats[0]);
        tone = CUI_TONE_SUCCESS;
    } else if (stats[1] && stats[2]) snprintf(msg, sizeof msg, "已经收藏了 %d 项；另外 %d 个不是文件夹，收藏不了", stats[1], stats[2]);
    else if (stats[1]) snprintf(msg, sizeof msg, "它已经在侧栏里了");
    else if (stats[2]) snprintf(msg, sizeof msg, "只能收藏文件夹");
    else snprintf(msg, sizeof msg, "收藏夹已满（最多 %d 项）", AFE_BOOKMARKS_MAX);
    afe_note(a, msg, tone);
}

/* 拖放结束时接管名字列表，访达传入的路径在当前帧内复制。 */
typedef struct {
    afe_app *a;
    afe_name_list paths, folders;
    char base[AFE_PATH_MAX];
    uint64_t after_uid;
    bool sidebar;
    int skipped;
} drop_req;

static void drop_work(afe_job *j) {
    drop_req *r = j->user;
    for (int i = 0; i < r->paths.count && !afe_job_cancelled(j); i++) {
        char full[AFE_PATH_MAX];
        const char *name = r->paths.names[i];
        if (r->base[0]) afe_path_join(full, sizeof full, r->base, name);
        else afe_path_normalize(name, full, sizeof full);
        if (!afe_op_is_dir(full)) { r->skipped++; continue; }
        afe_names_add(&r->folders, full);
        if (!r->sidebar && r->folders.count >= AFE_MAX_TABS) break;
    }
}

static void drop_free(drop_req *r) {
    afe_names_free(&r->paths);
    afe_names_free(&r->folders);
    free(r);
}

static void drop_done(afe_job *j) {
    drop_req *r = j->user;
    if (!afe_job_cancelled(j)) {
        if (r->sidebar) {
            int stats[3] = {0, 0, r->skipped};
            for (int i = 0; i < r->folders.count; i++)
                sidebar_drop_one(r->a, r->folders.names[i], stats);
            sidebar_drop_done(r->a, stats, stats[0] > 0);
        } else {
            afe_pane *p = afe_pane_by_uid(r->a, r->after_uid);
            afe_tabs_drop(r->a, &r->folders, r->skipped, p ? afe_pane_index(r->a, p) : -1);
        }
    }
    drop_free(r);
}

static void submit_drop(afe_app *a, bool sidebar, int hit, const char **paths, int n) {
    drop_req *r = calloc(1, sizeof *r);
    if (r) {
        r->a = a;
        r->sidebar = sidebar;
        if (hit >= 0 && hit < a->browser.count) r->after_uid = a->browser.tabs[hit].uid;
        if (paths) {
            for (int i = 0; i < n; i++) afe_names_add(&r->paths, paths[i]);
        } else {
            snprintf(r->base, sizeof r->base, "%s", a->drag.src_dir);
            r->paths = a->drag.names;
            a->drag.names = (afe_name_list){0};
        }
        if (afe_job_run(a, AFE_JOB_SCAN, drop_work, drop_done, r, "正在检查拖入的文件夹")) return;
        drop_free(r);
    }
    afe_note(a, "无法检查拖入的文件夹", CUI_TONE_DANGER);
}

void afe_drag_frame(cui_ctx *ui, afe_app *a) {
    cui_rect sidebar = a->sidebar.hidden ? (cui_rect){0} : cui_get_rect(ui, cui_make_id(ui, "sidebar"));
    cui_vec2 m = cui_mouse_pos(ui);

    /* 访达拖进来的文件：落在侧栏上就收藏其中的文件夹，落在标签栏上就各开一个标签页
     * （CUI 一次最多给 64 个）*/
    int dropped = cui_dropped_file_count(ui);
    if (dropped > 0) {
        const char *paths[64];
        int n = 0;
        for (int i = 0; i < dropped && n < 64; i++) {
            const char *path = cui_dropped_file(ui, i);
            if (path) paths[n++] = path;
        }
        int hit = n ? afe_tab_strip_at(a, m) : AFE_TAB_STRIP_NONE;
        if (n && in_rect(sidebar, m)) submit_drop(a, true, -1, paths, n);
        else if (hit != AFE_TAB_STRIP_NONE) submit_drop(a, false, hit, paths, n);
        return;
    }

    if (a->drag.pending) {
        if (!cui_mouse_down(ui, CUI_MOUSE_LEFT) || afe_any_dialog(a)) { a->drag.pending = false; return; }
        float dx = m.x - a->drag.x0, dy = m.y - a->drag.y0;
        if (dx * dx + dy * dy < DRAG_THRESHOLD * DRAG_THRESHOLD) return;
        drag_begin(a);
        if (!a->drag.active) return;
    }
    if (!a->drag.active) return;

    double now = cui_time(ui);
    float dt = (float)(now - a->drag.last_t);
    if (dt > 0.001f && dt < 0.2f) {
        a->drag.vx = (m.x - a->drag.last_x) / dt;
        a->drag.vy = (m.y - a->drag.last_y) / dt;
    } else if (dt >= 0.2f) {
        a->drag.vx = a->drag.vy = 0;      /* 指针已经停了：别拿旧速度继续往前推 */
    }
    a->drag.last_x = m.x;
    a->drag.last_y = m.y;
    a->drag.last_t = now;

    /* 高亮和松手用同一个预测点：反馈说会放哪儿，松手就放哪儿 */
    cui_vec2 projected = { m.x + a->drag.vx * 0.10f, m.y + a->drag.vy * 0.10f };
    int tab = afe_tab_strip_at(a, projected);
    a->drag.over_sidebar = a->drag.has_folder && in_rect(sidebar, projected);
    a->drag.over_tabs = a->drag.has_folder && tab != AFE_TAB_STRIP_NONE;
    a->drag.drop_tab = a->drag.over_tabs ? tab : AFE_TAB_STRIP_NONE;
    if (cui_mouse_down(ui, CUI_MOUSE_LEFT)) return;

    /* 松手：落在哪个落点上就放哪儿，否则什么也不做 */
    if (a->drag.over_sidebar || a->drag.over_tabs)
        submit_drop(a, a->drag.over_sidebar, a->drag.drop_tab, NULL, 0);
    drag_end(a);
}

/* ------------------------------------------------------------------ */
/* 浮层：跟着鼠标的小标签，和侧栏的落点高亮                            */
/* ------------------------------------------------------------------ */

typedef struct {
    cui_rect sidebar;            /* 落点区域：侧栏 */
    cui_rect tabs;               /* 落点区域：标签栏 */
    cui_rect tab;                /* 鼠标正压着的那个标签页（压着的话），松手会开在它右边 */
    bool highlight;              /* 鼠标正在落点上 */
    bool on_sidebar;             /* 落点是侧栏 */
    bool on_tabs;                /* 落点是标签栏 */
    const afe_name_list *names;  /* 应用内拖动时拖着的项目；访达拖进来时为 NULL */
    bool has_folder;
    float grab_x, grab_y;
    float mx, my;
} afe_drag_paint;

static void paint_overlay(cui_ctx *ui, cui_rect rect, void *user) {
    const afe_drag_paint *d = user;
    (void)rect;
    cui_color accent = cui_color_of(ui, CUI_COLOR_ACCENT);
    if (d->highlight && d->on_sidebar && d->sidebar.w > 0) {
        cui_rect inner = { d->sidebar.x + 3, d->sidebar.y + 3, d->sidebar.w - 6, d->sidebar.h - 6 };
        cui_draw_rect(ui, d->sidebar, CUI_CORNERS(8), cui_alpha(accent, 0.10f));
        cui_draw_rect_border(ui, inner, CUI_CORNERS(7), CUI_TRANSPARENT, accent, 1.5f);
        const char *hint = "松开，加到侧栏";
        cui_text_metrics tm = cui_measure_text(ui, CUI_FONT_MEDIUM, 12, hint, -1);
        cui_vec2 pos = { d->sidebar.x + (d->sidebar.w - tm.width) * 0.5f, d->sidebar.y + d->sidebar.h - 20 };
        cui_draw_text(ui, CUI_FONT_MEDIUM, 12, pos, accent, hint, -1);
    }
    if (d->highlight && d->on_tabs && d->tabs.w > 0) {
        /* 标签栏：压着某个标签页就在它四周描一圈（新标签页开在它右边），不然亮整条 */
        cui_rect zone = d->tab.w > 0 ? d->tab : d->tabs;
        cui_draw_rect(ui, d->tabs, CUI_CORNERS(8), cui_alpha(accent, d->tab.w > 0 ? 0.06f : 0.10f));
        cui_draw_rect_border(ui, (cui_rect){ zone.x + 1, zone.y + 1, zone.w - 2, zone.h - 2 }, CUI_CORNERS(7),
                             CUI_TRANSPARENT, accent, 1.5f);
        const char *hint = d->tab.w > 0 ? "松开，开在它右边" : "松开，在新标签页中打开";
        cui_text_metrics tm = cui_measure_text(ui, CUI_FONT_MEDIUM, 12, hint, -1);
        /* 提示写在标签栏靠右的地方（那里多半是空的），不跟着鼠标，免得被拖着的小标签盖住 */
        cui_vec2 pos = { d->tabs.x + d->tabs.w - tm.width - 24, d->tabs.y + (d->tabs.h - (tm.ascent + tm.descent)) * 0.5f };
        cui_draw_text(ui, CUI_FONT_MEDIUM, 12, pos, accent, hint, -1);
    }
    if (!d->names) return;

    /* 跟着鼠标的小标签：一个项目写名字，多个写数量 */
    char label[AFE_NAME_MAX + 32];
    if (d->names->count == 1) snprintf(label, sizeof label, "%s", d->names->names[0]);
    else snprintf(label, sizeof label, "%d 个项目", d->names->count);
    cui_text_metrics tm = cui_measure_text(ui, CUI_FONT_BODY, 12, label, -1);
    float w = 12 + 15 + 6 + tm.width + 12, h = 26;
    float bx = d->names ? d->mx - d->grab_x * w : d->mx + 14;
    float by = d->names ? d->my - d->grab_y * h : d->my + 12;
    cui_rect box = { bx, by, w, h };
    cui_vec2 drop = { 0, 4 };
    cui_draw_shadow(ui, box, CUI_CORNERS(8), 12, 0, drop, cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.18f));
    cui_draw_rect(ui, box, CUI_CORNERS(8), cui_color_of(ui, CUI_COLOR_SURFACE_RAISED));
    cui_rect icon = { box.x + 12, box.y + (h - 15) * 0.5f, 15, 15 };
    cui_draw_icon(ui, d->has_folder ? CUI_ICON_FOLDER : CUI_ICON_FILE, icon, 15, cui_color_of(ui, CUI_COLOR_ACCENT));
    /* cui_draw_text 的纵坐标是文字行的顶边：按升降部把字放到框的正中 */
    cui_vec2 pos = { box.x + 12 + 15 + 6, box.y + (h - (tm.ascent + tm.descent)) * 0.5f };
    cui_draw_text(ui, CUI_FONT_BODY, 12, pos, cui_color_of(ui, CUI_COLOR_FOREGROUND), label, -1);
}

void afe_drag_overlay(cui_ctx *ui, afe_app *a) {
    bool internal = a->drag.active, external = cui_file_drag_active(ui);
    if (!internal && !external) return;
    afe_drag_paint d;
    memset(&d, 0, sizeof d);
    d.sidebar = a->sidebar.hidden ? (cui_rect){0} : cui_get_rect(ui, cui_make_id(ui, "sidebar"));
    d.tabs = a->tabbar.strip;
    d.tabs.y -= AFE_TAB_ZONE_H;                   /* 底边往上这一段是标签栏 */
    d.tabs.h += AFE_TAB_ZONE_H + a->tabbar.strip.h;
    cui_vec2 m = cui_mouse_pos(ui);
    d.mx = m.x;
    d.my = m.y;
    d.names = internal ? &a->drag.names : NULL;
    d.has_folder = a->drag.has_folder;
    d.grab_x = a->drag.grab_x;
    d.grab_y = a->drag.grab_y;
    if (internal) {
        d.on_sidebar = a->drag.over_sidebar;
        d.on_tabs = a->drag.over_tabs;
        if (d.on_tabs && a->drag.drop_tab >= 0) d.tab = a->tabbar.rects[a->drag.drop_tab];
    } else {
        /* 访达拖进来的时候不知道是不是文件夹，先亮起来，落放了再说 */
        d.on_sidebar = in_rect(d.sidebar, m);
        int hit = afe_tab_strip_at(a, m);
        d.on_tabs = hit != AFE_TAB_STRIP_NONE;
        if (d.on_tabs) d.tab = a->tabbar.rects[hit];
    }
    d.highlight = (d.on_sidebar || d.on_tabs) && (external || a->drag.has_folder);
    cui_canvas(ui, "dragoverlay", CUI_FILL, CUI_FILL, paint_overlay, &d, sizeof d);
}
