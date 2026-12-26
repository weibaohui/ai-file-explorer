/*
 * ui_usage.c —— 空间分析对话框
 *
 * 数据由 usage.c 在后台读取和构建；这里只负责把当前树、筛选和待删列表画出来。
 */
#include "app.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define USAGE_DIALOG_W 1120.0f
#define USAGE_DOUBLE_CLICK_SEC 0.45
#define USAGE_CRUMB_MAX 20
#define USAGE_COL_W 216.0f
#define USAGE_DETAIL_W 248.0f
#define USAGE_GB (1024ull * 1024ull * 1024ull)

typedef struct {
    const afe_usage_node *tree;
    const int *afe_of;
    bool by_bytes;
} usage_tree_map;

typedef struct {
    afe_app *a;
    afe_usage *u;
} usage_tm_paint;

static void fmt_when(int64_t t, char *out, size_t cap) {
    if (t <= 0) {
        snprintf(out, cap, "—");
        return;
    }
    time_t tt = (time_t)t;
    struct tm lt;
    localtime_r(&tt, &lt);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d", lt.tm_year + 1900, lt.tm_mon + 1,
             lt.tm_mday, lt.tm_hour, lt.tm_min);
}

static void fmt_pct(uint64_t value, uint64_t total, char *out, size_t cap) {
    double p = total > 0 ? (double)value * 100.0 / (double)total : 0.0;
    snprintf(out, cap, "%.1f%%", p);
}

static uint64_t metric_value(const afe_usage *u, const afe_usage_node *n) {
    return u->by_bytes ? n->match_bytes : n->match_disk;
}

static uint64_t metric_total(const afe_usage *u, const afe_usage_node *n) {
    return u->by_bytes ? n->bytes : n->disk;
}

static cui_color size_color(uint64_t value) {
    if (value >= 10 * USAGE_GB) return CUI_COLOR_DANGER;
    if (value >= USAGE_GB) return CUI_COLOR_WARNING;
    return CUI_COLOR_TEXT_SECONDARY;
}

static const char *cat_name(int cat) {
    switch (cat) {
    case AFE_USAGE_CAT_ALL: return "全部";
    case AFE_USAGE_CAT_MEDIA: return "媒体";
    case AFE_USAGE_CAT_ARCHIVE: return "压缩包";
    case AFE_USAGE_CAT_SYSTEM: return "系统";
    case AFE_USAGE_CAT_DOCS: return "文档";
    case AFE_USAGE_CAT_CACHE: return "缓存";
    default: return "其他";
    }
}

static const char *cat_icon(int cat) {
    switch (cat) {
    case AFE_USAGE_CAT_MEDIA: return CUI_ICON_VIDEO;
    case AFE_USAGE_CAT_ARCHIVE: return CUI_ICON_ARCHIVE;
    case AFE_USAGE_CAT_SYSTEM: return CUI_ICON_SHIELD;
    case AFE_USAGE_CAT_DOCS: return CUI_ICON_FILE_TEXT;
    case AFE_USAGE_CAT_CACHE: return CUI_ICON_ZAP;
    case AFE_USAGE_CAT_OTHER: return CUI_ICON_BOX;
    default: return NULL;
    }
}

static cui_color cat_color(int cat) {
    switch (cat) {
    case AFE_USAGE_CAT_MEDIA: return CUI_RGB(0x3B82F6);
    case AFE_USAGE_CAT_ARCHIVE: return CUI_RGB(0xF59E0B);
    case AFE_USAGE_CAT_SYSTEM: return CUI_RGB(0x10B981);
    case AFE_USAGE_CAT_DOCS: return CUI_RGB(0x8B5CF6);
    case AFE_USAGE_CAT_CACHE: return CUI_RGB(0xEC4899);
    default: return CUI_RGB(0x64748B);
    }
}

static const char *node_icon(const afe_usage_node *n) {
    if (n->protected_path) return CUI_ICON_LOCK;
    if (n->is_dir) return CUI_ICON_FOLDER;
    switch (n->category) {
    case AFE_USAGE_CAT_MEDIA: return CUI_ICON_VIDEO;
    case AFE_USAGE_CAT_ARCHIVE: return CUI_ICON_ARCHIVE;
    case AFE_USAGE_CAT_SYSTEM: return CUI_ICON_SHIELD;
    case AFE_USAGE_CAT_DOCS: return CUI_ICON_FILE_TEXT;
    case AFE_USAGE_CAT_CACHE: return CUI_ICON_ZAP;
    default: return CUI_ICON_FILE;
    }
}

static bool node_before(const afe_usage *u, int a, int b) {
    uint64_t va = metric_value(u, &u->tree[a]);
    uint64_t vb = metric_value(u, &u->tree[b]);
    if (va != vb) return va > vb;
    return strcmp(u->tree[a].name, u->tree[b].name) < 0;
}

typedef struct {
    const char *icon, *label;
    bool checked, selected, disabled, focused;
} usage_menu_row_paint;

static float usage_menu_text_size(cui_ctx *ui) {
    const cui_theme *theme = cui_theme_get(ui);
    float scale = theme->font_scale > 0 ? theme->font_scale : 1.0f;
    return theme->text_sm * scale;
}

static void usage_menu_row_paint_fn(cui_ctx *ui, cui_rect rect, void *data) {
    usage_menu_row_paint *row = data;
    cui_color fg = row->disabled ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_FOREGROUND;
    if (row->selected) {
        cui_rect pill = { rect.x + 2, rect.y + 2, AFE_MAX(0.0f, rect.w - 4),
                          AFE_MAX(0.0f, rect.h - 4) };
        cui_draw_rect(ui, pill, CUI_CORNERS(6), CUI_COLOR_ACCENT_SUBTLE);
    }
    const cui_theme *theme = cui_theme_get(ui);
    float scale = theme->font_scale > 0 ? theme->font_scale : 1.0f;
    float icon_size = 14.0f * scale;
    float x = rect.x + 10;
    if (row->icon && *row->icon) {
        cui_draw_icon(ui, row->icon, (cui_rect){ x, rect.y + (rect.h - icon_size) * 0.5f,
                                                icon_size, icon_size }, icon_size, fg);
        x += icon_size + 6;
    }
    if (row->label && *row->label) {
        float size = usage_menu_text_size(ui);
        cui_text_metrics text = cui_measure_text(ui, CUI_FONT_MEDIUM, size, row->label, -1);
        float y = rect.y + (rect.h - (text.ascent + text.descent)) * 0.5f;
        cui_draw_text(ui, CUI_FONT_MEDIUM, size, (cui_vec2){ x, y }, fg, row->label, -1);
    }
    if (row->checked) {
        cui_draw_icon(ui, CUI_ICON_CHECK,
                      (cui_rect){ rect.x + rect.w - 26, rect.y + (rect.h - icon_size) * 0.5f,
                                  icon_size, icon_size }, icon_size, CUI_COLOR_ACCENT_STRONG);
    }
    if (row->focused) {
        cui_rect ring = { rect.x + 1, rect.y + 1, AFE_MAX(0.0f, rect.w - 2),
                          AFE_MAX(0.0f, rect.h - 2) };
        cui_draw_rect_border(ui, ring, CUI_CORNERS(7), CUI_TRANSPARENT,
                             CUI_COLOR_ACCENT, 1.5f);
    }
}

static cui_id usage_menu_item_id(cui_ctx *ui, int index) {
    cui_id id = cui_make_id(ui, "item");
    return id;
}

static int usage_menu_focus_index(cui_ctx *ui, int count) {
    cui_id focus = cui_focused_id(ui);
    for (int i = 0; i < count; i++) {
        cui_push_id_int(ui, i);
        cui_id id = usage_menu_item_id(ui, i);
        cui_pop_id(ui);
        if (focus == id) return i;
    }
    return -1;
}

static void usage_menu_focus_test(cui_ctx *ui, afe_app *a, int count) {
    if (a->test.enabled) a->test.usage_menu_focus = usage_menu_focus_index(ui, count);
}

static bool usage_menu_item(cui_ctx *ui, afe_app *a, int index, const char *icon, const char *label,
                            bool checked, bool selected, bool disabled,
                            const char *popover_id, cui_id trigger_id) {
    cui_push_id_int(ui, index);
    if (disabled) cui_push_disabled(ui, true);
    usage_menu_row_paint paint = {
        .icon = icon, .label = label, .checked = checked,
        .selected = selected, .disabled = disabled,
        .focused = cui_focus_visible(ui, usage_menu_item_id(ui, index)),
    };
    cui_canvas_result r = cui_canvas_ex(ui, "item", CUI_FILL, CUI_PX(30),
                                        usage_menu_row_paint_fn, &paint, sizeof paint,
                                        &(cui_canvas_opts){ .focusable = true });
    if (disabled) cui_pop_disabled(ui);
    cui_pop_id(ui);
    if (a->test.enabled && paint.focused) a->test.usage_menu_item_rect = cui_last_rect(ui);
    bool activated = r.clicked && !disabled;
    if (activated) {
        cui_popover_close(ui, popover_id);
        cui_focus_id(ui, trigger_id);
    }
    return activated;
}

static void usage_menu_key_nav(cui_ctx *ui, int count, cui_id trigger) {
    if (count <= 0) return;
    int focus = usage_menu_focus_index(ui, count);
    if (focus >= 0) {
        int next = focus;
        if (cui_key_pressed(ui, CUI_KEY_DOWN)) next = (focus + 1) % count;
        else if (cui_key_pressed(ui, CUI_KEY_UP)) next = (focus + count - 1) % count;
        else return;
        cui_push_id_int(ui, next);
        cui_focus_id(ui, usage_menu_item_id(ui, next));
        cui_pop_id(ui);
    } else if (trigger && cui_focused_id(ui) == trigger && cui_key_pressed(ui, CUI_KEY_DOWN)) {
        cui_push_id_int(ui, 0);
        cui_focus_id(ui, usage_menu_item_id(ui, 0));
        cui_pop_id(ui);
    }
}

