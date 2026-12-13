/*
 * ai_task.c —— 一个改名任务从头到尾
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
#include "ai_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

#define AI_MAX_TOKENS 8192       /* 一批（40 个文件）的回答，连模型的思考一起够用了 */

static uint64_t g_seq;           /* 每建一个任务加一，记在任务的 seq 上 */

static long long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}
int afe_ai_test_delay_ms = 0;    /* 自测用，见 ai_internal.h */

static const char AI_SYSTEM[] =
    "你是文件管理器里的重命名助手。用户选中了一些文件或文件夹，请你给每一项建议一个更清楚、规范的名字。\n"
    "必须遵守：\n"
    "1. 文件：只改主文件名，扩展名必须和原来完全一样；原来没有扩展名的，不要加。\n"
    "   文件夹没有扩展名的说法，名字可以整个换，不要给它添点后缀。\n"
    "2. 新名字里不能有 / \\ : * ? \" < > | 这些字符，不能是 . 或 ..，不要以点或空格开头或结尾，"
    "最长 80 个字节（一个汉字算 3 个字节）。\n"
    "3. 名字已经清楚规范的可以不改：把 target_name 写成原来的名字。\n"
    "4. 只能用文件清单里给出的 file_id，一个文件最多出现一次。\n"
    "5. 你看到的只有名字、种类、大小、修改日期（可能还有正文开头）。没给你正文的项目，不要假装读过它的内容。\n"
    "6. 只输出一个 JSON 对象，不要解释，不要用 Markdown。格式：\n"
    "{\"operations\":[{\"action\":\"rename\",\"file_id\":\"f001\",\"target_name\":\"新名字.扩展名\","
    "\"reason\":\"不超过 20 个字的理由\"}]}\n"
    "没有任何建议时输出 {\"operations\":[]}。\n";

static const char *const strategy_text[AFE_AI_STRAT_COUNT] = {
    "项目名称 + 文档类型 + 版本号：每一项写成「<项目名称> <文档类型> v<版本号>.扩展名」，同一类文档用一致的叫法，版本号从 1 起",
    "日期 + 文档名称 + 版本号：用修改日期（YYYY-MM-DD）开头，后面接文档名称和版本号",
    /* 头一版写的是「不要加多余的编号和日期」，模型就把截屏、微信图片的日期也去掉了，几张图分不开；
     * 要去掉的只是「新建」「副本」「(1)」这类没信息的字，能区分文件的都得留着 */
    "简洁语义命名：只看文件名（和正文开头）起一个一眼能懂的名字。去掉「新建」「副本」「(1)」这类没有信息的字，"
    "不加版本号；日期、序号、地点这些能区分文件的要留着（比如同一批截屏、同一个东西的几次导出）。"
    "光看名字不知道里面是什么的，不要硬猜，留着不改",
};

/* ------------------------------------------------------------------ */
/* 分析                                                                */
/* ------------------------------------------------------------------ */
typedef struct afe_ai_an {
    afe_app *a;                   /* 只在收尾（界面线程）时用 */
    uint64_t task_seq;            /* 回来时对一下号：还是不是现在这个任务 */
    afe_ai_cfg cfg;               /* 开始那一刻的配置（中途改设置不影响这一趟）*/
    char root[AFE_PATH_MAX];
    char system[8192];            /* 发给模型的 system：任务上写的（kind=rename 的技能），空着用内置契约 */
    int strategy;  char project[64];  bool send_text;
    afe_ai_file *files;  int n;   /* 清单的拷贝：身份、正文开头都在后台补上 */
    afe_ai_sugg *sugg;  int sugg_n;
    afe_ai_op *ops;  int op_n;    /* 建议变成了方案，后台里就连磁盘核对过 */
    int dropped;                  /* 清单里有几个文件已经不在了 */
    long long t0;                 /* 分析是哪一刻开始的 */
    volatile int batch, batches;
    int failed;  char error[256];
} afe_ai_an;

