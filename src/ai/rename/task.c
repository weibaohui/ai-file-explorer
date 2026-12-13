/*
 * task.c —— 一个改名任务从头到尾
 *
 * 状态怎么走：
 *   CREATED     清单建好了（选中的文件：编号、名字、种类、大小、修改时间；真实的文件夹程序自己拿着）。
 *               面板上先说清楚要发给谁、发什么，用户选好命名策略再点「开始分析」
 *   ANALYZING   后台分批问模型。模型的回答在这一步里只变成「建议」
 *   REVIEWING   建议核对完了，逐条列出来：用户看得见理由，能改新名字、能去掉勾选。
 *               有问题的（名字不合法、撞名、文件变了）不让勾
 *   EXECUTING   用户点了「确认重命名」。后台把勾选的几项再连磁盘核对一遍（发现问题就停下来，
 *               回到 REVIEWING），没问题就先写操作记录，再一项一项地改，不覆盖任何已有的项目
 *   DONE        勾选的都改了
 *   PARTIAL     改了一部分：有几项没成（文件变了、名字被占、叫停了……）
 *   FAILED      没改成任何一项（分析没成、操作记录写不下来、起不了后台任务……）
 *   CANCELLED   分析叫用户停了
 *   RECOVERY    改到一半操作记录写不进去了：后面的没有做，改过的能撤销
 *
 * 两条底线：
 *   1. 模型说的不算数。它给的只有编号和名字；真实的路径、文件的身份、能不能改，都在程序手里。
 *   2. 改盘上的东西永远是「不覆盖」的（afe_op_rename_at），改之前对指纹，改之后对 inode。
 *
 * 线程：工作函数只碰网络、磁盘和自己那份拷贝；任务（afe_ai_task）只在界面线程上改。
 * 用户点「确认」那一刻勾选的几项抄一份交给后台，之后界面上怎么变都影响不到它。
 */
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static uint64_t g_seq;           /* 每建一个任务加一，记在任务的 seq 上 */
long long afe_rename_now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}
/* 还在跑的工作线程有几个。退出的时候 afe_ai_release 先叫停，再等一等（afe_ai_workers_wait）：
 * 改到一半的那一项改完、操作记录跟上了，进程才走。不然名字改了、记录还没写，就对不上了 */
static volatile int g_workers;

void afe_rename_worker_finished(void) {
    __atomic_sub_fetch(&g_workers, 1, __ATOMIC_RELEASE);
}

/* 起一个后台任务，记上「又多了一个在跑的」。起不来就把记上的那个减回去 */
afe_job *afe_rename_run(afe_app *a, afe_job_work work, afe_job_done done, void *user, const char *title) {
    __atomic_add_fetch(&g_workers, 1, __ATOMIC_RELAXED);
    afe_job *j = afe_job_run(a, AFE_JOB_AI, work, done, user, title);
    if (!j) afe_rename_worker_finished();
    return j;
}

void afe_ai_workers_wait(int ms) {
    for (int t = 0; t < ms && __atomic_load_n(&g_workers, __ATOMIC_ACQUIRE) > 0; t += 10) usleep(10000);
}

/* ------------------------------------------------------------------ */
/* 界面上的动作                                                        */
/* ------------------------------------------------------------------ */
int afe_ai_task_selected(const afe_ai_task *t) {
    int n = 0;
    for (int i = 0; t && i < t->op_n; i++) n += t->ops[i].selected != 0;
    return n;
}

void afe_ai_files_free(afe_ai_file *files, int n) {
    if (!files) return;
    for (int i = 0; i < n; i++) free(files[i].image);
    free(files);
}

void afe_ai_task_free(afe_ai_task *t) {
    if (!t) return;
    afe_ai_files_free(t->files, t->n);
    free(t->ops);
    free(t);
}

void afe_ai_task_begin(afe_app *a, afe_pane *p) {
    afe_ai_task_begin_kind(a, p, AFE_AI_TASK_RENAME);
}

void afe_ai_organize_begin(afe_app *a, afe_pane *p) {
    afe_ai_task_begin_kind(a, p, AFE_AI_TASK_ORGANIZE);
}

