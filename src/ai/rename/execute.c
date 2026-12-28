#include "internal.h"
#include "../../ops.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

int afe_ai_test_delay_ms = 0;    /* 自测用，见 ai_internal.h */
/* ------------------------------------------------------------------ */
/* 执行、撤销                                                          */
/* ------------------------------------------------------------------ */
/* 批下来的一项：下标加上当时的那两个名字。后台只认这一份 */
typedef struct afe_ai_item {
    int op;
    int action;                  /* AFE_AI_A_* */
    int status;                  /* 撤销的时候：这一项改完以后的状态（只把「改好了」的改回去）*/
    char from[AFE_NAME_MAX], to[AFE_NAME_MAX], reason[AFE_AI_REASON_MAX];
    char target_dir[AFE_NAME_MAX];   /* move：挪进去的那个文件夹（一层名字）*/
    afe_ai_fp fp;  bool have_fp;
    dev_t mk_dev;  ino_t mk_ino;     /* mkdir 建成的那一个的身份：撤销收掉它以前核对一下 */
    bool have_mk;
} afe_ai_item;

typedef struct afe_ai_ex {
    afe_app *a;
    uint64_t task_seq;
    bool undo;
    int revision;                 /* 批下来的是第几版方案 */
    char id[48], root[AFE_PATH_MAX];
    afe_ai_item *plan;  int n;    /* 按原执行顺序排；撤销时从后往前做 */
    afe_ai_opres *res;  int res_n;   /* 结果按方案里的下标存 */
    int *conflict;  char (*why)[128];   /* 动手以前核对时新查出来的问题 */
    volatile int done;
    int ok, failed, skipped, review, recovery, stopped;
    int final_undo_failed;               /* 撤销收尾时全部项的最终计数（含上一轮留下的 undo_failed） */
    int uncertain;                       /* 有一项已动盘但状态不确定：停止余下操作，要求人工恢复 */
    int unsealed;
    char unsealed_reason[256];
    char error[256];
    char journal[AFE_PATH_MAX];
} afe_ai_ex;

static void ex_free(afe_ai_ex *x) {
    if (!x) return;
    free(x->plan);
    free(x->res);
    free(x->conflict);
    free(x->why);
    free(x);
}

static void res_set(afe_ai_ex *x, int i, int status, const char *msg) {
    x->res[i].status = status;
    snprintf(x->res[i].error, sizeof x->res[i].error, "%s", msg ? msg : "");
}

/* 把这一趟的现状写成操作记录 */
static bool journal_write(afe_ai_ex *x, const char *state) {
    /* 自测只让收尾写失败：前面的「操作先行」仍按真路径走，专门盯最后的失败要不要报出来 */
    if ((!strcmp(state, "partial") || !strcmp(state, "done")) && getenv("AFE_SELFTEST") &&
        getenv("AFE_TEST_AI_FAIL_FINAL_SAVE")) {
        snprintf(x->error, sizeof x->error, "自测注入的收尾失败");
        return false;
    }
    /* 行数按这一趟实际的条数来。整理方案能有「项数 + 建的文件夹数」条，比一次能选的项数多；
     * 定长的行数组会把多出来的悄悄漏掉——记不全的操作记录等于没有 */
    afe_ai_row *rows = calloc((size_t)x->n + 1, sizeof *rows);
    if (!rows) { snprintf(x->error, sizeof x->error, "内存不够，写不出操作记录"); return false; }
    for (int i = 0; i < x->n; i++) {
        rows[i].from = x->plan[i].from;
        rows[i].to = x->plan[i].to;
        rows[i].action = x->plan[i].action;
        rows[i].reason = x->plan[i].reason;
        rows[i].fp = x->plan[i].fp;
        rows[i].have_fp = x->plan[i].have_fp;
        rows[i].have_mk = x->plan[i].have_mk;
        rows[i].mk_dev = x->plan[i].mk_dev;
        rows[i].mk_ino = x->plan[i].mk_ino;
        /* 还没轮到的那几项：改名的时候是「待办」，撤销的时候还是上一次做完时的样子 */
        rows[i].status = x->res[i].status >= 0 ? x->res[i].status : (x->undo ? x->plan[i].status : AFE_AI_S_PENDING);
        rows[i].error = x->res[i].error;
    }
    bool ok = afe_ai_journal_save(x->id, x->root, state, rows, x->n, x->journal, sizeof x->journal,
                                  x->error, sizeof x->error);
    free(rows);
    return ok;
}

