/*
 * ui_usage.c —— 「空间分析」面板
 *
 * 数据在 usage.c 的后台线程上读；这里每帧只画 a->usage 里已经准备好的那一份：
 * 一屏十来行、一行一个占比条，点击文件夹下钻，面包屑和按钮在顶上/底下。
 */
#include "app.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

static void fmt_when(int64_t t, char *out, size_t cap) {
    if (t <= 0) { snprintf(out, cap, "还没有"); return; }
    time_t tt = (time_t)t;
    struct tm lt;
    localtime_r(&tt, &lt);
    snprintf(out, cap, "%02d-%02d %02d:%02d", lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
}

static void fmt_count(uint64_t v, char *out, size_t cap) {
    char digits[32];
    int n = snprintf(digits, sizeof digits, "%llu", (unsigned long long)v);
    size_t used = 0;
    for (int i = 0; i < n && used + 2 < cap; i++) {
        out[used++] = digits[i];
        if (i < n - 1 && (n - 1 - i) % 3 == 0) out[used++] = ',';
    }
    out[used] = 0;
}

static void status_section(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    char when[32], bytes[32], disk[32], line[256];
    fmt_when(u->view_meta.last_complete, when, sizeof when);
    afe_fmt_size(u->view_meta.bytes, bytes, sizeof bytes);
    afe_fmt_size(u->view_meta.disk, disk, sizeof disk);
    if (!u->view_meta.present) {
        snprintf(line, sizeof line, "还没有数据：下次夜间窗口自动开始，或者现在开始（会慢一些）。");
        cui_text(ui, line, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL);
    } else {
        snprintf(line, sizeof line, "数据截至 %s，覆盖 %s（磁盘占用 %s）", when, bytes, disk);
        cui_text(ui, line, .size = 13, .width = CUI_FILL);
        char files[32], dirs[32];
        fmt_count(u->view_meta.files, files, sizeof files);
        fmt_count(u->view_meta.dirs, dirs, sizeof dirs);
        snprintf(line, sizeof line, "共 %s 个文件、%s 个文件夹。磁盘占用是近似值：APFS 克隆、硬链接、稀疏文件会让数字偏大或偏小。",
                 files, dirs);
        cui_text(ui, line, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .width = CUI_FILL);
    }
    if (u->view_meta.incomplete)
        cui_text(ui, "有些目录没读到（没权限、层级太深），结果不完整。", .size = 12, .color = CUI_COLOR_WARNING);

    bool stale = u->view_meta.stale || u->recon_stale;
    if (stale) {
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 16, CUI_COLOR_WARNING);
            const char *why = u->recon_stale ? "磁盘可用空间和索引对不上，数据可能已经过时"
                                             : "数据已经过期";
            cui_text(ui, why, .size = 13, .color = CUI_COLOR_WARNING, .width = CUI_FILL);
            if (cui_button(ui, "重新分析", .variant = CUI_BUTTON_PRIMARY)) afe_usage_reanalyze(a);
        }
    }

    if (u->job && u->job_kind == 1) {
        uint64_t bytes_done = 0;
        int items_done = 0;
        bool measured = false;
        afe_job_read(u->job, &bytes_done, NULL, &items_done, NULL, &measured);
        char sz[32], cnt[32];
        afe_fmt_size(bytes_done, sz, sizeof sz);
        fmt_count((uint64_t)items_done, cnt, sizeof cnt);
        snprintf(line, sizeof line, "正在分析…已经看了 %s 项，%s", cnt, sz);
        cui_text(ui, line, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
        (void)measured;
        cui_progress(ui, 0.0f, .indeterminate = true, .height = 5);
        if (cui_button(ui, "停止本次")) afe_usage_stop(a);
    }
}

static const char *row_icon(const afe_usage_row *r) {
    return r->is_dir ? CUI_ICON_FOLDER : CUI_ICON_FILE;
}

static void sort_rows(afe_usage *u) {
    for (int i = 1; i < u->row_count; i++) {
        afe_usage_row keep = u->rows[i];
        uint64_t keep_v = u->by_bytes ? keep.bytes : keep.disk;
        int j = i - 1;
        while (j >= 0) {
            uint64_t v = u->by_bytes ? u->rows[j].bytes : u->rows[j].disk;
            if (v >= keep_v) break;
            u->rows[j + 1] = u->rows[j];
            j--;
        }
        u->rows[j + 1] = keep;
    }
}

