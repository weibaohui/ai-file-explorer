#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "result.h"
#include "../skills/input.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* ------------------------------------------------------------------ */
/* 面板上的对话（output=panel）：追问、重新生成、放掉                     */
/* ------------------------------------------------------------------ */

/* 把一轮挂进对话（text 的所有权交给对话；model 是这条回答实际用的模型，malloc 存进
 * 轮次里——追问可能换了模型，老回答的署名不该跟着改）。放不下时释放 text 并返回 false */
bool afe_result_push(afe_ai_result *res, bool mine, char *text, const char *model) {
    if (!text) return false;
    if (res->turn_n == res->turn_cap) {
        int cap = res->turn_cap ? res->turn_cap * 2 : 8;
        afe_ai_turn *grown = realloc(res->turns, (size_t)cap * sizeof *grown);
        if (!grown) { free(text); return false; }
        res->turns = grown;
        res->turn_cap = cap;
    }
    res->turns[res->turn_n].mine = mine;
    res->turns[res->turn_n].text = text;
    res->turns[res->turn_n].model = model && *model ? strdup(model) : NULL;
    res->turns[res->turn_n].tokens = 0;
    res->turn_n++;
    return true;
}

/* 把一场对话整个放掉（turns、最初的请求原文这些）*/
static void result_free(afe_ai_result *res) {
    if (!res) return;
    for (int i = 0; i < res->turn_n; i++) { free(res->turns[i].text); free(res->turns[i].model); }
    free(res->turns);
    free(res->user0);
    if (res->follow) afe_job_cancel(res->follow);    /* 还在跑的追问：收尾发现对话没了，自己把话咽回去 */
    free(res);
}

void afe_ai_result_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->result) return;
    afe_ai_result *res = ai->result;
    ai->result = NULL;
    result_free(res);
}

/* 把一场对话收进历史（最近用过的在前；留几场看 ai.history，0 是不留）。
 * 同一个文件在历史里已有旧场：先扔掉它——一个文件留一场 */
void afe_result_archive(afe_app *a, afe_ai_result *res) {
    afe_ai *ai = a->ai;
    if (!ai || !res) return;
    if (ai->result == res) ai->result = NULL;         /* 先解除当前引用：max=0 时下面直接放掉它 */
    int max = afe_ai_history_max(a);
    if (max == 0) { result_free(res); return; }
    for (int i = 0; i < ai->hist_n; i++) {           /* 同一文件的旧场让位 */
        if (!strcmp(ai->hist[i]->src_path, res->src_path)) {
            result_free(ai->hist[i]);
            memmove(ai->hist + i, ai->hist + i + 1, (size_t)(ai->hist_n - i - 1) * sizeof *ai->hist);
            ai->hist_n--;
            break;
        }
    }
    if (ai->hist_n >= max) {                          /* 满了：最旧的让位 */
        result_free(ai->hist[ai->hist_n - 1]);
        ai->hist_n--;
    }
    memmove(ai->hist + 1, ai->hist, (size_t)ai->hist_n * sizeof *ai->hist);
    ai->hist[0] = res;
    ai->hist_n++;
}

/* 「完成」：当前这场收进历史（误点能切回来），面板收起 */
void afe_ai_result_finish(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->result) return;
    afe_ai_result *res = ai->result;
    afe_result_archive(a, res);
}

int afe_ai_history_count(const afe_app *a) { return a->ai ? a->ai->hist_n : 0; }

const afe_ai_result *afe_ai_history_at(const afe_app *a, int i) {
    return (a->ai && i >= 0 && i < a->ai->hist_n) ? a->ai->hist[i] : NULL;
}

/* 切到历史里的第 i 场：它成为当前场，原当前场进历史。
 * 有回答正在生成（首答或追问）时不动：切走会让生成中的任务找不到对话 */
bool afe_ai_history_pick(afe_app *a, int i) {
    afe_ai *ai = a->ai;
    if (!ai || ai->skill_job || (ai->result && ai->result->follow)) return false;
    if (i < 0 || i >= ai->hist_n) return false;
    afe_ai_result *res = ai->hist[i];
    memmove(ai->hist + i, ai->hist + i + 1, (size_t)(ai->hist_n - i - 1) * sizeof *ai->hist);
    ai->hist_n--;
    if (ai->result) afe_result_archive(a, ai->result);
    ai->result = res;
    ai->result_version++;
    return true;
}