static int usage_volume_item_count(const afe_app *a) {
    int count = a->usage.monitor_count > 0 ? 1 : 0;
    char def[AFE_PATH_MAX];
    afe_usage_root_path(a, def, sizeof def);
    count++;
    for (int i = 0; i < a->sidebar.place_count; i++) {
        const afe_place *pl = &a->sidebar.places[i];
        if (pl->is_volume && strcmp(pl->path, def)) count++;
    }
    return count;
}

/* 当前目录下按当前指标排序的可见子项。树每层最多 64 个，调用方给的数组不用更大。 */
static int children_sorted(const afe_usage *u, uint32_t parent, int *out, int max) {
    if (!u->tree || parent >= (uint32_t)u->tree_count || max <= 0) return 0;
    int n = 0;
    for (uint32_t c = u->tree[parent].first_child; c != UINT32_MAX && n < max; c = u->tree[c].next_sibling) {
        const afe_usage_node *ch = &u->tree[c];
        if (!ch->visible || ch->removed) continue;
        out[n++] = (int)c;
    }
    for (int i = 1; i < n; i++) {
        int keep = out[i];
        int j = i - 1;
        while (j >= 0 && node_before(u, keep, out[j])) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = keep;
    }
    return n;
}

static bool has_nonzero_child(const afe_usage *u, uint32_t parent) {
    if (!u->tree || parent >= (uint32_t)u->tree_count) return false;
    for (uint32_t c = u->tree[parent].first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
        const afe_usage_node *ch = &u->tree[c];
        if (ch->visible && !ch->removed && metric_value(u, ch)) return true;
    }
    return false;
}

static void display_root_label(const afe_app *a, const char *root, char *out, size_t cap) {
    for (int i = 0; i < a->sidebar.place_count; i++) {
        const afe_place *pl = &a->sidebar.places[i];
        if (pl->is_volume && !strcmp(pl->path, root)) {
            snprintf(out, cap, "%s", pl->label);
            return;
        }
    }
    if (!strcmp(root, "/")) {
        snprintf(out, cap, "本地磁盘");
        return;
    }
    snprintf(out, cap, "%s", afe_path_last(root));
}

static void root_label(const afe_app *a, const afe_usage *u, char *out, size_t cap) {
    if (u->level == 0) {
        snprintf(out, cap, "重点对象");
        return;
    }
    display_root_label(a, u->root[0] ? u->root : "/", out, cap);
}

static int build_crumbs(const afe_app *a, const afe_usage *u, char segs[][128],
                        char targets[][AFE_PATH_MAX], const char *ptrs[]) {
    if (u->level == 0) {
        snprintf(segs[0], 128, "%s", "重点对象");
        targets[0][0] = 0;
        ptrs[0] = segs[0];
        return 1;
    }

    char base[AFE_PATH_MAX];
    snprintf(base, sizeof base, "%s", u->root[0] ? u->root : "/");
    char cur[AFE_PATH_MAX];
    const char *cp = u->tree && u->view_state == 2 && u->tree_root[0] ? u->tree_root : u->path;
    snprintf(cur, sizeof cur, "%s", cp && cp[0] == '/' ? cp : base);

    size_t bl = strlen(base);
    bool within = base[0] == '/' &&
                  (bl == 1 || (!strncmp(cur, base, bl) && (cur[bl] == 0 || cur[bl] == '/')));
    if (!within) snprintf(base, sizeof base, "%s", "/");
    bl = strlen(base);

    int n = 0;
    display_root_label(a, base, segs[n], sizeof segs[n]);
    snprintf(targets[n], sizeof targets[n], "%s", base);
    ptrs[n] = segs[n];
    n++;

    const char *p = cur;
    if (bl == 1) {
        while (*p == '/') p++;
    } else {
        if (!strncmp(p, base, bl)) p += bl;
        while (*p == '/') p++;
    }
    while (*p && n < USAGE_CRUMB_MAX) {
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t raw_len = (size_t)(p - start);
        if (raw_len == 0) continue;
        size_t label_len = raw_len < sizeof segs[n] ? raw_len : sizeof segs[n] - 1;
        while (label_len > 0 && ((unsigned char)start[label_len] & 0xC0) == 0x80)
            label_len--;
        memcpy(segs[n], start, label_len);
        segs[n][label_len] = 0;
        snprintf(targets[n], sizeof targets[n], "%.*s", (int)(p - cur), cur);
        ptrs[n] = segs[n];
        n++;
        while (*p == '/') p++;
    }
    return n;
}

static void usage_node_menu(cui_ctx *ui, afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node < 0 || node >= u->tree_count) return;
    const afe_usage_node *n = &u->tree[node];
    bool picked = afe_usage_node_picked(a, node);

    if (n->is_dir && node > 0 && cui_menu_item(ui, "进入", .icon = CUI_ICON_CHEVRON_RIGHT))
        afe_usage_drill_node(a, node);
    if (cui_menu_item(ui, picked ? "移出待删列表" : "移入待删列表",
                      .icon = picked ? CUI_ICON_CHECK : CUI_ICON_PLUS,
                      .disabled = node == 0 || n->removed || n->protected_path))
        afe_usage_pick_toggle(a, node);
    if (cui_menu_item(ui, "刷新", .icon = CUI_ICON_REFRESH_CW))
        afe_usage_refresh_node(a, node);
    cui_menu_separator(ui);
    if (cui_menu_item(ui, "在访达中显示", .icon = CUI_ICON_FOLDER_OPEN))
        afe_usage_reveal_node(a, node);
    if (cui_menu_item(ui, "在当前页签打开", .icon = CUI_ICON_EXTERNAL_LINK))
        afe_usage_open_node(a, node);
    if (cui_menu_item(ui, "拷贝路径", .icon = CUI_ICON_COPY)) {
        char path[AFE_PATH_MAX];
        if (afe_usage_node_path(a, node, path, sizeof path)) {
            cui_set_clipboard_text(ui, path);
            afe_note(a, "路径已拷贝", CUI_TONE_SUCCESS);
        }
    }
}

static const char *tree_label_cb(void *user, int node) {
    const usage_tree_map *m = user;
    return m->tree[m->afe_of[node]].name;
}

static int tree_cmp_cb(void *user, int a, int b) {
    const usage_tree_map *m = user;
    const afe_usage_node *na = &m->tree[m->afe_of[a]];
    const afe_usage_node *nb = &m->tree[m->afe_of[b]];
    uint64_t va = m->by_bytes ? na->match_bytes : na->match_disk;
    uint64_t vb = m->by_bytes ? nb->match_bytes : nb->match_disk;
    if (va != vb) return va < vb ? 1 : -1;
    return strcmp(na->name, nb->name);
}

static void usage_tree_pane(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    if (!u->tree || u->tree_count <= 0 || !u->tree[0].visible) return;

    int *map = cui_frame_alloc(ui, sizeof(int) * (size_t)u->tree_count);
    int *afe_of = cui_frame_alloc(ui, sizeof(int) * (size_t)u->tree_count);
    int *tail = cui_frame_alloc(ui, sizeof(int) * (size_t)u->tree_count);
    cui_tree_node *nodes = cui_frame_alloc(ui, sizeof(cui_tree_node) * (size_t)u->tree_count);
    if (!map || !afe_of || !tail || !nodes) return;

    int count = 0;
    for (int i = 0; i < u->tree_count; i++) map[i] = -1;
    for (int i = 0; i < u->tree_count; i++) {
        if (!u->tree[i].visible || u->tree[i].removed) continue;
        if (i > 0) {
            uint32_t parent = u->tree[i].parent;
            if (parent >= (uint32_t)u->tree_count || !u->tree[parent].visible) continue;
        }
        map[i] = count;
        afe_of[count] = i;
        count++;
    }
    if (count == 0) return;

    for (int ci = 0; ci < count; ci++) {
        int ai = afe_of[ci];
        cui_tree_node *cn = &nodes[ci];
        memset(cn, 0, sizeof *cn);
        cn->parent = ai == 0 ? -1 : map[u->tree[ai].parent];
        cn->first_child = cn->next_sibling = -1;
        tail[ci] = -1;
        if (ai == u->sel_node) cn->flags |= CUI_TREE_SELECTED;
    }
    for (int ci = 0; ci < count; ci++) {
        int ai = afe_of[ci];
        if (ai == 0) continue;
        int parent = nodes[ci].parent;
        if (parent < 0 || parent >= count) continue;
        if (tail[parent] < 0) nodes[parent].first_child = ci;
        else nodes[tail[parent]].next_sibling = ci;
        tail[parent] = ci;
    }
    for (int ci = 0; ci < count; ci++) {
        int ai = afe_of[ci];
        if (nodes[ci].first_child >= 0) {
            nodes[ci].flags |= CUI_TREE_HAS_CHILDREN;
            if (u->expanded[ai]) nodes[ci].flags |= CUI_TREE_OPEN;
        }
    }

    usage_tree_map vm = { .tree = u->tree, .afe_of = afe_of, .by_bytes = u->by_bytes };
    if (cui_tree_sort(nodes, count, 0, tree_cmp_cb, &vm) != 0) return;

    if (u->reveal_node >= 0) {
        u->tree_cursor = u->reveal_node;
        u->reveal_node = -1;
    }
    int cursor = 0;
    if (u->tree_cursor >= 0) {
        for (int ci = 0; ci < count; ci++)
            if (afe_of[ci] == u->tree_cursor) { cursor = ci; break; }
    }

    char table_id[64];
    snprintf(table_id, sizeof table_id, "usage-tree-%llu", (unsigned long long)u->tree_seq);
    static const cui_grid_column cols[] = {
        { .title = "名称", .width = 176, .align = CUI_TEXT_LEFT, .priority = 0 },
        { .title = "大小", .width = 82, .align = CUI_TEXT_RIGHT, .priority = 1 },
        { .title = "占比", .width = 58, .align = CUI_TEXT_RIGHT, .priority = 2 },
    };
    cui_tree_table_begin(ui, table_id, cols, 3, nodes, count,
                         .width = CUI_FILL, .height = CUI_FILL, .row_height = 28,
                         .root = 0, .cursor = &cursor, .guides = true,
                         .label = tree_label_cb, .user = &vm);
    int row;
    uint64_t total = metric_value(u, &u->tree[0]);
    while ((row = cui_tree_table_row(ui)) >= 0) {
        int ai = afe_of[row];
        const afe_usage_node *n = &u->tree[ai];
        char sz[32], pct[32];
        uint64_t value = metric_value(u, n);
        afe_fmt_size(value, sz, sizeof sz);
        fmt_pct(value, total, pct, sizeof pct);

        cui_tree_table_name(ui, n->name, node_icon(n));
        cui_data_grid_cell(ui);
        if (n->picked) cui_icon(ui, CUI_ICON_CHECK, 12, CUI_COLOR_ACCENT);
        if (n->incomplete) cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 12, CUI_COLOR_WARNING);
        cui_text(ui, sz, .size = 12, .font = value >= USAGE_GB ? CUI_FONT_MEDIUM : CUI_FONT_BODY,
                 .color = size_color(value), .tabular = true, .nowrap = true,
                 .width = CUI_FILL, .align = CUI_TEXT_RIGHT);
        cui_data_grid_cell(ui);
        cui_text(ui, pct, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true,
                 .nowrap = true, .width = CUI_FILL, .align = CUI_TEXT_RIGHT);
    }
    cui_tree_table_events ev = cui_tree_table_end(ui);

    for (int ci = 0; ci < count; ci++) {
        int ai = afe_of[ci];
        if (nodes[ci].first_child >= 0)
            u->expanded[ai] = (nodes[ci].flags & CUI_TREE_OPEN) != 0;
    }
    if (cursor >= 0 && cursor < count) u->tree_cursor = afe_of[cursor];
    else u->tree_cursor = -1;

    if (ev.selection_changed) {
        for (int ci = 0; ci < count; ci++) {
            if ((nodes[ci].flags & CUI_TREE_SELECTED) && afe_of[ci] != u->sel_node) {
                afe_usage_select_node(a, afe_of[ci]);
                break;
            }
        }
    }
    if (ev.activated >= 0 && ev.activated < count) {
        int ai = afe_of[ev.activated];
        if (u->tree[ai].is_dir) afe_usage_drill_node(a, ai);
    }

    int menu_node = -1;
    if (cui_tree_table_menu_begin(ui, table_id, &menu_node)) {
        if (menu_node >= 0 && menu_node < count) usage_node_menu(ui, a, afe_of[menu_node]);
        cui_tree_table_menu_end(ui);
    }
}

