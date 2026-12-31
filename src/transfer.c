#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "app.h"
#include "conflict.h"
#include "ops.h"
#include "monotonic.h"
#include "test_hooks.h"
#include "alloc.h"
#include <stdint.h>
#include <ctype.h>
#include <strings.h>
#include <sys/stat.h>
#include <errno.h>
#include <pthread.h>

typedef struct {
    afe_fp fp;
    bool present;
} target_identity;

#define TRANSFER_WORKERS 4

enum { TRANSFER_PLAN_NONE = 0, TRANSFER_PLAN_DO, TRANSFER_PLAN_REPLACE, TRANSFER_PLAN_SKIP };

typedef struct {
    int action;
    struct stat expected;         /* 替换：预检时看到的目标，提交前要再核一遍 */
} transfer_plan;

/* 一次粘贴或制作副本：把 src_dir 里的 names 搬到 dst_dir。在后台任务里跑 */
struct afe_transfer {
    afe_app *a;
    bool move;
    uint64_t clip_revision;
    target_identity *targets;
    transfer_plan *plan;
    afe_conflicts conflicts;
    afe_transfer *next;           /* 同时完成的冲突预检排队等待确认 */
    afe_conflict_policy policy;
    char src_dir[AFE_PATH_MAX], dst_dir[AFE_PATH_MAX];
    char **names;  int count;
    char **planned_names;         /* 冲突处理后的目标名；数据阶段用它提交 */
    char **final_names;           /* 搬完后的实际名字（"保留两者"会改名），用来在目标里选中 */
    uint64_t dst_uid, src_uid;    /* 完成后要刷新的页签，0 表示不用 */
    int ok, skipped, failed;      /* 工作线程写 */
    volatile int moved_items;     /* 已经搬完几项：界面线程据此隔一阵刷新一次目标文件夹 */
    int shown;                    /* 以下两个只有界面线程碰 */
    double last_refresh;
    char error[512];
    pthread_mutex_t error_lock;
};

/* ------------------------------------------------------------------ */
/* 文件剪贴板：拷贝、剪切、粘贴、制作副本                              */
/* ------------------------------------------------------------------ */

static int name_byte(const afe_name_set *set, unsigned char value) {
    return set->caseless ? tolower(value) : value;
}

static size_t afe_name_set_hash(const afe_name_set *set, const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) { h ^= (unsigned char)name_byte(set, *s); h *= 1099511628211ull; }
    return (size_t)h & (set->cap - 1);
}

static bool afe_name_set_equal(const afe_name_set *set, const char *a, const char *b) {
    return set->caseless ? strcasecmp(a, b) == 0 : strcmp(a, b) == 0;
}

static bool afe_name_set_has(const afe_name_set *set, const char *name) {
    if (!set || !set->slots) return false;
    for (size_t i = afe_name_set_hash(set, name);; i = (i + 1) & (set->cap - 1)) {
        if (!set->slots[i]) return false;
        if (afe_name_set_equal(set, set->slots[i], name)) return true;
    }
}

static void afe_name_set_add(afe_name_set *set, const char *name) {
    if (!set || !set->slots) return;
    size_t i = afe_name_set_hash(set, name);
    while (set->slots[i] && !afe_name_set_equal(set, set->slots[i], name)) i = (i + 1) & (set->cap - 1);
    if (!set->slots[i]) set->slots[i] = name;
}

static void afe_name_set_init(afe_name_set *set, int count) {
    size_t cap = 8;
    size_t need = (size_t)count * 2 + 1;
    while (cap < need) cap <<= 1;
    set->cap = cap;
    set->slots = xmalloc(cap * sizeof *set->slots);
    memset(set->slots, 0, cap * sizeof *set->slots);
}

static void afe_name_set_free(afe_name_set *set) {
    if (!set || !set->slots) return;
    free(set->slots);
    set->slots = NULL;
    set->cap = 0;
}

void afe_clip_clear(afe_app *a) {
    afe_name_set_free(&a->transfers.clip.cut_names);
    for (int i = 0; i < a->transfers.clip.count; i++) free(a->transfers.clip.names[i]);
    free(a->transfers.clip.names);
    a->transfers.clip_revision++;
    memset(&a->transfers.clip, 0, sizeof a->transfers.clip);
}