static void draw_row(cui_ctx *ui, afe_app *a, int i) {
    afe_usage *u = &a->usage;
    const afe_usage_row *r = &u->rows[i];
    char disk[32], pct[32];
    uint64_t value = u->by_bytes ? r->bytes : r->disk;
    uint64_t total = u->by_bytes ? u->total_bytes : u->total_disk;
    afe_fmt_size(value, disk, sizeof disk);
    uint64_t base = total ? total : 1;
    float p = (float)((double)value / (double)base);
    if (p < 0) p = 0;
    if (p > 1) p = 1;
    snprintf(pct, sizeof pct, "%.1f%%", (double)value * 100.0 / (double)base);

    char id[32];
    snprintf(id, sizeof id, "usage-row-%d", i);
    bool clicked = cui_card_begin(ui, &(cui_card_opts){
        .id = id, .width = CUI_FILL, .pad = 8, .hoverable = true, .selected = i == u->sel,
        .muted = u->level == 0 && i == u->row_count - 1,
    });
    cui_row(ui, .width = CUI_FILL, .gap = 10, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, row_icon(r), 22, r->is_dir ? CUI_COLOR_ACCENT : CUI_COLOR_TEXT_SECONDARY);
        cui_column(ui, .width = CUI_FILL, .gap = 4) {
            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                cui_text(ui, r->name, .size = 13, .width = CUI_FILL, .nowrap = true);
                if (r->incomplete) cui_icon(ui, CUI_ICON_CIRCLE_ALERT, 13, CUI_COLOR_WARNING);
                cui_text(ui, disk, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
                cui_text(ui, pct, .size = 12, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
            }
            cui_progress(ui, p, .height = 4, .tone = CUI_TONE_ACCENT);
        }
        if (u->level == 0 && i < a->usage.monitor_count) {
            if (cui_icon_button(ui, CUI_ICON_CHEVRON_RIGHT, .tooltip = "看里面")) afe_usage_drill(a, i);
            int index = i;
            if (cui_icon_button(ui, CUI_ICON_X, .tooltip = "不再重点监控")) afe_usage_remove_monitor(a, index);
        } else if (r->is_dir) {
            if (cui_icon_button(ui, CUI_ICON_CHEVRON_RIGHT, .tooltip = "看里面")) afe_usage_drill(a, i);
        }
    }
    cui_card_end(ui);
    if (clicked) afe_usage_select(a, i);
}

void afe_ui_usage_dialog(cui_ctx *ui, afe_app *a) {
    afe_usage *u = &a->usage;
    bool busy = u->view_state == 1;
    cui_dialog(ui, "空间分析", &a->dialogs.usage, .width = 720) {
        cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .gap = 8) {
            status_section(ui, a);
            cui_separator(ui);

            cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                if (u->level > 0) {
                    if (cui_button(ui, "上一级", .variant = CUI_BUTTON_GHOST,
                                   .icon = CUI_ICON_CHEVRON_LEFT)) afe_usage_up(a);
                    if (cui_button(ui, "监控对象", .variant = CUI_BUTTON_GHOST)) {
                        u->level = 0;
                        afe_usage_root_path(a, u->path, sizeof u->path);
                        u->sel = 0;
                        afe_usage_refresh_view(a);
                    }
                }
                cui_text(ui, u->level == 0 ? "重点监控对象" : u->path, .size = 13,
                         .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL, .nowrap = true);
                if (u->level == 0 && cui_button(ui, "添加当前文件夹", .icon = CUI_ICON_PLUS))
                    afe_usage_add_current(a);
                static const char *const metrics[] = { "磁盘占用", "逻辑大小" };
                int metric = u->by_bytes ? 1 : 0;
                if (cui_segmented(ui, "usage-metric", metrics, 2, &metric)) {
                    u->by_bytes = metric == 1;
                    u->sel = u->row_count ? 0 : -1;
                }
            }

            cui_push_disabled(ui, busy);
            if (u->view_state == 1) {
                cui_text(ui, "正在读取索引…", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            } else if (u->view_state == 3) {
                cui_text(ui, "读不了这个目录的索引。可以在上面点「重新分析」。",
                         .size = 13, .color = CUI_COLOR_DANGER);
            } else if (u->row_count == 0) {
                cui_text(ui, "这里还没有可显示的内容。", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            } else {
                sort_rows(u);
                cui_scroll(ui, .id = "usagebody", .width = CUI_FILL, .height = CUI_FILL,
                           .pad = 0, .fade_edges = true) {
                    cui_column(ui, .width = CUI_FILL, .gap = 4) {
                        for (int i = 0; i < u->row_count; i++) draw_row(ui, a, i);
                    }
                }
            }
            cui_pop_disabled(ui);
        }
        cui_dialog_footer(ui) {
            bool old_selection = u->view_state == 1;
            if (cui_button(ui, "在访达中显示", .disabled = old_selection || u->sel < 0))
                afe_usage_reveal_selected(a);
            if (cui_button(ui, "在当前页签打开", .disabled = old_selection || u->sel < 0))
                afe_usage_open_selected(a);
            cui_spacer(ui);
            if (u->job && u->job_kind == 1) {
                if (cui_button(ui, "停止", .variant = CUI_BUTTON_SECONDARY)) afe_usage_stop(a);
            } else if (cui_button(ui, u->view_meta.present ? "重新分析" : "现在开始",
                                  .disabled = !afe_usage_enabled(a))) {
                afe_usage_reanalyze(a);
            }
            if (cui_button(ui, "关闭", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.usage = false;
        }
    }
    if (!a->dialogs.usage) afe_usage_close(a);
}
