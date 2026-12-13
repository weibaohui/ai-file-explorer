/*
 * ai_client.c —— 跟模型说话：把一段话发过去，把回答读回来
 *
 * 用的是 OpenAI 兼容的那一套（POST {接口地址}/chat/completions，Authorization: Bearer 密钥），
 * MiniMax、OpenAI 这些都认。重命名方案的分析一次发过去、等一整段回答（回答是 JSON，流式没意义）；
 * 面板上的技能对话走 afe_ai_chat_stream：stream:true，回答一段一段到（SSE），
 * 服务器不支持流式就退回整段 JSON 的老读法，两边一个口味。
 *
 * 这里只管「说」和「听」：
 *   - 说的内容（系统提示、文件清单）由 rename/analyze.c 拼好传进来；
 *   - 听回来的正文原样交给 ai_plan.c 去严格地读，这里不猜、不补救；
 *   - 出了错翻译成一句给用户看的话。服务端的原话里要是把密钥带回来了，先抹掉再说。
 */
#include "client.h"
#include "ai_http.h"
#include "../core/text.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define AI_MAX_REPLY  (2u << 20)   /* 回答最多收这么多字节 */
#define AI_SAY_MAX    160          /* 服务端的解释最多转述这么多 */

/* 把 text 里的密钥抹成 ***（有的服务器报错时会把收到的密钥原样写回来；回答的正文也一样要抹：
 * 理由要显示在面板上、写进操作记录）*/
static void scrub(char *s, const char *key) {
    size_t kl = strlen(key);
    if (!s || kl < 8) return;
    for (char *at = strstr(s, key); at; at = strstr(at + kl, key)) memset(at, '*', kl);
}

/* 统一的「没成」：写一句给用户看的话（已经抹掉密钥）*/
static bool fail(char *err, size_t cap, const afe_ai_cfg *c, const char *fmt, ...) {
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
        scrub(err, c ? c->key : "");
    }
    return false;
}

/* 服务器在回答里解释了什么（error.message、message），抄前几句下来，换成一行 */
static void server_say(const char *body, const afe_ai_cfg *c, char *out, size_t cap) {
    out[0] = 0;
    if (!body) return;
    yyjson_doc *doc = yyjson_read(body, strlen(body), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc), *e = yyjson_obj_get(root, "error"), *m = NULL;
    const char *msg = NULL;
    if (yyjson_is_str(e)) msg = yyjson_get_str(e);
    else if (yyjson_is_obj(e)) {
        m = yyjson_obj_get(e, "message");
        if (yyjson_is_str(m)) msg = yyjson_get_str(m);
    }
    if (!msg) {
        m = yyjson_obj_get(root, "message");
        if (yyjson_is_str(m)) msg = yyjson_get_str(m);
    }
    if (msg) {
        snprintf(out, cap, "%s", msg);
        afe_ai_cut_utf8(out, cap);
        for (char *p = out; *p; p++)                       /* 换行压成空格，只留一行 */
            if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
        scrub(out, c->key);
    }
    yyjson_doc_free(doc);
}

/* 出错时把服务器的解释附在后面 */
static bool fail_say(char *err, size_t cap, const afe_ai_cfg *c, const char *say, const char *fmt, ...) {
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
        scrub(err, c->key);
        if (say && say[0]) {
            size_t n = strlen(err);
            snprintf(err + n, cap - n, "（服务器说：%s）", say);
        }
    }
    return false;
}