/* 发给模型的那一段话：命名策略、文件夹的名字、这一批文件的清单 */
static char *build_user(const afe_ai_an *x, int from, int count, const char *folder) {
    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
    if (!md) return NULL;
    yyjson_mut_val *arr = yyjson_mut_arr(md);
    yyjson_mut_doc_set_root(md, arr);
    for (int i = from; i < from + count && arr; i++) {
        const afe_ai_file *f = &x->files[i];
        char date[40];
        time_t t = (time_t)f->mtime;
        struct tm tm;
        if (!localtime_r(&t, &tm)) memset(&tm, 0, sizeof tm);
        strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tm);
        yyjson_mut_val *o = yyjson_mut_obj(md);
        if (!o) break;
        yyjson_mut_obj_add_str(md, o, "file_id", f->id);
        yyjson_mut_obj_add_str(md, o, "name", f->name);
        yyjson_mut_obj_add_str(md, o, "kind", f->kind < AFE_KIND_COUNT ? afe_kind_label((afe_kind)f->kind) : "文件");
        if (f->kind != AFE_KIND_FOLDER)               /* 文件夹的「大小」只是目录项占的几个字节，对模型没有意义，不发 */
            yyjson_mut_obj_add_int(md, o, "size", (int64_t)f->size);
        yyjson_mut_obj_add_str(md, o, "modified", date);
        if (f->head[0]) yyjson_mut_obj_add_str(md, o, "text_head", f->head);
        yyjson_mut_arr_append(arr, o);
    }
    char *files_json = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    if (!files_json) return NULL;

    char head[640];
    if (x->strategy == AFE_AI_STRAT_PROJECT)
        snprintf(head, sizeof head, "%s（项目名称：%s）", strategy_text[x->strategy], x->project[0] ? x->project : folder);
    else snprintf(head, sizeof head, "%s", strategy_text[x->strategy]);
    size_t cap = strlen(files_json) + strlen(head) + strlen(folder) + 320;
    char *s = malloc(cap);
    if (s)
        snprintf(s, cap, "命名策略：%s\n当前文件夹的名字：%s\n%s文件清单（JSON 数组，一共 %d 个）：\n%s\n请按系统提示里的格式输出。",
                 head, folder, x->send_text ? "带 text_head 的是正文的开头，只读了最前面的一点。\n" : "", count, files_json);
    free(files_json);
    return s;
}