static float tm_worst(const float *v, int n, float sum, float side) {
    float mx = 0, mn = 1e30f;
    for (int i = 0; i < n; i++) {
        if (v[i] > mx) mx = v[i];
        if (v[i] < mn) mn = v[i];
    }
    float s2 = side * side, sum2 = sum * sum;
    if (mn <= 0 || sum2 <= 0) return 1e30f;
    float a = s2 * mx / sum2;
    float b = sum2 / (s2 * mn);
    return a > b ? a : b;
}

static void tm_squarify(const float *v, int n, cui_rect r, cui_rect *out) {
    int i = 0;
    while (i < n) {
        float side = AFE_MIN(r.w, r.h);
        if (side <= 0) {
            for (; i < n; i++) out[i] = (cui_rect){ r.x, r.y, 0, 0 };
            return;
        }
        int j = i;
        float sum = 0, worst = 1e30f;
        while (j < n) {
            float next = sum + v[j];
            float w = tm_worst(v + i, j - i + 1, next, side);
            if (j > i && w > worst) break;
            worst = w;
            sum = next;
            j++;
        }
        float thick = sum / side;
        if (r.w >= r.h) {
            float y = r.y;
            for (int k = i; k < j; k++) {
                float h = thick > 0 ? v[k] / thick : 0;
                out[k] = (cui_rect){ r.x, y, thick, h };
                y += h;
            }
            r.x += thick;
            r.w -= thick;
        } else {
            float x = r.x;
            for (int k = i; k < j; k++) {
                float w = thick > 0 ? v[k] / thick : 0;
                out[k] = (cui_rect){ x, r.y, w, thick };
                x += w;
            }
            r.y += thick;
            r.h -= thick;
        }
        i = j;
    }
}

static int tm_layout_children(const afe_usage *u, uint32_t parent, cui_rect rect,
                              int *nodes, cui_rect *rects) {
    int raw[AFE_USAGE_TREE_FANOUT];
    int order[AFE_USAGE_TREE_FANOUT];
    float areas[AFE_USAGE_TREE_FANOUT];
    int raw_n = children_sorted(u, parent, raw, AFE_USAGE_TREE_FANOUT);
    int n = 0;
    for (int i = 0; i < raw_n; i++)
        if (metric_value(u, &u->tree[raw[i]])) order[n++] = raw[i];
    if (n <= 0) return 0;
    double sum = 0;
    for (int i = 0; i < n; i++) sum += (double)metric_value(u, &u->tree[order[i]]);
    if (sum <= 0) return 0;
    float total_area = rect.w > 0 && rect.h > 0 ? rect.w * rect.h : 0;
    if (total_area <= 0) return 0;
    for (int i = 0; i < n; i++) {
        areas[i] = (float)((double)metric_value(u, &u->tree[order[i]]) / sum * total_area);
        nodes[i] = order[i];
    }
    tm_squarify(areas, n, rect, rects);
    return n;
}

static cui_rect tm_tile_rect(cui_rect r) {
    return (cui_rect){ r.x + 1, r.y + 1, AFE_MAX(0.0f, r.w - 2), AFE_MAX(0.0f, r.h - 2) };
}

static cui_rect tm_inner_rect(cui_rect tile) {
    float head = tile.w >= 48 && tile.h >= 24 ? 16.0f : 0.0f;
    return (cui_rect){ tile.x + 3, tile.y + head + 2,
                       AFE_MAX(0.0f, tile.w - 6), AFE_MAX(0.0f, tile.h - head - 4) };
}

static int tm_hit_node(const afe_usage *u, uint32_t parent, cui_rect rect, cui_vec2 point) {
    int nodes[AFE_USAGE_TREE_FANOUT];
    cui_rect rects[AFE_USAGE_TREE_FANOUT];
    int n = tm_layout_children(u, parent, rect, nodes, rects);
    for (int i = 0; i < n; i++) {
        cui_rect tile = tm_tile_rect(rects[i]);
        if (point.x < tile.x || point.x >= tile.x + tile.w || point.y < tile.y || point.y >= tile.y + tile.h)
            continue;
        int node = nodes[i];
        if (u->tree[node].is_dir) {
            cui_rect inner = tm_inner_rect(tile);
            if (inner.w >= 12 && inner.h >= 10) {
                int child = tm_hit_node(u, (uint32_t)node, inner, point);
                if (child >= 0) return child;
            }
        }
        return node;
    }
    return -1;
}

static cui_color tm_ink(cui_color fill) {
    float lum = 0.2126f * fill.r + 0.7152f * fill.g + 0.0722f * fill.b;
    return lum > 135 ? CUI_RGB(0x0F172A) : CUI_RGB(0xF8FAFC);
}

static void tm_draw_label(cui_ctx *ui, const afe_usage *u, int node, cui_rect tile, bool header, cui_color ink) {
    const afe_usage_node *n = &u->tree[node];
    char size[32];
    afe_fmt_size(metric_value(u, n), size, sizeof size);
    char line[AFE_NAME_MAX + 48];
    snprintf(line, sizeof line, "%s", n->name);
    if (header) {
        float avail = tile.w - 8;
        float name_w = cui_measure_text(ui, CUI_FONT_MEDIUM, 11, n->name, -1).width;
        float size_w = cui_measure_text(ui, CUI_FONT_BODY, 11, size, -1).width;
        if (name_w + size_w + 12 <= avail)
            snprintf(line, sizeof line, "%s  %s", n->name, size);
    }
    cui_push_clip(ui, tile);
    cui_draw_text(ui, header ? CUI_FONT_MEDIUM : CUI_FONT_BODY, 11,
                  (cui_vec2){ tile.x + 4, tile.y + 3 }, ink, line, -1);
    if (!header && tile.h >= 32 && tile.w >= 48)
        cui_draw_text(ui, CUI_FONT_BODY, 10, (cui_vec2){ tile.x + 4, tile.y + 16 },
                      cui_alpha(ink, 0.7f), size, -1);
    cui_pop_clip(ui);
}

static void tm_draw_children(cui_ctx *ui, afe_usage *u, uint32_t parent, cui_rect rect, int depth) {
    int nodes[AFE_USAGE_TREE_FANOUT];
    cui_rect rects[AFE_USAGE_TREE_FANOUT];
    int n = tm_layout_children(u, parent, rect, nodes, rects);
    if (n <= 0) return;
    cui_color surface = cui_color_of(ui, CUI_COLOR_SURFACE);
    for (int i = 0; i < n; i++) {
        cui_rect tile = tm_tile_rect(rects[i]);
        if (tile.w < 1 || tile.h < 1) continue;
        int node = nodes[i];
        const afe_usage_node *nd = &u->tree[node];
        u->dbg_treemap_tiles++;

        cui_color fill = cui_mix(cui_color_of(ui, cat_color(nd->category)), surface,
                                 depth <= 1 ? 0.10f : 0.16f);
        if (node == u->hover_node && node != u->sel_node)
            fill = cui_mix(fill, cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.06f);
        cui_draw_rect(ui, tile, CUI_CORNERS(4), fill);

        if (nd->is_dir)
            cui_draw_rect_border(ui, tile, CUI_CORNERS(4), CUI_TRANSPARENT,
                                 cui_alpha(cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.14f), 1);
        if (nd->picked)
            cui_draw_rect_border(ui, tile, CUI_CORNERS(4), CUI_TRANSPARENT,
                                 cui_color_of(ui, CUI_COLOR_ACCENT), 1.5f);
        if (node == u->sel_node)
            cui_draw_rect_border(ui, tile, CUI_CORNERS(4), CUI_TRANSPARENT,
                                 cui_color_of(ui, CUI_COLOR_FOREGROUND), 2);
        else if (node == u->hover_node)
            cui_draw_rect_border(ui, tile, CUI_CORNERS(4), CUI_TRANSPARENT,
                                 cui_color_of(ui, CUI_COLOR_ACCENT), 1.5f);

        if (tile.w >= 40 && tile.h >= 16) {
            bool header = nd->is_dir && tile.h >= 28 && tile.w >= 48;
            tm_draw_label(ui, u, node, tile, header, tm_ink(fill));
        }
        if (nd->is_dir) {
            cui_rect inner = tm_inner_rect(tile);
            if (inner.w >= 12 && inner.h >= 10 && depth < AFE_USAGE_TREE_DEPTH)
                tm_draw_children(ui, u, (uint32_t)node, inner, depth + 1);
        }
    }
}

