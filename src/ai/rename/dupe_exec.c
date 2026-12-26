/*
 * dupe_exec.c —— 重复文件清理的执行：勾上的移到废纸篓（操作记录先行）
 *
 * 批下来那一刻的成员抄一份，后台只认那份。逐份对指纹、afe_op_trash（废纸篓里自动起
 * 不重名）、对不上的标出来。没有「撤销」这一步：找回要手动移回原处（访达的「放回原处」
 * 靠它自己移入时留下的记录，程序移进去的不一定有），程序不再倒腾一遍。
 *
 * 和改名走同一条流水线：操作记录行、指纹、带「在跑的线程」计数的 afe_rename_run
 * （退出时 afe_ai_workers_wait 等的就是这个计数，记录才不会写到一半被扔下）。
 */
#include "internal.h"
#include "../../ops.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* 执行：勾上的移到废纸篓（操作记录先行）。批下来那一刻的成员抄一份，后台只认那份   */
/* ------------------------------------------------------------------ */

typedef struct {
    int group, member;             /* 回写结果用 */
    char path[1024];
    afe_ai_fp fp;  bool have_fp;
    char keep_path[1024];          /* 这一组要保留的那一份：清走这一份以前，它得还在、还是扫描时那一版 */
    afe_ai_fp keep_fp;  bool keep_have_fp;
} dupe_item;

typedef struct {
    afe_app *a;
    uint64_t seq;
    char id[48], root[AFE_PATH_MAX];
    dupe_item *items;  int n;
    afe_ai_opres *res;
    afe_ai_row *rows;             /* 操作记录的行，和要动的份数一样多：一份都不能漏记 */
    char (*jfrom)[1024];          /* rows 只存指针，路径的值放这里 */
    int ok, failed, skipped, stopped, recovery, unsealed;
    char error[256];              /* 操作记录函数的进出通道（它往里写原因）*/
    char problem[256];            /* 给用户看的那句：做到一半为什么停（核对不上 / 记录写不进去）*/
    char journal[AFE_PATH_MAX];
} dupe_ex;

static void ex_free(dupe_ex *x) {
    if (!x) return;
    free(x->items);
    free(x->res);
    free(x->rows);
    free(x->jfrom);
    free(x);
}

static bool dupe_journal_write(dupe_ex *x, const char *state) {
    for (int i = 0; i < x->n; i++) {
        afe_ai_row *r = &x->rows[i];
        snprintf(x->jfrom[i], 1024, "%s", x->items[i].path);
        r->from = x->jfrom[i];
        r->to = "";
        r->action = AFE_AI_A_TRASH;
        r->reason = "重复文件清理：保留同组的另一份";
        r->fp = x->items[i].fp;
        r->have_fp = x->items[i].have_fp;
        r->status = x->res[i].status >= 0 ? x->res[i].status : AFE_AI_S_PENDING;
        r->error = x->res[i].error;
    }
    return afe_ai_journal_save(x->id, x->root, state, x->rows, x->n, x->journal, sizeof x->journal,
                               x->error, sizeof x->error);
}

/* 这一组要保留的那一份还在不在、还是不是扫描时那一版。没问题返回 NULL，否则一句话。
 * 清走一份以前要看它：预览到动手的这段工夫里，保留的那份要是被改了、被删了，这一份就成了独一份，不能再清 */