static void an_work(afe_job *j) {
    afe_ai_an *x = j->user;
    x->t0 = now_ms();
    int dfd = open(x->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        x->failed = 1;
        snprintf(x->error, sizeof x->error, "打不开这个文件夹了（%s）", strerror(errno));
        return;
    }

    /* 文件的身份。不在了的、已经不是普通文件或文件夹的，从清单里拿掉；正文开头也在这一步读 */
    int kept = 0;
    for (int i = 0; i < x->n; i++) {
        afe_ai_file f = x->files[i];
        struct stat st;
        if (fstatat(dfd, f.name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !afe_ai_rename_stat_ok(&st)) { x->dropped++; continue; }
        afe_ai_fp_of(&st, &f.fp);
        f.have_fp = true;
        f.size = (uint64_t)st.st_size;
#if defined(__APPLE__)
        f.mtime = (int64_t)st.st_mtimespec.tv_sec;
#else
        f.mtime = (int64_t)st.st_mtim.tv_sec;
#endif
        f.head[0] = 0;
        if (x->send_text && f.kind != AFE_KIND_FOLDER && afe_ai_text_file(f.name, f.size))
            afe_ai_read_head(dfd, f.name, f.head, sizeof f.head);
        x->files[kept++] = f;
    }
    x->n = kept;
    if (!kept) { close(dfd); x->failed = 1; snprintf(x->error, sizeof x->error, "这些项目都不在了，没有可以分析的"); return; }

    x->batches = (kept + AFE_AI_BATCH - 1) / AFE_AI_BATCH;
    afe_job_set_total(j, 0, x->batches);
    char folder[AFE_NAME_MAX];
    snprintf(folder, sizeof folder, "%s", afe_path_last(x->root));
    for (int b = 0; b < x->batches; b++) {
        if (afe_job_cancelled(j)) return;                  /* 叫停了：半份建议不要 */
        x->batch = b;
        int from = b * AFE_AI_BATCH, count = AFE_MIN(AFE_AI_BATCH, kept - from);
        char *user = build_user(x, from, count, folder);
        char *text = NULL;
        bool ok = user && afe_ai_chat(&x->cfg, x->system[0] ? x->system : AI_SYSTEM, user, AI_MAX_TOKENS,
                                      &j->cancel, &text, x->error, sizeof x->error);
        free(user);
        if (!ok) {
            if (afe_job_cancelled(j)) { close(dfd); return; }   /* 是用户叫停的：不算失败，收尾时按「已取消」算 */
            if (!x->error[0]) snprintf(x->error, sizeof x->error, "内存不够，发不出请求");
            x->failed = 1;
            close(dfd);
            return;
        }
        int k = afe_ai_plan_parse(text, x->files + from, count, from, x->sugg + x->sugg_n,
                                  AFE_AI_MAX_FILES - x->sugg_n, x->error, sizeof x->error);
        free(text);
        if (k < 0) { x->failed = 1; close(dfd); return; }
        x->sugg_n += k;
        afe_job_add(j, 0, 1);
    }
    x->batch = x->batches;

    /* 建议变成方案，连磁盘核对一遍（都在后台做，界面线程不碰盘）*/
    x->ops = calloc((size_t)x->sugg_n + 1, sizeof *x->ops);
    if (!x->ops) { x->failed = 1; snprintf(x->error, sizeof x->error, "内存不够，放不下方案"); close(dfd); return; }
    for (int k = 0; k < x->sugg_n; k++) {
        afe_ai_op *op = &x->ops[k];
        const afe_ai_sugg *s = &x->sugg[k];
        const afe_ai_file *f = &x->files[s->file];
        op->file = s->file;
        snprintf(op->from, sizeof op->from, "%s", f->name);
        snprintf(op->to, sizeof op->to, "%s", s->to);
        snprintf(op->orig_to, sizeof op->orig_to, "%s", s->to);
        snprintf(op->reason, sizeof op->reason, "%s", s->reason);
        op->fp = f->fp;
        op->have_fp = f->have_fp;
        afe_ai_op_fix_ext(op, f->kind);
        snprintf(op->orig_to, sizeof op->orig_to, "%s", op->to);
    }
    x->op_n = x->sugg_n;
    afe_ai_task tmp;
    memset(&tmp, 0, sizeof tmp);
    snprintf(tmp.root, sizeof tmp.root, "%s", x->root);
    tmp.files = x->files;  tmp.n = x->n;
    tmp.ops = x->ops;      tmp.op_n = x->op_n;
    afe_ai_plan_validate(&tmp, dfd);
    close(dfd);
}

static void an_free(afe_ai_an *x) {
    if (!x) return;
    free(x->files);
    free(x->sugg);
    free(x->ops);
    free(x);
}

static void an_done(afe_job *j) {
    afe_ai_an *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai && ai->task && ai->task->seq == x->task_seq) {
        afe_ai_task *t = ai->task;
        if (ai->job == j) ai->job = NULL;
        free(t->files);
        free(t->ops);
        t->files = x->files;  x->files = NULL;      /* 清单连同身份交还给任务 */
        t->n = x->n;
        t->ops = x->ops;      x->ops = NULL;
        t->op_n = x->op_n;
        t->an_ms = x->t0 ? (int)(now_ms() - x->t0) : 0;
        t->message[0] = 0;
        if (x->failed) {
            t->state = AFE_AI_FAILED;
            snprintf(t->message, sizeof t->message, "%s", x->error);
        } else if (afe_job_cancelled(j)) {
            t->state = AFE_AI_CANCELLED;
            snprintf(t->message, sizeof t->message, "没有出方案，没有改名");
        } else {
            t->state = AFE_AI_REVIEWING;
            for (int i = 0; i < t->op_n; i++) t->ops[i].selected = t->ops[i].conflict == AFE_AI_C_NONE;
            if (x->dropped) snprintf(t->message, sizeof t->message, "%d 项已经不在了，没有分析", x->dropped);
        }
    }
    an_free(x);
    free(j);
}

