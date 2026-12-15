/*
 * dupe_advise.c —— 重复文件清理里「AI 建议每组保留哪份」这一棒
 *
 * 建议不过是建议：解析不合格就当它没说，每组默认保留最旧的一份（扫描时定的），
 * 用户在面板上随时能换。建议并回任务在 advise_done，界面线程上做。
 */
#include "internal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

static const char AI_DUPE_SYSTEM[] =
    "你是文件管理器里的重复文件清理助手。用户有一批完全相同的重复文件，按组列出。"
    "每一组请建议保留哪一份：一般保留最完整、最新、或放在主目录下的那份。"
    "只输出一个 JSON 对象，格式：\n"
    "{\"keep\":[{\"group\":1,\"file\":\"那一份的相对路径\"}]}\n"
    "file 必须是这一组列出的成员之一；拿不准的组可以不写。不要解释。";

typedef struct {
    afe_app *a;
    uint64_t seq;
    afe_ai_cfg cfg;
    char body[16384];              /* 发给模型的分组摘要 */
    int listed;                    /* 摘要里列了前几组（放不下的是后面的组）：建议只认这个范围里的 */
    afe_ai_dupe *snapshot;         /* 建议写进这份快照，收尾时并回任务 */
    bool cancelled;
} advise_ctx;

static void advise_free(advise_ctx *x) {
    if (!x) return;
    free(x->snapshot);
    free(x);
}

/* 往摘要后面接一段。o 永远指着结尾的空字符（小于 cap）；这一段放不下就返回 false、o 不动，
 * 缓冲里截断的尾巴用空字符盖掉。snprintf 截断时返回的是「本来要写的长度」，直接拿它累加会让
 * o 越过 cap、下一次 cap - o 无符号下溢——所以成败在这儿判清楚 */
static bool advise_append(char *out, size_t cap, size_t *o, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *o) { out[*o] = 0; return false; }
    *o += (size_t)n;
    return true;
}

/* 发给模型的分组摘要。整组整组地放：放不下的组不列（结尾注明还有几组），AI 只对列出来的组给建议，
 * 没列出来的用本地默认。一组都放不下返回 false——那就不用问了。listed_out：列了几组（列的是开头的这几组）*/
static bool advise_build_body(const afe_ai_dupe *d, char *out, size_t cap, int *listed_out) {
    size_t o = 0;
    out[0] = 0;
    if (!advise_append(out, cap, &o, "重复文件的分组（每组内容完全相同，file 写成员的相对路径）：\n")) return false;
    int listed = 0;
    for (int i = 0; i < d->group_n; i++) {
        const afe_dupe_group *g = &d->group[i];
        if (g->n <= 0) continue;
        size_t start = o;
        if (!advise_append(out, cap, &o, "第 %d 组（%d 份，每份 %llu 字节）：\n", i + 1, g->n,
                           (unsigned long long)g->member[0].size)) {
            o = start;
            out[o] = 0;
            break;
        }
        bool whole = true;                                /* 这一组得列全：免得 AI 保了一个没列出来的 */
        for (int k = 0; k < g->n && whole; k++)
            whole = advise_append(out, cap, &o, "- %s\n", g->member[k].path);
        if (!whole) { o = start; out[o] = 0; break; }
        listed++;
    }
    if (!listed) return false;
    if (listed < d->group_n)
        (void)advise_append(out, cap, &o, "（还有 %d 组没有列出来，不用管它们）\n", d->group_n - listed);
    *listed_out = listed;
    return true;
}