/* 挪进去的那个文件夹现在能不能往里挪：得还是这个文件夹里的一个真文件夹。不能是替身（按完整路径挪会
 * 跟着替身走到别处去），也不能在别的卷上（挂载点：那样的「挪」其实是先拷贝再删源，挪完对不上身份、也没法撤销）。
 * 能挪返回 NULL，不能返回一句话。allow_missing：它还没有也算行（这一趟里排在前面的 mkdir 会先把它建好）*/
static const char *move_target_why(int dfd, dev_t root_dev, const char *dir, bool allow_missing,
                                   struct stat *out) {
    struct stat sd;
    if (fstatat(dfd, dir, &sd, AT_SYMLINK_NOFOLLOW) != 0)
        return allow_missing ? NULL : "要挪进去的文件夹不存在（要建它的那一条没勾上，或者它被删了）";
    if (S_ISLNK(sd.st_mode)) return "目标文件夹变成了替身：不往替身里挪";
    if (!S_ISDIR(sd.st_mode)) return "目标文件夹已经不是文件夹了";
    if (sd.st_dev != root_dev) return "目标文件夹在别的卷上：不挪";
    if (out) *out = sd;
    return NULL;
}

static void exec_rows(afe_job *j, afe_ai_ex *x, int dfd) {
    /* 动手以前把批下来的这几项再连磁盘核对一遍。有问题的这一趟什么都不改，回去给用户再看一眼 */
    struct stat rs;
    dev_t root_dev = fstat(dfd, &rs) == 0 ? rs.st_dev : 0;
    int bad = 0;
    for (int i = 0; i < x->n; i++) {
        afe_ai_item *it = &x->plan[i];
        bool planned = false;              /* 目标文件夹是这一趟里要建的：还没有不算问题 */
        if (it->action == AFE_AI_A_MOVE)
            for (int k = 0; k < x->n && !planned; k++)
                planned = x->plan[k].action == AFE_AI_A_MKDIR && !strcmp(x->plan[k].to, it->target_dir);
        const char *why = "";
        int c = afe_ai_disk_check(dfd, it->action, it->from, it->to, it->target_dir, planned,
                                  &it->fp, it->have_fp, true, &why);
        if (c) {
            x->conflict[i] = c;
            snprintf(x->why[i], sizeof x->why[i], "%s", why);
            bad++;
        }
    }
    if (bad) { x->review = 1; return; }

    /* 先写操作记录：写不下来就一个文件都不动 */
    if (!journal_write(x, "executing")) {
        char e[200];
        snprintf(e, sizeof e, "操作记录写不下来，没有改任何文件（%.120s）", x->error);
        for (int i = 0; i < x->n; i++) res_set(x, i, AFE_AI_S_FAILED, e);
        x->failed = x->n;
        snprintf(x->error, sizeof x->error, "%s", e);
        return;
    }

    for (int i = 0; i < x->n; i++) {
        afe_ai_item *it = &x->plan[i];
        struct stat st, st2;
        afe_ai_fp now;
        char e[128] = "";
        int status = AFE_AI_S_DONE;
        if (i > 0 && afe_ai_test_delay_ms > 0) {          /* 自测：把改名拖慢，好在中途叫停 */
            for (int ms = 0; ms < afe_ai_test_delay_ms && !afe_job_cancelled(j); ms += 10) usleep(10000);
        }
        if (afe_job_cancelled(j)) { status = AFE_AI_S_SKIPPED; snprintf(e, sizeof e, "叫停了"); x->stopped = 1; }
        else if (it->action == AFE_AI_A_MKDIR) {
            /* mkdir 本来就不覆盖：已存在就失败，和别的一样不会盖掉盘上的东西 */
            if (!afe_op_mkdir(x->root, it->to, e, sizeof e)) {
                status = AFE_AI_S_FAILED;
            } else if (fstatat(dfd, it->to, &st2, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st2.st_mode)) {
                status = AFE_AI_S_FAILED;
                snprintf(e, sizeof e, "建完以后核对不上");
                x->recovery = 1;
            } else {
                it->mk_dev = st2.st_dev;                 /* 记下建成的是哪一个：撤销时位置上被换了别的就不收 */
                it->mk_ino = st2.st_ino;
                it->have_mk = true;
            }
        } else if (it->action == AFE_AI_A_MOVE) {
            if (fstatat(dfd, it->from, &st, AT_SYMLINK_NOFOLLOW) != 0 || !afe_ai_rename_stat_ok(&st)) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "不在了");
            } else {
                afe_ai_fp_of(&st, &now);
                if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
                    status = AFE_AI_S_SKIPPED;
                    snprintf(e, sizeof e, "分析之后变过了");
                } else {
                    /* 临挪再看一眼目标文件夹：核对到动手的这点工夫里，它可能被换成了替身、或变成了挂载点 */
                    struct stat target_st;
                    const char *w = move_target_why(dfd, root_dev, it->target_dir, false, &target_st);
                    char dir[AFE_NAME_MAX], tname[AFE_NAME_MAX];
                    char e2[128] = "";
                    if (w) {
                        status = AFE_AI_S_SKIPPED;
                        snprintf(e, sizeof e, "%s", w);
                    } else if (!afe_ai_split_move_to(it->to, dir, sizeof dir, tname, sizeof tname) ||
                               strcmp(dir, it->target_dir) != 0) {
                        status = AFE_AI_S_SKIPPED;
                        snprintf(e, sizeof e, "目标路径不合法");
                    } else {
                        int dirfd = afe_op_open_dir_at(dfd, dir);
                        struct stat ds;
                        if (dirfd < 0 || fstat(dirfd, &ds) != 0 ||
                            ds.st_dev != target_st.st_dev || ds.st_ino != target_st.st_ino) {
                            status = AFE_AI_S_SKIPPED;
                            snprintf(e, sizeof e, "目标文件夹在核对以后被换掉了");
                        } else {
                            afe_op_result r = afe_op_rename_verified_at(dfd, it->from, dirfd, tname,
                                                                        &st, e2, sizeof e2);
                            /* 按打开后的目录 fd 挪进去：不跟着核对以后才换进来的替身走，也不覆盖同名目标 */
                            status = r == AFE_OP_OK ? AFE_AI_S_DONE : AFE_AI_S_FAILED;
                            snprintf(e, sizeof e, "%s", e2);
                            if (r == AFE_OP_UNCERTAIN) { x->uncertain = 1; x->recovery = 1; }
                        }
                        if (dirfd >= 0) close(dirfd);
                    }
                }
            }
        } else if (fstatat(dfd, it->from, &st, AT_SYMLINK_NOFOLLOW) != 0 || !afe_ai_rename_stat_ok(&st)) {
            status = AFE_AI_S_SKIPPED;
            snprintf(e, sizeof e, "不在了");
        } else {
            afe_ai_fp_of(&st, &now);
            if (it->have_fp && !afe_ai_fp_matches(&st, &it->fp)) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "分析之后变过了");
            } else {
                afe_op_result r = afe_op_rename_verified_at(dfd, it->from, dfd, it->to, &st, e, sizeof e);
                status = r == AFE_OP_OK ? AFE_AI_S_DONE : AFE_AI_S_FAILED;
                if (r == AFE_OP_UNCERTAIN) {
                    x->uncertain = 1;
                    x->recovery = 1;
                } else if (r == AFE_OP_OK &&
                           (fstatat(dfd, it->to, &st2, AT_SYMLINK_NOFOLLOW) != 0 ||
                            st2.st_dev != st.st_dev || st2.st_ino != st.st_ino)) {
                    status = AFE_AI_S_FAILED;
                    snprintf(e, sizeof e, "改完以后核对不上");
                    x->recovery = 1;
                }
            }
        }
        res_set(x, i, status, e);
        if (status == AFE_AI_S_DONE) x->ok++;
        else if (status == AFE_AI_S_FAILED) x->failed++;
        else x->skipped++;
        x->done++;
        afe_job_add(j, 0, 1);
        if (status == AFE_AI_S_SKIPPED) continue;
        bool stopping = x->recovery || x->uncertain;
        if (stopping) {
            for (int k = i + 1; k < x->n; k++) { res_set(x, k, AFE_AI_S_SKIPPED, "前面的停了，没有做"); x->skipped++; }
        }
        bool journaled = journal_write(x, "executing");
        if (stopping || !journaled) {
            /* 磁盘状态不确定，或者操作记录跟不上实际进度：立刻停手，剩下的都不做 */
            x->recovery = 1;
            char reason[240];
            if (stopping) {
                const char *why = e[0] ? e : (x->uncertain ? "状态不确定，需要人工恢复" : "改到一半核对不上，需要人工恢复");
                if (journaled)
                    snprintf(reason, sizeof reason, "%.220s", why);
                else
                    snprintf(reason, sizeof reason, "%.150s；操作记录也没写进去（%.40s）", why, x->error);
            } else {
                snprintf(reason, sizeof reason, "改到一半，操作记录写不进去了：%.160s", x->error);
            }
            snprintf(x->error, sizeof x->error, "%s", reason);
            if (!stopping) {
                for (int k = i + 1; k < x->n; k++) { res_set(x, k, AFE_AI_S_SKIPPED, "前面的停了，没有做"); x->skipped++; }
            }
            break;
        }
    }
    if (!x->recovery && !journal_write(x, (x->failed || x->skipped) ? "partial" : "done")) {
        x->unsealed = 1;
        snprintf(x->unsealed_reason, sizeof x->unsealed_reason, "操作记录没有收尾（%.160s）", x->error);
    }
}