/* ------------------------------------------------------------------ */
/* 执行、撤销                                                          */
/* ------------------------------------------------------------------ */
/* 批下来的一项：下标加上当时的那两个名字。后台只认这一份 */
typedef struct afe_ai_item {
    int op;
    int status;                  /* 撤销的时候：这一项改完以后的状态（只把「改好了」的改回去）*/
    char from[AFE_NAME_MAX], to[AFE_NAME_MAX], reason[AFE_AI_REASON_MAX];
    afe_ai_fp fp;  bool have_fp;
} afe_ai_item;

typedef struct afe_ai_ex {
    afe_app *a;
    uint64_t task_seq;
    bool undo;
    int revision;                 /* 批下来的是第几版方案 */
    char id[48], root[AFE_PATH_MAX];
    afe_ai_item *plan;  int n;    /* 撤销的时候是倒着排的 */
    afe_ai_opres *res;  int res_n;   /* 结果按方案里的下标存 */
    int *conflict;  char (*why)[128];   /* 动手以前核对时新查出来的问题 */
    volatile int done;
    int ok, failed, skipped, review, recovery, stopped;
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
    afe_ai_row rows[AFE_AI_MAX_FILES];
    int n = AFE_MIN(x->n, AFE_AI_MAX_FILES);
    for (int i = 0; i < n; i++) {
        rows[i].from = x->plan[i].from;
        rows[i].to = x->plan[i].to;
        rows[i].reason = x->plan[i].reason;
        rows[i].fp = x->plan[i].fp;
        rows[i].have_fp = x->plan[i].have_fp;
        /* 还没轮到的那几项：改名的时候是「待办」，撤销的时候还是上一次做完时的样子 */
        rows[i].status = x->res[i].status >= 0 ? x->res[i].status : (x->undo ? x->plan[i].status : AFE_AI_S_PENDING);
        rows[i].error = x->res[i].error;
    }
    return afe_ai_journal_save(x->id, x->root, state, rows, n, x->journal, sizeof x->journal,
                               x->error, sizeof x->error);
}

static void exec_rows(afe_job *j, afe_ai_ex *x, int dfd) {
    /* 动手以前把批下来的这几项再连磁盘核对一遍。有问题的这一趟什么都不改，回去给用户再看一眼 */
    int bad = 0;
    for (int i = 0; i < x->n; i++) {
        afe_ai_item *it = &x->plan[i];
        struct stat st, st2;
        afe_ai_fp now;
        int c = 0;
        const char *why = "";
        if (fstatat(dfd, it->from, &st, AT_SYMLINK_NOFOLLOW) != 0 || !afe_ai_rename_stat_ok(&st)) {
            c = AFE_AI_C_GONE;
            why = "分析之后不在了";
        } else {
            afe_ai_fp_of(&st, &now);
            if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
                c = AFE_AI_C_GONE;
                why = "分析之后变过了";
            } else if (fstatat(dfd, it->to, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
                       !(st2.st_ino == st.st_ino && st2.st_dev == st.st_dev)) {
                c = AFE_AI_C_TAKEN;
                why = "已经有同名的项目了";
            }
        }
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
        else if (fstatat(dfd, it->from, &st, AT_SYMLINK_NOFOLLOW) != 0 || !afe_ai_rename_stat_ok(&st)) {
            status = AFE_AI_S_SKIPPED;
            snprintf(e, sizeof e, "不在了");
        } else {
            afe_ai_fp_of(&st, &now);
            if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "分析之后变过了");
            } else if (!afe_op_rename_at(dfd, it->from, it->to, e, sizeof e)) {
                status = AFE_AI_S_FAILED;
            } else if (fstatat(dfd, it->to, &st2, AT_SYMLINK_NOFOLLOW) != 0 || st2.st_ino != st.st_ino) {
                status = AFE_AI_S_FAILED;
                snprintf(e, sizeof e, "改完以后核对不上");
                x->recovery = 1;
            }
        }
        res_set(x, i, status, e);
        if (status == AFE_AI_S_DONE) x->ok++;
        else if (status == AFE_AI_S_FAILED) x->failed++;
        else x->skipped++;
        x->done++;
        afe_job_add(j, 0, 1);
        if (x->recovery || !journal_write(x, "executing")) {
            /* 操作记录跟不上实际进度了：立刻停手，剩下的都不做 */
            x->recovery = 1;
            char e[256];
            snprintf(e, sizeof e, "改到一半，操作记录写不进去了：%.160s", x->error);
            snprintf(x->error, sizeof x->error, "%s", e);
            for (int k = i + 1; k < x->n; k++) { res_set(x, k, AFE_AI_S_SKIPPED, "前面的停了，没有做"); x->skipped++; }
            break;
        }
    }
    if (!x->recovery) (void)journal_write(x, (x->failed || x->skipped) ? "partial" : "done");
}