static char *build_body(const afe_ai_cfg *c, const char *system, const char *user,
                        const char *const *images, int n_images, int max_tokens, bool stream) {
    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
    if (!md) return NULL;
    yyjson_mut_val *root = yyjson_mut_obj(md);
    yyjson_mut_doc_set_root(md, root);
    yyjson_mut_obj_add_str(md, root, "model", c->model);
    yyjson_mut_val *msgs = yyjson_mut_arr(md);
    if (system && *system) {
        yyjson_mut_val *m = yyjson_mut_obj(md);
        yyjson_mut_obj_add_str(md, m, "role", "system");
        yyjson_mut_obj_add_str(md, m, "content", system);
        yyjson_mut_arr_append(msgs, m);
    }
    yyjson_mut_val *u = yyjson_mut_obj(md);
    yyjson_mut_obj_add_str(md, u, "role", "user");
    if (images && n_images > 0) {
        /* 带图的（技能的 input=image、看图改名的一批）：content 用数组那套——一段文字、
         * 一串图片，OpenAI 兼容接口的标准写法。图片是 data URL（data:image/png;base64,…），
         * 密钥不沾它 */
        yyjson_mut_val *parts = yyjson_mut_arr(md);
        yyjson_mut_val *t = yyjson_mut_obj(md);
        yyjson_mut_obj_add_str(md, t, "type", "text");
        yyjson_mut_obj_add_str(md, t, "text", user);
        yyjson_mut_arr_append(parts, t);
        for (int i = 0; i < n_images; i++) {
            if (!images[i] || !*images[i]) continue;
            yyjson_mut_val *img = yyjson_mut_obj(md);
            yyjson_mut_obj_add_str(md, img, "type", "image_url");
            yyjson_mut_val *iu = yyjson_mut_obj(md);
            yyjson_mut_obj_add_str(md, iu, "url", images[i]);
            yyjson_mut_obj_add_val(md, img, "image_url", iu);
            yyjson_mut_arr_append(parts, img);
        }
        yyjson_mut_obj_add_val(md, u, "content", parts);
    } else {
        yyjson_mut_obj_add_str(md, u, "content", user);
    }
    yyjson_mut_arr_append(msgs, u);
    yyjson_mut_obj_add_val(md, root, "messages", msgs);
    yyjson_mut_obj_add_int(md, root, "max_tokens", max_tokens);
    if (stream) yyjson_mut_obj_add_bool(md, root, "stream", true);
    if (c->have_temp)                                 /* 温度：设置里填了才传（0 是有效值）*/
        yyjson_mut_obj_add_double(md, root, "temperature", (double)c->temperature);
    if (c->effort[0] && strcmp(c->effort, "none"))
        yyjson_mut_obj_add_str(md, root, "reasoning_effort", c->effort);
    char *json = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    return json;
}

static bool send_ex(const afe_ai_cfg *c, const char *body, const volatile int *cancel,
                    afe_http_res *res, char *err, size_t errcap,
                    void (*on_data)(void *ud, const char *bytes, size_t n), void *ud) {
    char host[256];
    if (!afe_ai_url_check(c->url, host, sizeof host, err, errcap)) return false;
    size_t n = strlen(c->url);
    while (n && c->url[n - 1] == '/') n--;                 /* 结尾多打的 / 去掉 */
    char ep[384];
    snprintf(ep, sizeof ep, "%.*s/chat/completions", (int)n, c->url);

    /* 密钥两头的空白去掉（从别处抄进来的常带着）*/
    const char *k = c->key, *ke = c->key + strlen(c->key);
    while (*k == ' ' || *k == '\t') k++;
    while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t' || ke[-1] == '\n' || ke[-1] == '\r')) ke--;
    char auth[AFE_AI_KEY_MAX + 16];
    if (ke > k) snprintf(auth, sizeof auth, "Bearer %.*s", (int)(ke - k), k);
    else auth[0] = 0;

    if (afe_http_post_ex(ep, auth[0] ? auth : NULL, body, afe_ai_timeout(), cancel, AI_MAX_REPLY, res, on_data, ud)) return true;
    switch (res->code) {
    case AFE_HTTP_CANCELLED: return fail(err, errcap, c, "已叫停");
    case AFE_HTTP_TIMEOUT:   return fail(err, errcap, c, "等了 %d 秒，%s 没有回音", afe_ai_timeout(), host);
    case AFE_HTTP_TOO_LARGE: return fail(err, errcap, c, "%s 的回答太长了，不要了", host);
    case AFE_HTTP_BAD_INPUT: return fail(err, errcap, c, "%s", res->error);
    default:                 return fail(err, errcap, c, "连不上 %s：%s", host, res->error[0] ? res->error : "网络出错");
    }
}

static bool send(const afe_ai_cfg *c, const char *body, const volatile int *cancel,
                 afe_http_res *res, char *err, size_t errcap) {
    return send_ex(c, body, cancel, res, err, errcap, NULL, NULL);
}

/* 200 的回答正文：把 choices[0].message.content 读出来。need_text：一定要拿到一段正文
 * 才算成功（「测试连接」不用：服务器正常回话就够了）。text 是 malloc 的，调用方放掉。
 * ptok/ctok：服务器的 token 用量写在里面（没有报是 0；可以是 NULL）*/