/* 撤销前写不下日志就保留原结果；已动盘后写失败，不能再推进或冒充已收尾。 */
static bool undo_checkpoint(afe_ai_ex *x, const char *state, const char *stage) {
    const char *fault = getenv("AFE_SELFTEST") ? getenv("AFE_TEST_UNDO_FAIL") : NULL;
    if (fault && !strcmp(fault, stage))
        snprintf(x->error, sizeof x->error, "自测注入的写入失败");
    else if (journal_write(x, state)) return true;
    x->unsealed = 1;
    snprintf(x->unsealed_reason, sizeof x->unsealed_reason,
             "操作记录写入失败（%.160s）", x->error);
    return false;
}

static void undo_rows(afe_job *j, afe_ai_ex *x, int dfd) {
    if (!undo_checkpoint(x, "undoing", "start")) return;
    struct stat rs;
    dev_t root_dev = fstat(dfd, &rs) == 0 ? rs.st_dev : 0;
    char uncertain_why[256] = "";
    for (int i = x->n - 1; i >= 0; i--) {
        afe_ai_item *it = &x->plan[i];                 /* 计划按原执行顺序排，撤销从最后改的那一项往回改 */
        struct stat st, st2;
        afe_ai_fp now;
        char e[128] = "";
        int status = AFE_AI_S_UNDONE;
        if (it->status != AFE_AI_S_DONE) continue;     /* 当初就没改成的：不动它，操作记录里留着原来的结果 */
        if (x->done > 0 && afe_ai_test_delay_ms > 0) {  /* 自测：把撤销拖慢，好在中途叫停 */
            for (int ms = 0; ms < afe_ai_test_delay_ms && !afe_job_cancelled(j); ms += 10) usleep(10000);
        }
        if (afe_job_cancelled(j)) { res_set(x, i, -1, ""); x->stopped = 1; continue; }   /* 没轮到它：还是改过以后的样子 */
        if (it->action == AFE_AI_A_MKDIR) {
            /* 建出来的文件夹往回收：rmdir 只收得走空文件夹——里面的东西还没挪回去时它收不走，
             * 会标成没撤成（不硬删，不丢东西）。收以前先核对这还是不是当初建出来的那一个：
             * 位置上被换了别的空文件夹（这个被改名走了、又有人放了个新的）不收，说清楚 */
            struct stat expected;
            memset(&expected, 0, sizeof expected);
            expected.st_mode = S_IFDIR;
            expected.st_dev = it->mk_dev;
            expected.st_ino = it->mk_ino;
            if (!it->have_mk) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "记录里没有目录身份，没有收掉");
            } else {
                afe_op_result r = afe_op_rmdir_verified_at(dfd, it->to, &expected, e, sizeof e);
                status = r == AFE_OP_OK ? AFE_AI_S_UNDONE : AFE_AI_S_UNDO_FAILED;
                if (r == AFE_OP_UNCERTAIN) x->uncertain = 1;
            }
        } else if (it->action == AFE_AI_A_MOVE) {
            /* 挪出去的挪回来：对指纹（同卷挪动不改身份），原来的位置被占就停 */
            char dir[AFE_NAME_MAX], name[AFE_NAME_MAX];
            int dirfd = -1;
            if (!afe_ai_split_move_to(it->to, dir, sizeof dir, name, sizeof name)) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "记录里的路径不合法");
            } else if ((dirfd = afe_op_open_dir_at(dfd, dir)) < 0) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "%s", errno == ENOENT ? "目标文件夹不在了" :
                         (errno == ELOOP || errno == ENOTDIR) ? "目标文件夹变成了替身或不是文件夹" : "打不开目标文件夹");
            } else if (fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "不在了");
            } else if (!afe_ai_rename_stat_ok(&st)) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "目标类型不对");
            } else {
                afe_ai_fp_of(&st, &now);
                if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
                    status = AFE_AI_S_UNDO_FAILED;
                    snprintf(e, sizeof e, "挪完以后又变过了");
                } else if (fstatat(dfd, it->from, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
                           !(st2.st_ino == st.st_ino && st2.st_dev == st.st_dev)) {
                    status = AFE_AI_S_UNDO_FAILED;
                    snprintf(e, sizeof e, "原来的位置被占了");
                } else if (st.st_dev != root_dev) {
                    /* 挪过去的时候是同一个文件夹里的；现在它在别的卷上，说明那个文件夹被换成了挂载点或替身。
                     * 挪回来得先拷贝再删源，不给任务递叫停信号的话中途停不下来——不挪，说清楚 */
                    status = AFE_AI_S_UNDO_FAILED;
                    snprintf(e, sizeof e, "它现在在别的卷上，没有挪回来");
                } else {
                    afe_op_result r = afe_op_rename_verified_at(dirfd, name, dfd, it->from,
                                                                 &st, e, sizeof e);
                    status = r == AFE_OP_OK ? AFE_AI_S_UNDONE : AFE_AI_S_UNDO_FAILED;
                    if (r == AFE_OP_UNCERTAIN) x->uncertain = 1;
                }
            }
            if (dirfd >= 0) close(dirfd);
        } else if (fstatat(dfd, it->to, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            status = AFE_AI_S_UNDO_FAILED;
            snprintf(e, sizeof e, "不在了");
        } else if (!afe_ai_rename_stat_ok(&st)) {
            status = AFE_AI_S_UNDO_FAILED;
            snprintf(e, sizeof e, "目标类型不对");
        } else {
            afe_ai_fp_of(&st, &now);
            if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "改完以后又变过了");
            } else if (fstatat(dfd, it->from, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
                       !(st2.st_ino == st.st_ino && st2.st_dev == st.st_dev)) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "原来的名字被占了");
            } else {
                afe_op_result r = afe_op_rename_verified_at(dfd, it->to, dfd, it->from,
                                                             &st, e, sizeof e);
                status = r == AFE_OP_OK ? AFE_AI_S_UNDONE : AFE_AI_S_UNDO_FAILED;
                if (r == AFE_OP_UNCERTAIN) x->uncertain = 1;
            }
        }
        res_set(x, i, status, e);
        if (status == AFE_AI_S_UNDONE) x->ok++;
        else x->failed++;
        x->done++;
        afe_job_add(j, 0, 1);
        /* 状态不确定或单步写失败后停止动盘，仍尝试封存实际进度，供人工/重启恢复。 */
        bool saved = undo_checkpoint(x, "undoing", "step");
        if (x->uncertain)
            snprintf(uncertain_why, sizeof uncertain_why, "%.220s",
                     x->res[i].error[0] ? x->res[i].error : "状态不确定，需要人工恢复");
        if (x->uncertain || !saved) break;
    }
    int left = 0, undo_failed = 0;                     /* 还改着的（含叫停没轮到的）和撤销失败的一起算，重启后还能接着恢复 */
    for (int i = 0; i < x->n; i++) {
        int st = x->res[i].status >= 0 ? x->res[i].status : x->plan[i].status;
        afe_ai_undo_count(st, &left, &undo_failed);
    }
    x->final_undo_failed = undo_failed;
    undo_checkpoint(x, (undo_failed || left) ? "partial" : "undone", "finish");
    if (uncertain_why[0])
        snprintf(x->error, sizeof x->error, "%s", uncertain_why);
}