static void undo_rows(afe_job *j, afe_ai_ex *x, int dfd) {
    if (!journal_write(x, "undoing")) {
        char e[200];
        snprintf(e, sizeof e, "操作记录写不下来，什么都没有动（%.120s）", x->error);
        for (int i = 0; i < x->n; i++) res_set(x, i, AFE_AI_S_UNDO_FAILED, e);
        snprintf(x->error, sizeof x->error, "%s", e);
        return;
    }
    for (int i = 0; i < x->n; i++) {
        afe_ai_item *it = &x->plan[i];                 /* 倒着排的：从最后改的那一项往回改 */
        struct stat st, st2;
        afe_ai_fp now;
        char e[128] = "";
        int status = AFE_AI_S_UNDONE;
        if (it->status != AFE_AI_S_DONE) continue;     /* 当初就没改成的：不动它，操作记录里留着原来的结果 */
        if (afe_job_cancelled(j)) { res_set(x, i, -1, ""); x->stopped = 1; continue; }   /* 没轮到它：还是改过以后的样子 */
        if (fstatat(dfd, it->to, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            status = AFE_AI_S_UNDO_FAILED;
            snprintf(e, sizeof e, "不在了");
        } else {
            afe_ai_fp_of(&st, &now);
            if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "改完以后又变过了");
            } else if (fstatat(dfd, it->from, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
                       !(st2.st_ino == st.st_ino && st2.st_dev == st.st_dev)) {
                status = AFE_AI_S_UNDO_FAILED;
                snprintf(e, sizeof e, "原来的名字被占了");
            } else if (!afe_op_rename_at(dfd, it->to, it->from, e, sizeof e)) {
                status = AFE_AI_S_UNDO_FAILED;
            }
        }
        res_set(x, i, status, e);
        if (status == AFE_AI_S_UNDONE) x->ok++;
        else x->failed++;
        x->done++;
        afe_job_add(j, 0, 1);
        if (!journal_write(x, "undoing")) {
            for (int k = i + 1; k < x->n; k++) res_set(x, k, -1, "");
            break;
        }
    }
    (void)journal_write(x, x->failed ? "partial" : "undone");
}

static void ex_work(afe_job *j) {
    afe_ai_ex *x = j->user;
    afe_job_set_total(j, 0, x->n);
    int dfd = open(x->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        snprintf(x->error, sizeof x->error, "打不开这个文件夹了（%s），什么都没有改", strerror(errno));
        for (int i = 0; i < x->n; i++) res_set(x, i, x->undo ? AFE_AI_S_UNDO_FAILED : AFE_AI_S_FAILED, x->error);
        x->failed = x->n;
        return;
    }
    if (x->undo) undo_rows(j, x, dfd);
    else exec_rows(j, x, dfd);
    close(dfd);
}

/* 还在跑的工作线程有几个。退出的时候 afe_ai_release 先叫停，再等一等（afe_ai_workers_wait）：
 * 改到一半的那一项改完、操作记录跟上了，进程才走。不然名字改了、记录还没写，就对不上了 */
static volatile int g_workers;