static bool parse_reply(const afe_ai_cfg *c, const char *body, size_t body_len, bool need_text,
                        char **text, long *ptok, long *ctok, char *err, size_t errcap) {
    yyjson_doc *doc = yyjson_read(body, body_len, 0);
    if (!doc) return fail(err, errcap, c, "服务器回来的不是 JSON（接口地址可能填错了）");
    bool ok = false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *usage = yyjson_obj_get(root, "usage");
    if (yyjson_is_obj(usage)) {                       /* token 用量（有的话先抄下来）*/
        yyjson_val *v = yyjson_obj_get(usage, "prompt_tokens");
        if (ptok && yyjson_is_int(v)) *ptok = (long)yyjson_get_int(v);
        v = yyjson_obj_get(usage, "completion_tokens");
        if (ctok && yyjson_is_int(v)) *ctok = (long)yyjson_get_int(v);
    }
    yyjson_val *choices = yyjson_obj_get(root, "choices");
    if (!yyjson_is_arr(choices) || yyjson_arr_size(choices) == 0) {
        /* MiniMax 自己的错法：状态码是 200，出错写在 base_resp 里 */
        yyjson_val *br = yyjson_obj_get(root, "base_resp");
        yyjson_val *code = yyjson_obj_get(br, "status_code"), *sm = yyjson_obj_get(br, "status_msg");
        long n = yyjson_is_num(code) ? (long)yyjson_get_int(code) : 0;
        if (n) fail(err, errcap, c, "模型服务报错（代码 %ld）：%s", n, yyjson_is_str(sm) ? yyjson_get_str(sm) : "");
        else fail(err, errcap, c, "服务器回来的不是模型的回答（接口地址可能填错了）");
    } else {
        yyjson_val *choice = yyjson_arr_get_first(choices);
        yyjson_val *message = yyjson_obj_get(choice, "message");
        yyjson_val *content = yyjson_obj_get(message, "content");
        yyjson_val *finish = yyjson_obj_get(choice, "finish_reason");
        yyjson_val *refusal = yyjson_obj_get(message, "refusal");
        const char *fr = yyjson_is_str(finish) ? yyjson_get_str(finish) : "";
        bool have = yyjson_is_str(content) && yyjson_get_len(content) > 0;
        if (yyjson_is_str(refusal) && yyjson_get_len(refusal) > 0)
            fail(err, errcap, c, "模型不肯回答：%s", yyjson_get_str(refusal));
        else if (!need_text) ok = true;
        else if (!strcmp(fr, "length")) fail(err, errcap, c, "模型的话没说完（输出被截断了）：少选几个文件再试");
        else if (!strcmp(fr, "content_filter")) fail(err, errcap, c, "模型服务把这次回答拦下了（内容过滤）");
        else if (!have) fail(err, errcap, c, "模型的回答是空的，再试一次");
        else if (text) {
            *text = strdup(yyjson_get_str(content));
            ok = *text != NULL;
            if (!ok) fail(err, errcap, c, "内存不够，放不下模型的回答");
            else scrub(*text, c->key);
        } else ok = true;
    }
    yyjson_doc_free(doc);
    return ok;
}

static bool chat(const afe_ai_cfg *c, const char *system, const char *user,
                 const char *const *images, int n_images,
                 int max_tokens, bool need_text,
                 const volatile int *cancel, char **text, char *err, size_t errcap) {
    if (text) *text = NULL;
    if (err && errcap) err[0] = 0;
    if (!c->model[0]) return fail(err, errcap, c, "还没有填模型的名字（在设置里填）");

    char *body = build_body(c, system, user, images, n_images, max_tokens, false);
    if (!body) return fail(err, errcap, c, "内存不够，发不出请求");
    afe_http_res res;
    bool sent = send(c, body, cancel, &res, err, errcap);
    free(body);
    if (!sent) return false;

    bool ok = false;
    int st = res.status;
    char say[AI_SAY_MAX];
    server_say(res.body, c, say, sizeof say);
    if (st >= 300 && st < 400)
        fail_say(err, errcap, c, say, "接口地址跳转到了别的地方（HTTP %d），没有跟着走：请把它填成最终的那一个", st);
    else if (st == 401 || st == 403)
        fail_say(err, errcap, c, say, "密钥不对，或者这个密钥没有权限（HTTP %d）", st);
    else if (st == 404)
        fail_say(err, errcap, c, say, "接口地址不对，或者没有这个模型（HTTP 404）");
    else if (st == 429)
        fail_say(err, errcap, c, say, "请求太频繁，或者额度用完了（HTTP 429），过一会儿再试");
    else if (st >= 500)
        fail_say(err, errcap, c, say, "模型服务出错了（HTTP %d），过一会儿再试", st);
    else if (st >= 400)
        fail_say(err, errcap, c, say, "服务器拒绝了这次请求（HTTP %d）", st);
    else if (st < 200 || st >= 300)
        fail_say(err, errcap, c, say, "服务器没有正常回答（HTTP %d）", st);
    else
        ok = parse_reply(c, res.body, res.body_len, need_text, text, NULL, NULL, err, errcap);
    afe_http_res_free(&res);
    return ok;
}