static void ex_work(afe_job *j) {
    afe_ai_ex *x = j->user;
    afe_job_set_total(j, 0, x->n);
    int dfd = open(x->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        snprintf(x->error, sizeof x->error, "打不开这个文件夹了（%s），什么都没有改", strerror(errno));
        int left = 0, undo_failed = 0;
        for (int i = 0; i < x->n; i++) {
            if (x->undo && x->plan[i].status != AFE_AI_S_DONE) continue;
            res_set(x, i, x->undo ? AFE_AI_S_UNDO_FAILED : AFE_AI_S_FAILED, x->error);
        }
        if (x->undo) {
            for (int i = 0; i < x->n; i++) {
                int st = x->res[i].status >= 0 ? x->res[i].status : x->plan[i].status;
                afe_ai_undo_count(st, &left, &undo_failed);
            }
            x->final_undo_failed = undo_failed;
        }
        x->failed = x->undo ? undo_failed : x->n;
        return;
    }
    if (x->undo) undo_rows(j, x, dfd);
    else exec_rows(j, x, dfd);
    close(dfd);
}

static void ex_work_counted(afe_job *j) { ex_work(j); afe_rename_worker_finished(); }
/* 改完以后刷新那个页签：选中这几项现在的名字 */
static void refresh_pane(afe_app *a, const afe_ai_task *t) {
    afe_pane *p = afe_pane_by_uid(a, t->pane_uid);
    if (!p || strcmp(p->dir.path, t->root) != 0) return;     /* 这个页签已经去了别处 */
    afe_name_list list;
    memset(&list, 0, sizeof list);
    for (int i = 0; i < t->op_n; i++) {
        const afe_ai_op *op = &t->ops[i];
        const char *name = NULL;
        if (op->status == AFE_AI_S_DONE) {
            /* 改成以后的名字。挪走的（to 带着 /）不在这个文件夹里了；建出来的文件夹还在，选中它 */
            if (op->action == AFE_AI_A_MOVE) continue;
            name = op->to;
        } else if (op->action == AFE_AI_A_MKDIR) {
            continue;                                        /* 没建成的文件夹无从选中 */
        } else {
            name = op->from;
        }
        afe_names_add(&list, name);
    }
    if (list.count) {                                        /* 光标落在头一项上：cursor 是另一份，names 读完还要排序 */
        size_t n = strlen(list.names[0]) + 1;
        list.cursor = malloc(n);
        if (list.cursor) memcpy(list.cursor, list.names[0], n);
    }
    afe_pane_reload(a, p, &list);
}

