/*
 * ai_client.c —— 跟模型说话：把一段话发过去，把回答读回来
 *
 * 用的是 OpenAI 兼容的那一套（POST {接口地址}/chat/completions，Authorization: Bearer 密钥），
 * MiniMax、OpenAI 这些都认。不流式：一次发过去，等一整段回答。
 *
 * 这里只管「说」和「听」：
 *   - 说的内容（系统提示、文件清单）由 ai_task.c 拼好传进来；
 *   - 听回来的正文原样交给 ai_plan.c 去严格地读，这里不猜、不补救；
 *   - 出了错翻译成一句给用户看的话。服务端的原话里要是把密钥带回来了，先抹掉再说。
 */
#include "ai_internal.h"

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
                        const char *image, int max_tokens) {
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
    if (image && *image) {
        /* 带图的（技能的 input=image）：content 用数组那套——一段文字、一个图片，
         * OpenAI 兼容接口的标准写法。图片是 data URL（data:image/png;base64,…），密钥不沾它 */
        yyjson_mut_val *parts = yyjson_mut_arr(md);
        yyjson_mut_val *t = yyjson_mut_obj(md);
        yyjson_mut_obj_add_str(md, t, "type", "text");
        yyjson_mut_obj_add_str(md, t, "text", user);
        yyjson_mut_arr_append(parts, t);
        yyjson_mut_val *img = yyjson_mut_obj(md);
        yyjson_mut_obj_add_str(md, img, "type", "image_url");
        yyjson_mut_val *iu = yyjson_mut_obj(md);
        yyjson_mut_obj_add_str(md, iu, "url", image);
        yyjson_mut_obj_add_val(md, img, "image_url", iu);
        yyjson_mut_arr_append(parts, img);
        yyjson_mut_obj_add_val(md, u, "content", parts);
    } else {
        yyjson_mut_obj_add_str(md, u, "content", user);
    }
    yyjson_mut_arr_append(msgs, u);
    yyjson_mut_obj_add_val(md, root, "messages", msgs);
    yyjson_mut_obj_add_int(md, root, "max_tokens", max_tokens);
    if (c->effort[0] && strcmp(c->effort, "none"))
        yyjson_mut_obj_add_str(md, root, "reasoning_effort", c->effort);
    char *json = yyjson_mut_write(md, 0, NULL);
    yyjson_mut_doc_free(md);
    return json;
}

static bool send(const afe_ai_cfg *c, const char *body, const volatile int *cancel,
                 afe_http_res *res, char *err, size_t errcap) {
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

    if (afe_http_post(ep, auth[0] ? auth : NULL, body, afe_ai_timeout(), cancel, AI_MAX_REPLY, res)) return true;
    switch (res->code) {
    case AFE_HTTP_CANCELLED: return fail(err, errcap, c, "已叫停");
    case AFE_HTTP_TIMEOUT:   return fail(err, errcap, c, "等了 %d 秒，%s 没有回音", afe_ai_timeout(), host);
    case AFE_HTTP_TOO_LARGE: return fail(err, errcap, c, "%s 的回答太长了，不要了", host);
    case AFE_HTTP_BAD_INPUT: return fail(err, errcap, c, "%s", res->error);
    default:                 return fail(err, errcap, c, "连不上 %s：%s", host, res->error[0] ? res->error : "网络出错");
    }
}

/* need_text：一定要拿到一段正文才算成功（「测试连接」不用：服务器正常回话就够了）*/
static bool chat(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                 int max_tokens, bool need_text,
                 const volatile int *cancel, char **text, char *err, size_t errcap) {
    if (text) *text = NULL;
    if (err && errcap) err[0] = 0;
    if (!c->model[0]) return fail(err, errcap, c, "还没有填模型的名字（在设置里填）");

    char *body = build_body(c, system, user, image, max_tokens);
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
    else {
        yyjson_doc *doc = yyjson_read(res.body, res.body_len, 0);
        if (!doc) fail(err, errcap, c, "服务器回来的不是 JSON（接口地址可能填错了）");
        else {
            yyjson_val *root = yyjson_doc_get_root(doc);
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
        }
    }
    afe_http_res_free(&res);
    return ok;
}

bool afe_ai_chat(const afe_ai_cfg *c, const char *system, const char *user, int max_tokens,
                 const volatile int *cancel, char **text, char *err, size_t errcap) {
    return chat(c, system, user, NULL, max_tokens, true, cancel, text, err, errcap);
}

bool afe_ai_chat_image(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                       int max_tokens, const volatile int *cancel, char **text, char *err, size_t errcap) {
    return chat(c, system, user, image && *image ? image : NULL, max_tokens, true, cancel, text, err, errcap);
}

bool afe_ai_ping(const afe_ai_cfg *c, const volatile int *cancel, char *err, size_t errcap) {
    /* 服务器正常回话就算通：不要求它一定答出一句话（想得久的模型可能把这点额度都花在思考上）*/
    return chat(c, NULL, "只回复两个字母：OK", NULL, 1024, false, cancel, NULL, err, errcap);
}