bool afe_ai_chat(const afe_ai_cfg *c, const char *system, const char *user, int max_tokens,
                 const volatile int *cancel, char **text, char *err, size_t errcap) {
    return chat(c, system, user, NULL, 0, max_tokens, true, cancel, text, err, errcap);
}

bool afe_ai_chat_image(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                       int max_tokens, const volatile int *cancel, char **text, char *err, size_t errcap) {
    return chat(c, system, user, image && *image ? &image : NULL, image && *image ? 1 : 0,
                max_tokens, true, cancel, text, err, errcap);
}

bool afe_ai_chat_images(const afe_ai_cfg *c, const char *system, const char *user,
                        const char *const *image_urls, int n_images,
                        int max_tokens, const volatile int *cancel, char **text, char *err, size_t errcap) {
    /* 没有一张能用的图就退回纯文本的请求 */
    int n = 0;
    if (image_urls)
        for (int i = 0; i < n_images; i++)
            if (image_urls[i] && *image_urls[i]) n++;
    return chat(c, system, user, n ? image_urls : NULL, n ? n_images : 0,
                max_tokens, true, cancel, text, err, errcap);
}

bool afe_ai_ping(const afe_ai_cfg *c, const volatile int *cancel, char *err, size_t errcap) {
    /* 服务器正常回话就算通：不要求它一定答出一句话（想得久的模型可能把这点额度都花在思考上）*/
    return chat(c, NULL, "只回复两个字母：OK", NULL, 0, 1024, false, cancel, NULL, err, errcap);
}

/* ------------------------------------------------------------------ */
/* 流式的一轮对话（SSE）                                                */
/* ------------------------------------------------------------------ */

/* 到目前为止的回答，一次只有一个流式任务在写它。加锁的代价是每段几微秒，无所谓 */
void afe_ai_stream_init(afe_ai_stream *st) {
    memset(st, 0, sizeof *st);
    pthread_mutex_init(&st->mx, NULL);
}

void afe_ai_stream_free(afe_ai_stream *st) {
    if (!st) return;
    pthread_mutex_lock(&st->mx);
    free(st->text);
    st->text = NULL;
    st->len = st->cap = 0;
    pthread_mutex_unlock(&st->mx);
    pthread_mutex_destroy(&st->mx);
}

void afe_ai_stream_reset(afe_ai_stream *st) {
    if (!st) return;
    pthread_mutex_lock(&st->mx);
    st->len = 0;
    st->prompt_tok = st->completion_tok = 0;
    if (st->text) st->text[0] = 0;
    pthread_mutex_unlock(&st->mx);
}

void afe_ai_stream_usage(const afe_ai_stream *st, long *prompt_tok, long *completion_tok) {
    if (!st) return;
    pthread_mutex_lock(&((afe_ai_stream *)st)->mx);
    if (prompt_tok) *prompt_tok = st->prompt_tok;
    if (completion_tok) *completion_tok = st->completion_tok;
    pthread_mutex_unlock(&((afe_ai_stream *)st)->mx);
}

size_t afe_ai_stream_snapshot(const afe_ai_stream *st, char *buf, size_t cap) {
    if (!buf || !cap) return 0;
    buf[0] = 0;
    if (!st) return 0;
    pthread_mutex_lock(&((afe_ai_stream *)st)->mx);      /* mx 本来就在很近的地方用，取快照一并锁 */
    size_t n = st->len;
    if (n > cap - 1) n = cap - 1;                        /* 放不下的部分截掉：界面显示够用 */
    memcpy(buf, st->text ? st->text : "", n);
    buf[n] = 0;
    pthread_mutex_unlock(&((afe_ai_stream *)st)->mx);
    return n;
}

char *afe_ai_stream_take(afe_ai_stream *st) {
    if (!st) return NULL;
    pthread_mutex_lock(&st->mx);
    char *out = st->text;
    st->text = NULL;
    st->len = st->cap = 0;
    pthread_mutex_unlock(&st->mx);
    return out;
}