static void recount(afe_ai_task *t) {
    t->ok = t->failed = t->skipped = 0;
    for (int i = 0; i < t->op_n; i++) {
        if (t->ops[i].status == AFE_AI_S_DONE) t->ok++;
        else if (t->ops[i].status == AFE_AI_S_FAILED || t->ops[i].status == AFE_AI_S_UNDO_FAILED) t->failed++;
        else if (t->ops[i].status == AFE_AI_S_SKIPPED) t->skipped++;
    }
}

static void ex_done(afe_job *j) {
    afe_ai_ex *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai && ai->task && ai->task->seq == x->task_seq) {
        afe_ai_task *t = ai->task;
        if (ai->job == j) ai->job = NULL;
        t->message[0] = 0;
        if (x->review) {
            /* 动手以前的核对发现问题了：标到那几项上，回到方案让用户再看一眼 */
            int bad = 0;
            for (int i = 0; i < x->n; i++) {
                if (!x->conflict[i]) continue;
                afe_ai_op *op = &t->ops[x->plan[i].op];
                op->disk = x->conflict[i];
                snprintf(op->disk_why, sizeof op->disk_why, "%s", x->why[i]);
                bad++;
            }
            afe_ai_plan_validate(t, -1);
            t->revision++;
            t->state = AFE_AI_REVIEWING;
            snprintf(t->message, sizeof t->message, "核对出 %d 项有问题，没有%s", bad,
                     t->kind == AFE_AI_TASK_ORGANIZE ? "整理" : "改名");
        } else {
            for (int i = 0; i < x->n; i++) {
                afe_ai_op *op = &t->ops[x->plan[i].op];
                if (x->res[i].status > 0) {
                    op->status = x->res[i].status;
                    snprintf(op->error, sizeof op->error, "%s", x->res[i].error);
                }
                op->mk_dev = x->plan[i].mk_dev;           /* 建出来的文件夹是哪一个：撤销的时候核对用 */
                op->mk_ino = x->plan[i].mk_ino;
                op->have_mk = x->plan[i].have_mk;
            }
            recount(t);
            if (x->journal[0]) snprintf(t->journal, sizeof t->journal, "%s", x->journal);
            if (ai) ai->jlist_dirty = true;
            refresh_pane(a, t);
            if (x->undo) {
                t->state = (x->final_undo_failed || t->ok > 0 || x->unsealed) ? AFE_AI_PARTIAL : AFE_AI_DONE;
                if (x->unsealed) {
                    if (x->uncertain)
                        snprintf(t->message, sizeof t->message, "撤销了 %d 项，%d 项没改回去；%.110s；%.120s",
                                 x->ok, x->final_undo_failed, x->error, x->unsealed_reason);
                    else
                        snprintf(t->message, sizeof t->message, "撤销了 %d 项，%s", x->ok, x->unsealed_reason);
                }
                else if (x->uncertain)
                    snprintf(t->message, sizeof t->message, "撤销了 %d 项，%d 项没改回去；%.150s",
                             x->ok, x->final_undo_failed, x->error);
                else if (x->stopped)
                    snprintf(t->message, sizeof t->message, "撤销叫停了，改回了 %d 项", x->ok);
                else if (x->final_undo_failed || t->ok > 0)
                    snprintf(t->message, sizeof t->message, "撤销了 %d 项，%d 项没改回去", x->ok, x->final_undo_failed);
                else snprintf(t->message, sizeof t->message, "撤销了 %d 项", x->ok);
            } else if (x->recovery) {
                t->state = AFE_AI_RECOVERY;
                snprintf(t->message, sizeof t->message, "%s", x->error);
            } else if (x->ok == 0) {
                t->state = AFE_AI_FAILED;
                snprintf(t->message, sizeof t->message, "一项都没有改成。%s", x->n && x->res[0].error[0] ? x->res[0].error : "");
            } else {
                t->state = (x->failed || x->skipped) ? AFE_AI_PARTIAL : AFE_AI_DONE;
                const char *verb = t->kind == AFE_AI_TASK_ORGANIZE ? "整理" : "改";
                if (x->unsealed) {
                    t->state = AFE_AI_PARTIAL;
                    snprintf(t->message, sizeof t->message, "%s了 %d 项，%d 项没改%s；%s", verb,
                             x->ok, x->n - x->ok, x->stopped ? "（叫停）" : "", x->unsealed_reason);
                } else if (x->ok == x->n) snprintf(t->message, sizeof t->message, "%s好了 %d 项", verb, x->ok);
                else snprintf(t->message, sizeof t->message, "%s了 %d 项，%d 项没改%s", verb, x->ok, x->n - x->ok,
                              x->stopped ? "（叫停）" : "");
            }
        }
    }
    ex_free(x);
}