/* 退出收尾：历史整段放掉（当前场由 afe_ai_result_release 管）*/
void afe_ai_hist_clear(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    for (int i = 0; i < ai->hist_n; i++) result_free(ai->hist[i]);
    ai->hist_n = 0;
}

/* 追问的后台任务：system 还是技能的 SKILL.md，user 是拼好的「之前的对话 + 新问题」。
 * image 非空（重新生成图片对话的第一轮）就照原样带上 */
typedef struct afe_follow_req {
    afe_app *a;
    afe_ai_cfg cfg;
    afe_ai_stream stream;
    char system[8192];
    char *user;                    /* 拼好的 user 消息（malloc）*/
    char *image;                   /* 图片的 data URL（重新生成图片对话的第一轮才有）*/
    bool ok;
    char err[192];
} afe_follow_req;

static void follow_work(afe_job *j) {
    afe_follow_req *x = j->user;
    x->ok = afe_ai_chat_stream(&x->cfg, x->system, x->user, x->image, x->cfg.max_tokens, &j->cancel,
                               &x->stream, x->err, sizeof x->err);
}

static void follow_done(afe_job *j) {
    afe_follow_req *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai) {
        if (ai->stream == &x->stream) ai->stream = NULL;
        afe_ai_result *res = ai->result;
        if (res && res->follow == j) {                /* 还是同一场对话：回答挂上去；对话换过了就只把任务清掉 */
            res->follow = NULL;
            if (x->ok) {
                char *answer = afe_ai_stream_take(&x->stream);
                if (answer && answer[0]) {
                    if (!afe_result_push(res, false, answer, x->cfg.model)) {
                        afe_note(a, "内存不够，无法保存回答", CUI_TONE_DANGER);
                        goto cleanup;
                    }
                    long ptok = 0, ctok = 0;
                    afe_ai_stream_usage(&x->stream, &ptok, &ctok);
                    res->turns[res->turn_n - 1].tokens = ctok;   /* 这条回答的 token 消耗 */
                    res->ctx_used = ptok + ctok;
                    ai->result_version++;             /* 新的一轮有自己的滚动位置 */
                } else {
                    free(answer);
                    afe_note(a, "模型的回答是空的", CUI_TONE_DANGER);
                }
            } else {
                afe_note(a, x->err, CUI_TONE_DANGER);
            }
        }
    }
cleanup:
    afe_ai_stream_free(&x->stream);
    free(x->user);
    free(x->image);
    free(x);
}

/* 拼追问的 user 消息：最初的请求原文 + 到目前为止的对话，末尾是新的问题。
 * 文件正文在最初的请求里，回答要接得上就原样带上。对话带最近几轮（ai.follow_turns，
 * 默认 8），更早的略去——上下文太长模型抓不住重点，请求也越拖越大 */
static char *follow_build_user(const afe_ai_result *res, const char *q, int turns_max) {
    size_t un = res->user0 ? strlen(res->user0) : 0;
    size_t cap = un + 2048;
    int from = res->turn_n - 1 - turns_max;
    if (from < 0) from = 0;
    for (int i = from; i < res->turn_n; i++) cap += strlen(res->turns[i].text) + 16;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t o = (size_t)snprintf(out, cap, "之前你为文件 %s 回答过。这是同一件事的延续：\n\n【用户最初的请求】\n%s\n\n【之后的对话】\n",
                                res->src, res->user0 && res->user0[0] ? res->user0 : "（原话没留下）");
    if (from > 0) o += (size_t)snprintf(out + o, cap - o, "（更早的问答略去了）\n");
    for (int i = from; i < res->turn_n - 1; i++) {    /* 最后一条是新问题，单独写在末尾 */
        if (o + strlen(res->turns[i].text) + 32 >= cap) break;
        o += (size_t)snprintf(out + o, cap - o, "%s：%s\n", res->turns[i].mine ? "用户" : "助手", res->turns[i].text);
    }
    snprintf(out + o, cap - o, "\n现在用户接着问：%s\n只回答这个新问题。", q);
    return out;
}

