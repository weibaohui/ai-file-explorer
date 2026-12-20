/*
 * dupe.c —— 重复文件清理：对外入口和界面线程的接口
 *
 * 一个完整流程分在四个文件里：本地扫描在 dupe_scan.c，AI 建议保留哪份在 dupe_advise.c，
 * 执行（移到废纸篓）在 dupe_exec.c，这里只放界面上用得到的那几个查询/操作和入口。
 * 三者之间的接力声明在 internal.h 里；对外仍然只有 ai_internal.h 的 afe_ai_dupe_*。
 *
 * 放在重命名这一组里：执行和改名走同一条流水线——操作记录行、指纹、带「在跑的线程」计数的
 * afe_rename_run（退出时 afe_ai_workers_wait 等的就是这个计数，记录才不会写到一半被扔下）。
 */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t g_dupe_seq;           /* 每建一个清理任务加一 */

int dupe_count_selected(const afe_ai_dupe *d) {
    int n = 0;
    for (int i = 0; i < d->group_n; i++)
        for (int k = 0; k < d->group[i].n; k++) n += d->group[i].member[k].selected;
    return n;
}

/* ------------------------------------------------------------------ */
/* 界面线程的接口                                                        */
/* ------------------------------------------------------------------ */

int afe_ai_dupe_rows(const afe_ai_dupe *d) {
    int rows = 0;
    for (int i = 0; i < d->group_n; i++) rows += 1 + d->group[i].n;
    return rows;
}

/* 扫描进行了几秒（状态条上数秒用，同 afe_ai_task_an_seconds）*/
float afe_ai_dupe_seconds(const afe_ai_dupe *d) {
    if (!d || d->state != AFE_DUPE_SCANNING || !d->start_ms) return 0;
    long long ms = afe_rename_now_ms() - d->start_ms;
    return ms > 0 ? (float)ms / 1000.0f : 0;
}

bool afe_ai_dupe_is_header(const afe_ai_dupe *d, int row) {
    int r = 0;
    for (int i = 0; i < d->group_n; i++) {
        if (row == r) return true;
        r += 1 + d->group[i].n;
        if (row < r) return false;
    }
    return false;
}

int afe_ai_dupe_row_group(const afe_ai_dupe *d, int row) {
    int r = 0;
    for (int i = 0; i < d->group_n; i++) {
        if (row == r) return i;
        r += 1 + d->group[i].n;
        if (row < r) return i;
    }
    return -1;
}

int afe_ai_dupe_row_member(const afe_ai_dupe *d, int row) {
    int r = 0;
    for (int i = 0; i < d->group_n; i++) {
        if (row == r) return -1;                      /* 组头 */
        r += 1 + d->group[i].n;
        if (row < r) return row - (r - d->group[i].n);   /* 组头在 r - n - 1 的位置 */
    }
    return -1;
}

void afe_ai_dupe_toggle_keep(afe_app *a, int row) {
    afe_ai *ai = a->ai;
    afe_ai_dupe *d = ai ? ai->dupe : NULL;
    if (!d || d->state != AFE_DUPE_REVIEWING) return;
    int g = afe_ai_dupe_row_group(d, row), k = afe_ai_dupe_row_member(d, row);
    if (g < 0 || k < 0) return;
    /* 勾一个成员 = 换这一组的保留份：保留它，其余的都算要清走的 */
    for (int q = 0; q < d->group[g].n; q++) {
        d->group[g].member[q].keep = q == k;
        d->group[g].member[q].selected = q != k;
        d->group[g].member[q].status = AFE_AI_S_PENDING;
        d->group[g].member[q].error[0] = 0;
    }
    d->selected = dupe_count_selected(d);
}

void afe_ai_dupe_cancel(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (ai->dupe_job) afe_job_cancel(ai->dupe_job);
    if (ai->advise_job) afe_job_cancel(ai->advise_job);
    if (ai->dupe && ai->dupe->state == AFE_DUPE_EXECUTING && ai->dupe_ex_job) afe_job_cancel(ai->dupe_ex_job);
}

void afe_ai_dupe_dismiss(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->dupe) return;
    if (ai->dupe->state == AFE_DUPE_EXECUTING) return;    /* 正在动手的时候不能走 */
    afe_ai_dupe_release(a);
    ai->panel = ai->task != NULL || ai->result != NULL || ai->skill_job != NULL;   /* 没别的内容就收起 */
}