/* 起一个后台任务去改（改或者撤销）。成功时任务已经是 EXECUTING，ai->job 是那个后台任务。
 * back：起不来的时候任务退回哪个状态 */
static bool launch(afe_app *a, afe_ai_ex *x, const char *title, int back, const char *msg) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    int was = t->state;
    t->state = AFE_AI_EXECUTING;
    t->ex_start_ms = afe_rename_now_ms();               /* agent 状态条数秒用 */
    t->message[0] = 0;
    ai->err[0] = 0;
    afe_job *j = afe_rename_run(a, ex_work_counted, ex_done, x, title);
    if (!j) {
        t->state = back >= 0 ? back : was;
        t->message[0] = 0;
        snprintf(ai->err, sizeof ai->err, "%s", msg);
        ex_free(x);
        return false;
    }
    j->wake_ms = 100;
    ai->job = j;
    return true;
}

void afe_ai_task_confirm(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai ? ai->task : NULL;
    if (!t || t->state != AFE_AI_REVIEWING) return;
    ai->err[0] = 0;
    afe_ai_plan_validate(t, -1);                            /* 不碰磁盘的那几项再算一遍，图个放心 */
    int sel = afe_ai_task_selected(t);
    if (!sel) { snprintf(ai->err, sizeof ai->err, "没有可以改的：一项都没有勾上，或者勾上的都有问题"); return; }

    afe_ai_ex *x = calloc(1, sizeof *x);
    if (!x) { snprintf(ai->err, sizeof ai->err, "内存不够"); return; }
    x->a = a;
    x->task_seq = t->seq;
    x->revision = t->revision;
    snprintf(x->id, sizeof x->id, "%s", t->id);
    snprintf(x->root, sizeof x->root, "%s", t->root);
    x->plan = calloc((size_t)sel, sizeof *x->plan);
    x->conflict = calloc((size_t)sel, sizeof *x->conflict);
    x->why = calloc((size_t)sel, sizeof *x->why);
    x->res = calloc((size_t)t->op_n + 1, sizeof *x->res);
    if (!x->plan || !x->conflict || !x->why || !x->res) { ex_free(x); snprintf(ai->err, sizeof ai->err, "内存不够"); return; }
    x->n = 0;
    for (int i = 0; i < t->op_n; i++) {
        const afe_ai_op *op = &t->ops[i];
        if (!op->selected || op->conflict) continue;
        afe_ai_item *it = &x->plan[x->n++];
        it->op = i;
        it->action = op->action;
        snprintf(it->from, sizeof it->from, "%s", op->from);
        snprintf(it->to, sizeof it->to, "%s", op->to);
        snprintf(it->target_dir, sizeof it->target_dir, "%s", op->target_dir);
        snprintf(it->reason, sizeof it->reason, "%s", op->reason);
        it->fp = op->fp;
        it->have_fp = op->have_fp;
        it->mk_dev = op->mk_dev;
        it->mk_ino = op->mk_ino;
        it->have_mk = op->have_mk;
    }
    x->res_n = t->op_n;
    t->approved_revision = t->revision;
    launch(a, x, t->kind == AFE_AI_TASK_ORGANIZE ? "AI 正在整理" : "AI 正在改名",
           AFE_AI_REVIEWING, "起不了后台任务，稍后再试");
}