/* follow_req 需要一张图时（重新生成图片对话的第一轮）在这里读好带过去 */
static void follow_start(afe_app *a, const char *q, char *image /* malloc 的 data URL，所有权跟进来 */) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai->result;
    if (!res || res->follow || !q || !*q) {
        free(image);
        return;
    }
    if (!afe_ai_ready(a)) { afe_note(a, "还没有启用 AI", CUI_TONE_WARNING); free(image); return; }
    if (ai->skill_job) { afe_note(a, "上一次转换还在跑", CUI_TONE_WARNING); free(image); return; }

    afe_follow_req *x = calloc(1, sizeof *x);
    if (!x) { afe_note(a, "内存不够，问题没发出去", CUI_TONE_WARNING); free(image); return; }
    x->a = a;
    afe_ai_cfg_load(a, &x->cfg);
    snprintf(x->system, sizeof x->system, "%s", res->system);
    x->user = follow_build_user(res, q, afe_ai_follow_turns(a));
    x->image = image;                                 /* 有就带上（图片技能的重新生成）*/
    if (!x->user) { free(x->image); free(x); afe_note(a, "内存不够，问题没发出去", CUI_TONE_WARNING); return; }

    afe_ai_stream_init(&x->stream);
    afe_job *job = afe_job_run(a, AFE_JOB_AI, follow_work, follow_done, x, "AI 正在回答");
    if (!job) { afe_ai_stream_free(&x->stream); free(x->user); free(x->image); free(x); afe_note(a, "系统这会儿起不了新的线程，问题没发出去", CUI_TONE_WARNING); return; }
    job->wake_ms = 60;
    res->follow = job;
    ai->stream = &x->stream;
}

/* 面板对话的追问：把问题挂成一轮（mine），后台接着原来的对话问模型，回答流式回来 */
void afe_ai_result_follow(afe_app *a, const char *q) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai ? ai->result : NULL;
    if (!res || res->follow) return;
    if (!q || !*q) return;
    if (!afe_result_push(res, true, strdup(q), NULL)) { afe_note(a, "内存不够，问题没发出去", CUI_TONE_WARNING); return; }
    follow_start(a, q, NULL);
}

/* 重新生成最后一条回答：把最后一轮回答扔掉，按它前面的那个问题重新问一遍。
 * 还没追问过（对话就是请求 + 回答）：按最初的请求原样重发——图片对话把图片
 * 重新读出来附上（图片在首答发完就放了，重发得重读） */
void afe_ai_result_regenerate(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai ? ai->result : NULL;
    if (!res || res->follow) return;
    int last_mine = -1;
    for (int i = 0; i < res->turn_n; i++)
        if (res->turns[i].mine) last_mine = i;
    if (last_mine < 0) return;
    if (last_mine == 0 && !res->user0) {
        /* 第一轮的请求压根没有发出去过（文件夹没读成、图片没读成）：user0 连空串都没存下。
         * 没有原文可重发，硬发的话模型只会收到一句「原话没留下」。让它重新跑一次技能。
         * 存下了空串的（模板渲染出来就是空的）是真发出去过的，照样能重新生成 */
        afe_note(a, "第一次的请求没有发出去过，重新生成用不上：请重新运行一次这个技能", CUI_TONE_WARNING);
        return;
    }
    if (last_mine + 1 < res->turn_n && !res->turns[last_mine + 1].mine) {
        free(res->turns[last_mine + 1].text);         /* 旧的那条回答不要了 */
        free(res->turns[last_mine + 1].model);
        memmove(res->turns + last_mine + 1, res->turns + last_mine + 2,
                (size_t)(res->turn_n - last_mine - 2) * sizeof *res->turns);
        res->turn_n--;
    }
    /* 重发的是第一轮请求、而且这一场是图片对话：把源文件重新读成 data URL 附上。
     * 读不成（文件没了、坏了）就不带图问——至少话还在 */
    char *image = NULL;
    if (res->in_image && last_mine == 0) {
        char ext[16] = "";
        const char *dot = strrchr(res->src_path, '.');
        if (dot && dot != res->src_path) afe_skill_norm_ext(ext, sizeof ext, dot + 1);
        char err[192];
        if (!afe_skill_read_image(res->src_path, ext, &image, err, sizeof err))
            afe_note(a, err, CUI_TONE_WARNING);       /* 图没了：还是把话发出去，模型能靠历史接上 */
    }
    follow_start(a, res->turns[last_mine].text, image);
}