void afe_ai_task_begin_kind(afe_app *a, afe_pane *p, int kind) {
    afe_ai *ai = a->ai;
    if (!ai || !p) return;
    if (ai->task && ai->task->state == AFE_AI_EXECUTING) {
        afe_note(a, kind == AFE_AI_TASK_ORGANIZE ? "正在整理" : "正在改名字", CUI_TONE_WARNING);
        return;
    }

    /* 选中的项目，按列表里的顺序。文件和文件夹都能改，替身不改。
     * 整理任务不带「选中」的概念：整个文件夹里的东西都算（替身、隐藏的除外）*/
    afe_ai_file *files = calloc(AFE_AI_MAX_FILES, sizeof *files);
    if (!files) return;
    int n = 0, over = 0;
    int total = kind == AFE_AI_TASK_ORGANIZE ? p->dir.count : p->dir.view_count;
    for (int r = 0; r < total; r++) {
        int i = kind == AFE_AI_TASK_ORGANIZE ? r : p->dir.view[r];
        if (i < 0 || i >= p->dir.count) continue;
        if (kind == AFE_AI_TASK_RENAME && (!p->sel.flags || !p->sel.flags[i])) continue;
        const afe_entry *e = &p->dir.items[i];
        if (e->is_link) continue;
        if (kind == AFE_AI_TASK_ORGANIZE && e->is_hidden) continue;
        if (n == AFE_AI_MAX_FILES) { over++; continue; }
        afe_ai_file *f = &files[n];
        snprintf(f->id, sizeof f->id, "f%03d", n + 1);
        snprintf(f->name, sizeof f->name, "%s", afe_entry_name(&p->dir, i));
        f->kind = e->kind;
        f->size = e->size;
        f->mtime = e->mtime;
        n++;
    }
    if (!n) {
        free(files);
        afe_note(a, kind == AFE_AI_TASK_ORGANIZE ? "这个文件夹里没有可整理的项目（替身不算）"
                                                  : "没有能改名的项目（替身不改名）", CUI_TONE_WARNING);
        return;
    }
    if (over) {
        char msg[160];
        snprintf(msg, sizeof msg, "一次最多 %d 项，略过 %d 项", AFE_AI_MAX_FILES, over);
        afe_note(a, msg, CUI_TONE_WARNING);
    }

    /* 上一个任务不要了。它那个后台任务还在跑的话叫停：回来的时候对不上号，自己收掉 */
    afe_job_detach(&ai->job);
    afe_ai_task *t = calloc(1, sizeof *t);
    if (!t) { free(files); return; }
    afe_ai_task_free(ai->task);
    t->seq = ++g_seq;
    snprintf(t->id, sizeof t->id, "t-%lld-%llu", (long long)time(NULL), (unsigned long long)t->seq);
    snprintf(t->root, sizeof t->root, "%s", p->dir.path);
    t->state = AFE_AI_CREATED;
    t->pane_uid = p->uid;
    t->kind = kind;
    t->files = files;
    t->n = n;
    t->strategy = ai->opt_strategy < AFE_AI_STRAT_COUNT ? ai->opt_strategy : AFE_AI_STRAT_PLAIN;
    t->send_text = ai->opt_text;
    t->send_images = ai->opt_images;
    if (!ai->opt_project[0]) snprintf(ai->opt_project, sizeof ai->opt_project, "%s", afe_path_last(t->root));
    snprintf(t->project, sizeof t->project, "%s", ai->opt_project);

    ai->task = t;
    ai->panel = true;
    ai->err[0] = 0;
    ai->scroll = 0;
}

bool afe_ai_task_is_result(int state) {
    return state == AFE_AI_DONE || state == AFE_AI_PARTIAL || state == AFE_AI_RECOVERY;
}

/* 返回可编辑状态，不自动联网或改盘。已执行的结果不能重新提交。 */
void afe_ai_task_retry(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai ? ai->task : NULL;
    if (!t || ai->job) return;
    if (t->state == AFE_AI_FAILED && t->op_n > 0)
        t->state = AFE_AI_REVIEWING;
    else if (t->state == AFE_AI_CANCELLED || t->state == AFE_AI_FAILED ||
             (t->state == AFE_AI_REVIEWING && !t->op_n))
        t->state = AFE_AI_CREATED;
    else
        return;
    t->message[0] = 0;
    ai->err[0] = 0;
}

