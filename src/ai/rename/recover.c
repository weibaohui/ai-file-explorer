/*
 * recover.c —— 操作记录的保守恢复
 *
 * 只认已经明确能倒回去的动作：rename / mkdir / move。重复文件清理的 trash 不自动恢复。
 * 只在记录的状态是 done 或 partial 时启动；executing / undoing（重启时留下的未完成记录）、
 * undone、损坏的记录一律拒绝。
 *
 * 动手以前逐项核对：目标还在不在、指纹还是不是改完那一个、原来的位置空不空、目标文件夹
 * 还是不是真的文件夹（不是替身、不在别的卷上）。每一项单独判，拒绝的那一项写成 undo_failed
 * 并留下原因，别的项照常处理。全程本地磁盘操作，不调用模型、不联网。后台任务可以叫停。
 */
#include "internal.h"
#include "../../ops.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct afe_ai_rec {
    afe_app *a;
    char file[AFE_PATH_MAX];
    char id[64], root[AFE_PATH_MAX];
    afe_ai_joprec *ops;
    int n;
    int ok, failed, stopped;
    bool journal_failed;
    char final_state[24];
    char message[256];
    char journal[AFE_PATH_MAX];
    char error[256];
} afe_ai_rec;

static bool component_ok(const char *s) {
    if (!s || !*s) return false;
    if (!strcmp(s, ".") || !strcmp(s, "..") || strchr(s, '/')) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return false;
    return true;
}

/* move 的 to 是「一层文件夹名/原名」：拆开并各自校验，不能带别的斜杠、不能是 . 或 .. */
static bool split_move_to(const char *to, char *dir, size_t dircap, char *name, size_t namecap) {
    const char *slash = strchr(to, '/');
    if (!slash || strchr(slash + 1, '/')) return false;
    size_t dl = (size_t)(slash - to), nl = strlen(slash + 1);
    if (!dl || !nl || dl >= dircap || nl >= namecap) return false;
    memcpy(dir, to, dl); dir[dl] = 0;
    memcpy(name, slash + 1, nl + 1);
    return component_ok(dir) && component_ok(name);
}

static bool save_journal(afe_ai_rec *x, const char *state) {
    afe_ai_row *rows = calloc((size_t)(x->n ? x->n : 1), sizeof *rows);
    if (!rows) { snprintf(x->error, sizeof x->error, "内存不够"); return false; }
    for (int i = 0; i < x->n; i++) {
        rows[i].from = x->ops[i].from;
        rows[i].to = x->ops[i].to;
        rows[i].reason = x->ops[i].reason;
        rows[i].action = x->ops[i].action;
        rows[i].fp = x->ops[i].fp;
        rows[i].have_fp = x->ops[i].have_fp;
        rows[i].have_mk = x->ops[i].have_mk;
        rows[i].mk_dev = x->ops[i].mk_dev;
        rows[i].mk_ino = x->ops[i].mk_ino;
        rows[i].status = x->ops[i].status;
        rows[i].error = x->ops[i].error;
    }
    bool ok = afe_ai_journal_save(x->id, x->root, state, rows, x->n, x->journal, sizeof x->journal,
                                  x->error, sizeof x->error);
    free(rows);
    return ok;
}

static bool dir_empty(int fd, const char *name, char *why, size_t cap) {
    DIR *d = fdopendir(fd);
    if (!d) { close(fd); snprintf(why, cap, "打不开文件夹（%s）", strerror(errno)); return false; }
    bool empty = true;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        empty = false;
        break;
    }
    closedir(d);
    if (!empty) { snprintf(why, cap, "文件夹不是空的，里面的东西先挪回去"); return false; }
    (void)name;
    return true;
}