static bool clip_can_paste(const afe_app *a) { return a->transfers.clip.valid && a->transfers.clip.count > 0; }

void afe_clip_copy(afe_app *a, bool cut) {
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    afe_clip_clear(a);
    a->transfers.clip.valid = true;
    a->transfers.clip.cut = cut;
    snprintf(a->transfers.clip.dir, sizeof a->transfers.clip.dir, "%s", p->dir.path);
    a->transfers.clip.names = xmalloc((size_t)p->sel.count * sizeof *a->transfers.clip.names);
    /* 按视图里的顺序收（排好序的），之后列给用户看时不会是磁盘上的乱序 */
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (p->sel.flags[i]) a->transfers.clip.names[a->transfers.clip.count++] = xstrdup(afe_entry_name(&p->dir, i));
    }
    afe_clip *clip = &a->transfers.clip;
    if (cut && clip->count >= 16) {
        afe_name_set_init(&clip->cut_names, clip->count);
        for (int i = 0; i < clip->count; i++) afe_name_set_add(&clip->cut_names, clip->names[i]);
    }
    char msg[96];
    snprintf(msg, sizeof msg, cut ? "已剪切 %d 项，粘贴后会从原处移走" : "已拷贝 %d 项", p->sel.count);
    afe_note(a, msg, CUI_TONE_NEUTRAL);
}

bool afe_clip_cut_item(const afe_app *a, const afe_pane *p, const char *name) {
    if (!a->transfers.clip.valid || !a->transfers.clip.cut || strcmp(a->transfers.clip.dir, p->dir.path)) return false;
    if (a->transfers.clip.cut_names.slots) return afe_name_set_has(&a->transfers.clip.cut_names, name);
    for (int i = 0; i < a->transfers.clip.count; i++) if (!strcmp(a->transfers.clip.names[i], name)) return true;
    return false;
}

static void transfer_free(afe_transfer *t);
static afe_transfer *transfer_alloc(afe_app *a, const char *src_dir, const afe_pane *dst, bool move, int count) {
    afe_transfer *t = xmalloc(sizeof *t);
    memset(t, 0, sizeof *t);
    t->a = a;
    t->move = move;
    t->clip_revision = a->transfers.clip_revision;
    snprintf(t->src_dir, sizeof t->src_dir, "%s", src_dir);
    snprintf(t->dst_dir, sizeof t->dst_dir, "%s", dst->dir.path);
    t->count = count;
    t->names = xmalloc((size_t)count * sizeof *t->names);
    memset(t->names, 0, (size_t)count * sizeof *t->names);
    t->planned_names = xmalloc((size_t)count * sizeof *t->planned_names);
    memset(t->planned_names, 0, (size_t)count * sizeof *t->planned_names);
    t->final_names = xmalloc((size_t)count * sizeof *t->final_names);
    memset(t->final_names, 0, (size_t)count * sizeof *t->final_names);
    t->dst_uid = dst->uid;
    const afe_pane *src = !strcmp(dst->dir.path, src_dir) ? dst : afe_pane_by_path(a, src_dir);
    if (src) t->src_uid = src->uid;
    pthread_mutex_init(&t->error_lock, NULL);
    return t;
}

static void transfer_free(afe_transfer *t) {
    for (int i = 0; i < t->count; i++) {
        free(t->names[i]);
        free(t->planned_names[i]);
        free(t->final_names[i]);
    }
    free(t->names);
    free(t->planned_names);
    free(t->final_names);
    free(t->targets);
    free(t->plan);
    pthread_mutex_destroy(&t->error_lock);
    free(t);
}