static const char *keep_why(int dfd, const dupe_item *it) {
    struct stat st;
    if (fstatat(dfd, it->keep_path, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
        return "这一组要保留的那一份不在了，没有动：重新找一遍";
    afe_ai_fp now;
    afe_ai_fp_of(&st, &now);
    if (it->keep_have_fp && !afe_ai_fp_same(&now, &it->keep_fp))
        return "这一组要保留的那一份变过了，没有动：重新找一遍";
    return NULL;
}

static void dupe_ex_work(afe_job *j) {
    dupe_ex *x = j->user;
    afe_job_set_total(j, 0, x->n);
    /* 动手以前把每一份再连磁盘核对一遍（还在不在、还是不是那一份）。有问题的这趟什么都不动 */
    int dfd = open(x->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        snprintf(x->error, sizeof x->error, "打不开这个文件夹了（%s），什么都没有动", strerror(errno));
        for (int i = 0; i < x->n; i++) x->res[i].status = AFE_AI_S_FAILED;
        x->failed = x->n;
        return;
    }
    struct stat st;
    for (int i = 0; i < x->n; i++) {
        dupe_item *it = &x->items[i];
        const char *w = keep_why(dfd, it);
        if (w) {
            /* 保留的那一份靠不住了：这一组的都不动（别的组不受牵连），记成跳过 */
            x->res[i].status = AFE_AI_S_SKIPPED;
            snprintf(x->res[i].error, sizeof x->res[i].error, "%s", w);
            x->skipped++;
            continue;
        }
        if (fstatat(dfd, it->path, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
            snprintf(x->error, sizeof x->error, "%.200s 已经不在了，先重新找一遍", it->path);
            for (int q = 0; q < x->n; q++) { x->res[q].status = AFE_AI_S_FAILED; snprintf(x->res[q].error, sizeof x->res[q].error, "%s", x->error); }
            x->failed = x->n;
            x->skipped = 0;
            close(dfd);
            return;
        }
        afe_ai_fp now;
        afe_ai_fp_of(&st, &now);
        if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
            snprintf(x->error, sizeof x->error, "%.200s 变过了，先重新找一遍", it->path);
            for (int q = 0; q < x->n; q++) { x->res[q].status = AFE_AI_S_FAILED; snprintf(x->res[q].error, sizeof x->res[q].error, "%s", x->error); }
            x->failed = x->n;
            x->skipped = 0;
            close(dfd);
            return;
        }
    }

    /* 操作记录先行：写不下来一份都不动。还没轮到的记成「待办」；核对时已经定了不动的（跳过）保留着 */
    for (int i = 0; i < x->n; i++) if (!x->res[i].status) x->res[i].status = -1;
    if (!dupe_journal_write(x, "executing")) {
        char e[200];
        snprintf(e, sizeof e, "操作记录写不下来，没有动任何文件（%.120s）", x->error);
        for (int i = 0; i < x->n; i++) { x->res[i].status = AFE_AI_S_FAILED; snprintf(x->res[i].error, sizeof x->res[i].error, "%s", e); }
        x->failed = x->n;
        x->skipped = 0;
        snprintf(x->error, sizeof x->error, "%s", e);
        close(dfd);
        return;
    }

    for (int i = 0; i < x->n; i++) {
        dupe_item *it = &x->items[i];
        char e[128] = "";
        int status = AFE_AI_S_DONE;
        if (x->res[i].status > 0) {                       /* 核对的时候已经定了不动它（上面数过跳过了）*/
            afe_job_add(j, 0, 1);
            continue;
        }
        if (afe_job_cancelled(j)) { status = AFE_AI_S_SKIPPED; snprintf(e, sizeof e, "叫停了"); x->stopped = 1; }
        else {
            char full[2 * AFE_PATH_MAX];
            struct stat st2;
            snprintf(full, sizeof full, "%s/%s", x->root, it->path);
            const char *w = keep_why(dfd, it);            /* 临清再看一眼保留的那份 */
            afe_ai_fp now;
            bool same = fstatat(dfd, it->path, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
            if (same) { afe_ai_fp_of(&st, &now); same = !it->have_fp || afe_ai_fp_same(&now, &it->fp); }
            if (!same) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "核对之后变了，没有动");
            } else if (w) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "%s", w);
            } else if (!afe_op_trash(full, e, sizeof e)) {
                status = AFE_AI_S_FAILED;
            } else if (fstatat(dfd, it->path, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
                       st2.st_ino == st.st_ino && st2.st_dev == st.st_dev) {
                /* 移成功了，原地还是它自己：那是移废纸篓的内部出了问题。别的程序这时候在原地放了个
                 * 同名的新文件不算——那是另一份文件，这一份已经走了 */
                status = AFE_AI_S_FAILED;
                snprintf(e, sizeof e, "还在原地，没有挪进废纸篓");
                x->recovery = 1;
                snprintf(x->problem, sizeof x->problem, "有一份（%.100s）移进废纸篓以后核对不上，这一趟停在了半路", it->path);
            }
        }
        x->res[i].status = status;
        snprintf(x->res[i].error, sizeof x->res[i].error, "%s", e);
        if (status == AFE_AI_S_DONE) x->ok++;
        else if (status == AFE_AI_S_FAILED) x->failed++;
        else x->skipped++;
        afe_job_add(j, 0, 1);
        /* 叫停后只更新跳过原因和进度，剩余项目没有改盘，统一在收尾时写入。 */
        if (x->stopped) continue;
        bool journaled = dupe_journal_write(x, "executing");
        if (x->recovery || !journaled) {
            /* 有一份移走以后核对不上、或者操作记录跟不上实际进度：立刻停手，剩下的都不做（移进废纸篓的那几份记着呢）*/
            x->recovery = 1;
            if (!journaled && !x->problem[0]) {
                char reason[192];
                snprintf(reason, sizeof reason, "%.150s", x->error);   /* 先把原因抄出来：下面写的还是 x->error 自己 */
                snprintf(x->problem, sizeof x->problem, "做到一半，操作记录写不进去了：%s", reason);
            }
            for (int k = i + 1; k < x->n; k++) {
                if (x->res[k].status >= 0) continue;      /* 核对的时候就定了不动的那几份：说法和计数都留着 */
                x->res[k].status = AFE_AI_S_SKIPPED;
                snprintf(x->res[k].error, sizeof x->res[k].error, "前面的停了，没有做");
                x->skipped++;
            }
            break;
        }
    }
    if (!x->recovery) {
        /* 收尾：把最后的状态写进操作记录。写不下来文件也已经移走了——数目是真的，面板上说明记录没收住 */
        if (!dupe_journal_write(x, (x->failed || x->skipped) ? "partial" : "done")) {
            x->unsealed = 1;
            snprintf(x->problem, sizeof x->problem, "清走了 %d 份，操作记录没有收尾（%.120s）", x->ok, x->error);
        }
    }
    close(dfd);
}
static void dupe_ex_work_counted(afe_job *j) { dupe_ex_work(j); afe_rename_worker_finished(); }   /* 退出时的等待靠这个计数归零 */