/* 尝试倒回一项。返回 AFE_AI_S_UNDONE 或 AFE_AI_S_UNDO_FAILED，失败原因写进 why */
static int recover_one(afe_ai_rec *x, int dfd, dev_t root_dev, int i, char *why, size_t cap) {
    afe_ai_joprec *op = &x->ops[i];
    struct stat st, st2;
    if (op->action == AFE_AI_A_RENAME) {
        if (!component_ok(op->from) || !component_ok(op->to)) { snprintf(why, cap, "记录里的名字不合法"); return AFE_AI_S_UNDO_FAILED; }
        if (fstatat(dfd, op->to, &st, AT_SYMLINK_NOFOLLOW) != 0) { snprintf(why, cap, "目标不在了"); return AFE_AI_S_UNDO_FAILED; }
        if (!afe_ai_rename_stat_ok(&st)) { snprintf(why, cap, "目标类型不对"); return AFE_AI_S_UNDO_FAILED; }
        if (!op->have_fp) { snprintf(why, cap, "记录里没有指纹，无法核对"); return AFE_AI_S_UNDO_FAILED; }
        if (!afe_ai_fp_matches(&st, &op->fp)) { snprintf(why, cap, "指纹变了（改完以后又变过了）"); return AFE_AI_S_UNDO_FAILED; }
        if (fstatat(dfd, op->from, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
            !(st2.st_dev == st.st_dev && st2.st_ino == st.st_ino)) {
            snprintf(why, cap, "原来的名字被占了");
            return AFE_AI_S_UNDO_FAILED;
        }
        if (!afe_op_rename_at(dfd, op->to, op->from, why, cap)) return AFE_AI_S_UNDO_FAILED;
        if (fstatat(dfd, op->from, &st2, AT_SYMLINK_NOFOLLOW) != 0 ||
            st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
            snprintf(why, cap, "改回去以后核对不上");
            return AFE_AI_S_UNDO_FAILED;
        }
        return AFE_AI_S_UNDONE;
    }
    if (op->action == AFE_AI_A_MOVE) {
        char dir[AFE_NAME_MAX], name[AFE_NAME_MAX];
        if (!component_ok(op->from) || !split_move_to(op->to, dir, sizeof dir, name, sizeof name)) {
            snprintf(why, cap, "记录里的路径不合法");
            return AFE_AI_S_UNDO_FAILED;
        }
        struct stat sd;
        if (fstatat(dfd, dir, &sd, AT_SYMLINK_NOFOLLOW) != 0) { snprintf(why, cap, "原来的目标文件夹不在了"); return AFE_AI_S_UNDO_FAILED; }
        if (S_ISLNK(sd.st_mode)) { snprintf(why, cap, "目标文件夹变成了替身，不往里找"); return AFE_AI_S_UNDO_FAILED; }
        if (!S_ISDIR(sd.st_mode)) { snprintf(why, cap, "目标文件夹已经不是文件夹了"); return AFE_AI_S_UNDO_FAILED; }
        if (sd.st_dev != root_dev) { snprintf(why, cap, "目标文件夹在别的卷上，没有挪回来"); return AFE_AI_S_UNDO_FAILED; }
        if (fstatat(dfd, op->to, &st, AT_SYMLINK_NOFOLLOW) != 0) { snprintf(why, cap, "目标不在了"); return AFE_AI_S_UNDO_FAILED; }
        if (!afe_ai_rename_stat_ok(&st)) { snprintf(why, cap, "目标类型不对"); return AFE_AI_S_UNDO_FAILED; }
        if (!op->have_fp) { snprintf(why, cap, "记录里没有指纹，无法核对"); return AFE_AI_S_UNDO_FAILED; }
        if (!afe_ai_fp_matches(&st, &op->fp)) { snprintf(why, cap, "指纹变了（挪完以后又变过了）"); return AFE_AI_S_UNDO_FAILED; }
        if (fstatat(dfd, op->from, &st2, AT_SYMLINK_NOFOLLOW) == 0) { snprintf(why, cap, "原来的位置被占了"); return AFE_AI_S_UNDO_FAILED; }
        if (st.st_dev != root_dev) { snprintf(why, cap, "它现在在别的卷上，没有挪回来"); return AFE_AI_S_UNDO_FAILED; }
        char src[AFE_PATH_MAX], dst[AFE_PATH_MAX];
        afe_path_join(src, sizeof src, x->root, op->to);
        afe_path_join(dst, sizeof dst, x->root, op->from);
        if (!afe_op_move(src, dst, NULL, why, cap)) return AFE_AI_S_UNDO_FAILED;
        if (fstatat(dfd, op->from, &st2, AT_SYMLINK_NOFOLLOW) != 0 ||
            st2.st_dev != st.st_dev || st2.st_ino != st.st_ino) {
            snprintf(why, cap, "挪回去以后核对不上");
            return AFE_AI_S_UNDO_FAILED;
        }
        return AFE_AI_S_UNDONE;
    }
    if (op->action == AFE_AI_A_MKDIR) {
        if (!component_ok(op->to)) { snprintf(why, cap, "记录里的名字不合法"); return AFE_AI_S_UNDO_FAILED; }
        if (fstatat(dfd, op->to, &st, AT_SYMLINK_NOFOLLOW) != 0) { snprintf(why, cap, "目标文件夹不在了"); return AFE_AI_S_UNDO_FAILED; }
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) { snprintf(why, cap, "目标已经不是文件夹了"); return AFE_AI_S_UNDO_FAILED; }
        if (st.st_dev != root_dev) { snprintf(why, cap, "目标在别的卷上，没有收掉"); return AFE_AI_S_UNDO_FAILED; }
        if (!op->have_mk) {
            snprintf(why, cap, "记录里没有目录身份，不能确认是建出来的那个文件夹");
            return AFE_AI_S_UNDO_FAILED;
        }
        if (st.st_dev != op->mk_dev || st.st_ino != op->mk_ino) {
            snprintf(why, cap, "它已经不是建出来的那一个，没有收掉");
            return AFE_AI_S_UNDO_FAILED;
        }
        int fd = openat(dfd, op->to, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { snprintf(why, cap, "打不开文件夹（%s）", strerror(errno)); return AFE_AI_S_UNDO_FAILED; }
        if (!dir_empty(fd, op->to, why, cap)) return AFE_AI_S_UNDO_FAILED;
        if (unlinkat(dfd, op->to, AT_REMOVEDIR) != 0) {
            snprintf(why, cap, errno == ENOTEMPTY ? "文件夹不是空的，里面的东西先挪回去" : "收不掉（%s）", strerror(errno));
            return AFE_AI_S_UNDO_FAILED;
        }
        return AFE_AI_S_UNDONE;
    }
    snprintf(why, cap, "这个动作不支持自动恢复");
    return AFE_AI_S_UNDO_FAILED;
}

static bool recoverable_action(int action) {
    return action == AFE_AI_A_RENAME || action == AFE_AI_A_MKDIR || action == AFE_AI_A_MOVE;
}

static void final_counts(const afe_ai_rec *x, int *left, int *failed) {
    *left = *failed = 0;
    for (int i = 0; i < x->n; i++) {
        if (x->ops[i].status == AFE_AI_S_DONE) (*left)++;
        else if (x->ops[i].status == AFE_AI_S_UNDO_FAILED) (*failed)++;
    }
}

static void rec_work(afe_job *j) {
    afe_ai_rec *x = j->user;
    afe_job_set_total(j, 0, x->n);
    int dfd = open(x->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        char e[160];
        snprintf(e, sizeof e, "打不开这个文件夹（%s），什么都没有动", strerror(errno));
        for (int i = 0; i < x->n; i++)
            if (x->ops[i].status == AFE_AI_S_DONE && recoverable_action(x->ops[i].action)) {
                x->ops[i].status = AFE_AI_S_UNDO_FAILED;
                snprintf(x->ops[i].error, sizeof x->ops[i].error, "%s", e);
                x->failed++;
            }
        snprintf(x->message, sizeof x->message, "%s", e);
        if (save_journal(x, "partial")) snprintf(x->final_state, sizeof x->final_state, "partial");
        return;
    }
    struct stat rs;
    dev_t root_dev = fstat(dfd, &rs) == 0 ? rs.st_dev : 0;
    if (!save_journal(x, "undoing")) {
        snprintf(x->message, sizeof x->message, "操作记录写不下来，没有动任何文件（%.160s）", x->error);
        close(dfd);
        return;
    }
    int processed = 0;
    for (int i = x->n - 1; i >= 0; i--) {
        afe_ai_joprec *op = &x->ops[i];
        if (op->status != AFE_AI_S_DONE || !recoverable_action(op->action)) continue;
        if (processed > 0 && afe_ai_test_delay_ms > 0) {
            for (int ms = 0; ms < afe_ai_test_delay_ms && !afe_job_cancelled(j); ms += 10) usleep(10000);
        }
        if (afe_job_cancelled(j)) { x->stopped = 1; break; }
        char why[160] = "";
        int status = recover_one(x, dfd, root_dev, i, why, sizeof why);
        op->status = status;
        if (status == AFE_AI_S_UNDONE) {
            op->error[0] = 0;
            x->ok++;
        } else {
            snprintf(op->error, sizeof op->error, "%s", why[0] ? why : "恢复没有成");
            x->failed++;
        }
        processed++;
        afe_job_add(j, 0, 1);
        if (!save_journal(x, "undoing")) {
            x->journal_failed = true;
            snprintf(x->message, sizeof x->message, "恢复做了一半，操作记录写不进去了（%.150s）", x->error);
            snprintf(x->final_state, sizeof x->final_state, "undoing");
            break;
        }
    }
    close(dfd);
    if (x->journal_failed) return;
    int left = 0, failed = 0;
    final_counts(x, &left, &failed);
    if (x->stopped) {
        snprintf(x->message, sizeof x->message, "恢复叫停了，恢复了 %d 项，%d 项没有动", x->ok, left);
    } else if (x->failed && x->ok) {
        snprintf(x->message, sizeof x->message, "恢复了 %d 项，%d 项被拒绝", x->ok, x->failed);
    } else if (x->failed) {
        snprintf(x->message, sizeof x->message, "%d 项被拒绝，没有恢复", x->failed);
    } else if (x->ok) {
        snprintf(x->message, sizeof x->message, "恢复了 %d 项", x->ok);
    } else {
        snprintf(x->message, sizeof x->message, "没有可以恢复的操作");
    }
    const char *state = (left || failed) ? "partial" : "undone";
    if (save_journal(x, state)) {
        snprintf(x->final_state, sizeof x->final_state, "%s", state);
    } else {
        snprintf(x->final_state, sizeof x->final_state, "undoing");
        snprintf(x->message, sizeof x->message, "恢复了 %d 项，但操作记录没有写成（%.120s）", x->ok, x->error);
    }
}

static void rec_work_counted(afe_job *j) {
    rec_work(j);
    afe_rename_worker_finished();
}

static void rec_done(afe_job *j) {
    afe_ai_rec *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai) {
        if (ai->jhist_job == j) ai->jhist_job = NULL;
        afe_ai_jview *v = &ai->jview;
        if (v->open && !strcmp(v->sum.file, x->file) && v->ops) {
            if (x->n == v->op_n) {
                for (int i = 0; i < x->n; i++) {
                    v->ops[i].status = x->ops[i].status;
                    snprintf(v->ops[i].error, sizeof v->ops[i].error, "%s", x->ops[i].error);
                }
                v->sum.op_n = x->n;
                v->sum.done = v->sum.failed = v->sum.skipped = v->sum.undone = v->sum.undo_failed = v->sum.pending = 0;
                bool any_rec = false;
                for (int i = 0; i < x->n; i++) {
                    const afe_ai_joprec *op = &v->ops[i];
                    switch (op->status) {
                    case AFE_AI_S_DONE:
                        v->sum.done++;
                        if (recoverable_action(op->action)) any_rec = true;
                        break;
                    case AFE_AI_S_FAILED: v->sum.failed++; break;
                    case AFE_AI_S_SKIPPED: v->sum.skipped++; break;
                    case AFE_AI_S_UNDONE: v->sum.undone++; break;
                    case AFE_AI_S_UNDO_FAILED: v->sum.undo_failed++; break;
                    default: v->sum.pending++; break;
                    }
                }
                if (x->final_state[0]) snprintf(v->sum.state, sizeof v->sum.state, "%s", x->final_state);
                v->sum.recoverable = any_rec &&
                    (!strcmp(v->sum.state, "done") || !strcmp(v->sum.state, "partial"));
            }
            snprintf(v->msg, sizeof v->msg, "%s", x->message);
        }
        ai->jlist_dirty = true;
        if (a->browser.count > 0) {
            for (int i = 0; i < a->browser.count; i++) {
                afe_pane *p = &a->browser.tabs[i];
                if (!strcmp(p->dir.path, x->root)) afe_pane_reload(a, p, NULL);
            }
        }
    }
    free(x->ops);
    free(x);
}