static void tm_path_lines(cui_ctx *ui, const char *path, char first[AFE_PATH_MAX],
                          char second[AFE_PATH_MAX], float maxw) {
    snprintf(first, AFE_PATH_MAX, "%s", path);
    second[0] = 0;
    if (cui_measure_text(ui, CUI_FONT_MONO, 10, first, -1).width <= maxw) return;
    size_t n = strlen(path);
    size_t cut = n > 72 ? 68 : n / 2;
    while (cut > 1 && path[cut] != '/') cut--;
    if (cut <= 1) {
        cut = n / 2;
        while (cut > 1 && ((unsigned char)path[cut] & 0xC0) == 0x80) cut--;
    }
    memcpy(first, path, cut);
    first[cut] = 0;
    snprintf(second, AFE_PATH_MAX, "%s", path + cut + (path[cut] == '/' ? 1 : 0));
}

static void tm_draw_tooltip(cui_ctx *ui, const afe_app *a, const afe_usage *u, int node, cui_rect canvas) {
    if (!u->tree || node < 0 || node >= u->tree_count) return;
    const afe_usage_node *n = &u->tree[node];
    char path[AFE_PATH_MAX], first[AFE_PATH_MAX], second[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;

    float maxw = AFE_MIN(360.0f, AFE_MAX(180.0f, canvas.w - 24));
    tm_path_lines(ui, path, first, second, maxw - 16);
    char size[32], bytes[32], pct[32], files[32], dirs[32], when[32];
    uint64_t value = metric_value(u, n);
    afe_fmt_size(value, size, sizeof size);
    afe_fmt_count(value, bytes, sizeof bytes);
    uint32_t parent = n->parent;
    uint64_t ptotal = parent < (uint32_t)u->tree_count ? metric_value(u, &u->tree[parent]) : value;
    fmt_pct(value, ptotal ? ptotal : value, pct, sizeof pct);
    afe_fmt_count(n->files, files, sizeof files);
    afe_fmt_count(n->dirs, dirs, sizeof dirs);
    fmt_when(n->mtime, when, sizeof when);

    char exact[96], counts[96], share[64];
    snprintf(exact, sizeof exact, "%s · %s 字节", size, bytes);
    snprintf(counts, sizeof counts, "%s 文件 · %s 文件夹", files, dirs);
    snprintf(share, sizeof share, "占比 %s · %s", pct, cat_name(n->category));

    const char *lines[] = { n->name, first, second, exact, share, counts, when };
    float widths[7];
    float h = 16;
    for (int i = 0; i < 7; i++) {
        if (!lines[i] || !lines[i][0]) {
            widths[i] = 0;
            continue;
        }
        cui_font f = i == 0 ? CUI_FONT_MEDIUM : (i == 1 || i == 2 ? CUI_FONT_MONO : CUI_FONT_BODY);
        float sz = i == 0 ? 12 : (i == 1 || i == 2 ? 10 : 11);
        widths[i] = AFE_MIN(maxw - 16, cui_measure_text(ui, f, sz, lines[i], -1).width);
        h += i == 0 ? 18 : 15;
    }
    float w = 16;
    for (int i = 0; i < 7; i++) if (widths[i] + 16 > w) w = widths[i] + 16;

    cui_vec2 m = cui_mouse_pos(ui);
    float x = m.x + 14, y = m.y + 14;
    if (x + w > canvas.x + canvas.w - 4) x = m.x - w - 14;
    if (y + h > canvas.y + canvas.h - 4) y = m.y - h - 14;
    if (x < canvas.x + 4) x = canvas.x + 4;
    if (y < canvas.y + 4) y = canvas.y + 4;
    if (x + w > canvas.x + canvas.w - 4) w = canvas.x + canvas.w - 4 - x;
    if (y + h > canvas.y + canvas.h - 4) h = canvas.y + canvas.h - 4 - y;
    if (w < 80 || h < 30) return;

    cui_rect box = { x, y, w, h };
    cui_draw_rect(ui, box, CUI_CORNERS(7), CUI_RGBA(0x0F172AEB));
    cui_draw_rect_border(ui, box, CUI_CORNERS(7), CUI_TRANSPARENT, CUI_RGBA(0x334155FF), 1);
    float ty = y + 8;
    for (int i = 0; i < 7; i++) {
        if (!lines[i] || !lines[i][0]) continue;
        cui_font f = i == 0 ? CUI_FONT_MEDIUM : (i == 1 || i == 2 ? CUI_FONT_MONO : CUI_FONT_BODY);
        float sz = i == 0 ? 12 : (i == 1 || i == 2 ? 10 : 11);
        cui_color c = i == 0 ? CUI_RGB(0xF8FAFC) : (i == 1 || i == 2 ? CUI_RGB(0x94A3B8) : CUI_RGB(0xCBD5E1));
        cui_push_clip(ui, box);
        cui_draw_text(ui, f, sz, (cui_vec2){ x + 8, ty }, c, lines[i], -1);
        cui_pop_clip(ui);
        ty += i == 0 ? 18 : 15;
    }
}

static void paint_treemap(cui_ctx *ui, cui_rect rect, void *user) {
    usage_tm_paint *p = user;
    afe_usage *u = p->u;
    cui_rect root = { rect.x + 2, rect.y + 2, AFE_MAX(0.0f, rect.w - 4), AFE_MAX(0.0f, rect.h - 4) };
    if (root.w < 2 || root.h < 2) return;
    tm_draw_children(ui, u, 0, root, 1);
    if (u->hover_node >= 0) tm_draw_tooltip(ui, p->a, u, u->hover_node, rect);
    if (u->tree && u->tree_count > 0 && !has_nonzero_child(u, 0)) {
        cui_draw_text(ui, CUI_FONT_BODY, 12,
                      (cui_vec2){ rect.x + rect.w * 0.5f - 18, rect.y + rect.h * 0.5f - 8 },
                      cui_color_of(ui, CUI_COLOR_TEXT_MUTED), "—", -1);
    }
}

static void usage_treemap_pane(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    u->dbg_treemap_tiles = 0;
    usage_tm_paint p = { .a = a, .u = u };
    cui_canvas_result cv = cui_canvas(ui, "usage-treemap", CUI_FILL, CUI_FILL, paint_treemap, &p, sizeof p);
    cui_vec2 m = cui_mouse_pos(ui);
    int hit = -1;
    if (cv.rect.w > 1 && cv.rect.h > 1 && cv.hovered)
        hit = tm_hit_node(u, 0, (cui_rect){ cv.rect.x + 2, cv.rect.y + 2,
                                            AFE_MAX(0.0f, cv.rect.w - 4), AFE_MAX(0.0f, cv.rect.h - 4) }, m);
    u->hover_node = hit;

    if (cui_mouse_clicked(ui, CUI_MOUSE_RIGHT) && hit >= 0) {
        u->ctx_node = hit;
        afe_usage_select_node(a, hit);
    }
    if (u->ctx_node >= 0 && u->ctx_node < u->tree_count) {
        if (cui_context_menu_begin(ui, "usage-treemap-menu")) {
            usage_node_menu(ui, a, u->ctx_node);
            cui_context_menu_end(ui);
        } else if (!cui_mouse_clicked(ui, CUI_MOUSE_RIGHT)) {
            u->ctx_node = -1;
        }
    }

    if (cv.clicked && hit >= 0) {
        double now = cui_time(ui);
        bool dbl = u->last_click_node == hit && now - u->last_click_time <= USAGE_DOUBLE_CLICK_SEC;
        u->last_click_time = now;
        u->last_click_node = hit;
        afe_usage_select_node(a, hit);
        if (dbl && u->tree[hit].is_dir) afe_usage_drill_node(a, hit);
    }
}

static void detail_line(cui_ctx *ui, const char *label, const char *value,
                        cui_color color, bool tabular) {
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_START) {
        cui_text(ui, label, .size = 11, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true,
                 .width = CUI_PX(48));
        cui_text(ui, value, .size = 12, .color = color, .tabular = tabular,
                 .width = CUI_FILL, .nowrap = true);
    }
}

static size_t path_next_utf8(const char *s, size_t n, size_t i) {
    i++;
    while (i < n && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i;
}

static void path_tail(cui_ctx *ui, const char *path, float maxw, char *out, size_t cap) {
    snprintf(out, cap, "%s", path);
    if (cui_measure_text(ui, CUI_FONT_BODY, 10, out, -1).width <= maxw) return;
    size_t n = strlen(path);
    size_t lo = 0, hi = n;
    char candidate[AFE_PATH_MAX + 4];
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        while (mid > lo && ((unsigned char)path[mid] & 0xC0) == 0x80) mid--;
        snprintf(candidate, sizeof candidate, "…%s", path + mid);
        if (cui_measure_text(ui, CUI_FONT_BODY, 10, candidate, -1).width <= maxw)
            hi = mid;
        else
            lo = path_next_utf8(path, n, mid);
    }
    const char *slash = strchr(path + lo, '/');
    if (slash && slash[1]) {
        snprintf(candidate, sizeof candidate, "…%s", slash + 1);
        if (cui_measure_text(ui, CUI_FONT_BODY, 10, candidate, -1).width <= maxw)
            lo = (size_t)(slash + 1 - path);
    }
    snprintf(out, cap, "…%s", path + lo);
}