void afe_ai_task_undo(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai ? ai->task : NULL;
    if (!t || (t->state != AFE_AI_DONE && t->state != AFE_AI_PARTIAL && t->state != AFE_AI_RECOVERY)) return;
    int k = 0;
    for (int i = 0; i < t->op_n; i++) k += t->ops[i].status == AFE_AI_S_DONE;
    if (!k) return;

    afe_ai_ex *x = calloc(1, sizeof *x);
    if (!x) return;
    x->a = a;
    x->task_seq = t->seq;
    x->undo = true;
    x->revision = t->revision;
    snprintf(x->id, sizeof x->id, "%s", t->id);
    snprintf(x->root, sizeof x->root, "%s", t->root);
    int touched = 0;                                            /* 上一次动手碰过的项（改成了的、没改成的）*/
    for (int i = 0; i < t->op_n; i++) touched += t->ops[i].status != AFE_AI_S_PENDING;
    x->plan = calloc((size_t)touched + 1, sizeof *x->plan);
    x->res = calloc((size_t)touched + 1, sizeof *x->res);
    if (!x->plan || !x->res) { ex_free(x); return; }
    for (int i = 0; i < t->op_n; i++) {                        /* 按原执行顺序落盘；撤销时从后往前做 */
        const afe_ai_op *op = &t->ops[i];
        if (op->status == AFE_AI_S_PENDING) continue;
        afe_ai_item *it = &x->plan[x->n++];                    /* 没改成的也带着：操作记录里要留着它们原来的结果 */
        it->op = i;
        it->action = op->action;
        it->status = op->status;
        snprintf(it->from, sizeof it->from, "%s", op->from);
        snprintf(it->to, sizeof it->to, "%s", op->to);
        snprintf(it->target_dir, sizeof it->target_dir, "%s", op->target_dir);
        snprintf(it->reason, sizeof it->reason, "%s", op->reason);
        it->fp = op->fp;
        it->have_fp = op->have_fp;
        it->mk_dev = op->mk_dev;
        it->mk_ino = op->mk_ino;
        it->have_mk = op->have_mk;
    }
    for (int i = 0; i < x->n; i++) {
        x->res[i].status = -1;                                 /* -1：这一趟没碰它，结果保持原样 */
        snprintf(x->res[i].error, sizeof x->res[i].error, "%s", t->ops[x->plan[i].op].error);
    }
    launch(a, x, t->kind == AFE_AI_TASK_ORGANIZE ? "AI 正在撤销整理" : "AI 正在撤销改名", -1,
           "起不了后台任务，撤销没有做，稍后再试");
}
