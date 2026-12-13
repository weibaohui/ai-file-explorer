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

void afe_ui_filter(cui_ctx *ui, afe_app *a, afe_pane *p) {
    const char *const types[] = {"不限", "文件夹", "文件", "文档", "图片", "音频", "视频", "压缩包", "安装包", "自定义扩展名"};
    const char *const sizes[] = {"不限", "小于 1 MB", "1–10 MB", "10–100 MB", "100 MB–1 GB", "1 GB 及以上", "自定义范围"};
    const char *const dates[] = {"不限", "今天", "昨天", "近 7 天", "近 30 天", "近 365 天", "自定义日期"};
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
    afe_filter *draft = &a->filter.draft;
    afe_filter next;
    cui_popover(ui, AFE_FILTER_POPOVER, .placement = CUI_PLACE_BOTTOM_END, .width = 350, .pad = 14, .gap = 8) {
        was_open = cui_popover_is_open(ui, AFE_FILTER_POPOVER);
        cui_text(ui, "筛选当前文件夹", .font = CUI_FONT_MEDIUM);
        int type = draft->type;
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, "类型", .width = CUI_PX(62));
            if (cui_select(ui, "filter-type", types, AFE_TYPE_EXTENSION + 1, &type, .width = CUI_FILL))
                draft->type = (afe_filter_type)type;
            if (a->test.enabled) a->test.filter_type = cui_get_rect(ui, cui_make_id(ui, "filter-type"));
        }
        if (draft->type == AFE_TYPE_EXTENSION)
            cui_input(ui, "filter-ext", draft->extension, sizeof draft->extension, .placeholder = "扩展名，例如 jpg",
                      .width = CUI_FILL, .clearable = true);

        int size = draft->size;
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, "大小", .width = CUI_PX(62));
            if (cui_select(ui, "filter-size", sizes, AFE_SIZE_CUSTOM + 1, &size, .width = CUI_FILL))
                draft->size = (afe_filter_size)size;
        }
        if (draft->size == AFE_SIZE_CUSTOM) {
            cui_row(ui, .width = CUI_FILL, .gap = 8) {
                cui_input(ui, "filter-min", a->filter.min, sizeof a->filter.min,
                          .placeholder = "最小", .suffix = "MB", .width = CUI_FILL);
                cui_input(ui, "filter-max", a->filter.max, sizeof a->filter.max,
                          .placeholder = "最大", .suffix = "MB", .width = CUI_FILL);
            }
        }

        int date = draft->date;
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, "修改日期", .width = CUI_PX(62));
            if (cui_select(ui, "filter-date", dates, AFE_DATE_CUSTOM + 1, &date, .width = CUI_FILL))
                draft->date = (afe_filter_date)date;
        }
        if (draft->date == AFE_DATE_CUSTOM) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
                filter_date_picker(ui, "filter-start", &draft->start, "开始日期");
                if (draft->start.year && cui_icon_button(ui, CUI_ICON_X, .tooltip = "清除开始日期"))
                    draft->start = (afe_date){0};
                filter_date_picker(ui, "filter-end", &draft->end, "结束日期");
                if (draft->end.year && cui_icon_button(ui, CUI_ICON_X, .tooltip = "清除结束日期"))
                    draft->end = (afe_date){0};
            }
        }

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
    } else if (was_open && !cui_popover_is_open(ui, AFE_FILTER_POPOVER)) {
        /* 下拉菜单选中一项时 CUI 会关闭所有弹层，继续显示可编辑的筛选条件。
         * Esc 和点击外面的关闭发生在进入弹层内容之前，不会走到这里。 */
        cui_popover_open(ui, AFE_FILTER_POPOVER);
    }
    a->filter.open = cui_popover_is_open(ui, AFE_FILTER_POPOVER);
}