static void usage_details_column(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    int node = u->sel_node;
    bool valid = u->tree && node >= 0 && node < u->tree_count;
    cui_push_id(ui, "usage-details");
    cui_box(ui, .width = CUI_PX(USAGE_DETAIL_W), .height = CUI_FILL, .pad = 12, .gap = 6,
            .bg = CUI_COLOR_SURFACE, .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE,
            .radius = 7, .clip = true) {
        cui_text(ui, "详情", .size = 11, .font = CUI_FONT_MEDIUM,
                 .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        cui_separator(ui);
        if (!valid) {
            cui_text(ui, "—", .size = 13, .color = CUI_COLOR_TEXT_MUTED);
        } else {
            const afe_usage_node *n = &u->tree[node];
            char path[AFE_PATH_MAX], shown_path[AFE_PATH_MAX];
            char sz[32], disk[32], when[32], files[32], dirs[32];
            afe_usage_node_path(a, node, path, sizeof path);
            path_tail(ui, path, USAGE_DETAIL_W - 56, shown_path, sizeof shown_path);
            afe_fmt_size(metric_value(u, n), sz, sizeof sz);
            afe_fmt_size(u->by_bytes ? n->disk : n->bytes, disk, sizeof disk);
            fmt_when(n->mtime, when, sizeof when);
            afe_fmt_count(n->files, files, sizeof files);
            afe_fmt_count(n->dirs, dirs, sizeof dirs);

            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, node_icon(n), 20, n->is_dir ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_SECONDARY);
                cui_column(ui, .width = CUI_FILL, .gap = 1) {
                    cui_text(ui, n->name, .size = 13, .font = CUI_FONT_MEDIUM, .nowrap = true,
                             .width = CUI_FILL);
                    cui_text(ui, shown_path, .size = 10, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true,
                             .width = CUI_FILL);
                }
            }
            if (n->protected_path) {
                cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, CUI_ICON_LOCK, 12, CUI_COLOR_WARNING);
                    cui_text(ui, "受保护", .size = 11, .color = CUI_COLOR_WARNING, .nowrap = true);
                }
            }
            cui_separator(ui);
            detail_line(ui, "大小", sz, size_color(metric_value(u, n)), true);
            detail_line(ui, u->by_bytes ? "磁盘占用" : "逻辑大小", disk, CUI_COLOR_TEXT_SECONDARY, true);
            detail_line(ui, "修改", when, CUI_COLOR_TEXT_SECONDARY, true);
            detail_line(ui, "文件", files, CUI_COLOR_TEXT_SECONDARY, true);
            detail_line(ui, "文件夹", dirs, CUI_COLOR_TEXT_SECONDARY, true);
            detail_line(ui, "类别", cat_name(n->category), CUI_COLOR_TEXT_SECONDARY, false);
            cui_gap(ui, 4);
            if (n->is_dir && node > 0 &&
                cui_button(ui, "进入", .icon = CUI_ICON_CHEVRON_RIGHT, .full_width = true))
                afe_usage_drill_node(a, node);
            if (cui_button(ui, "刷新", .icon = CUI_ICON_REFRESH_CW, .full_width = true))
                afe_usage_refresh_node(a, node);
            bool picked = afe_usage_node_picked(a, node);
            if (cui_button(ui, picked ? "移出待删列表" : "移入待删列表",
                           .icon = picked ? CUI_ICON_CHECK : CUI_ICON_PLUS, .full_width = true,
                           .disabled = node == 0 || n->removed || n->protected_path))
                afe_usage_pick_toggle(a, node);
            if (cui_button(ui, "在访达中显示", .icon = CUI_ICON_FOLDER_OPEN, .full_width = true))
                afe_usage_reveal_node(a, node);
        }
    }
    cui_pop_id(ui);
}

static void usage_columns_pane(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    u->dbg_treemap_tiles = 0;
    int drill = -1;
    cui_box(ui, .width = CUI_FILL, .height = CUI_FILL, .bg = CUI_COLOR_BACKGROUND,
            .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 7, .clip = true) {
        cui_row(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_STRETCH, .gap = 6) {
            cui_scroll(ui, .id = "usage-columns", .width = CUI_FILL, .height = CUI_FILL,
                       .horizontal = true, .pad = 0, .fade_edges = true) {
                cui_row(ui, .width = CUI_FIT, .height = CUI_FILL, .align = CUI_ALIGN_STRETCH, .gap = 6) {
                    int cols = u->col_count > 0 ? u->col_count : 1;
                    for (int k = 0; k < cols; k++) {
                        int parent = u->col_stack[k];
                        if (parent < 0 || parent >= u->tree_count) continue;
                        char scope[24];
                        snprintf(scope, sizeof scope, "usage-col-%d", k);
                        cui_push_id(ui, scope);
                        cui_box(ui, .width = CUI_PX(USAGE_COL_W), .height = CUI_FILL, .pad = 8,
                                .gap = 4, .bg = CUI_COLOR_SURFACE, .border = 1,
                                .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 7, .clip = true) {
                            const afe_usage_node *pn = &u->tree[parent];
                            char sz[32];
                            afe_fmt_size(metric_value(u, pn), sz, sizeof sz);
                            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                                cui_icon(ui, parent == 0 ? CUI_ICON_DATABASE : CUI_ICON_FOLDER, 15,
                                         CUI_COLOR_TEXT_SECONDARY);
                                cui_text(ui, pn->name, .size = 12, .font = CUI_FONT_MEDIUM,
                                         .width = CUI_FILL, .nowrap = true);
                                cui_text(ui, sz, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY,
                                         .tabular = true, .nowrap = true);
                            }
                            cui_separator(ui);
                            int kids[AFE_USAGE_TREE_FANOUT];
                            int nkids = children_sorted(u, (uint32_t)parent, kids, AFE_USAGE_TREE_FANOUT);
                            cui_scroll(ui, .id = "usage-col-list", .width = CUI_FILL, .height = CUI_FILL,
                                       .pad = 0, .gap = 4, .fade_edges = true) {
                                if (nkids == 0)
                                    cui_text(ui, "—", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
                                for (int i = 0; i < nkids; i++) {
                                    int node = kids[i];
                                    const afe_usage_node *n = &u->tree[node];
                                    char tail[64];
                                    afe_fmt_size(metric_value(u, n), tail, sizeof tail);
                                    if (n->is_dir) strncat(tail, "  ›", sizeof tail - strlen(tail) - 1);
                                    cui_push_id_int(ui, node);
                                    bool clicked = cui_list_item(ui, n->name, .icon = node_icon(n),
                                                                 .trailing = tail,
                                                                 .selected = node == u->sel_node);
                                    if (clicked) {
                                        double now = cui_time(ui);
                                        bool dbl = u->last_click_node == node &&
                                                   now - u->last_click_time <= USAGE_DOUBLE_CLICK_SEC;
                                        u->last_click_time = now;
                                        u->last_click_node = node;
                                        if (dbl && n->is_dir) drill = node;
                                        else afe_usage_col_choose(a, k, node);
                                    }
                                    if (cui_context_menu_begin(ui, "usage-column-menu")) {
                                        usage_node_menu(ui, a, node);
                                        cui_context_menu_end(ui);
                                    }
                                    cui_pop_id(ui);
                                }
                            }
                        }
                        cui_pop_id(ui);
                    }
                }
            }
            usage_details_column(ui, a);
        }
    }
    if (drill >= 0) afe_usage_drill_node(a, drill);
}

static void usage_tree_panel(cui_ctx *ui, afe_app *a, float height) {
    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(height), .bg = CUI_COLOR_SURFACE,
            .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 7, .clip = true) {
        usage_tree_pane(ui, a);
    }
}

static void usage_visual_panel(cui_ctx *ui, afe_app *a, float height) {
    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(height), .bg = CUI_COLOR_SURFACE,
            .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 7, .clip = true) {
        if (a->usage.view_mode == AFE_USAGE_VIEW_COLUMNS) usage_columns_pane(ui, a);
        else usage_treemap_pane(ui, a);
    }
}

static void usage_monitor_row(cui_ctx *ui, afe_app *a, int index) {
    afe_usage *u = &a->usage;
    const afe_usage_row *r = &u->rows[index];
    char id[32], sz[32], pct[32];
    snprintf(id, sizeof id, "usage-monitor-%d", index);
    uint64_t value = u->by_bytes ? r->bytes : r->disk;
    uint64_t total = u->by_bytes ? u->total_bytes : u->total_disk;
    char root[AFE_PATH_MAX];
    afe_usage_root_path(a, root, sizeof root);
    afe_fmt_size(value, sz, sizeof sz);
    fmt_pct(value, total ? total : 1, pct, sizeof pct);
    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = id, .width = CUI_FILL, .pad = 10, .hoverable = true,
        .selected = index == u->sel, .muted = !strcmp(r->path, root),
    });
    cui_row(ui, .width = CUI_FILL, .gap = 10, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, r->is_dir ? CUI_ICON_FOLDER : CUI_ICON_FILE, 22,
                 r->is_dir ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_SECONDARY);
        cui_column(ui, .width = CUI_FILL, .gap = 4) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, r->name, .size = 13, .width = CUI_FILL, .nowrap = true);
                if (r->incomplete) cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 13, CUI_COLOR_WARNING);
                cui_text(ui, sz, .size = 13, .color = size_color(value), .tabular = true, .nowrap = true);
                cui_text(ui, pct, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .tabular = true, .nowrap = true);
            }
            cui_progress(ui, total ? (float)((double)value / (double)total) : 0.0f,
                         .height = 4, .tone = CUI_TONE_ACCENT);
        }
        if (index < u->monitor_count) {
            if (cui_icon_button(ui, CUI_ICON_CHEVRON_RIGHT, .tooltip = "进入"))
                afe_usage_drill(a, index);
            if (cui_icon_button(ui, CUI_ICON_X, .tooltip = "移除"))
                afe_usage_remove_monitor(a, index);
        } else {
            if (cui_icon_button(ui, CUI_ICON_CHEVRON_RIGHT, .tooltip = "进入"))
                afe_usage_drill(a, index);
        }
    }
    cui_card_end(ui);
    if (clicked) {
        double now = cui_time(ui);
        bool dbl = u->last_click_node == index && now - u->last_click_time <= USAGE_DOUBLE_CLICK_SEC;
        u->last_click_time = now;
        u->last_click_node = index;
        u->sel = index;
        if (dbl && r->is_dir) afe_usage_drill(a, index);
    }
}

