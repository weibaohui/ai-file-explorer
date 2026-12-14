/*
 * ui_tasks.c —— 后台任务管理器面板
 *
 * 只画 tasks.c 整理好的快照：活任务按「暂停 → 运行 → 排队」排，历史新到旧。
 * 任务按导航 / AI / 磁盘三个队列分组，每组写着占用了几个 worker、还有多少在排队；
 * 行尾只给能力表允许的按钮。
 * 暂停中的任务不申请 60fps 唤醒，面板开着时自己隔半秒约一帧更新时间。
 */
#include "app.h"
#include "monotonic.h"
#include "ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TASK_ROWS_MAX 256
#define TASK_GROUPS   4

typedef struct { const afe_job *j; int rank; } task_row;

static int group_of(afe_job_kind kind) {
    if (kind == AFE_JOB_LOAD || kind == AFE_JOB_INDEX) return 0;
    if (kind == AFE_JOB_AI) return 1;
    if (kind == AFE_JOB_USAGE) return 3;
    return 2;
}

static int row_rank(const afe_job *j) {
    if (afe_job_paused(j)) return 0;                                  /* 暂停（含正在暂停）*/
    if (afe_job_state_of(j) == AFE_JOB_STATE_QUEUED) return 2;        /* 排队 */
    return 1;                                                         /* 运行 */
}

static int row_cmp(const void *pa, const void *pb) {
    const task_row *a = pa, *b = pb;
    if (a->rank != b->rank) return a->rank < b->rank ? -1 : 1;
    return a->j->seq < b->j->seq ? -1 : a->j->seq > b->j->seq ? 1 : 0;
}

static void fmt_duration(double ms, char *out, size_t cap) {
    if (ms < 0) ms = 0;
    if (ms < 1000) snprintf(out, cap, "%.0f 毫秒", ms);
    else if (ms < 60000) snprintf(out, cap, "%.1f 秒", ms / 1000.0);
    else snprintf(out, cap, "%d:%02d", (int)(ms / 60000), (int)((ms / 1000.0) - (int)(ms / 60000) * 60));
}

static const char *job_state_text(const afe_job *j) {
    if (afe_job_cancelled(j)) return "正在停止…";
    int st = afe_job_state_of(j);
    if (st == AFE_JOB_STATE_QUEUED) return "排队中";
    if (st == AFE_JOB_STATE_DONE) return "收尾中";
    if (afe_job_paused(j))
        return st == AFE_JOB_STATE_PAUSED ? "暂停中" : "正在暂停…";
    return "运行中";
}

static const char *outcome_text(int outcome) {
    return outcome == AFE_JOB_CANCELLED ? "已停止" : outcome == AFE_JOB_FAILED ? "失败" : "完成";
}

static cui_color outcome_color(int outcome) {
    return outcome == AFE_JOB_CANCELLED ? CUI_COLOR_TEXT_SECONDARY
         : outcome == AFE_JOB_FAILED ? CUI_COLOR_DANGER : CUI_COLOR_SUCCESS;
}

static const char *kind_icon(afe_job_kind kind) {
    switch (kind) {
    case AFE_JOB_LOAD: return CUI_ICON_FOLDER;
    case AFE_JOB_INDEX: return CUI_ICON_LIST;
    case AFE_JOB_TRANSFER: return CUI_ICON_DOWNLOAD;
    case AFE_JOB_DELETE: return CUI_ICON_TRASH_2;
    case AFE_JOB_PROPS: return CUI_ICON_LAYOUT_DASHBOARD;
    case AFE_JOB_DUPE: return CUI_ICON_CHECK_CHECK;
    case AFE_JOB_AI: return CUI_ICON_SPARKLES;
    case AFE_JOB_PREFLIGHT: return CUI_ICON_CIRCLE_ALERT;
    case AFE_JOB_SCAN: return CUI_ICON_ACTIVITY;
    case AFE_JOB_USAGE: return CUI_ICON_LAYOUT_DASHBOARD;
    default: return CUI_ICON_ACTIVITY;
    }
}

static float job_progress(const afe_job *j, bool *measured) {
    uint64_t db = 0, tb = 0;
    int di = 0, ti = 0;
    afe_job_read(j, &db, &tb, &di, &ti, measured);
    float v = 0.0f;
    if (tb > 0) v = (float)db / (float)tb;
    else if (ti > 0) v = (float)di / (float)ti;
    return v > 1.0f ? 1.0f : v;
}

