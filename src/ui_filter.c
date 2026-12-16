/* 工具栏筛选弹层：编辑中的条件在点「应用」前不会改变文件列表。 */
#include "app.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MB UINT64_C(1000000)

static bool parse_mb(const char *text, uint64_t fallback, uint64_t *bytes) {
    if (!*text) {
        *bytes = fallback;
        return true;
    }
    if (strspn(text, "0123456789") != strlen(text)) return false;
    errno = 0;
    uintmax_t mb = strtoumax(text, NULL, 10);
    if (errno == ERANGE || mb > UINT64_MAX / MB) return false;
    *bytes = (uint64_t)mb * MB;
    return true;
}

static bool parse_extension(char *text) {
    const char *start = text;
    while (isspace((unsigned char)*start)) start++;
    if (*start == '.') start++;
    size_t n = strlen(start);
    while (n && isspace((unsigned char)start[n - 1])) n--;
    if (!n) return false;
    for (size_t i = 0; i < n; i++)
        if (isspace((unsigned char)start[i]) || strchr("./\\", start[i])) return false;
    memmove(text, start, n);
    text[n] = '\0';
    return true;
}

static void filter_date_picker(cui_ctx *ui, const char *id, afe_date *date, const char *placeholder) {
    cui_date value = {date->year, date->month, date->day};
    cui_date_picker(ui, id, &value, .placeholder = placeholder, .width = CUI_FILL);
    *date = (afe_date){value.year, value.month, value.day};
}

static int date_key(afe_date d) { return d.year * 10000 + d.month * 100 + d.day; }

static const char *validate_filter(afe_filter *f, const afe_app *a) {
    if (f->type == AFE_TYPE_EXTENSION && !parse_extension(f->extension)) return "请输入一个扩展名，例如 jpg";
    if (f->size == AFE_SIZE_CUSTOM &&
        ((!a->filter.min[0] && !a->filter.max[0]) ||
         !parse_mb(a->filter.min, 0, &f->min_bytes) ||
         !parse_mb(a->filter.max, UINT64_MAX, &f->max_bytes) || f->min_bytes > f->max_bytes))
        return "请输入有效的 MB 整数范围";
    if (f->date == AFE_DATE_CUSTOM &&
        ((!f->start.year && !f->end.year) ||
         (f->start.year && f->end.year && date_key(f->start) > date_key(f->end))))
        return "请选择有效的修改日期范围";
    return NULL;
}

static void open_filter(afe_app *a, const afe_pane *p) {
    a->filter.uid = p->uid;
    snprintf(a->filter.path, sizeof a->filter.path, "%s", p->dir.path);
    a->filter.draft = p->filter;
    a->filter.min[0] = a->filter.max[0] = '\0';
    if (p->filter.size == AFE_SIZE_CUSTOM) {
        if (p->filter.min_bytes || p->filter.max_bytes == UINT64_MAX)
            snprintf(a->filter.min, sizeof a->filter.min, "%" PRIu64, p->filter.min_bytes / MB);
        if (p->filter.max_bytes != UINT64_MAX)
            snprintf(a->filter.max, sizeof a->filter.max, "%" PRIu64, p->filter.max_bytes / MB);
    }
}

static bool in_rect(cui_rect r, cui_vec2 m) {
    return r.w > 0 && r.h > 0 && m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
}

/* Hovering another entry closes the submenu only after two consecutive frames,
 * so diagonal mouse paths into the submenu are not lost to a transient miss. */
typedef struct {
    afe_filter_state *state;
    int which;
    const char *popover;
    const char *label;
} filter_cascade;

static bool cascade_entry(cui_ctx *ui, afe_app *a, filter_cascade *c, bool active) {
    afe_filter_state *f = c->state;
    static bool button_down[AFE_FILTER_CASCADE_DATE + 1];
    uint64_t frame = cui_frame_count(ui);
    if (frame > f->cascade_last_frame + 1) {
        f->cascade = AFE_FILTER_CASCADE_NONE;
        f->cascade_dismiss = false;
        f->cascade_box = (cui_rect){0};
    }
    f->cascade_last_frame = frame;

    cui_vec2 mouse = cui_mouse_pos(ui);
    cui_rect row = cui_get_rect(ui, cui_make_id(ui, c->label));
    bool on_row = in_rect(row, mouse);
    bool on = on_row || (f->cascade == c->which && in_rect(f->cascade_box, mouse));
    if (!on) f->cascade_dismiss = false;
    if (on && !f->cascade_dismiss) {
        f->cascade = c->which;
        f->cascade_wait = 0;
    } else if (f->cascade == c->which) {
        f->cascade_wait++;
    }
    if (f->cascade_wait >= 2) f->cascade = AFE_FILTER_CASCADE_NONE;
    if (f->cascade == c->which && cui_key_pressed(ui, CUI_KEY_ESCAPE)) {
        f->cascade = AFE_FILTER_CASCADE_NONE;
        f->cascade_dismiss = true;
    }

    if (a->test.enabled && c->which == AFE_FILTER_CASCADE_TYPE) a->test.filter_type = row;
    bool down = cui_mouse_down(ui, CUI_MOUSE_LEFT);
    bool swallow = !down && button_down[c->which] && on_row;
    button_down[c->which] = down;
    if (swallow) cui_push_id_int(ui, 1);
    cui_canvas(ui, c->label, CUI_PX(0), CUI_PX(0), NULL, NULL, 0);
    (void)cui_menu_item(ui, c->label, .shortcut = "›", .checked = active);
    if (swallow) cui_pop_id(ui);
    return false;
}