static void usage_monitor_view(cui_ctx *ui, afe_app *a, float height) {
    afe_usage *u = &a->usage;
    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(height), .pad = 10, .gap = 8,
            .bg = CUI_COLOR_SURFACE, .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE,
            .radius = 7, .clip = true) {
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, "重点对象", .size = 14, .font = CUI_FONT_MEDIUM, .width = CUI_FILL);
            if (cui_button(ui, "添加当前文件夹", .size = CUI_SIZE_SM, .icon = CUI_ICON_PLUS))
                afe_usage_add_current(a);
        }
        if (u->row_count == 0) {
            cui_spacer(ui);
            cui_text(ui, "尚无索引", .size = 13, .color = CUI_COLOR_TEXT_MUTED);
            cui_spacer(ui);
        } else {
            int order[AFE_USAGE_ROWS_MAX];
            for (int i = 0; i < u->row_count; i++) order[i] = i;
            for (int i = 1; i < u->row_count; i++) {
                int keep = order[i];
                uint64_t kv = u->by_bytes ? u->rows[keep].bytes : u->rows[keep].disk;
                int j = i - 1;
                while (j >= 0) {
                    uint64_t v = u->by_bytes ? u->rows[order[j]].bytes : u->rows[order[j]].disk;
                    if (v >= kv) break;
                    order[j + 1] = order[j];
                    j--;
                }
                order[j + 1] = keep;
            }
            cui_scroll(ui, .id = "usage-monitor-list", .width = CUI_FILL, .height = CUI_FILL,
                       .pad = 0, .fade_edges = true) {
                cui_column(ui, .width = CUI_FILL, .gap = 6) {
                    for (int i = 0; i < u->row_count; i++) usage_monitor_row(ui, a, order[i]);
                }
            }
        }
    }
}

static void usage_loading_view(cui_ctx *ui, float height, const char *label, bool error, bool spinning) {
    cui_box(ui, .width = CUI_FILL, .height = CUI_PX(height), .bg = CUI_COLOR_SURFACE,
            .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 7,
            .align = CUI_ALIGN_CENTER, .justify = CUI_JUSTIFY_CENTER) {
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            if (error) cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 16, CUI_COLOR_DANGER);
            else if (spinning) cui_spinner(ui, 16);
            else cui_icon(ui, CUI_ICON_DATABASE, 16, CUI_COLOR_TEXT_MUTED);
            cui_text(ui, label, .size = 13, .color = error ? CUI_COLOR_DANGER : CUI_COLOR_TEXT_SECONDARY);
        }
    }
}

static void usage_toolbar(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    bool busy = u->view_state == 1;
    cui_vec2 vp = cui_viewport_size(ui);
    bool compact_view = vp.x <= 720.0f;
    static bool vol_menu_rendered_last;
    bool vol_menu_now_open = cui_popover_is_open(ui, "usage-volume-menu");
    if (vol_menu_rendered_last && !vol_menu_now_open && a->test.usage_volume_trigger_id)
        cui_focus_id(ui, a->test.usage_volume_trigger_id);
    vol_menu_rendered_last = vol_menu_now_open;
    if (a->test.enabled) a->test.usage_vol_popover = false;
    if (a->test.enabled) a->test.usage_vol_trigger_focus =
        a->test.usage_volume_trigger_id && cui_focused_id(ui) == a->test.usage_volume_trigger_id;
    cui_row(ui, .id = "usage-toolbar", .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        char label[96], volume_label[96];
        root_label(a, u, label, sizeof label);
        int volume_count = usage_volume_item_count(a);
        int volume_focus = -1;
        cui_push_id(ui, "usage-volume-trigger");
        /* ### 后缀固定 ID；预留 24 字节给后缀，超长卷名截断显示但不影响 ID */
        snprintf(volume_label, sizeof volume_label, "%.*s###usage-volume-trigger",
                 (int)(sizeof volume_label - 24), label);
        bool volume_clicked = cui_button(ui, volume_label, .size = CUI_SIZE_SM,
                                         .icon = CUI_ICON_DATABASE, .variant = CUI_BUTTON_GHOST,
                                         .icon_right = CUI_ICON_CHEVRON_DOWN);
        cui_id volume_trigger = cui_last_id(ui);
        cui_pop_id(ui);
        if (a->test.enabled) a->test.usage_volume_trigger_id = volume_trigger;
        if (volume_clicked) {
            if (cui_popover_is_open(ui, "usage-volume-menu"))
                cui_popover_close(ui, "usage-volume-menu");
            else {
                cui_popover_open(ui, "usage-volume-menu");
                volume_focus = 0;
            }
        }
        if (!cui_popover_is_open(ui, "usage-volume-menu") &&
            cui_focused_id(ui) == volume_trigger &&
            cui_focus_visible(ui, volume_trigger) &&
            cui_key_pressed(ui, CUI_KEY_DOWN)) {
            cui_popover_open(ui, "usage-volume-menu");
            volume_focus = 0;
        }
        cui_popover(ui, "usage-volume-menu", .placement = CUI_PLACE_BOTTOM_START, .width = 220) {
            if (a->test.enabled) a->test.usage_vol_popover = true;
            if (volume_focus < 0) usage_menu_key_nav(ui, volume_count, volume_trigger);
            usage_menu_focus_test(ui, a, volume_count);
            if (u->monitor_count > 0) {
                if (usage_menu_item(ui, a, 0, CUI_ICON_BOOKMARK, "重点对象", u->level == 0,
                                    u->level == 0, false,
                                    "usage-volume-menu", volume_trigger)) {
                    if (a->test.enabled) a->test.usage_vol_selected = 1;
                    u->level = 0;
                    snprintf(u->path, sizeof u->path, "%s", u->root);
                    u->sel = 0;
                    afe_usage_refresh_view(a);
                }
            }
            char def[AFE_PATH_MAX], def_label[96];
            afe_usage_root_path(a, def, sizeof def);
            display_root_label(a, def, def_label, sizeof def_label);
            if (usage_menu_item(ui, a, u->monitor_count > 0 ? 1 : 0, CUI_ICON_DATABASE, def_label,
                                !strcmp(u->root, def) && u->level > 0,
                                !strcmp(u->root, def) && u->level > 0, false,
                                "usage-volume-menu", volume_trigger))
            {
                if (a->test.enabled) a->test.usage_vol_selected = 1;
                afe_usage_set_volume_root(a, def);
            }
            int volume_item = (u->monitor_count > 0 ? 1 : 0) + 1;
            for (int i = 0; i < a->sidebar.place_count; i++) {
                const afe_place *pl = &a->sidebar.places[i];
                if (!pl->is_volume || !strcmp(pl->path, def)) continue;
                if (usage_menu_item(ui, a, volume_item, CUI_ICON_SERVER, pl->label,
                                    !strcmp(u->root, pl->path) && u->level > 0,
                                    !strcmp(u->root, pl->path) && u->level > 0, false,
                                    "usage-volume-menu", volume_trigger))
                    {
                        if (a->test.enabled) a->test.usage_vol_selected = 1;
                        afe_usage_set_volume_root(a, pl->path);
                    }
                volume_item++;
            }
            if (volume_focus >= 0) {
                cui_push_id_int(ui, volume_focus);
                cui_focus_id(ui, usage_menu_item_id(ui, volume_focus));
                cui_pop_id(ui);
            }
        }

        char segs[USAGE_CRUMB_MAX][128];
        char targets[USAGE_CRUMB_MAX][AFE_PATH_MAX];
        const char *ptrs[USAGE_CRUMB_MAX];
        int n = build_crumbs(a, u, segs, targets, ptrs);
        cui_path_bar_result pb = cui_path_bar(ui, "usage-path", ptrs, n,
                                              .size = CUI_SIZE_SM, .no_edit = true,
                                              .width = CUI_FILL);
        if (pb.clicked >= 0 && pb.clicked < n - 1 && targets[pb.clicked][0])
            afe_usage_set_root(a, targets[pb.clicked]);
        if (a->test.enabled) a->test.usage_crumbs = n;

        cui_id search_id = cui_make_id(ui, "usage-search");
        if (a->test.enabled) a->test.usage_search_id = search_id;
        bool search_disabled = u->level == 0 || busy;
        bool search_focused = !search_disabled && cui_focused_id(ui) == search_id;
        int sf = 0;
        bool search_was_open = u->search_open;
        if (search_disabled) u->search_open = false;
        else if (vp.x > 720.0f) u->search_open = true;
        bool search_just_opened = false;
        bool search_shortcut = !search_disabled && !cui_wants_keyboard(ui) &&
            ((cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_K) ||
              cui_shortcut(ui, CUI_MOD_CTRL, CUI_KEY_K) ||
              cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_F) ||
              cui_shortcut(ui, CUI_MOD_CTRL, CUI_KEY_F)));
        if (search_shortcut)
            search_just_opened = !u->search_open, u->search_open = true;
        if (search_shortcut || search_focused)
            cui_focus_id(ui, search_id);

        if (compact_view && !u->search_open) {
            bool icon_clicked = cui_icon_button(ui, CUI_ICON_SEARCH, .size = CUI_SIZE_SM,
                                                .tooltip = "搜索", .disabled = search_disabled,
                                                .selected = u->search[0] != 0);
            if (a->test.enabled) a->test.usage_search_icon = cui_last_rect(ui);
            if (a->test.enabled) a->test.usage_search_icon_id = cui_last_id(ui);
            if (icon_clicked) {
                search_just_opened = !u->search_open;
                u->search_open = true;
                cui_focus_id(ui, search_id);
            }
        }
        if (u->search_open) {
            float search_w = 120.0f + 120.0f *
                AFE_MIN(1.0f, AFE_MAX(0.0f, (vp.x - 900.0f) / 220.0f));
            if (search_focused) search_w += 24.0f;
            sf = cui_search(ui, "usage-search", u->search, sizeof u->search,
                            .placeholder = "搜索", .size = CUI_SIZE_SM,
                            .width = CUI_PX(search_w), .clearable = true,
                            .disabled = search_disabled);
            if ((sf & CUI_BLURRED) && (!search_just_opened || search_was_open))
                u->search_open = false;
            if (a->test.enabled) {
                a->test.usage_search = cui_last_rect(ui);
                a->test.usage_search_icon = (cui_rect){0};
                a->test.usage_search_icon_id = 0;
                a->test.usage_search_focus = !search_disabled && cui_focused_id(ui) == search_id;
            }
        }
        if (search_disabled) u->search_open = false;
        if ((sf & CUI_CHANGED) && u->level > 0) afe_usage_recompute_filter(a);
        if (a->test.enabled) a->test.usage_toolbar = cui_get_rect(ui, cui_make_id(ui, "usage-toolbar"));
    }
}