static void an_work_counted(afe_job *j) { an_work(j); __atomic_sub_fetch(&g_workers, 1, __ATOMIC_RELAXED); }
static void ex_work_counted(afe_job *j) { ex_work(j); __atomic_sub_fetch(&g_workers, 1, __ATOMIC_RELAXED); }

/* 起一个后台任务，记上「又多了一个在跑的」。起不来就把记上的那个减回去 */
static afe_job *run_counted(afe_app *a, afe_job_work work, afe_job_done done, void *user, const char *title) {
    __atomic_add_fetch(&g_workers, 1, __ATOMIC_RELAXED);
    afe_job *j = afe_job_run_async(a, work, done, user, title);
    if (!j) __atomic_sub_fetch(&g_workers, 1, __ATOMIC_RELAXED);
    return j;
}

void afe_ai_workers_wait(int ms) {
    for (int t = 0; t < ms && __atomic_load_n(&g_workers, __ATOMIC_RELAXED) > 0; t += 10) usleep(10000);
}

/* 改完以后刷新那个页签：选中这几项现在的名字 */
static void refresh_pane(afe_app *a, const afe_ai_task *t) {
    afe_pane *p = afe_pane_by_uid(a, t->pane_uid);
    if (!p || strcmp(p->dir.path, t->root) != 0) return;     /* 这个页签已经去了别处 */
    afe_name_list list;
    memset(&list, 0, sizeof list);
    for (int i = 0; i < t->op_n; i++) {
        const afe_ai_op *op = &t->ops[i];
        afe_names_add(&list, op->status == AFE_AI_S_DONE ? op->to : op->from);
    }
    if (list.count) {                                        /* 光标落在头一项上：cursor 是另一份，names 读完还要排序 */
        size_t n = strlen(list.names[0]) + 1;
        list.cursor = malloc(n);
        if (list.cursor) memcpy(list.cursor, list.names[0], n);
    }
    afe_pane_reload(a, p, afe_pane_index(a, p), &list);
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
            snprintf(t->message, sizeof t->message, "核对出 %d 项有问题，没有改名", bad);
        } else {
            for (int i = 0; i < x->n; i++) {
                afe_ai_op *op = &t->ops[x->plan[i].op];
                if (x->res[i].status > 0) {
                    op->status = x->res[i].status;
                    snprintf(op->error, sizeof op->error, "%s", x->res[i].error);
                }
            }
            recount(t);
            snprintf(t->journal, sizeof t->journal, "%s", x->journal);
            refresh_pane(a, t);
            if (x->undo) {
                t->state = (x->failed || t->ok > 0) ? AFE_AI_PARTIAL : AFE_AI_DONE;
                if (x->stopped)
                    snprintf(t->message, sizeof t->message, "撤销叫停了，改回了 %d 项", x->ok);
                else if (x->failed || t->ok > 0)
                    snprintf(t->message, sizeof t->message, "撤销了 %d 项，%d 项没改回去", x->ok, x->failed);
                else snprintf(t->message, sizeof t->message, "撤销了 %d 项", x->ok);
            } else if (x->recovery) {
                t->state = AFE_AI_RECOVERY;
                snprintf(t->message, sizeof t->message, "%s", x->error);
            } else if (x->ok == 0) {
                t->state = AFE_AI_FAILED;
                snprintf(t->message, sizeof t->message, "一项都没有改成。%s", x->n && x->res[0].error[0] ? x->res[0].error : "");
            } else {
                t->state = (x->failed || x->skipped) ? AFE_AI_PARTIAL : AFE_AI_DONE;
                if (x->ok == x->n) snprintf(t->message, sizeof t->message, "改好了 %d 项", x->ok);
                else snprintf(t->message, sizeof t->message, "改了 %d 项，%d 项没改%s", x->ok, x->n - x->ok, x->stopped ? "（叫停）" : "");
            }
        }
    }
    ex_free(x);
    free(j);
}

/* 起一个后台任务去改（改或者撤销）。成功时任务已经是 EXECUTING，ai->job 是那个后台任务。
 * back：起不来的时候任务退回哪个状态 */
