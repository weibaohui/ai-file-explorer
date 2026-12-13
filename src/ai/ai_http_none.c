/*
 * ai_http_none.c —— 不是 macOS 的时候：这个平台还没有网络实现（ai_http.h）
 *
 * 现在只保证 macOS 上的构建能联网。别的平台上 AI 面板照样画得出来，一点「开始分析」
 * 就说这个平台还不支持，不会自己去装别的网络库
 */
#include "ai_http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool afe_http_post(const char *url, const char *auth, const char *body, int timeout_s,
                   const volatile int *cancel, size_t max_body, afe_http_res *out) {
    (void)url; (void)auth; (void)body; (void)timeout_s; (void)cancel; (void)max_body;
    memset(out, 0, sizeof *out);
    out->code = AFE_HTTP_TRANSPORT;
    snprintf(out->error, sizeof out->error, "这个平台还没有网络实现，AI 功能暂时用不了");
    return false;
}

bool afe_http_post_ex(const char *url, const char *auth, const char *body, int timeout_s,
                      const volatile int *cancel, size_t max_body, afe_http_res *out,
                      void (*on_data)(void *ud, const char *bytes, size_t n), void *ud) {
    (void)on_data; (void)ud;
    return afe_http_post(url, auth, body, timeout_s, cancel, max_body, out);
}

void afe_http_res_free(afe_http_res *r) {
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->body_len = 0;
}