static void dupe_ex_done(afe_job *j) {
    dupe_ex *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai && ai->dupe && ai->dupe->seq == x->seq) {
        afe_ai_dupe *d = ai->dupe;
        ai->jlist_dirty = true;
        if (ai->dupe_ex_job == j) ai->dupe_ex_job = NULL;
        for (int i = 0; i < x->n; i++) {
            afe_dupe_member *m = &d->group[x->items[i].group].member[x->items[i].member];
            if (x->res[i].status > 0) {
                m->status = x->res[i].status;
                snprintf(m->error, sizeof m->error, "%s", x->res[i].error);
            }
        }
        d->ok = x->ok;
        d->failed = x->failed;
        d->skipped = x->skipped;
        snprintf(d->journal, sizeof d->journal, "%s", x->journal);
        /* 清完的页签刷新一下（挪走的消失，留下的还在）*/
        afe_pane *p = afe_pane_by_uid(a, d->pane_uid);
        if (p && !strcmp(p->dir.path, d->root)) afe_pane_reload_uid(a, p->uid);
        /* 先说做到一半为什么停（核对不上、记录写不进去），叫停、清走了几份都记在后面 */
        if (x->recovery) {
            d->state = AFE_DUPE_FAILED;
            if (x->stopped)
                snprintf(d->message, sizeof d->message, "%s（叫停以前清走了 %d 份）",
                         x->problem[0] ? x->problem : x->error, x->ok);
            else
                snprintf(d->message, sizeof d->message, "%s", x->problem[0] ? x->problem : x->error);
        } else if (x->stopped) {
            d->state = x->ok > 0 ? AFE_DUPE_PARTIAL : AFE_DUPE_CANCELLED;
            snprintf(d->message, sizeof d->message, "叫停了：清走了 %d 份%s", x->ok,
                     x->unsealed ? "；操作记录没有收尾" : "");
        } else if (x->unsealed) {
            d->state = AFE_DUPE_PARTIAL;
            snprintf(d->message, sizeof d->message, "%s", x->problem);
        } else if (x->ok == 0) {
            d->state = AFE_DUPE_FAILED;
            /* 整批停下来的时候，让大家停下的那一份写在 x->error 里（res[0] 可能是别的组的跳过原因）*/
            snprintf(d->message, sizeof d->message, "一份都没有清成。%s",
                     x->error[0] ? x->error : (x->n ? x->res[0].error : ""));
        } else {
            d->state = (x->failed || x->skipped) ? AFE_DUPE_PARTIAL : AFE_DUPE_DONE;
            snprintf(d->message, sizeof d->message, "清走了 %d 份%s", x->ok,
                     (x->failed || x->skipped) ? "，有几份没动" : "");
        }
    }
    ex_free(x);
}