static int cascade_items(cui_ctx *ui, afe_app *a, filter_cascade *c, const char *const *items, int count, int current) {
    int pick = -1;
    cui_rect first = {0}, last = {0};
    afe_filter_state *f = c->state;
    bool testing = a->test.enabled;
    if (testing && f->cascade == AFE_FILTER_CASCADE_TYPE) a->test.filter_menu = true;
    if (f->cascade == c->which && !cui_popover_is_open(ui, c->popover)) cui_popover_open(ui, c->popover);
    if (f->cascade != c->which && cui_popover_is_open(ui, c->popover)) cui_popover_close(ui, c->popover);
    bool show = cui_popover_is_open(ui, c->popover) &&
                cui_popover_begin(ui, c->popover, &(cui_popover_opts){ .placement = CUI_PLACE_RIGHT_START, .pad = 6, .gap = 0 });
    if (show && testing)
        for (int i = 0; i < (int)(sizeof a->test.filter_item / sizeof *a->test.filter_item); i++)
            a->test.filter_item[i] = (cui_rect){0};
    cui_rect picked_rect = {0};
    for (int i = 0; show && i < count; i++) {
        if (cui_menu_item(ui, items[i], .checked = i == current)) pick = i;
        cui_rect item = cui_get_rect(ui, cui_make_id(ui, items[i]));
        if (item.h > 0) picked_rect = item;
        if (item.h > 0) {
            if (first.h <= 0) first = item;
            last = item;
        }
        if (testing && i < (int)(sizeof a->test.filter_item / sizeof *a->test.filter_item))
            a->test.filter_item[i] = item;
    }
    if (show) cui_popover_end(ui);
    if (f->cascade == c->which) {
        if (pick >= 0 && picked_rect.h > 0) f->cascade_box = picked_rect;
        else
            f->cascade_box = first.h > 0 && last.h > 0
                           ? (cui_rect){first.x - 8, first.y - 6, first.w + 16, (last.y + last.h) - first.y + 12}
                           : (cui_rect){0};
    }
    return pick;
}

static int run_filter_cascade(cui_ctx *ui, afe_app *a, filter_cascade *c, const char *const *items, int count, int current,
                          bool active) {
    cascade_entry(ui, a, c, active);
    return cascade_items(ui, a, c, items, count, current);
}

static void filter_rows(cui_ctx *ui, afe_app *a, afe_filter *draft, int *picked_type, int *picked_size,
                        int *picked_date) {
    static const char *const types[] = {"不限", "文件夹", "文件", "文档", "图片", "音频", "视频",
                                        "压缩包", "安装包", "自定义扩展名"};
    static const char *const sizes[] = {"不限", "小于 1 MB", "1–10 MB", "10–100 MB", "100 MB–1 GB",
                                        "1 GB 及以上", "自定义范围"};
    static const char *const dates[] = {"不限", "今天", "昨天", "近 7 天", "近 30 天", "近 365 天", "自定义日期"};
    filter_cascade type_menu = {&a->filter, AFE_FILTER_CASCADE_TYPE, "filter-type-menu", "类型"};
    filter_cascade size_menu = {&a->filter, AFE_FILTER_CASCADE_SIZE, "filter-size-menu", "大小"};
    filter_cascade date_menu = {&a->filter, AFE_FILTER_CASCADE_DATE, "filter-date-menu", "修改日期"};
    int type = (int)draft->type;
    if (type < 0 || type > AFE_TYPE_EXTENSION) type = AFE_TYPE_ANY;
    type = run_filter_cascade(ui, a, &type_menu, types, AFE_TYPE_EXTENSION + 1, type, type != AFE_TYPE_ANY);
    if (type >= 0) {
        draft->type = (afe_filter_type)type;
        if (type != AFE_TYPE_EXTENSION) *picked_type = type;
    }
    draft->type = type >= 0 ? (afe_filter_type)type : draft->type;
    if (draft->type == AFE_TYPE_EXTENSION)
        cui_input(ui, "filter-ext", draft->extension, sizeof draft->extension, .placeholder = "扩展名，例如 jpg",
                  .width = CUI_FILL, .clearable = true);

    int size = (int)draft->size;
    if (size < 0 || size > AFE_SIZE_CUSTOM) size = AFE_SIZE_ANY;
    size = run_filter_cascade(ui, a, &size_menu, sizes, AFE_SIZE_CUSTOM + 1, size, size != AFE_SIZE_ANY);
    if (size >= 0) {
        draft->size = (afe_filter_size)size;
        if (size != AFE_SIZE_CUSTOM) *picked_size = size;
    }
    if (draft->size == AFE_SIZE_CUSTOM)
        cui_row(ui, .width = CUI_FILL, .gap = 8) {
            cui_input(ui, "filter-min", a->filter.min, sizeof a->filter.min,
                      .placeholder = "最小", .suffix = "MB", .width = CUI_FILL);
            cui_input(ui, "filter-max", a->filter.max, sizeof a->filter.max,
                      .placeholder = "最大", .suffix = "MB", .width = CUI_FILL);
        }

    int date = (int)draft->date;
    if (date < 0 || date > AFE_DATE_CUSTOM) date = AFE_DATE_ANY;
    date = run_filter_cascade(ui, a, &date_menu, dates, AFE_DATE_CUSTOM + 1, date, date != AFE_DATE_ANY);
    if (date >= 0) {
        draft->date = (afe_filter_date)date;
        if (date != AFE_DATE_CUSTOM) *picked_date = date;
    }
    if (draft->date == AFE_DATE_CUSTOM)
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
            filter_date_picker(ui, "filter-start", &draft->start, "开始日期");
            if (draft->start.year && cui_icon_button(ui, CUI_ICON_X, .tooltip = "清除开始日期"))
                draft->start = (afe_date){0};
            filter_date_picker(ui, "filter-end", &draft->end, "结束日期");
            if (draft->end.year && cui_icon_button(ui, CUI_ICON_X, .tooltip = "清除结束日期"))
                draft->end = (afe_date){0};
        }
}