/* 把一段正文追加进流（在 st->mx 里）*/
static void stream_append(afe_ai_stream *st, const char *s, size_t n) {
    pthread_mutex_lock(&st->mx);
    if (st->len + n + 1 > st->cap) {
        size_t want = st->cap ? st->cap : 8192;
        while (st->len + n + 1 > want) want *= 2;
        char *p = realloc(st->text, want);
        if (!p) { pthread_mutex_unlock(&st->mx); return; }   /* 放不下就丢掉这一段：整段回答不会因此错位 */
        st->text = p;
        st->cap = want;
    }
    memcpy(st->text + st->len, s, n);
    st->len += n;
    st->text[st->len] = 0;
    pthread_mutex_unlock(&st->mx);
}

/* SSE 的一个 data: 行的正文就是一小段 JSON：choices[0].delta.content 是到货的那一段
 * （老式一点的服务器写在 message 里，都认），finish_reason 到了这轮就完了。
 * 出错也认：有的服务器 200 里带着 {"error":{...}} */
typedef struct {
    afe_ai_stream *st;
    char *line; size_t line_len, line_cap;   /* 拼到一半的行（一段字节不一定恰好是一行）*/
    bool got_any;                            /* 见到过 data: 行没有（区分流式回答和整段 JSON）*/
    bool failed;
    char errmsg[192];
    const afe_ai_cfg *cfg;
} sse_parser;

static void sse_line(sse_parser *p, char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = 0;   /* 行尾的换行去掉 */
    if (strncmp(s, "data:", 5)) return;               /* event:、注释行、空行都不要 */
    s += 5;
    while (*s == ' ') s++;
    p->got_any = true;
    if (!strcmp(s, "[DONE]")) return;
    yyjson_doc *doc = yyjson_read(s, strlen(s), 0);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *error = yyjson_obj_get(root, "error");
    if (yyjson_is_obj(error)) {
        yyjson_val *m = yyjson_obj_get(error, "message");
        if (!p->failed && yyjson_is_str(m)) {
            p->failed = true;
            snprintf(p->errmsg, sizeof p->errmsg, "%s", yyjson_get_str(m));
            afe_ai_cut_utf8(p->errmsg, sizeof p->errmsg);
            scrub(p->errmsg, p->cfg ? p->cfg->key : "");
        }
    } else {
        yyjson_val *ch = yyjson_arr_get(yyjson_obj_get(root, "choices"), 0);
        yyjson_val *delta = ch ? yyjson_obj_get(ch, "delta") : NULL;
        if (!delta) delta = ch ? yyjson_obj_get(ch, "message") : NULL;
        yyjson_val *piece = yyjson_obj_get(delta, "content");
        if (yyjson_is_str(piece) && yyjson_get_len(piece) > 0)
            stream_append(p->st, yyjson_get_str(piece), yyjson_get_len(piece));
        yyjson_val *refusal = yyjson_obj_get(delta, "refusal");
        if (!p->failed && yyjson_is_str(refusal) && yyjson_get_len(refusal) > 0) {
            p->failed = true;
            snprintf(p->errmsg, sizeof p->errmsg, "模型不肯回答：%s", yyjson_get_str(refusal));
        }
        yyjson_val *finish = ch ? yyjson_obj_get(ch, "finish_reason") : NULL;
        if (!p->failed && yyjson_is_str(finish)) {   /* length/filter：话没说完 / 被拦了，跟整段 JSON 一个口径 */
            const char *fr = yyjson_get_str(finish);
            if (!strcmp(fr, "length")) {
                p->failed = true;
                snprintf(p->errmsg, sizeof p->errmsg, "模型的话没说完（输出被截断了）：少选几个文件再试");
            } else if (!strcmp(fr, "content_filter")) {
                p->failed = true;
                snprintf(p->errmsg, sizeof p->errmsg, "模型服务把这次回答拦下了（内容过滤）");
            }
        }
        yyjson_val *usage = yyjson_obj_get(root, "usage");   /* 最后一个事件带着 token 用量（有的话）*/
        if (yyjson_is_obj(usage)) {
            pthread_mutex_lock(&p->st->mx);
            yyjson_val *v = yyjson_obj_get(usage, "prompt_tokens");
            if (yyjson_is_int(v)) p->st->prompt_tok = (long)yyjson_get_int(v);
            v = yyjson_obj_get(usage, "completion_tokens");
            if (yyjson_is_int(v)) p->st->completion_tok = (long)yyjson_get_int(v);
            pthread_mutex_unlock(&p->st->mx);
        }
    }
    yyjson_doc_free(doc);
}

