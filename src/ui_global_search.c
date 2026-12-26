/* 全局搜索对话框：当前目录 / 全盘两种范围，索引进度、取消、根目录与排除项、重建和清理。 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static void add_root_done(afe_app *a, const char *path) {
    if (path && *path && !afe_global_search_add_root(a, path))
        afe_note(a, "索引根没有保存", CUI_TONE_WARNING);
}

static int live_entries(const afe_global_search *s) {
    int n = 0;
    for (int i = 0; i < s->root_count; i++)
        if (s->db[i]) n += (int)afe_index_entry_count(s->db[i]);
    return n;
}

static const char *root_state(const afe_index_root *r) {
    if (!r->available) return "未挂载";
    if (r->identity_changed) return "已更换";
    if (r->incomplete) return "不完整";
    return "";
}

static void index_scope_bar(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        bool current = s->scope == AFE_SEARCH_SCOPE_CURRENT;
        bool all = s->scope == AFE_SEARCH_SCOPE_INDEX;
        if (cui_chip(ui, "当前目录", &current, .icon = CUI_ICON_FOLDER)) {
            if (s->scope != AFE_SEARCH_SCOPE_CURRENT) afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_CURRENT);
        }
        if (cui_chip(ui, "全盘", &all, .icon = CUI_ICON_DATABASE)) {
            if (s->scope != AFE_SEARCH_SCOPE_INDEX) afe_global_search_set_scope(a, AFE_SEARCH_SCOPE_INDEX);
        }
        cui_spacer(ui);
        bool enabled = s->enabled;
        if (cui_checkbox(ui, "启用索引", &enabled)) afe_global_search_set_enabled(a, enabled);
    }
}

static void index_job_bar(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (s->job) {
            uint64_t bytes = 0;
            int items = 0;
            afe_job_read(s->job, &bytes, NULL, &items, NULL, NULL);
            (void)bytes;
            cui_spinner(ui, 14);
            char line[128], cnt[32];
            afe_fmt_count((uint64_t)items, cnt, sizeof cnt);
            snprintf(line, sizeof line, "%s · %s 项",
                     s->job_kind == AFE_INDEX_JOB_BUILD ? "重建中" :
                     s->job_kind == AFE_INDEX_JOB_LOAD ? "读取中" : "更新中", cnt);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true, .nowrap = true);
            cui_progress(ui, 0.0f, .indeterminate = true, .width = CUI_PX(120), .height = 4);
            if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM))
                afe_global_search_cancel(a);
        } else {
            char line[128], cnt[32];
            afe_fmt_count((uint64_t)live_entries(s), cnt, sizeof cnt);
            snprintf(line, sizeof line, "%s · %s 项", s->enabled ? "已启用" : "已关闭", cnt);
            cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .tabular = true, .nowrap = true);
            if (s->incomplete_pending || s->need_rebuild) {
                cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 12, CUI_COLOR_WARNING);
                cui_text(ui, "不完整", .size = 11, .color = CUI_COLOR_WARNING, .nowrap = true);
            }
        }
        cui_spacer(ui);
        if (cui_button(ui, "添加…", .size = CUI_SIZE_SM,
                       .disabled = s->root_count >= AFE_INDEX_ROOTS_MAX))
            afe_native_pick_folder(a, add_root_done);
        if (cui_button(ui, "重建", .size = CUI_SIZE_SM,
                       .disabled = !s->enabled || s->root_count == 0 || s->job != NULL))
            afe_global_search_rebuild(a);
        if (cui_button(ui, "清理", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                       .disabled = s->job != NULL)) {
            if (!afe_global_search_clear(a))
                afe_note(a, "旧索引文件没有删除", CUI_TONE_WARNING);
        }
    }
}

static void index_roots(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (!s->root_count) return;
    cui_separator(ui);
    cui_label(ui, "索引根目录");
    for (int i = 0; i < s->root_count; i++) {
        bool removed = false;
        cui_push_id(ui, "index-roots");
        cui_push_id_int(ui, i);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, s->roots[i].available ? CUI_ICON_FOLDER : CUI_ICON_SERVER, 14,
                     s->roots[i].available ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_WARNING);
            cui_text(ui, s->roots[i].path, .size = 12, .nowrap = true);
            const char *state = root_state(&s->roots[i]);
            if (*state) cui_text(ui, state, .size = 11, .color = CUI_COLOR_WARNING, .nowrap = true);
            cui_spacer(ui);
            if (cui_button(ui, "移除", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM,
                           .disabled = s->job != NULL)) {
                if (!afe_global_search_remove_root(a, i))
                    afe_note(a, "索引根没有移除", CUI_TONE_WARNING);
                else
                    removed = true;
            }
            s->dbg_root_remove[i] = cui_last_rect(ui);
        }
        cui_pop_id(ui);
        cui_pop_id(ui);
        if (removed) break;
    }
}

static void index_excludes(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_label(ui, "排除目录");
        if (cui_button(ui, "排除当前目录", .size = CUI_SIZE_SM,
                       .disabled = s->exclude_count >= AFE_INDEX_EXCLUDES_MAX) &&
            !afe_global_search_add_exclude(a, afe_active(a)->dir.path))
            afe_note(a, "排除目录没有保存", CUI_TONE_WARNING);
    }
    for (int i = 0; i < s->exclude_count; i++) {
        bool removed = false;
        cui_push_id(ui, "index-excludes");
        cui_push_id_int(ui, i);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_MINUS, 12, CUI_COLOR_TEXT_MUTED);
            cui_text(ui, s->excludes[i], .size = 12, .nowrap = true);
            cui_spacer(ui);
            if (cui_button(ui, "移除", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM)) {
                if (!afe_global_search_remove_exclude(a, i))
                    afe_note(a, "排除目录没有移除", CUI_TONE_WARNING);
                else
                    removed = true;
            }
            s->dbg_exclude_remove[i] = cui_last_rect(ui);
        }
        cui_pop_id(ui);
        cui_pop_id(ui);
        if (removed) break;
    }
}

static void search_results(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (!s->query[0]) {
        cui_empty_state(ui, "输入文件名", .icon = CUI_ICON_SEARCH);
        return;
    }
    if (s->scope == AFE_SEARCH_SCOPE_INDEX && s->job && s->job_kind == AFE_INDEX_JOB_LOAD) {
        cui_empty_state(ui, "正在读取索引…", .icon = CUI_ICON_DATABASE);
        return;
    }
    if (s->result_count == 0) {
        cui_empty_state(ui, "没有匹配的项目", .icon = CUI_ICON_SEARCH);
        return;
    }
    cui_scroll(ui, .id = "global-results", .width = CUI_FILL, .height = CUI_FILL, .pad = 0,
               .fade_edges = true) {
        for (int i = 0; i < s->result_count; i++) {
            const afe_index_result *r = &s->results[i];
            char subtitle[AFE_PATH_MAX];
            snprintf(subtitle, sizeof subtitle, "%s", r->path);
            cui_push_id(ui, "global-result");
            cui_push_id(ui, r->path);
            if (cui_list_item(ui, afe_index_result_name(r), .icon = r->is_dir ? CUI_ICON_FOLDER : CUI_ICON_FILE,
                              .subtitle = subtitle, .selected = i == s->selected)) {
                s->selected = i;
                afe_global_search_open_result(a, i);
            }
            cui_pop_id(ui);
            cui_pop_id(ui);
        }
    }
}

void afe_ui_global_search_dialog(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (!s->open) return;
    cui_dialog(ui, "全局搜索", &s->open, .width = 820) {
        index_scope_bar(ui, a);
        int flags = cui_search(ui, "global-search", s->query, sizeof s->query,
                               .placeholder = "搜索文件名", .clearable = true, .autofocus = true,
                               .width = CUI_FILL);
        if (flags & CUI_CHANGED) afe_global_search_set_query(a, s->query);
        if (s->scope == AFE_SEARCH_SCOPE_INDEX) {
            index_job_bar(ui, a);
            if (a->test.enabled) {
                /* 场景可以按上一帧的矩形点按钮；这里只记录整行就够。 */
                s->last_progress_ms = (int64_t)cui_frame_count(ui);
            }
            bool show_manage = s->enabled || s->root_count > 0;
            if (show_manage) {
                cui_scroll(ui, .id = "global-manage", .width = CUI_FILL, .height = CUI_PX(160),
                           .pad = 0, .fade_edges = true) {
                    index_roots(ui, a);
                    index_excludes(ui, a);
                }
            }
        }
        search_results(ui, a);
    }
}