static void summary_row(cui_ctx *ui, const task_row *rows, int n) {
    int busy = 0, queued = 0, paused = 0, limit = 0;
    for (int i = 0; i < n; i++) {
        const afe_job *j = rows[i].j;
        int st = afe_job_state_of(j);
        if (st == AFE_JOB_STATE_QUEUED) queued++;
        else busy++;
        if (afe_job_paused(j)) paused++;
    }
    int seen[TASK_GROUPS] = {0};
    for (int i = 0; i < n; i++) {
        int g = group_of(rows[i].j->kind);
        if (seen[g]++) continue;
        limit += afe_job_queue_limit(rows[i].j->kind);
    }
    char line[128];
    snprintf(line, sizeof line, "运行 %d / %d · 排队 %d · 暂停 %d", busy, limit, queued, paused);
    cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 10) {
        cui_label(ui, "任务管理器");
        cui_spacer(ui);
        cui_text(ui, line, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
    }
}

static void group_header(cui_ctx *ui, const task_row *rows, int n, int group) {
    int busy = 0, queued = 0, paused = 0, limit = 0;
    const char *label = "";
    for (int i = 0; i < n; i++) {
        if (group_of(rows[i].j->kind) != group) continue;
        const afe_job *j = rows[i].j;
        if (!limit) {
            limit = afe_job_queue_limit(j->kind);
            label = afe_task_queue_label(j->kind);
        }
        if (afe_job_state_of(j) == AFE_JOB_STATE_QUEUED) queued++;
        else busy++;
        if (afe_job_paused(j)) paused++;
    }
    if (!limit) return;
    char line[128];
    snprintf(line, sizeof line, "%s  ·  运行 %d / %d  ·  排队 %d%s", label,
             busy, limit, queued, paused ? "  ·  暂停" : "");
    cui_text(ui, line, .size = 12, .font = CUI_FONT_MEDIUM, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
}

static void active_row(cui_ctx *ui, afe_app *a, const afe_job *j) {
    char elapsed[64], state[64], line[256];
    double started = j->started_at > 0 ? j->started_at : j->queued_at;
    fmt_duration(afe_now_ms() - started, elapsed, sizeof elapsed);

    cui_push_id_int(ui, (int)j->seq);
    cui_card(ui, .width = CUI_FILL, .pad = 10, .muted = true) {
        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 8) {
            cui_icon(ui, kind_icon(j->kind), 16, CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, j->title[0] ? j->title : afe_task_kind_name(j->kind), .size = 13,
                     .font = CUI_FONT_MEDIUM, .nowrap = true, .width = CUI_PX(260));
            if (j->detail[0])
                cui_text(ui, j->detail, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            cui_spacer(ui);
            snprintf(state, sizeof state, "%s · %s", job_state_text(j), elapsed);
            cui_text(ui, state, .size = 12, .color = afe_job_paused(j) ? CUI_COLOR_WARNING : CUI_COLOR_TEXT_MUTED,
                     .nowrap = true);
        }

        if (afe_job_state_of(j) != AFE_JOB_STATE_QUEUED) {
            bool measured = false;
            float value = job_progress(j, &measured);
            uint64_t db = 0, tb = 0;
            int di = 0, ti = 0;
            afe_job_read(j, &db, &tb, &di, &ti, NULL);
            if (measured && tb > 0) {
                char a1[32], a2[32];
                afe_fmt_size(db, a1, sizeof a1);
                afe_fmt_size(tb, a2, sizeof a2);
                snprintf(line, sizeof line, "%s / %s", a1, a2);
            } else if (measured && ti > 0) {
                snprintf(line, sizeof line, "%d / %d 项", di, ti);
            } else {
                snprintf(line, sizeof line, "未测量");
            }
            cui_progress(ui, value, .indeterminate = !measured, .height = 4, .width = CUI_FILL);
            cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_MUTED, .nowrap = true);
        }

        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 6) {
            cui_spacer(ui);
            int st = afe_job_state_of(j);
            if (afe_tasks_can_pause(j->kind) && !afe_job_cancelled(j) && st != AFE_JOB_STATE_QUEUED) {
                if (afe_job_paused(j)) {
                    if (cui_button(ui, "继续", .size = CUI_SIZE_SM, .icon = CUI_ICON_PLAY,
                                   .variant = CUI_BUTTON_PRIMARY))
                        afe_tasks_resume(a, (afe_job *)j);
                } else if (st == AFE_JOB_STATE_RUNNING) {
                    if (cui_button(ui, "暂停", .size = CUI_SIZE_SM, .icon = CUI_ICON_PAUSE)) {
                        if (!afe_tasks_pause(a, (afe_job *)j))
                            afe_note(a, "该队列已有暂停任务，先继续或停止它再暂停这个", CUI_TONE_WARNING);
                    }
                }
            }
            if (afe_tasks_can_stop(j->kind) && !afe_job_cancelled(j)) {
                if (cui_button(ui, "停止", .size = CUI_SIZE_SM, .icon = CUI_ICON_SQUARE,
                               .tooltip = "停止这个任务；已经做完的部分保留"))
                    afe_tasks_stop(a, (afe_job *)j);
            }
        }
    }
    cui_pop_id(ui);
}

