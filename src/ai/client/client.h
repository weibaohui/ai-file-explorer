#ifndef AFE_AI_CLIENT_H
#define AFE_AI_CLIENT_H

#include "../core/config.h"
#include <pthread.h>

/* 发一轮对话，把回答的正文放进 *text（malloc 的，调用方放掉）。
 * 出错时 err 里是给用户看的一句话，已经把密钥从服务端的原话里抹掉 */
bool afe_ai_chat(const afe_ai_cfg *c, const char *system, const char *user, int max_tokens,
                 const volatile int *cancel, char **text, char *err, size_t errcap);
/* 同上，多带一张图片（data URL，data:image/png;base64,… 那种）：content 用数组那套发出去。
 * 技能的 input=image 走这一个；不带图的一律走 afe_ai_chat */
bool afe_ai_chat_image(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                       int max_tokens, const volatile int *cancel, char **text, char *err, size_t errcap);
/* 同上，带任意多张图片（image_urls 里每项都是一个 data URL）。看图改名一批多张走这一个 */
bool afe_ai_chat_images(const afe_ai_cfg *c, const char *system, const char *user,
                        const char *const *image_urls, int n_images,
                        int max_tokens, const volatile int *cancel, char **text, char *err, size_t errcap);
/* 「测试连接」：同一次最短的对话。成功时 err 是空的 */
bool afe_ai_ping(const afe_ai_cfg *c, const volatile int *cancel, char *err, size_t errcap);

/* 流式的一轮对话（OpenAI 兼容接口的 stream:true，SSE）：回答一段一段到，
 * 每到一段就追加进 st（st->mx 保护着，界面线程随时能读快照）。
 * 服务器不支持流式（回的是整段 JSON）也能用：最后当成一次普通回答读出来。 */
typedef struct afe_ai_stream {
    pthread_mutex_t mx;
    char *text;                    /* 到目前为止的回答（读写都在 mx 里）*/
    size_t len, cap;
    long prompt_tok, completion_tok;   /* 服务器报的 token 用量（有就记下，没有是 0）*/
} afe_ai_stream;

void afe_ai_stream_init(afe_ai_stream *st);
void afe_ai_stream_free(afe_ai_stream *st);
void afe_ai_stream_reset(afe_ai_stream *st);                   /* 清空重来（新一轮回答）*/
/* 界面线程读快照：拷进 buf（截到 cap - 1），返回此刻的字节数。随时可调 */
size_t afe_ai_stream_snapshot(const afe_ai_stream *st, char *buf, size_t cap);
/* 接管累积好的全文（malloc 的整块移交给调用方，st 清回空）：回答收完的时候用 */
char *afe_ai_stream_take(afe_ai_stream *st);
/* 这轮回答的 token 用量（服务器的 usage；没报是 0）*/
void afe_ai_stream_usage(const afe_ai_stream *st, long *prompt_tok, long *completion_tok);

bool afe_ai_chat_stream(const afe_ai_cfg *c, const char *system, const char *user, const char *image,
                        int max_tokens, const volatile int *cancel, afe_ai_stream *st, char *err, size_t errcap);

#endif
