#include "internal.h"
#include "../skills/input.h"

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

/* 整理任务的那一份：动作是 mkdir（建分类文件夹）和 move（挪进去），名字不改 */
static const char AI_SYSTEM_ORG[] =
    "你是文件管理器里的整理助手。用户想把当前文件夹里的东西按用途或类型归组到子文件夹里。\n"
    "输出 operations 数组，两种动作：\n"
    "- 新建一个分类文件夹：{\"action\":\"mkdir\",\"target_name\":\"文件夹名\",\"reason\":\"理由\"}\n"
    "- 把一项挪进某个文件夹：{\"action\":\"move\",\"file_id\":\"f001\",\"target_dir\":\"文件夹名\",\"reason\":\"理由\"}\n"
    "必须遵守：\n"
    "1. target_dir 必须是当前文件夹下的一个子文件夹的名字：可以是清单里已经有的文件夹，"
    "也可以是你先用 mkdir 建的。不许写到别的地方去。\n"
    "2. target_name 和 target_dir 都只是一个名字：不能带 / 或 \\\\，不能是 . 或 ..。\n"
    "3. 每一项最多被挪一次。挪动不改名字：move 之后它还是原来的名字。\n"
    "4. 拿不准归属的留在原地（不给它 move）。文件夹也可以被挪，但不要把文件夹挪进它自己。\n"
    "5. reason 不超过 20 个字。\n"
    "6. 只输出一个 JSON 对象，不要解释，不要用 Markdown。\n"
    "没有需要整理的就输出 {\"operations\":[]}。\n";

/* 看图改名的那一份：多了图片的说明（勾了「附带图片内容」用）*/
static const char AI_SYSTEM_IMG[] =
    "你是文件管理器里的重命名助手。用户选中了一些文件或文件夹，请你给每一项建议一个更清楚、规范的名字。\n"
    "请求的清单后面附了一些图片：user 消息里 image_seq 指出每张图对应清单里的哪一项，看到图的项目请根据图片内容起名。\n"
    "必须遵守：\n"
    "1. 文件：只改主文件名，扩展名必须和原来完全一样；原来没有扩展名的，不要加。\n"
    "   文件夹没有扩展名的说法，名字可以整个换，不要给它添点后缀。\n"
    "2. 新名字里不能有 / \\ : * ? \" < > | 这些字符，不能是 . 或 ..，不要以点或空格开头或结尾，"
    "最长 80 个字节（一个汉字算 3 个字节）。\n"
    "3. 名字已经清楚规范的可以不改：把 target_name 写成原来的名字。\n"
    "4. 只能用文件清单里给出的 file_id，一个文件最多出现一次。\n"
    "5. 没附图片、又没给你正文的项目，不要假装读过它的内容。\n"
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
    int kind;                     /* AFE_AI_TASK_*：改名 / 整理 */
    int strategy;  char project[64];  bool send_text;  bool send_images;
    afe_ai_file *files;  int n;   /* 清单的拷贝：身份、正文开头都在后台补上；图片只在用到的那一批里短暂地挂着 */
    afe_ai_sugg *sugg;  int sugg_n;
    int sugg_cap;                  /* sugg 实际有几格。改名每项至多一条；整理还能多出建文件夹的，得按任务种类留 */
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
        /* add_str 只存指针不拷贝：date 是这一轮的栈缓冲，下一轮就被盖掉了。得拷进文档里（add_strcpy），
         * 不然写请求的时候每一行的修改时间都成了最后一个文件的 */
        yyjson_mut_obj_add_strcpy(md, o, "modified", date);
        if (f->head[0]) yyjson_mut_obj_add_str(md, o, "text_head", f->head);
        if (f->img_attached) yyjson_mut_obj_add_int(md, o, "image_seq", f->img_seq);
        else if (x->send_images && f->kind == AFE_KIND_IMAGE)
            yyjson_mut_obj_add_str(md, o, "image", "这张的图片没有附上（读不到或超出大小、数量预算）");
        yyjson_mut_arr_append(arr, o);
    }
    char *files_json = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    if (!files_json) return NULL;

    if (x->kind == AFE_AI_TASK_ORGANIZE) {                /* 整理：没有命名策略那一套 */
        size_t cap = strlen(files_json) + strlen(folder) + 320;
        char *s = malloc(cap);
        if (s)
            snprintf(s, cap, "当前文件夹的名字：%s\n%s文件清单（JSON 数组，一共 %d 个）：\n%s\n请按系统提示里的格式输出。",
                     folder, x->send_text ? "带 text_head 的是正文的开头，只读了最前面的一点。\n" : "",
                     count, files_json);
        free(files_json);
        return s;
    }

    char head[640];
    if (x->strategy == AFE_AI_STRAT_PROJECT)
        snprintf(head, sizeof head, "%s（项目名称：%s）", strategy_text[x->strategy], x->project[0] ? x->project : folder);
    else snprintf(head, sizeof head, "%s", strategy_text[x->strategy]);
    size_t cap = strlen(files_json) + strlen(head) + strlen(folder) + 420;
    char *s = malloc(cap);
    if (s)
        snprintf(s, cap, "命名策略：%s\n当前文件夹的名字：%s\n%s%s文件清单（JSON 数组，一共 %d 个）：\n%s\n请按系统提示里的格式输出。",
                 head, folder, x->send_text ? "带 text_head 的是正文的开头，只读了最前面的一点。\n" : "",
                 x->send_images ? "清单后面跟着附带的图片：image_seq 指出每张对应哪一项。\n" : "",
                 count, files_json);
    free(files_json);
    return s;
}