static void advise_work(afe_job *j) {
    advise_ctx *x = j->user;
    char *text = NULL;
    char err[192];
    bool ok = afe_ai_chat(&x->cfg, AI_DUPE_SYSTEM, x->body, 2048, &j->cancel, &text, err, sizeof err);
    if (afe_job_cancelled(j)) { free(text); x->cancelled = true; return; }
    if (!ok) { free(text); return; }                      /* 模型没答上来：用本地默认，不出错 */

    /* 宽松地读：读不出期望的形状就整个当它没说 */
    yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
    free(text);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc), *arr = yyjson_obj_get(root, "keep");
    if (yyjson_is_arr(arr)) {
        size_t idx, max_idx;
        yyjson_val *v;
        yyjson_arr_foreach(arr, idx, max_idx, v) {
            yyjson_val *gv = yyjson_obj_get(v, "group"), *fv = yyjson_obj_get(v, "file");
            if (!yyjson_is_str(fv)) continue;
            /* 组号是正整数，解析器记成无符号；先验范围、再减一——按 int 读再减一的话最小的那个 int 会溢出，
             * 64 位的最小值减一也是未定义行为。没列出来的组它没见过，不听它的 */
            int64_t gi = -1;
            if (yyjson_is_sint(gv)) {
                int64_t g = yyjson_get_sint(gv);
                if (g >= 1 && g <= (int64_t)x->listed) gi = g - 1;
            } else if (yyjson_is_uint(gv)) {
                uint64_t gu = yyjson_get_uint(gv);
                if (gu >= 1 && gu <= (uint64_t)x->listed) gi = (int64_t)(gu - 1);
            }
            if (gi < 0 || gi >= x->listed) continue;
            afe_dupe_group *g = &x->snapshot->group[gi];
            int hit = -1;
            for (int k = 0; k < g->n; k++)
                if (!strcmp(g->member[k].path, yyjson_get_str(fv))) { hit = k; break; }
            if (hit < 0) continue;                        /* 它保了个组里没有的：不听 */
            for (int k = 0; k < g->n; k++) {
                g->member[k].keep = k == hit;
                g->member[k].selected = k != hit;
            }
            x->snapshot->ai_advised = true;
        }
    }
    yyjson_doc_free(doc);
}

static void advise_done(afe_job *j) {
    advise_ctx *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    /* 工作函数检查过一次叫停，但用户在那之后、这一回调之前也可能点了「叫停」：
     * 这时任务不该带着建议进预览，得跟早一点叫停的一个样 */
    if (x->cancelled || (ai && afe_job_cancelled(j))) x->cancelled = true;
    if (ai && ai->dupe && ai->dupe->seq == x->seq && ai->dupe->state == AFE_DUPE_ANALYZING) {
        afe_ai_dupe *d = ai->dupe;
        if (ai->advise_job == j) ai->advise_job = NULL;
        if (x->cancelled) {
            d->state = AFE_DUPE_CANCELLED;
            snprintf(d->message, sizeof d->message, "叫停了");
        } else {
            /* 快照里的建议并回任务：keep/selected 按组照抄 */
            for (int i = 0; i < d->group_n; i++)
                for (int k = 0; k < d->group[i].n && k < x->snapshot->group[i].n; k++) {
                    d->group[i].member[k].keep = x->snapshot->group[i].member[k].keep;
                    d->group[i].member[k].selected = x->snapshot->group[i].member[k].selected;
                }
            d->ai_advised = x->snapshot->ai_advised;
            d->selected = dupe_count_selected(d);
            d->state = AFE_DUPE_REVIEWING;
            /* 扫描到上限、没能核对的提示跟着结果走：有没有建议都不该把它挤掉 */
            char caveat[128];
            dupe_scan_caveat(d, caveat, sizeof caveat);
            snprintf(d->message, sizeof d->message, "发现了 %d 组重复%s%s", d->group_n,
                     d->ai_advised ? "（AI 建议了保留哪份）" : "", caveat);
        }
    }
    advise_free(x);
}
static void advise_work_counted(afe_job *j) { advise_work(j); afe_rename_worker_finished(); }   /* 退出时的等待靠这个计数归零 */

/* 让 AI 建议每组保留哪份。接上了返回 true（任务转去 ANALYZING，收尾在 advise_done）；
 * 分组摘要一组都装不下、或者起不了任务，返回 false——调用方接着进预览，本地默认照旧 */
bool dupe_advise_start(afe_app *a, afe_ai_dupe *d) {
    advise_ctx *ax = calloc(1, sizeof *ax);
    if (!ax) return false;
    ax->a = a;
    ax->seq = d->seq;
    afe_ai_cfg_load(a, &ax->cfg);
    if (!advise_build_body(d, ax->body, sizeof ax->body, &ax->listed)) { free(ax); return false; }
    ax->snapshot = malloc(sizeof *ax->snapshot);
    if (!ax->snapshot) { advise_free(ax); return false; }
    memcpy(ax->snapshot, d, sizeof *ax->snapshot);
    ax->snapshot->message[0] = 0;
    afe_job *aj = afe_rename_run(a, advise_work_counted, advise_done, ax, "AI 正在建议保留哪份");
    if (!aj) { advise_free(ax); return false; }
    aj->wake_ms = DUPE_WAKE_MS;
    a->ai->advise_job = aj;
    d->state = AFE_DUPE_ANALYZING;
    return true;
}