void afe_ui_filter(cui_ctx *ui, afe_app *a, afe_pane *p) {
    bool active = afe_filter_active(&p->filter);

    if (cui_icon_button(ui, CUI_ICON_FILTER, .tooltip = active ? "筛选已启用" : "筛选当前文件夹",
                        .variant = CUI_BUTTON_GHOST, .selected = active || a->filter.open,
                        .color = active ? CUI_COLOR_ACCENT : CUI_COLOR_FOREGROUND)) {
        if (!a->filter.open) open_filter(a, p);
        cui_popover_toggle(ui, AFE_FILTER_POPOVER);
    }
    a->title.filter = cui_get_rect(ui, cui_last_id(ui));
    if (a->filter.open && (a->filter.uid != p->uid || strcmp(a->filter.path, p->dir.path) || afe_any_dialog(a)))
        cui_popover_close(ui, AFE_FILTER_POPOVER);
    bool apply = false, reset = false, was_open = false;
    int picked_type = -1, picked_size = -1, picked_date = -1;
    afe_filter *draft = &a->filter.draft;
    afe_filter next;
    cui_popover(ui, AFE_FILTER_POPOVER, .placement = CUI_PLACE_BOTTOM_END, .width = 350, .pad = 14, .gap = 8) {
        was_open = cui_popover_is_open(ui, AFE_FILTER_POPOVER);
        cui_text(ui, "筛选当前文件夹", .font = CUI_FONT_MEDIUM);
        filter_rows(ui, a, draft, &picked_type, &picked_size, &picked_date);

        next = *draft;
        const char *error = validate_filter(&next, a);
        if (error) cui_text(ui, error, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY);
        cui_separator(ui);
        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 8) {
            reset = cui_button(ui, "重置", .icon = CUI_ICON_ROTATE_CCW, .variant = CUI_BUTTON_GHOST);
            cui_spacer(ui);
            apply = cui_button(ui, "应用", .variant = CUI_BUTTON_PRIMARY, .disabled = error != NULL);
            if (a->test.enabled) a->test.filter_apply = cui_get_rect(ui, cui_last_id(ui));
        }
    }
    if (reset || apply) {
        afe_set_filter(a, reset ? &(afe_filter){0} : &next);
        cui_popover_close(ui, AFE_FILTER_POPOVER);
    } else if (picked_type >= 0 || picked_size >= 0 || picked_date >= 0) {
        if (validate_filter(&next, a) == NULL) {
            afe_set_filter(a, &next);
            cui_popover_close(ui, AFE_FILTER_POPOVER);
            if (picked_type >= 0) a->test.filter_picked = picked_type;
            else if (picked_size >= 0) a->test.filter_picked = picked_size;
            else if (picked_date >= 0) a->test.filter_picked = picked_date;
        }
    } else if (was_open && !cui_popover_is_open(ui, AFE_FILTER_POPOVER)) {
        /* 下拉菜单选中一项时 CUI 会关闭所有弹层，继续显示可编辑的筛选条件。
         * Esc 和点击外面的关闭发生在进入弹层内容之前，不会走到这里。 */
        cui_popover_open(ui, AFE_FILTER_POPOVER);
    }
    a->filter.open = cui_popover_is_open(ui, AFE_FILTER_POPOVER);
}
