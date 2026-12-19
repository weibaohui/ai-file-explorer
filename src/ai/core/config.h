#ifndef AFE_AI_CONFIG_H
#define AFE_AI_CONFIG_H

#include "../../base.h"

#define AFE_AI_KEY_MAX     256

typedef struct afe_ai_cfg {
    bool enabled;
    char url[256];                 /* 接口地址，不带结尾的 /chat/completions */
    char model[64];
    char key[AFE_AI_KEY_MAX];      /* 明文只在内存里：macOS 钥匙串，不可用时退回设置文件 */
    char effort[16];               /* 思考力度 low / medium / high；none 是不传 */
    bool have_temp;  float temperature;   /* 采样温度（ai.temperature，空是不传）*/
    int max_tokens;                /* 单次回复的 token 上限（ai.max_tokens，载入时算好）*/
} afe_ai_cfg;

void afe_ai_cfg_load(const afe_app *a, afe_ai_cfg *c);        /* 从设置里读，没填的补上默认值 */
const char *afe_ai_default_url(void);                         /* 没填接口地址时用的 */
const char *afe_ai_default_model(void);                       /* 没填模型时用的 */
bool afe_ai_ready(const afe_app *a);                          /* 开关开着，地址和模型有效，密钥不为空 */
/* 对话历史留几场（settings.conf 的 ai.history，默认 4；0 是不留，最多 8）*/
int  afe_ai_history_max(const afe_app *a);
/* 记下的模型名单（settings.conf 的 ai.models，一行逗号分隔，最多 8 个）。
 * load 把「当前模型、默认模型」也并进去（去重），names 每个有 64 字节 */
int  afe_ai_models_load(const afe_app *a, char names[][64], int max);
bool afe_ai_model_remember(afe_app *a, const char *name);         /* 记一个模型（去重，新的在前，最多 8 个）*/
bool afe_ai_model_use(afe_app *a, const char *name);              /* 换当前模型（存 ai.model，记进名单）*/
/* 接口地址合不合规矩：https；http 只许本机回环地址；不带用户名密码、? 和 #。
 * 合规矩时 host 里写上「主机名」或「主机名:端口」（面板上告诉用户数据发去哪里），返回 true */
bool afe_ai_url_check(const char *url, char *host, size_t hostcap, char *err, size_t errcap);
int  afe_ai_timeout(void);                                     /* 一次请求最多等几秒 */
int  afe_ai_follow_turns(const afe_app *a);                    /* 追问带最近几轮（ai.follow_turns，默认 8）*/
bool afe_ai_vision(const afe_app *a);                          /* 接口支不支持图片（ai.vision，默认支持）*/
int  afe_ai_max_tokens(const afe_app *a);                      /* 单次回复的 token 上限（ai.max_tokens，默认 8192）*/
long afe_ai_context_limit(const afe_app *a);                   /* 上下文长度（ai.context，0 是不知道：面板不画占用）*/

#endif