void afe_ai_dupe_confirm(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_dupe *d = ai ? ai->dupe : NULL;
    if (!d || d->state != AFE_DUPE_REVIEWING) return;
    int sel = dupe_count_selected(d);
    if (!sel) return;
    ai->err[0] = 0;

    dupe_ex *x = calloc(1, sizeof *x);
    if (!x) return;
    x->a = a;
    x->seq = d->seq;
    snprintf(x->id, sizeof x->id, "%s", d->id);
    snprintf(x->root, sizeof x->root, "%s", d->root);
    x->items = calloc((size_t)sel, sizeof *x->items);
    x->res = calloc((size_t)sel, sizeof *x->res);
    x->rows = calloc((size_t)sel, sizeof *x->rows);
    x->jfrom = calloc((size_t)sel, sizeof *x->jfrom);
    if (!x->items || !x->res || !x->rows || !x->jfrom) { ex_free(x); return; }
    for (int i = 0; i < d->group_n; i++) {
        const afe_dupe_member *keep = NULL;             /* 这一组要保留的那一份（扫描和 toggle 都保证恰好一份）*/
        for (int k = 0; k < d->group[i].n; k++)
            if (d->group[i].member[k].keep) { keep = &d->group[i].member[k]; break; }
        if (!keep && d->group[i].n > 0) keep = &d->group[i].member[0];   /* 万一一个都没标：留头一份，它自己不清 */
        for (int k = 0; k < d->group[i].n; k++) {
            const afe_dupe_member *m = &d->group[i].member[k];
            if (!m->selected || m->status == AFE_AI_S_DONE || m == keep) continue;
            dupe_item *it = &x->items[x->n++];
            it->group = i;
            it->member = k;
            snprintf(it->path, sizeof it->path, "%s", m->path);
            it->fp = m->fp;
            it->have_fp = m->have_fp;
            snprintf(it->keep_path, sizeof it->keep_path, "%s", keep->path);
            it->keep_fp = keep->fp;
            it->keep_have_fp = keep->have_fp;
        }
    }
    d->state = AFE_DUPE_EXECUTING;
    d->message[0] = 0;
    ai->panel = true;
    afe_job *j = afe_rename_run(a, dupe_ex_work_counted, dupe_ex_done, x, "AI 正在清理重复文件");
    if (!j) {
        d->state = AFE_DUPE_REVIEWING;
        snprintf(ai->err, sizeof ai->err, "起不了后台任务，稍后再试");
        ex_free(x);
        return;
    }
    j->wake_ms = 100;
    ai->dupe_ex_job = j;
}