/* 会话队列上回调：一段字节不一定恰好是一行，先拼行，拼完整行（\n）才处理 */
static void sse_feed(void *ud, const char *bytes, size_t n) {
    sse_parser *p = ud;
    size_t at = 0;
    while (at < n) {
        const char *nl = memchr(bytes + at, '\n', n - at);
        size_t take = nl ? (size_t)(nl - (bytes + at)) + 1 : n - at;
        if (p->line_len + take > 65536) {                 /* 单行太长：整行丢掉，并按失败算——
                                                           * 静默丢弃会让不完整的回答被当成成功 */
            p->failed = true;
            snprintf(p->errmsg, sizeof p->errmsg, "服务器的一段数据太长，回答收不完整");
            p->line_len = 0;
            if (!nl) break;
            at += take;
            continue;
        }
        if (p->line_cap < p->line_len + take + 1) {
            size_t want = p->line_cap ? p->line_cap * 2 : 8192;
            while (want < p->line_len + take + 1) want *= 2;
            char *grown = realloc(p->line, want);
            if (!grown) return;                           /* 内存不够：剩下的到货内容当没看见 */
            p->line = grown;
            p->line_cap = want;
        }
        memcpy(p->line + p->line_len, bytes + at, take);
        p->line_len += take;
        p->line[p->line_len] = 0;
        at += take;
        if (nl) {                                          /* 行收全了（连换行一起）：处理掉、缓冲清空 */
            sse_line(p, p->line);
            p->line_len = 0;
        }
    }
}

bool afe_ai_chat_stream(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                        int max_tokens, const volatile int *cancel, afe_ai_stream *st, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!st || !c->model[0]) return fail(err, errcap, c, "还没有填模型的名字（在设置里填）");
    afe_ai_stream_reset(st);

    char *body = build_body(c, system, user, image && *image ? &image : NULL, image && *image ? 1 : 0,
                            max_tokens, true);
    if (!body) return fail(err, errcap, c, "内存不够，发不出请求");
    sse_parser sp;
    memset(&sp, 0, sizeof sp);
    sp.st = st;
    sp.cfg = c;
    afe_http_res res;
    bool sent = send_ex(c, body, cancel, &res, err, errcap, sse_feed, &sp);
    free(body);
    if (!sent) { free(sp.line); afe_http_res_free(&res); return false; }

    /* 服务器不支持流式（回的是整段 JSON，最后一个事件可能没带换行）：把拼到一半的行再喂一遍 */
    if (sp.line_len) sse_feed(&sp, "\n", 1);
    free(sp.line);

    bool ok = false;
    int stt = res.status;
    if (stt < 200 || stt >= 300) {
        char say[AI_SAY_MAX];
        server_say(res.body, c, say, sizeof say);
        fail_say(err, errcap, c, say,
                 stt == 401 || stt == 403 ? "密钥不对，或者这个密钥没有权限（HTTP %d）" :
                 stt == 404 ? "接口地址不对，或者没有这个模型（HTTP 404）" :
                 stt == 429 ? "请求太频繁，或者额度用完了（HTTP 429），过一会儿再试" :
                 stt >= 500 ? "模型服务出错了（HTTP %d），过一会儿再试" :
                 "服务器没有正常回答（HTTP %d）", stt);
    } else if (sp.failed) {
        fail_say(err, errcap, c, NULL, "%s", sp.errmsg);
    } else if (!sp.got_any) {
        /* 一段 data: 都没见到：不支持流式的服务器回的是整段 JSON，老读法照样把它读出来，
         * 结果照旧放进 st——调用方不用分服务器支不支持 */
        char *txt = NULL;
        if (parse_reply(c, res.body, res.body_len, true, &txt, &st->prompt_tok, &st->completion_tok, err, errcap) && txt && txt[0]) {
            stream_append(st, txt, strlen(txt));
            ok = true;
        }
        free(txt);
    } else {
        pthread_mutex_lock(&st->mx);
        if (st->len == 0) fail(err, errcap, c, "模型的回答是空的，再试一次");
        else { scrub(st->text, c->key); ok = true; }
        pthread_mutex_unlock(&st->mx);
    }
    afe_http_res_free(&res);
    return ok;
}