static void usage_filter_bar(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    bool busy = u->view_state == 1;
    cui_vec2 vp = cui_viewport_size(ui);
    bool compact_view = vp.x <= 720.0f;
    static bool cat_menu_rendered_last;
    bool cat_menu_now_open = cui_popover_is_open(ui, "usage-category-menu");
    if (cat_menu_rendered_last && !cat_menu_now_open && a->test.usage_category_trigger_id)
        cui_focus_id(ui, a->test.usage_category_trigger_id);
    cat_menu_rendered_last = cat_menu_now_open;
    if (a->test.enabled) a->test.usage_cat_popover = false;
    if (a->test.enabled) a->test.usage_cat_trigger_focus =
        a->test.usage_category_trigger_id && cui_focused_id(ui) == a->test.usage_category_trigger_id;
    static const int cats[] = {
        AFE_USAGE_CAT_ALL, AFE_USAGE_CAT_MEDIA, AFE_USAGE_CAT_ARCHIVE,
        AFE_USAGE_CAT_CACHE, AFE_USAGE_CAT_SYSTEM, AFE_USAGE_CAT_DOCS,
        AFE_USAGE_CAT_OTHER,
    };
    bool compact_cats = vp.x <= 900.0f;
    bool filter_disabled = busy || u->level == 0;
    cui_row(ui, .id = "usage-filter", .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (compact_cats) {
            cui_push_disabled(ui, filter_disabled);
            int category_count = (int)(sizeof cats / sizeof cats[0]);
            int category_focus = -1;
            cui_push_id(ui, "usage-category-trigger");
            char cat_label[96];
            snprintf(cat_label, sizeof cat_label, "%s###usage-category-trigger", cat_name(u->filter));
            bool category_clicked = cui_button(ui, cat_label, .size = CUI_SIZE_SM,
                                               .icon = cat_icon(u->filter),
                                               .icon_right = CUI_ICON_CHEVRON_DOWN);
            cui_id category_trigger = cui_last_id(ui);
            cui_pop_id(ui);
            if (a->test.enabled) a->test.usage_category_trigger_id = category_trigger;
            if (category_clicked) {
                if (cui_popover_is_open(ui, "usage-category-menu"))
                    cui_popover_close(ui, "usage-category-menu");
                else {
                    cui_popover_open(ui, "usage-category-menu");
                    category_focus = 0;
                }
            }
            if (!cui_popover_is_open(ui, "usage-category-menu") &&
                cui_focused_id(ui) == category_trigger &&
                cui_focus_visible(ui, category_trigger) &&
                cui_key_pressed(ui, CUI_KEY_DOWN)) {
                cui_popover_open(ui, "usage-category-menu");
                category_focus = 0;
            }
            if (a->test.enabled) a->test.usage_category_button = cui_last_rect(ui);
            if (a->test.enabled) a->test.usage_cat_popover = cui_popover_is_open(ui, "usage-category-menu");
            cui_popover(ui, "usage-category-menu", .placement = CUI_PLACE_BOTTOM_START,
                        .width = 180) {
                if (category_focus < 0)
                    usage_menu_key_nav(ui, category_count, category_trigger);
                usage_menu_focus_test(ui, a, category_count);
                for (size_t i = 0; i < sizeof cats / sizeof cats[0]; i++) {
                    int index = (int)i;
                    if (usage_menu_item(ui, a, index, cat_icon(cats[i]), cat_name(cats[i]),
                                        u->filter == cats[i], u->filter == cats[i],
                                        false, "usage-category-menu", category_trigger))
                    {
                        if (a->test.enabled) a->test.usage_cat_selected = 1;
                        afe_usage_set_filter(a, cats[i]);
                    }
                }
                if (category_focus >= 0) {
                    cui_push_id_int(ui, category_focus);
                    cui_focus_id(ui, usage_menu_item_id(ui, category_focus));
                    cui_pop_id(ui);
                }
            }
            cui_pop_disabled(ui);
        } else {
            cui_row(ui, .gap = 4, .align = CUI_ALIGN_CENTER) {
                for (size_t i = 0; i < sizeof cats / sizeof cats[0]; i++) {
                    bool sel = u->filter == cats[i];
                    if (cui_chip(ui, cat_name(cats[i]), &sel, .icon = cat_icon(cats[i]),
                                 .disabled = filter_disabled))
                        afe_usage_set_filter(a, cats[i]);
                }
            }
        }
        cui_spacer(ui);
        cui_row(ui, .gap = 6, .align = CUI_ALIGN_CENTER) {
            static const char *const metric_items[] = { "磁盘占用", "逻辑大小" };
            int metric = u->by_bytes ? 1 : 0;
            if (cui_segmented(ui, "usage-metric", metric_items, 2, &metric,
                              .size = CUI_SIZE_SM))
                u->by_bytes = metric == 1;
            cui_box(ui, .width = CUI_PX(1), .height = CUI_PX(18),
                    .bg = CUI_COLOR_BORDER_SUBTLE) { }
            static const char *const view_items[] = { "树图", "分栏" };
            static const char *const view_icons[] = { CUI_ICON_GRID_3X3, CUI_ICON_LIST };
            int mode = u->view_mode;
            if (compact_view) {
                cui_row(ui, .gap = 2, .align = CUI_ALIGN_CENTER) {
                    static const char *const labels[] = { "树图", "分栏" };
                    for (int view = 0; view < 2; view++) {
                        if (cui_icon_button(ui, view_icons[view], .size = CUI_SIZE_SM,
                                            .tooltip = labels[view], .selected = mode == view))
                            mode = view;
                        if (a->test.enabled) a->test.usage_view_icon[view] = cui_last_rect(ui);
                    }
                }
            } else if (cui_segmented(ui, "usage-view-mode", view_items, 2, &mode,
                                     .size = CUI_SIZE_SM, .icons = view_icons))
                afe_usage_set_view_mode(a, mode);
            if (mode != u->view_mode) afe_usage_set_view_mode(a, mode);
        }
    }
    if (a->test.enabled) {
        a->test.usage_filter = cui_get_rect(ui, cui_make_id(ui, "usage-filter"));
        a->test.usage_cat_compact = compact_cats;
        a->test.usage_view_icons = compact_view ? 2 : 0;
    }
}

static void usage_status_bar(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    char line[256];
    cui_vec2 vp = cui_viewport_size(ui);
    bool compact_actions = vp.x <= 720.0f;
    cui_box(ui, .id = "usage-status", .width = CUI_FILL, .dir = CUI_ROW, .pad_x = 10, .pad_y = 6, .gap = 8,
            .align = CUI_ALIGN_CENTER, .bg = CUI_COLOR_SURFACE_MUTED,
            .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 7,
            .clip = true) {
        if (u->job && u->job_kind == AFE_USAGE_JOB_SCAN) {
            uint64_t bytes = 0;
            int items = 0;
            afe_job_read(u->job, &bytes, NULL, &items, NULL, NULL);
            char sz[32], cnt[32];
            afe_fmt_size(bytes, sz, sizeof sz);
            afe_fmt_count((uint64_t)items, cnt, sizeof cnt);
            cui_spinner(ui, 14);
            snprintf(line, sizeof line, "%s %s 项 · %s",
                     u->refreshing ? "刷新中" : "分析中", cnt, sz);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true,
                     .nowrap = true);
            cui_progress(ui, 0.0f, .indeterminate = true, .width = CUI_PX(72), .height = 4);
            cui_request_wakeup(ui, 0.1f);
        } else if (u->view_state == 1) {
            cui_spinner(ui, 14);
            cui_text(ui, "读取索引…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        } else if (u->view_state == 3) {
            cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 14, CUI_COLOR_DANGER);
            cui_text(ui, "读取失败", .size = 12, .color = CUI_COLOR_DANGER, .nowrap = true);
        } else if (u->level == 0) {
            snprintf(line, sizeof line, "重点对象 %d", u->monitor_count);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true,
                     .nowrap = true);
        } else if (u->tree && u->tree_count > 0 && !u->tree_index_missing) {
            const afe_usage_node *root = &u->tree[0];
            bool constrained = u->filter != AFE_USAGE_CAT_ALL || u->search[0];
            char total[32], matched[32], matched_n[32], files[32];
            afe_fmt_size(metric_total(u, root), total, sizeof total);
            afe_fmt_size(metric_value(u, root), matched, sizeof matched);
            afe_fmt_count(root->match_files, matched_n, sizeof matched_n);
            afe_fmt_count(root->files, files, sizeof files);
            if (constrained)
                snprintf(line, sizeof line, "匹配 %s / %s · %s 项", matched, total, matched_n);
            else
                snprintf(line, sizeof line, "%s · %s 项", total, files);
            cui_icon(ui, CUI_ICON_FOLDER, 13, CUI_COLOR_TEXT_MUTED);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true,
                     .nowrap = true);
            if (u->tree_incomplete) {
                cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 12, CUI_COLOR_WARNING);
                cui_text(ui, "不完整", .size = 11, .color = CUI_COLOR_WARNING, .nowrap = true);
            }
            if (u->tree_truncated) {
                cui_icon(ui, CUI_ICON_LIST, 12, CUI_COLOR_TEXT_MUTED);
                cui_text(ui, "部分未展开", .size = 11, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            }
            if (u->view_meta.stale || u->recon_stale) {
                cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 12, CUI_COLOR_WARNING);
                cui_text(ui, "数据已过期", .size = 11, .color = CUI_COLOR_WARNING, .nowrap = true);
            }
        }
        if (u->space_total > 0 && u->space_root[0] && !strcmp(u->space_root, u->root)) {
            char used[32], total[32], cap[96];
            uint64_t freeb = AFE_MIN(u->space_free, u->space_total);
            afe_fmt_size(u->space_total - freeb, used, sizeof used);
            afe_fmt_size(u->space_total, total, sizeof total);
            snprintf(cap, sizeof cap, "已用 %s / %s", used, total);
            cui_row(ui, .id = "usage-capacity", .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, cap, .size = 10, .color = CUI_COLOR_TEXT_MUTED, .tabular = true,
                         .nowrap = true);
                float frac = u->space_total ? (float)((double)(u->space_total - freeb) / (double)u->space_total) : 0;
                cui_progress(ui, frac, .width = CUI_PX(compact_actions ? 40 : 54), .height = 4,
                             .tone = CUI_TONE_ACCENT);
            }
            if (a->test.enabled) a->test.usage_capacity = cui_get_rect(ui, cui_make_id(ui, "usage-capacity"));
        }
        cui_spacer(ui);
        if (u->trashing) {
            cui_spinner(ui, 13);
            cui_text(ui, "移到废纸篓…", .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }
        char pick[96], psz[32];
        afe_fmt_size(u->pick_disk, psz, sizeof psz);
        snprintf(pick, sizeof pick, "%d 项 · %s", u->pick_count, psz);
        cui_icon(ui, CUI_ICON_SHOPPING_CART, 14,
                 u->pick_count ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_MUTED);
        cui_text(ui, pick, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true,
                 .nowrap = true);
        if (compact_actions) {
            if (cui_icon_button(ui, CUI_ICON_LIST, .size = CUI_SIZE_SM, .tooltip = "查看待删列表",
                                .variant = CUI_BUTTON_GHOST,
                                .disabled = u->pick_count == 0 || u->trashing))
                u->pick_list_open = true;
            if (cui_icon_button(ui, CUI_ICON_TRASH_2, .size = CUI_SIZE_SM, .tooltip = "移到废纸篓",
                                .variant = CUI_BUTTON_DANGER,
                                .disabled = u->pick_count == 0 || u->trashing))
                u->pick_confirm_open = true;
        } else {
            if (cui_button(ui, "查看待删列表", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_GHOST,
                           .disabled = u->pick_count == 0 || u->trashing))
                u->pick_list_open = true;
            if (cui_button(ui, "移到废纸篓", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_DANGER,
                           .icon = CUI_ICON_TRASH_2,
                           .disabled = u->pick_count == 0 || u->trashing))
                u->pick_confirm_open = true;
        }
    }
    if (a->test.enabled) {
        a->test.usage_status = cui_get_rect(ui, cui_make_id(ui, "usage-status"));
        a->test.usage_status_compact = compact_actions;
    }
}