static bool launch(afe_app *a, afe_ai_ex *x, const char *title, int back, const char *msg) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai->task;
    int was = t->state;
    t->state = AFE_AI_EXECUTING;
    t->ex_start_ms = now_ms();               /* agent 状态条数秒用 */
    t->message[0] = 0;
    ai->err[0] = 0;
    afe_job *j = run_counted(a, ex_work_counted, ex_done, x, title);
    if (!j) {
        t->state = back >= 0 ? back : was;
        t->message[0] = 0;
        snprintf(ai->err, sizeof ai->err, "%s", msg);
        ex_free(x);
        return false;
    }
    j->kind = AFE_JOB_AI;
    j->wake_ms = 100;
    ai->job = j;
    return true;
}

/* ------------------------------------------------------------------ */
/* 界面上的动作                                                        */
/* ------------------------------------------------------------------ */
int afe_ai_task_selected(const afe_ai_task *t) {
    int n = 0;
    for (int i = 0; t && i < t->op_n; i++) n += t->ops[i].selected != 0;
    return n;
}

void afe_ai_task_free(afe_ai_task *t) {
    if (!t) return;
    free(t->files);
    free(t->ops);
    free(t);
}

void afe_ai_task_begin(afe_app *a, afe_pane *p) {
    afe_ai *ai = a->ai;
    if (!ai || !p) return;
    if (ai->task && ai->task->state == AFE_AI_EXECUTING) {
        afe_note(a, "正在改名字", CUI_TONE_WARNING);
        return;
    }

    /* 选中的项目，按列表里的顺序。文件和文件夹都能改，替身不改 */
    afe_ai_file *files = calloc(AFE_AI_MAX_FILES, sizeof *files);
    if (!files) return;
    int n = 0, over = 0;
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (i < 0 || i >= p->dir.count || !p->sel.flags || !p->sel.flags[i]) continue;
        const afe_entry *e = &p->dir.items[i];
        if (e->is_link) continue;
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
        afe_note(a, "没有能改名的项目（替身不改名）", CUI_TONE_WARNING);
        return;
    }
    if (over) {
        char msg[160];
        snprintf(msg, sizeof msg, "一次最多 %d 项，略过 %d 项", AFE_AI_MAX_FILES, over);
        afe_note(a, msg, CUI_TONE_WARNING);
    }

    /* 上一个任务不要了。它那个后台任务还在跑的话叫停：回来的时候对不上号，自己收掉 */
    if (ai->job) { afe_job_cancel(ai->job); afe_job_unwatch(ai->job); ai->job = NULL; }
    afe_ai_task *t = calloc(1, sizeof *t);
    if (!t) { free(files); return; }
    afe_ai_task_free(ai->task);
    t->seq = ++g_seq;
    snprintf(t->id, sizeof t->id, "t-%lld-%llu", (long long)time(NULL), (unsigned long long)t->seq);
    snprintf(t->root, sizeof t->root, "%s", p->dir.path);
    t->state = AFE_AI_CREATED;
    t->pane_uid = p->uid;
    t->files = files;
    t->n = n;
    t->strategy = ai->opt_strategy < AFE_AI_STRAT_COUNT ? ai->opt_strategy : AFE_AI_STRAT_PLAIN;
    t->send_text = ai->opt_text;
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