bool afe_ai_jhist_recover(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai || !ai->jview.open) return false;
    afe_ai_jview *v = &ai->jview;
    if (ai->jhist_job) return false;
    if (afe_ai_busy(a)) {
        snprintf(v->msg, sizeof v->msg, "另一个任务还在进行，稍后再试");
        return false;
    }
    char why[160] = "";
    if (!afe_ai_jhist_can_recover(v, why, sizeof why)) {
        snprintf(v->msg, sizeof v->msg, "%s", why[0] ? why : "不能恢复");
        return false;
    }
    afe_ai_rec *x = calloc(1, sizeof *x);
    if (!x) { snprintf(v->msg, sizeof v->msg, "内存不够"); return false; }
    x->a = a;
    snprintf(x->file, sizeof x->file, "%s", v->sum.file);
    snprintf(x->id, sizeof x->id, "%s", v->sum.name);
    char *dot = strrchr(x->id, '.');
    if (dot) *dot = 0;
    if (!x->id[0] || strchr(x->id, '/')) {
        free(x);
        snprintf(v->msg, sizeof v->msg, "记录文件名不合法，不能恢复");
        return false;
    }
    snprintf(x->root, sizeof x->root, "%s", v->sum.root);
    x->n = v->op_n;
    x->ops = calloc((size_t)(x->n ? x->n : 1), sizeof *x->ops);
    if (!x->ops) {
        free(x);
        snprintf(v->msg, sizeof v->msg, "内存不够");
        return false;
    }
    if (x->n) memcpy(x->ops, v->ops, (size_t)x->n * sizeof *x->ops);
    v->msg[0] = 0;
    afe_job *j = afe_rename_run(a, rec_work_counted, rec_done, x, "AI 正在恢复");
    if (!j) {
        free(x->ops);
        free(x);
        snprintf(v->msg, sizeof v->msg, "起不了后台任务，稍后再试");
        return false;
    }
    j->wake_ms = 100;
    ai->jhist_job = j;
    return true;
}

void afe_ai_jhist_cancel(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (ai && ai->jhist_job) afe_job_cancel(ai->jhist_job);
}