/* 预检和写入分别在后台执行。弹窗只展示这次预检的快照。 */
static void check_work(afe_job *j) {
    afe_transfer *t = j->user;
    afe_conflicts *c = &t->conflicts;
    c->move = t->move;
    c->destination = t->dst_dir;
    t->targets = calloc((size_t)t->count, sizeof *t->targets);
    if (!t->targets) {
        snprintf(t->error, sizeof t->error, "内存不足，无法检查同名项目");
        return;
    }
    for (int i = 0; i < t->count; i++) {
        if (!afe_job_pause_point(j)) break;
        char dst[AFE_PATH_MAX];
        struct stat st;
        afe_path_join(dst, sizeof dst, t->dst_dir, t->names[i]);
        if (lstat(dst, &st) != 0) {
            if (errno == ENOENT) continue;
            snprintf(t->error, sizeof t->error, "无法检查目标文件：%s", strerror(errno));
            return;
        }
        afe_fp_of(&st, &t->targets[i].fp);
        t->targets[i].present = true;
        c->count++;
        if (c->shown < (int)(sizeof c->examples / sizeof c->examples[0]))
            c->examples[c->shown++] = t->names[i];
    }
}

/* 只允许替换预检时见过的目标，不能把源本身移到废纸篓。 */
static bool can_replace(const afe_transfer *t, int i, const char *src, const char *dst, struct stat *expected) {
    const target_identity *old = &t->targets[i];
    struct stat from, to;
    if (!old->present || lstat(src, &from) || lstat(dst, &to)) return false;
    *expected = to;
    afe_fp now;
    afe_fp_of(&to, &now);
    return afe_fp_same(&old->fp, &now) && (from.st_dev != to.st_dev || from.st_ino != to.st_ino);
}

static bool name_is_reserved(void *ctx, const char *name) {
    return afe_name_set_has(ctx, name);
}

static void transfer_note_error(afe_transfer *t, const char *text) {
    pthread_mutex_lock(&t->error_lock);
    if (!t->error[0]) snprintf(t->error, sizeof t->error, "%s", text);
    pthread_mutex_unlock(&t->error_lock);
}

/* 遍历和元数据阶段：统计总量、排好每一项的目标名和替换条件。数据阶段再按这份清单并行跑。 */
static void transfer_prepare(afe_transfer *t, afe_job *j, uint64_t *bytes, int *items) {
    char src[AFE_PATH_MAX], dst[AFE_PATH_MAX], name[AFE_PATH_MAX];
    bool cross = t->move && !afe_op_same_volume(t->src_dir, t->dst_dir);
    bool same_move = t->move && !cross;
    afe_name_set reserved = {0};
    if (t->policy == AFE_CONFLICT_KEEP_BOTH) {
#if defined(_PC_CASE_SENSITIVE)
        reserved.caseless = pathconf(t->dst_dir, _PC_CASE_SENSITIVE) == 0;
#endif
        afe_name_set_init(&reserved, t->count);
    }
    t->plan = xmalloc((size_t)t->count * sizeof *t->plan);
    memset(t->plan, 0, (size_t)t->count * sizeof *t->plan);

    for (int i = 0; i < t->count; i++) {
        if (!afe_job_pause_point(j)) break;
        transfer_plan *p = &t->plan[i];
        if (!afe_path_join_checked(src, sizeof src, t->src_dir, t->names[i])) {
            p->action = TRANSFER_PLAN_SKIP;
            t->failed++;
            transfer_note_error(t, "路径过长");
            continue;
        }
        snprintf(name, sizeof name, "%s", t->names[i]);
        if (!afe_path_join_checked(dst, sizeof dst, t->dst_dir, name)) {
            p->action = TRANSFER_PLAN_SKIP;
            t->failed++;
            transfer_note_error(t, "路径过长");
            continue;
        }

        if (afe_op_exists(dst)) {
            if (t->policy == AFE_CONFLICT_SKIP) {
                p->action = TRANSFER_PLAN_SKIP;
                t->skipped++;
                continue;
            }
            if (t->policy == AFE_CONFLICT_REPLACE) {
                if (!can_replace(t, i, src, dst, &p->expected)) {
                    p->action = TRANSFER_PLAN_SKIP;
                    t->failed++;
                    transfer_note_error(t, "目标已变化或与源相同，未替换");
                    continue;
                }
                p->action = TRANSFER_PLAN_REPLACE;
            }
        }
        if (t->policy == AFE_CONFLICT_KEEP_BOTH) {
            /* 目标里没有同名也要避开本趟已经准备好的名字。 */
            if (!afe_op_unique_name_ex(t->dst_dir, t->names[i], name_is_reserved, &reserved,
                                       name, sizeof name)) {
                p->action = TRANSFER_PLAN_SKIP;
                t->failed++;
                transfer_note_error(t, "找不到可用的新名字");
                continue;
            }
            p->action = TRANSFER_PLAN_DO;
        }
        if (p->action == TRANSFER_PLAN_NONE) p->action = TRANSFER_PLAN_DO;
        free(t->planned_names[i]);
        t->planned_names[i] = xstrdup(name);
        afe_name_set_add(&reserved, t->planned_names[i]);
        if (same_move) (*items)++;
        else afe_op_measure(src, j, bytes, items, NULL, 0);
    }
    afe_job_set_total(j, same_move ? 0 : *bytes, cross ? *items * 2 : *items);
    afe_name_set_free(&reserved);
}