void afe_ai_dupe_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    afe_job_detach(&ai->dupe_job);
    afe_job_detach(&ai->advise_job);
    afe_job_detach(&ai->dupe_ex_job);
    free(ai->dupe);
    ai->dupe = NULL;
}

/* ------------------------------------------------------------------ */
/* 入口                                                                  */
/* ------------------------------------------------------------------ */

void afe_ai_dupe_begin(afe_app *a, afe_pane *p) {
    afe_ai *ai = a->ai;
    if (!ai || !p) return;
    if (ai->dupe && ai->dupe->state == AFE_DUPE_EXECUTING) {
        afe_note(a, "正在清理重复文件", CUI_TONE_WARNING);
        return;
    }
    if (afe_ai_busy(a)) {
        /* 面板是同一个：这时候开扫描，会把改名/整理的进度和「叫停」盖掉 */
        afe_note(a, "正在改名或整理，等这一趟完了再找重复文件", CUI_TONE_WARNING);
        return;
    }
    /* 废纸篓在个人文件夹里（同卷改名才挪得进去）：这个文件夹不在那一卷上，清走的那一步做不成，先说清楚 */
    struct stat rs, hs;
    const char *home = getenv("HOME");
    if (home && *home && stat(p->dir.path, &rs) == 0 && stat(home, &hs) == 0 && rs.st_dev != hs.st_dev) {
        afe_note(a, "这个卷上的文件移不进废纸篓，查找重复文件在这儿用不了", CUI_TONE_WARNING);
        return;
    }

    afe_ai_dupe_release(a);
    afe_ai_dupe *d = calloc(1, sizeof *d);
    if (!d) return;
    d->seq = ++g_dupe_seq;
    /* d- 开头：和改名/整理的 t-<时间>-<序号> 分开——两边各数各的序号，同一秒里建的一个改名任务和一个
     * 清理任务会算出同一个名字，操作记录就是同一个文件，后写的把先写的盖掉 */
    snprintf(d->id, sizeof d->id, "d-%lld-%llu", (long long)time(NULL), (unsigned long long)d->seq);
    snprintf(d->root, sizeof d->root, "%s", p->dir.path);
    d->state = AFE_DUPE_SCANNING;
    d->start_ms = afe_rename_now_ms();
    d->pane_uid = p->uid;

    ai->dupe = d;
    if (!dupe_scan_start(a, d)) {
        afe_ai_dupe_release(a);
        afe_note(a, "系统这会儿起不了新的线程，查找没有发出去", CUI_TONE_WARNING);
        return;
    }
    /* 提交成功了才打开面板：分配失败/起不了线程时保持面板原来的状态 */
    ai->panel = true;
    ai->err[0] = 0;
}

/* ------------------------------------------------------------------ */
/* 转储（自测）                                                          */
/* ------------------------------------------------------------------ */

void afe_ai_dupe_dump(const afe_ai_dupe *d) {
    if (!d) return;
    static const char *const names[] = { "scanning", "analyzing", "reviewing", "executing", "done", "partial", "failed", "cancelled" };
    printf("SET ai.dupest=%s groups=%d sel=%d ok=%d failed=%d skipped=%d partial=%d unver=%d advised=%d msg=%s\n",
           d->state >= 0 && d->state < (int)(sizeof names / sizeof names[0]) ? names[d->state] : "?",
           d->group_n, d->selected, d->ok, d->failed, d->skipped, d->partial_scan ? 1 : 0,
           d->unverified_scan ? 1 : 0, d->ai_advised ? 1 : 0, d->message[0] ? d->message : "-");
    printf("SET ai.dupehash=walked=%d hashed=%d full=%d verified=%d\n",
           d->dbg_walked, d->dbg_hashed, d->dbg_full, d->dbg_verified);
    printf("SET ai.dupeq=%s\n", d->journal[0] ? d->journal : "-");
    for (int i = 0; i < d->group_n; i++)
        for (int k = 0; k < d->group[i].n; k++) {
            const afe_dupe_member *m = &d->group[i].member[k];
            printf("DUPE g=%d i=%d keep=%d sel=%d status=%d err=%s path=%s\n", i, k,
                   m->keep ? 1 : 0, m->selected ? 1 : 0, m->status,
                   m->error[0] ? m->error : "-", m->path);
        }
}