void afe_ai_task_start(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_task *t = ai ? ai->task : NULL;
    if (!t || t->state != AFE_AI_CREATED) return;
    ai->err[0] = 0;
    afe_ai_cfg cfg;
    afe_ai_cfg_load(a, &cfg);
    if (!cfg.enabled) { snprintf(ai->err, sizeof ai->err, "AI 功能没有启用"); return; }
    if (!cfg.key[0]) { snprintf(ai->err, sizeof ai->err, "还没有填 API 密钥"); return; }
    if (!cfg.model[0]) { snprintf(ai->err, sizeof ai->err, "还没有填模型的名字"); return; }
    if (!afe_ai_url_check(cfg.url, NULL, 0, ai->err, sizeof ai->err)) return;

    /* 面板上选的（策略、项目名称、带不带正文）以点这一下的时候为准 */
    t->strategy = ai->opt_strategy < AFE_AI_STRAT_COUNT ? ai->opt_strategy : AFE_AI_STRAT_PLAIN;
    t->send_text = ai->opt_text;
    snprintf(t->project, sizeof t->project, "%s", ai->opt_project);

    afe_ai_an *x = calloc(1, sizeof *x);
    if (!x) { snprintf(ai->err, sizeof ai->err, "内存不够"); return; }
    x->a = a;
    x->task_seq = t->seq;
    x->cfg = cfg;
    snprintf(x->root, sizeof x->root, "%s", t->root);
    snprintf(x->system, sizeof x->system, "%s", t->system[0] ? t->system : AI_SYSTEM);
    x->strategy = t->strategy;
    snprintf(x->project, sizeof x->project, "%s", t->project);
    x->send_text = t->send_text;
    x->files = malloc((size_t)t->n * sizeof *x->files);
    x->sugg = calloc((size_t)t->n, sizeof *x->sugg);
    if (!x->files || !x->sugg) { an_free(x); snprintf(ai->err, sizeof ai->err, "内存不够"); return; }
    memcpy(x->files, t->files, (size_t)t->n * sizeof *x->files);
    x->n = t->n;

    t->state = AFE_AI_ANALYZING;
    t->batch = 0;
    t->an_start_ms = now_ms();               /* agent 状态条数秒用 */
    t->message[0] = 0;
    afe_job *j = run_counted(a, an_work_counted, an_done, x, "AI 正在分析文件名");
    if (!j) {
        t->state = AFE_AI_CREATED;
        an_free(x);
        snprintf(ai->err, sizeof ai->err, "起不了后台任务，稍后再试");
        return;
    }
    j->kind = AFE_JOB_AI;
    j->wake_ms = 120;
    ai->job = j;
}

void afe_ai_task_cancel(afe_app *a) {
    afe_ai *ai = a->ai;
    if (ai && ai->job && ai->task) afe_job_cancel(ai->job);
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
        snprintf(it->from, sizeof it->from, "%s", op->from);
        snprintf(it->to, sizeof it->to, "%s", op->to);
        snprintf(it->reason, sizeof it->reason, "%s", op->reason);
        it->fp = op->fp;
        it->have_fp = op->have_fp;
    }
    x->res_n = t->op_n;
    t->approved_revision = t->revision;
    launch(a, x, "AI 正在改名", AFE_AI_REVIEWING, "起不了后台任务，稍后再试");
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
    for (int i = t->op_n - 1; i >= 0; i--) {                   /* 倒着排：从最后改的那一项往回改 */
        const afe_ai_op *op = &t->ops[i];
        if (op->status == AFE_AI_S_PENDING) continue;
        afe_ai_item *it = &x->plan[x->n++];                    /* 没改成的也带着：操作记录里要留着它们原来的结果 */
        it->op = i;
        it->status = op->status;
        snprintf(it->from, sizeof it->from, "%s", op->from);
        snprintf(it->to, sizeof it->to, "%s", op->to);
        snprintf(it->reason, sizeof it->reason, "%s", op->reason);
        it->fp = op->fp;
        it->have_fp = op->have_fp;
    }
    for (int i = 0; i < x->n; i++) x->res[i].status = -1;      /* -1：这一趟没碰它，结果保持原样 */
    launch(a, x, "AI 正在撤销改名", -1, "起不了后台任务，撤销没有做，稍后再试");
}

void afe_ai_task_dismiss(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (ai->task && ai->task->state == AFE_AI_EXECUTING) return;    /* 正在改文件的时候不能走 */
    if (ai->job) { afe_job_cancel(ai->job); afe_job_unwatch(ai->job); ai->job = NULL; }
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
    long long ms = now_ms() - t->an_start_ms;
    return ms > 0 ? (float)ms / 1000.0f : 0;
}

float afe_ai_task_ex_seconds(const afe_ai_task *t) {
    if (!t || t->state != AFE_AI_EXECUTING || !t->ex_start_ms) return 0;
    long long ms = now_ms() - t->ex_start_ms;
    return ms > 0 ? (float)ms / 1000.0f : 0;
}