typedef struct {
    afe_transfer *t;
    afe_job *j;
} transfer_worker_ctx;

static void transfer_one(void *arg, int i) {
    transfer_worker_ctx *w = arg;
    afe_transfer *t = w->t;
    if (!afe_job_pause_point(w->j)) return;
    transfer_plan *p = &t->plan[i];
    if (p->action == TRANSFER_PLAN_NONE || p->action == TRANSFER_PLAN_SKIP) return;

    char src[AFE_PATH_MAX], dst[AFE_PATH_MAX], err[512] = "";
    if (!afe_path_join_checked(src, sizeof src, t->src_dir, t->names[i]) ||
        !afe_path_join_checked(dst, sizeof dst, t->dst_dir, t->planned_names[i])) {
        __atomic_add_fetch(&t->failed, 1, __ATOMIC_RELAXED);
        transfer_note_error(t, "路径过长");
        return;
    }
    if (p->action == TRANSFER_PLAN_DO && t->policy == AFE_CONFLICT_SKIP && afe_op_exists(dst)) {
        __atomic_add_fetch(&t->skipped, 1, __ATOMIC_RELAXED);
        afe_job_add(w->j, 0, 1);
        return;
    }

    bool ok = p->action == TRANSFER_PLAN_REPLACE
              ? afe_op_replace(src, dst, t->move, &p->expected, w->j, err, sizeof err)
              : t->move ? afe_op_move(src, dst, w->j, err, sizeof err)
                        : afe_op_copy(src, dst, w->j, err, sizeof err);
    if (!ok) {
        if (afe_job_cancelled(w->j)) return;
        __atomic_add_fetch(&t->failed, 1, __ATOMIC_RELAXED);
        transfer_note_error(t, err[0] ? err : "操作没有完成");
        return;
    }
    __atomic_add_fetch(&t->ok, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&t->moved_items, 1, __ATOMIC_RELAXED);
    free(t->final_names[i]);
    t->final_names[i] = xstrdup(t->planned_names[i]);
}

static void transfer_work(afe_job *j) {
    afe_transfer *t = j->user;
    double task_t0 = afe_diagnostics() ? afe_now_ms() : 0;

    uint64_t bytes = 0;
    int items = 0;
    transfer_prepare(t, j, &bytes, &items);
    if (afe_job_pause_point(j)) {
        transfer_worker_ctx w = { t, j };
        int workers = t->count < TRANSFER_WORKERS ? t->count : TRANSFER_WORKERS;
        if (workers < 1) workers = 1;
        afe_parallel_for(workers, t->count, transfer_one, &w);
    }
    if (task_t0)
        afe_diag_batch(t->move ? (t->move && !afe_op_same_volume(t->src_dir, t->dst_dir)
                                 ? "move_cross_volume" : "move") : "copy",
                       j->started_at - j->queued_at, afe_now_ms() - task_t0,
                       t->ok, bytes, afe_job_cancelled(j));
}