void afe_ai_task_cancel(afe_app *a) {
    afe_ai *ai = a->ai;
    if (ai && ai->job && ai->task) afe_job_cancel(ai->job);
}

void afe_ai_task_dismiss(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (ai->task && ai->task->state == AFE_AI_EXECUTING) return;    /* 正在改文件的时候不能走 */
    afe_job_detach(&ai->job);
    afe_ai_task_free(ai->task);
    ai->task = NULL;
    ai->err[0] = 0;
    ai->scroll = 0;
}

void afe_ai_task_toggle(afe_app *a, int i, bool on) {
    afe_ai_task *t = a->ai ? a->ai->task : NULL;
    if (!t || t->state != AFE_AI_REVIEWING || i < 0 || i >= t->op_n) return;
    afe_ai_op *op = &t->ops[i];
    if (on && (op->conflict || op->status == AFE_AI_S_DONE)) return;   /* 有问题的、已经改过的不让勾 */
    if (op->selected == on) return;
    op->selected = on;
    t->revision++;
}

void afe_ai_task_select_all(afe_app *a, bool on) {
    afe_ai_task *t = a->ai ? a->ai->task : NULL;
    if (!t || t->state != AFE_AI_REVIEWING) return;
    for (int i = 0; i < t->op_n; i++) {
        afe_ai_op *op = &t->ops[i];
        if (on && (op->conflict || op->status == AFE_AI_S_DONE)) continue;
        op->selected = on;
    }
    t->revision++;
}

void afe_ai_task_edited(afe_app *a, int i, const char *name) {
    afe_ai_task *t = a->ai ? a->ai->task : NULL;
    if (!t || t->state != AFE_AI_REVIEWING || i < 0 || i >= t->op_n || !name) return;
    afe_ai_op *op = &t->ops[i];
    if (!strcmp(op->to, name)) return;
    snprintf(op->to, sizeof op->to, "%s", name);
    if (op->disk == AFE_AI_C_TAKEN) op->disk = AFE_AI_C_NONE;    /* 换了名字，原来「被占用」的结论不算了 */
    afe_ai_plan_validate(t, -1);
    if (!op->conflict && op->status != AFE_AI_S_DONE) op->selected = true;   /* 用户亲手改好的，替他勾上 */
    t->revision++;
}

void afe_ai_task_blur(afe_app *a, int i) {
    afe_ai_task *t = a->ai ? a->ai->task : NULL;
    if (!t || t->state != AFE_AI_REVIEWING || i < 0 || i >= t->op_n) return;
    /* 先在副本上补扩展名，保留原值供 edited 判断这次是否真的有变更。 */
    afe_ai_op draft = t->ops[i];
    afe_ai_op_fix_ext(&draft, t->files[draft.file].kind);
    afe_ai_task_edited(a, i, draft.to);
}

void afe_ai_task_reset(afe_app *a) {
    afe_ai_task *t = a->ai ? a->ai->task : NULL;
    if (!t || t->state != AFE_AI_REVIEWING) return;
    for (int i = 0; i < t->op_n; i++) {
        afe_ai_op *op = &t->ops[i];
        if (op->status == AFE_AI_S_DONE || op->status == AFE_AI_S_UNDONE) continue;
        snprintf(op->to, sizeof op->to, "%s", op->orig_to);
        if (op->disk == AFE_AI_C_TAKEN) op->disk = AFE_AI_C_NONE;
    }
    afe_ai_plan_validate(t, -1);
    for (int i = 0; i < t->op_n; i++) t->ops[i].selected = t->ops[i].conflict == AFE_AI_C_NONE && t->ops[i].status != AFE_AI_S_DONE;
    t->revision++;
    a->ai->err[0] = 0;
}

float afe_ai_task_an_seconds(const afe_ai_task *t) {
    if (!t || t->state != AFE_AI_ANALYZING || !t->an_start_ms) return 0;
    long long ms = afe_rename_now_ms() - t->an_start_ms;
    return ms > 0 ? (float)ms / 1000.0f : 0;
}

float afe_ai_task_ex_seconds(const afe_ai_task *t) {
    if (!t || t->state != AFE_AI_EXECUTING || !t->ex_start_ms) return 0;
    long long ms = afe_rename_now_ms() - t->ex_start_ms;
    return ms > 0 ? (float)ms / 1000.0f : 0;
}