static const char *restart_why(const afe_app *a, const afe_task_record *r) {
    switch (r->kind) {
    case AFE_JOB_LOAD:
    case AFE_JOB_INDEX: return "那个页签已经关了";
    case AFE_JOB_PROPS: return "原来的路径已经不在了";
    case AFE_JOB_DUPE:
        if (!a->ai) return "这个版本没有启用 AI";
        if (!r->target_path[0] || !afe_op_exists(r->target_path)) return "原来的路径已经不在了";
        return "现在没有打开那个文件夹的页签";
    default: return NULL;
    }
}

static void history_row(cui_ctx *ui, afe_app *a, const afe_task_record *r, int key) {
    char elapsed[64], line[256];
    fmt_duration(r->ended_at - r->started_at, elapsed, sizeof elapsed);
    cui_push_id_int(ui, -(key + 1));
    cui_card(ui, .width = CUI_FILL, .pad = 10, .muted = true) {
        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER, .gap = 8) {
            cui_icon(ui, kind_icon(r->kind), 16, CUI_COLOR_TEXT_MUTED);
            cui_text(ui, r->title[0] ? r->title : afe_task_kind_name(r->kind), .size = 13,
                     .nowrap = true, .width = CUI_PX(260));
            if (r->detail[0])
                cui_text(ui, r->detail, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            cui_spacer(ui);
            snprintf(line, sizeof line, "%s · %s", outcome_text(r->outcome), elapsed);
            cui_text(ui, line, .size = 12, .color = outcome_color(r->outcome), .nowrap = true);
        }
        switch (r->kind) {
        case AFE_JOB_LOAD: case AFE_JOB_INDEX: case AFE_JOB_PROPS: case AFE_JOB_DUPE: {
            const char *why = restart_why(a, r);
            bool can = afe_tasks_can_restart(a, r);
            cui_row(ui, .width = CUI_FILL) {
                cui_spacer(ui);
                if (cui_button(ui, "重新开始", .size = CUI_SIZE_SM, .icon = CUI_ICON_REFRESH_CW,
                               .disabled = !can, .tooltip = can ? "重新跑一次" : why))
                    afe_tasks_restart(a, r);
            }
            break;
        }
        default:
            break;
        }
    }
    cui_pop_id(ui);
}

void afe_ui_tasks_dialog(cui_ctx *ui, afe_app *a) {
    if (!a->tasks.open) return;

    task_row rows[TASK_ROWS_MAX];
    int n = 0;
    for (const afe_job *j = a->jobs; j && n < TASK_ROWS_MAX; j = j->app_next) {
        if (!afe_tasks_listed(j->kind) || afe_job_state_of(j) == AFE_JOB_STATE_DONE) continue;
        rows[n++] = (task_row){ j, row_rank(j) };
    }
    qsort(rows, (size_t)n, sizeof *rows, row_cmp);

    cui_dialog(ui, "任务管理器", &a->tasks.open, .width = 760,
               .description = "本应用的后台任务。暂停在下一个检查点生效，停止沿用原来的取消语义。") {
        cui_scroll(ui, .id = "tasksbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0, .fade_edges = true) {
            cui_column(ui, .width = CUI_FILL, .gap = 10) {
                summary_row(ui, rows, n);
                if (n == 0) cui_text(ui, "现在没有后台任务", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
                for (int g = 0; g < TASK_GROUPS; g++) {
                    bool any = false;
                    for (int i = 0; i < n; i++) if (group_of(rows[i].j->kind) == g) { any = true; break; }
                    if (!any) continue;
                    cui_separator(ui);
                    group_header(ui, rows, n, g);
                    for (int i = 0; i < n; i++)
                        if (group_of(rows[i].j->kind) == g) active_row(ui, a, rows[i].j);
                }

                if (a->tasks.hist_count > 0) {
                    cui_separator(ui);
                    cui_text(ui, "最近结束", .size = 12, .font = CUI_FONT_MEDIUM,
                             .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
                    for (int k = 0; k < a->tasks.hist_count; k++) {
                        const afe_task_record *r = afe_tasks_history_at(a, k);
                        if (r) history_row(ui, a, r, k);
                    }
                }
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "关闭", .variant = CUI_BUTTON_PRIMARY)) a->tasks.open = false;
        }
    }

    /* 暂停中的任务不再申请 60fps 唤醒；面板开着时时间还在走，隔半秒更新一次就够了。*/
    if (a->tasks.open && n > 0) cui_request_wakeup(ui, 0.5f);
}
