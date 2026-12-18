/*
 * ai_http.h —— 应用里唯一发网络请求的地方
 *
 * POST 把一段 JSON 发给模型接口；GET 给扩展更新查 GitHub Release、下载资产。都在后台线程上
 * 同步调（界面线程从不调它）。https；http 只许本机回环地址上的（自测的假模型和本地 Release
 * 服务）。POST 不跟着重定向走——带着密钥的请求不能被转到别的地址上去，3xx 原样交给调用方
 * 去报错；GET 不带密钥，允许跟重定向，但只跟到 https 或本机回环地址。
 */
#ifndef AFE_AI_HTTP_H
#define AFE_AI_HTTP_H

#include <stdbool.h>
#include <stddef.h>

enum {
    AFE_HTTP_OK = 0,          /* 服务器回答了（状态码在 status 里，是不是成功由调用方看）*/
    AFE_HTTP_CANCELLED,       /* 调用方叫停了 */
    AFE_HTTP_TIMEOUT,         /* 等太久 */
    AFE_HTTP_TRANSPORT,       /* 连不上、断了、证书不对……error 里有一句说明 */
    AFE_HTTP_BAD_INPUT,       /* 地址不合规矩 */
    AFE_HTTP_TOO_LARGE,       /* 回答超过 max_body 字节：不要了 */
};

typedef struct afe_http_res {
    int code;                 /* AFE_HTTP_* */
    int status;               /* HTTP 状态码；没拿到是 0 */
    char *body;               /* 回答的正文（malloc 的，可能是 NULL）；afe_http_res_free 放掉 */
    size_t body_len;
    char error[200];
} afe_http_res;

/* auth 是完整的 Authorization 头的值（"Bearer …"），可以是 NULL。
 * cancel 不是 NULL 时，它一变成非 0 就中断请求，返回 AFE_HTTP_CANCELLED。
 * 返回 true 当且仅当 code 是 AFE_HTTP_OK */
bool afe_http_post(const char *url, const char *auth, const char *body, int timeout_s,
                   const volatile int *cancel, size_t max_body, afe_http_res *out);
void afe_http_res_free(afe_http_res *r);

/* 同 afe_http_post，但回答一边到一边交给 on_data（在会话自己的队列上回调，
 * 别在它里面做慢事；ud 原样传回）。回答结束时 res->body 还是完整的原文——
 * 流式的错误（前几个字节里就报 4xx）、以及服务器不支持流式回整段 JSON 的场合，
 * 调用方照样拿得到全文。on_data 为 NULL 等价于 afe_http_post */
bool afe_http_post_ex(const char *url, const char *auth, const char *body, int timeout_s,
                      const volatile int *cancel, size_t max_body, afe_http_res *out,
                      void (*on_data)(void *ud, const char *bytes, size_t n), void *ud);

/* GET 请求。on_data 在会话自己的队列上回调，把原始字节交给调用方；它返回 false 会立刻
 * 中断下载。返回 false 时 out->error 里是用户可读的一句话；res->status 是拿到的 HTTP
 * 状态码（没拿到是 0）。GET 不带密钥，可以跟着 Release 的重定向走。 */
bool afe_http_get_to(const char *url, const char *auth, int timeout_s, const volatile int *cancel,
                     size_t max_body,
                     bool (*on_data)(void *ud, const char *bytes, size_t n), void *ud,
                     afe_http_res *out);
bool afe_http_get_bytes(const char *url, const char *auth, int timeout_s, const volatile int *cancel,
                        size_t max_body, char *out, size_t cap, size_t *len, afe_http_res *res);

#endif /* AFE_AI_HTTP_H */