static void transfer_launch(afe_app *a, afe_transfer *t);
static void transfer_done(afe_job *j) {
    afe_transfer *t = j->user;
    afe_app *a = t->a;
    afe_job_read(j, NULL, NULL, NULL, &a->test.transfer_total_items, NULL);
    /* 刷新目标，把搬过去的项目选上（"保留两者"改过名，所以用的是搬完的实际名字）*/
    afe_pane *dst = afe_pane_by_uid(a, t->dst_uid);
    if (dst && !strcmp(dst->dir.path, t->dst_dir)) {
        afe_name_list sel;
        memset(&sel, 0, sizeof sel);
        for (int i = 0; i < t->count; i++) if (t->final_names[i]) afe_names_add(&sel, t->final_names[i]);
        sel.last_row = 0;
        if (sel.count) sel.cursor = xstrdup(sel.names[0]);
        afe_pane_reload(a, dst, sel.count ? &sel : NULL);
    }
    /* 是移动的话，源文件夹也变了 */
    afe_pane *src = afe_pane_by_uid(a, t->src_uid);
    if (t->move && src && !strcmp(src->dir.path, t->src_dir)) afe_pane_reload_uid(a, t->src_uid);

    char msg[640];
    if (afe_job_cancelled(j))
        snprintf(msg, sizeof msg, "已取消：处理了 %d / %d 项", t->ok + t->skipped, t->count);
    else if (t->failed)
        snprintf(msg, sizeof msg, "%d 项没能%s：%s", t->failed, t->move ? "移动" : "拷贝", t->error);
    else {
        char skipped[64] = "";
        if (t->skipped) snprintf(skipped, sizeof skipped, "，跳过了 %d 项同名的", t->skipped);
        snprintf(msg, sizeof msg, "已%s %d 项%s", t->move ? "移动" : "拷贝", t->ok, skipped);
    }
    afe_note(a, msg, t->failed ? CUI_TONE_DANGER : afe_job_cancelled(j) ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
    if (t->failed) afe_job_fail(j);

    transfer_free(t);
}


static void transfer_launch(afe_app *a, afe_transfer *t) {
    char title[96];
    snprintf(title, sizeof title, "正在%s %d 项", t->move ? "移动" : "拷贝", t->count);
    afe_job *job = afe_job_run(a, AFE_JOB_TRANSFER, transfer_work, transfer_done, t, title);
    if (!job) {
        transfer_free(t);
        afe_note(a, "无法启动传输，请稍后重试", CUI_TONE_DANGER);
        return;
    }
    char detail[192];
    snprintf(detail, sizeof detail, "%s：%s", t->move ? "移动到" : "拷贝到", t->dst_dir);
    afe_job_set_detail(job, detail);
    if (t->move && t->clip_revision == a->transfers.clip_revision) afe_clip_clear(a);
}

static void check_done(afe_job *j) {
    afe_transfer *t = j->user;
    afe_app *a = t->a;
    if (afe_job_cancelled(j) || t->error[0]) {
        if (t->error[0]) afe_note(a, t->error, CUI_TONE_DANGER);
        else afe_note(a, "已取消粘贴", CUI_TONE_NEUTRAL);
        transfer_free(t);
    } else if (t->conflicts.count) {
        afe_transfer **tail = &a->transfers.pending;
        while (*tail) tail = &(*tail)->next;
        *tail = t;
    } else {
        if (afe_test_scenario_active() && !strcmp(a->test.bench_transfer.dst_dir, t->dst_dir))
            a->test.bench_transfer.done = 1;
        transfer_launch(a, t);
    }
}

const afe_conflicts *afe_paste_conflicts(const afe_app *a) {
    return a->transfers.pending ? &a->transfers.pending->conflicts : NULL;
}

void afe_paste_to(afe_app *a, const char *dst_dir) {
    if (!clip_can_paste(a) || (a->transfers.clip.cut && !strcmp(a->transfers.clip.dir, dst_dir))) return;
    if (a->transfers.clip.cut) {
        const afe_job *j = NULL;
        while ((j = afe_jobs_next(a, AFE_JOB_PREFLIGHT, j)))
            if (((afe_transfer *)j->user)->clip_revision == a->transfers.clip_revision) return;
        for (afe_transfer *q = a->transfers.pending; q; q = q->next)
            if (q->clip_revision == a->transfers.clip_revision) return;
    }
    if (afe_test_scenario_active()) {
        snprintf(a->test.bench_transfer.src_dir, sizeof a->test.bench_transfer.src_dir, "%s", a->transfers.clip.dir);
        snprintf(a->test.bench_transfer.dst_dir, sizeof a->test.bench_transfer.dst_dir, "%s", dst_dir);
        a->test.bench_transfer.done = 0;
    }
    afe_pane *active = afe_active(a);
    afe_pane *dst = active && !strcmp(active->dir.path, dst_dir)
                    ? active : afe_pane_by_path(a, dst_dir);
    afe_pane fake;
    if (!dst) {
        memset(&fake, 0, sizeof fake);
        snprintf(fake.dir.path, sizeof fake.dir.path, "%s", dst_dir);
        fake.uid = 0;
        dst = &fake;
    }
    afe_transfer *t = transfer_alloc(a, a->transfers.clip.dir, dst, a->transfers.clip.cut, a->transfers.clip.count);
    for (int i = 0; i < t->count; i++) t->names[i] = xstrdup(a->transfers.clip.names[i]);
    afe_job *job = afe_job_run(a, AFE_JOB_PREFLIGHT, check_work, check_done, t, "正在检查同名项目");
    if (!job) {
        transfer_free(t);
        afe_note(a, "无法检查同名项目，请稍后重试", CUI_TONE_DANGER);
        return;
    }
    char detail[192];
    snprintf(detail, sizeof detail, "检查同名：%s", t->dst_dir);
    afe_job_set_detail(job, detail);
}

void afe_paste(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (!clip_can_paste(a)) {
        afe_note(a, "没有可粘贴的项目（先按 " K_CMD "C 拷贝或 " K_CMD "X 剪切）", CUI_TONE_WARNING);
        return;
    }
    if (a->transfers.clip.cut && !strcmp(a->transfers.clip.dir, p->dir.path)) {
        afe_note(a, "要移动的项目已经在这个文件夹里了", CUI_TONE_WARNING);
        return;
    }
    afe_paste_to(a, p->dir.path);
}

void afe_paste_resolve(afe_app *a, afe_conflict_policy policy) {
    a->dialogs.conflict = false;
    afe_transfer *t = a->transfers.pending;
    if (!t) return;
    a->transfers.pending = t->next;
    t->next = NULL;
    if (policy == AFE_CONFLICT_ASK) { transfer_free(t); return; }   /* 取消 */
    t->policy = policy;
    transfer_launch(a, t);
}

void afe_bench_transfer_clear(afe_app *a) {
    a->test.bench_transfer.src_dir[0] = a->test.bench_transfer.dst_dir[0] = 0;
    a->test.bench_transfer.done = 0;
}

void afe_duplicate(afe_app *a) {
    if (!afe_directory_ready(a)) return;
    afe_pane *p = afe_active(a);
    if (p->sel.count < 1) { afe_note(a, "没有选中任何项目", CUI_TONE_WARNING); return; }
    afe_name_list l;
    afe_selection_capture(&l, p);
    afe_transfer *t = transfer_alloc(a, p->dir.path, p, false, l.count);
    for (int i = 0; i < l.count; i++) t->names[i] = l.names[i];     /* 名字的所有权交给任务 */
    free(l.names);
    free(l.cursor);
    t->policy = AFE_CONFLICT_KEEP_BOTH;      /* 副本永远不改原名的东西 */
    transfer_launch(a, t);
}

/* 搬运还在跑的时候隔一阵刷新一次目标文件夹：文件一个个出现，而不是最后一起冒出来 */
void afe_transfers_tick(cui_ctx *ui, afe_app *a) {
    if (a->transfers.pending && !afe_any_dialog(a) && !a->filter.open)
        a->dialogs.conflict = true;
    double now = cui_time(ui);
    const afe_job *j = NULL;
    while ((j = afe_jobs_next(a, AFE_JOB_TRANSFER, j))) {
        afe_transfer *t = j->user;
        int moved = __atomic_load_n(&t->moved_items, __ATOMIC_RELAXED);
        if (moved == t->shown || now - t->last_refresh < 0.5) continue;
        t->shown = moved;
        t->last_refresh = now;
        afe_pane *dst = afe_pane_by_uid(a, t->dst_uid);
        if (dst && !strcmp(dst->dir.path, t->dst_dir)) afe_pane_reload_uid(a, t->dst_uid);
    }
}

void afe_transfers_release(afe_app *a) {
    while (a->transfers.pending) afe_paste_resolve(a, AFE_CONFLICT_ASK);
    afe_clip_clear(a);
}