static void usage_footer(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    bool busy = u->view_state == 1;
    bool have_node = u->sel_node >= 0 && u->sel_node < u->tree_count;
    bool have_row = u->sel >= 0 && u->sel < u->row_count;
    cui_dialog_footer(ui) {
        if (cui_button(ui, "上一级", .variant = CUI_BUTTON_GHOST, .icon = CUI_ICON_CHEVRON_LEFT,
                       .disabled = busy || u->level == 0))
            afe_usage_up(a);
        if (u->level == 0) {
            if (cui_button(ui, "在访达中显示", .disabled = busy || !have_row))
                afe_usage_reveal_selected(a);
            if (cui_button(ui, "在当前页签打开", .disabled = busy || !have_row))
                afe_usage_open_selected(a);
        } else {
            if (cui_button(ui, "在访达中显示", .disabled = busy || !have_node))
                afe_usage_reveal_node(a, u->sel_node);
            if (cui_button(ui, "在当前页签打开", .disabled = busy || !have_node))
                afe_usage_open_node(a, u->sel_node);
        }
        cui_spacer(ui);
        if (u->job && u->job_kind == AFE_USAGE_JOB_SCAN) {
            u->dbg_start_disabled = -1;
            if (cui_button(ui, "停止", .variant = CUI_BUTTON_SECONDARY)) afe_usage_stop(a);
        } else {
            cui_button_opts start_opts = { .disabled = busy };
            u->dbg_start_disabled = start_opts.disabled ? 1 : 0;
            if (cui_button_ex(ui, u->view_meta.present ? "重新分析" : "现在开始", &start_opts))
                afe_usage_reanalyze(a);
        }
        if (cui_button(ui, "关闭", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.usage = false;
    }
}

static void pick_row(cui_ctx *ui, const afe_usage_pick *p, int index, bool removable, int *remove_out) {
    char sz[32];
    afe_fmt_size(p->disk, sz, sizeof sz);
    cui_push_id_int(ui, index);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER,
            .pad_y = 4, .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE, .radius = 5) {
        cui_icon(ui, p->is_dir ? CUI_ICON_FOLDER : CUI_ICON_FILE, 15, CUI_COLOR_TEXT_SECONDARY);
        cui_column(ui, .width = CUI_FILL, .gap = 1) {
            cui_text(ui, p->name, .size = 12, .font = CUI_FONT_MEDIUM, .width = CUI_FILL, .nowrap = true);
            cui_text(ui, p->path, .size = 10, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL, .nowrap = true);
        }
        cui_text(ui, sz, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true,
                 .nowrap = true);
        if (removable && cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM, .tooltip = "移出待删列表"))
            *remove_out = index;
    }
    cui_pop_id(ui);
}

static void usage_pick_list_dialog(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    cui_dialog(ui, "待删列表", &u->pick_list_open, .width = 560) {
        char summary[96], sz[32];
        afe_fmt_size(u->pick_disk, sz, sizeof sz);
        snprintf(summary, sizeof summary, "%d 项 · %s", u->pick_count, sz);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_SHOPPING_CART, 18, CUI_COLOR_ACCENT);
            cui_text(ui, summary, .size = 13, .font = CUI_FONT_MEDIUM, .tabular = true,
                     .width = CUI_FILL, .nowrap = true);
        }
        int remove = -1;
        if (u->pick_count > 0) {
            float h = AFE_MIN((float)u->pick_count, 8.0f) * 42.0f + 8;
            cui_scroll(ui, .id = "usage-pick-list", .width = CUI_FILL, .height = CUI_PX(h),
                       .pad = 2, .fade_edges = true) {
                cui_column(ui, .width = CUI_FILL, .gap = 4) {
                    for (int i = 0; i < u->pick_count; i++) pick_row(ui, &u->picks[i], i, true, &remove);
                }
            }
        } else {
            cui_text(ui, "待删列表是空的", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        }
        if (remove >= 0) afe_usage_pick_remove(a, remove);
        if (u->trashing) {
            cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 13);
                cui_text(ui, "移到废纸篓…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "关闭", .variant = CUI_BUTTON_SECONDARY)) u->pick_list_open = false;
            if (cui_button(ui, "移到废纸篓", .variant = CUI_BUTTON_DANGER, .icon = CUI_ICON_TRASH_2,
                           .disabled = u->pick_count == 0 || u->trashing)) {
                u->pick_list_open = false;
                u->pick_confirm_open = true;
            }
        }
    }
}

static void usage_pick_confirm_dialog(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    cui_dialog(ui, "移到废纸篓", &u->pick_confirm_open, .width = 540, .persistent = u->trashing) {
        char summary[96], sz[32];
        afe_fmt_size(u->pick_disk, sz, sizeof sz);
        snprintf(summary, sizeof summary, "%d 项 · %s", u->pick_count, sz);
        cui_text(ui, summary, .size = 13, .font = CUI_FONT_MEDIUM, .tabular = true,
                 .width = CUI_FILL, .nowrap = true);
        if (u->pick_count > 0) {
            float h = AFE_MIN((float)u->pick_count, 8.0f) * 40.0f + 8;
            cui_scroll(ui, .id = "usage-pick-confirm", .width = CUI_FILL,
                       .height = CUI_PX(h), .pad = 2, .fade_edges = true) {
                cui_column(ui, .width = CUI_FILL, .gap = 4) {
                    int dummy = -1;
                    for (int i = 0; i < u->pick_count; i++)
                        pick_row(ui, &u->picks[i], i, false, &dummy);
                }
            }
        }
        if (u->trashing) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_spinner(ui, 14);
                cui_text(ui, "移到废纸篓…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_SECONDARY, .disabled = u->trashing))
                u->pick_confirm_open = false;
            if (cui_button(ui, "移到废纸篓", .variant = CUI_BUTTON_DANGER, .icon = CUI_ICON_TRASH_2,
                           .disabled = u->pick_count == 0 || u->trashing,
                           .loading = u->trashing))
                afe_usage_trash_picks(a);
        }
    }
}

void afe_ui_usage_dialog(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    bool busy = u->view_state == 1;
    cui_vec2 vp = cui_viewport_size(ui);
    float work_h = AFE_MAX(220.0f, AFE_MIN(560.0f, vp.y - 330.0f));

    cui_dialog(ui, "空间分析", &a->dialogs.usage, .width = USAGE_DIALOG_W) {
        cui_column(ui, .width = CUI_FILL, .gap = 8) {
            usage_toolbar(ui, a);
            usage_filter_bar(ui, a);
            if (busy) {
                usage_loading_view(ui, work_h, "读取索引…", false, true);
            } else if (u->view_state == 3) {
                usage_loading_view(ui, work_h, "读取失败", true, false);
            } else if (u->level == 0) {
                usage_monitor_view(ui, a, work_h);
            } else if (u->tree_index_missing) {
                usage_loading_view(ui, work_h, "尚无索引", false, false);
            } else if (!u->tree || u->tree_count <= 0 || u->dbg_tree_match == 0) {
                usage_loading_view(ui, work_h, u->tree ? "无匹配项" : "尚无索引", false, false);
            } else {
                cui_split_begin(ui, "usage-split", &u->split_ratio, &(cui_split_opts){
                    .width = CUI_FILL, .height = CUI_PX(work_h),
                    .min_first = 280, .min_second = 320,
                });
                usage_tree_panel(ui, a, work_h);
                cui_split_next(ui);
                usage_visual_panel(ui, a, work_h);
                cui_split_end(ui);
            }
            usage_status_bar(ui, a);
        }
        usage_footer(ui, a);
    }

    usage_pick_list_dialog(ui, a);
    usage_pick_confirm_dialog(ui, a);
    if (!a->dialogs.usage) afe_usage_close(a);
}