/* 整理方案的展示顺序：mkdir 在前，move 按目标文件夹归组 */
static int org_op_cmp(const void *a, const void *b) {
    const afe_ai_op *oa = a, *ob = b;
    if (oa->action != ob->action) return oa->action == AFE_AI_A_MKDIR ? -1 : 1;
    int c = strcmp(oa->target_dir, ob->target_dir);
    if (c) return c;
    return strcmp(oa->to, ob->to);
}

/* 一张图片编成 data URL 以后有多长（不含收尾的空字符）：base64 每 3 个字节出 4 个字符 */
static long long image_url_len(const char *mime, uint64_t size) {
    return (long long)(strlen("data:") + strlen(mime) + strlen(";base64,") + (size + 2) / 3 * 4);
}

static void an_work(afe_job *j) {
    if (afe_job_cancelled(j)) return;
    afe_ai_an *x = j->user;
    x->t0 = afe_rename_now_ms();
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

    /* 带图的批次小一点：每张图都是几千 KB 的 base64，40 个一批请求大到没法发 */
    int batch_n = x->send_images ? AFE_AI_BATCH_IMG : AFE_AI_BATCH;
    x->batches = (kept + batch_n - 1) / batch_n;
    afe_job_set_total(j, 0, x->batches);
    const char *sys = x->system[0] ? x->system : AI_SYSTEM;
    char folder[AFE_NAME_MAX];
    snprintf(folder, sizeof folder, "%s", afe_path_last(x->root));
    for (int b = 0; b < x->batches; b++) {
        if (afe_job_cancelled(j)) { close(dfd); return; }    /* 叫停了：半份建议不要 */
        x->batch = b;
        int from = b * batch_n, count = AFE_MIN(batch_n, kept - from);
        /* 这一批发哪几张图：一个请求里图片的总量有预算，放不下的只发元数据（清单里注明）。
         * 图到要用的时候才读、这一批问完就放：手里最多只有一个请求的量，不把整个任务的图都堆在内存里 */
        const char *imgs[AFE_AI_BATCH_IMG];
        int img_n = 0;
        long long img_bytes = 0;
        for (int i = from; i < from + count; i++) {
            afe_ai_file *f = &x->files[i];
            f->img_attached = false;
            if (!x->send_images || f->kind != AFE_KIND_IMAGE) continue;
            char ext[16];
            afe_skill_item_ext(ext, sizeof ext, f->name);
            const char *mime = afe_skill_image_mime(ext);
            if (!mime) continue;                             /* 不是认得的图片格式：只发元数据 */
            if (img_bytes + image_url_len(mime, f->size) > (long long)AFE_AI_IMG_BUDGET) continue;   /* 放不下：不白读 */
            /* 相对这个文件夹、不跟进替身地打开，再连指纹核对一遍：读到的得是清单里核对过的那一个文件，
             * 不是中途被换上来的别的什么 */
            int ifd = openat(dfd, f->name, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
            struct stat ist;
            afe_ai_fp now;
            if (ifd >= 0) {
                if (fstat(ifd, &ist) == 0 && S_ISREG(ist.st_mode)) {
                    afe_ai_fp_of(&ist, &now);
                    if (afe_ai_fp_same(&now, &f->fp)) afe_skill_read_image_fd(ifd, ext, &f->image, NULL, 0);
                }
                close(ifd);
            }
            if (!f->image) continue;                         /* 读不成（太大、变了、读不了）：清单里会注明没有附上 */
            f->img_attached = true;
            f->img_seq = img_n + 1;
            img_bytes += (long long)strlen(f->image);
            imgs[img_n++] = f->image;
        }
        char *user = build_user(x, from, count, folder);
        char *text = NULL;
        bool ok = user && (x->kind == AFE_AI_TASK_ORGANIZE
            ? afe_ai_chat(&x->cfg, sys, user, AI_MAX_TOKENS, &j->cancel, &text, x->error, sizeof x->error)
            : img_n
            ? afe_ai_chat_images(&x->cfg, sys, user, imgs, img_n, AI_MAX_TOKENS, &j->cancel, &text, x->error, sizeof x->error)
            : afe_ai_chat(&x->cfg, sys, user, AI_MAX_TOKENS, &j->cancel, &text, x->error, sizeof x->error));
        free(user);
        if (!ok) {
            if (afe_job_cancelled(j)) { close(dfd); return; }   /* 是用户叫停的：不算失败，收尾时按「已取消」算 */
            if (!x->error[0]) snprintf(x->error, sizeof x->error, "内存不够，发不出请求");
            x->failed = 1;
            close(dfd);
            return;
        }
        /* 问完了：这一批的图放掉（下面的解析、后面的批次都用不着它们了）*/
        for (int i = from; i < from + count; i++) { free(x->files[i].image); x->files[i].image = NULL; }
        int k = x->kind == AFE_AI_TASK_ORGANIZE
            ? afe_ai_plan_parse_organize(text, x->files + from, count, from, x->sugg + x->sugg_n,
                                         x->sugg_cap - x->sugg_n, x->error, sizeof x->error)
            : afe_ai_plan_parse(text, x->files + from, count, from, x->sugg + x->sugg_n,
                                x->sugg_cap - x->sugg_n, x->error, sizeof x->error);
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
        snprintf(op->reason, sizeof op->reason, "%s", s->reason);
        op->action = s->action;
        if (s->action == AFE_AI_A_MKDIR) {                /* 不挪东西：没有源、没有指纹，只有要建的名字 */
            op->file = -1;
            snprintf(op->to, sizeof op->to, "%s", s->to);
            snprintf(op->orig_to, sizeof op->orig_to, "%s", op->to);
            continue;
        }
        const afe_ai_file *f = &x->files[s->file];
        op->file = s->file;
        snprintf(op->from, sizeof op->from, "%s", f->name);
        if (s->action == AFE_AI_A_MOVE) {                 /* 目标路径本地拼（模型只给一层文件夹名）*/
            snprintf(op->target_dir, sizeof op->target_dir, "%s", s->target_dir);
            /* 两个名字各自合规（各 ≤255 字节）正好放得下；放不下说明模型给的目标文件夹太长。
             * 不悄悄截断：截出来的路径要么是另一个名字、要么是别的文件夹 */
            if (snprintf(op->to, sizeof op->to, "%s/%s", s->target_dir, f->name) >= (int)sizeof op->to) {
                x->failed = 1;
                snprintf(x->error, sizeof x->error, "模型给的目标文件夹名字太长（「%.32s」），这份方案不要了", s->target_dir);
                close(dfd);
                return;
            }
            snprintf(op->orig_to, sizeof op->orig_to, "%s", op->to);
            op->fp = f->fp;
            op->have_fp = f->have_fp;
            continue;
        }
        snprintf(op->to, sizeof op->to, "%s", s->to);
        snprintf(op->orig_to, sizeof op->orig_to, "%s", s->to);
        op->fp = f->fp;
        op->have_fp = f->have_fp;
        afe_ai_op_fix_ext(op, f->kind);
        snprintf(op->orig_to, sizeof op->orig_to, "%s", op->to);
    }
    x->op_n = x->sugg_n;
    if (x->kind == AFE_AI_TASK_ORGANIZE) {                /* 预览按「先建文件夹、再挪进去」排，同一个目标的挨在一起 */
        qsort(x->ops, (size_t)x->op_n, sizeof *x->ops, org_op_cmp);
    }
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
    if (x->files)                                       /* 清单还在自己手里：图片也一起放掉 */
        for (int i = 0; i < x->n; i++) free(x->files[i].image);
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
        afe_ai_files_free(t->files, t->n);                 /* 上一份清单（可能带着图）放掉 */
        free(t->ops);
        t->files = x->files;  x->files = NULL;      /* 清单连同身份交还给任务（图片在每一批问完时就放了）*/
        t->n = x->n;
        t->ops = x->ops;      x->ops = NULL;
        t->op_n = x->op_n;
        t->an_ms = x->t0 ? (int)(afe_rename_now_ms() - x->t0) : 0;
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
}

static void an_work_counted(afe_job *j) { an_work(j); afe_rename_worker_finished(); }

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

    /* 面板上选的（策略、项目名称、带不带正文、带不带图）以点这一下的时候为准。
     * 带不带图还得看设置里「支持图片输入」这会儿开没开：勾了以后又把它关掉的，一张图都不发 */
    t->strategy = ai->opt_strategy < AFE_AI_STRAT_COUNT ? ai->opt_strategy : AFE_AI_STRAT_PLAIN;
    t->send_text = ai->opt_text;
    t->send_images = ai->opt_images && afe_ai_vision(a);
    snprintf(t->project, sizeof t->project, "%s", ai->opt_project);

    afe_ai_an *x = calloc(1, sizeof *x);
    if (!x) { snprintf(ai->err, sizeof ai->err, "内存不够"); return; }
    x->a = a;
    x->task_seq = t->seq;
    x->cfg = cfg;
    snprintf(x->root, sizeof x->root, "%s", t->root);
    x->kind = t->kind;
    snprintf(x->system, sizeof x->system, "%s",
             t->system[0] ? t->system
             : t->kind == AFE_AI_TASK_ORGANIZE ? AI_SYSTEM_ORG
             : t->send_images ? AI_SYSTEM_IMG : AI_SYSTEM);
    x->strategy = t->strategy;
    snprintf(x->project, sizeof x->project, "%s", t->project);
    x->send_text = t->send_text;
    /* 整理不看图：它面对的是整个文件夹，图一张张发又贵又没必要 */
    x->send_images = t->send_images && t->kind != AFE_AI_TASK_ORGANIZE;
    x->files = malloc((size_t)t->n * sizeof *x->files);
    /* 建议最多有几条：改名每一项至多一条；整理每一项至多被挪一次，另外还能建文件夹（解析器按「条数不超过
     * 两倍的项数」把关）。只按项数留的话，「建一个文件夹、把所有项都挪进去」就是最平常的方案，也会写出去 */
    x->sugg_cap = t->kind == AFE_AI_TASK_ORGANIZE ? t->n * 2 : t->n;
    x->sugg = calloc((size_t)x->sugg_cap, sizeof *x->sugg);
    if (!x->files || !x->sugg) { an_free(x); snprintf(ai->err, sizeof ai->err, "内存不够"); return; }
    memcpy(x->files, t->files, (size_t)t->n * sizeof *x->files);
    for (int i = 0; i < t->n; i++) t->files[i].image = NULL;   /* 图片的包袱移交给了拷贝：两份清单别抱着同一张图 */
    x->n = t->n;

    t->state = AFE_AI_ANALYZING;
    t->batch = 0;
    t->an_start_ms = afe_rename_now_ms();               /* agent 状态条数秒用 */
    t->message[0] = 0;
    afe_job *j = afe_rename_run(a, an_work_counted, an_done, x, "AI 正在分析文件名");
    if (!j) {
        t->state = AFE_AI_CREATED;
        an_free(x);
        snprintf(ai->err, sizeof ai->err, "起不了后台任务，稍后再试");
        return;
    }
    j->wake_ms = 120;
    ai->job = j;
}
