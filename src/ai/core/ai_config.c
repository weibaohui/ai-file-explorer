/*
 * ai_config.c —— AI 的设置从哪里来、接口地址合不合规矩
 *
 * 设置都在 settings.conf 里（settings.c），一共五项：
 *   ai.enabled   1 是开着。默认是关的：没开就不发任何请求、不起任何后台任务
 *   ai.url       接口地址，默认 https://api.minimax.cn/v1
 *   ai.model     模型的名字，默认 MiniMax-M4
 *   ai.key       密钥。macOS 钥匙串里存一份（platform/keychain_mac.m）；旧版本留在
 *                settings.conf 里的会在启动时搬进钥匙串并从文件里删掉。钥匙串不可用时
 *                明确退回 settings.conf（权限 600），功能照常
 *   ai.effort    模型思考的力度，默认 low（起名字这件事不用想太久，快很多）；none 是不传
 *   ai.models    记下的模型名单（逗号分隔，最多 8 个）：模型选择器从这里读，
 *                「换模型」不用每次把名字重新敲一遍
 */
#include "config.h"
#include "../ai_internal.h"
#include "../../platform/keychain.h"
#include "../../settings.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define AI_URL_DEFAULT    "https://api.minimax.cn/v1"
#define AI_MODEL_DEFAULT  "MiniMax-M4"
#define AI_EFFORT_DEFAULT "low"
#define AI_TIMEOUT_DEFAULT 60
#define AI_KEYCHAIN_ACCOUNT "ai.key"
#define AI_KEY_PENDING      "ai.key_pending"   /* fallback：设置文件里有待迁移的新密钥；delete：待删掉钥匙串里的旧项 */

static void copy_set(const afe_app *a, const char *key, char *out, size_t cap, const char *def) {
    const char *v = afe_settings_get(a, key);
    snprintf(out, cap, "%s", (v && *v) ? v : def);
}

const char *afe_ai_default_url(void) { return AI_URL_DEFAULT; }
const char *afe_ai_default_model(void) { return AI_MODEL_DEFAULT; }

void afe_ai_cfg_load(const afe_app *a, afe_ai_cfg *c) {
    memset(c, 0, sizeof *c);
    copy_set(a, "ai.url", c->url, sizeof c->url, AI_URL_DEFAULT);
    copy_set(a, "ai.model", c->model, sizeof c->model, AI_MODEL_DEFAULT);
    copy_set(a, "ai.effort", c->effort, sizeof c->effort, AI_EFFORT_DEFAULT);
    const afe_ai *ai = a->ai;
    if (ai && ai->key_loaded) snprintf(c->key, sizeof c->key, "%s", ai->key);
    else snprintf(c->key, sizeof c->key, "%s", afe_settings_get(a, "ai.key"));
    c->enabled = !strcmp(afe_settings_get(a, "ai.enabled"), "1");
    const char *t = afe_settings_get(a, "ai.temperature");
    if (t && *t) {                                    /* 空着是不传，让模型用自己的默认值；0 是有效值 */
        float temp = strtof(t, NULL);
        if (temp >= 0 && temp <= 2) { c->have_temp = true; c->temperature = temp; }
    }
    c->max_tokens = afe_ai_max_tokens(a);
}

/* 启动时把密钥从旧设置文件搬到钥匙串。钥匙串里有就用它；没有就搬旧的；钥匙串不可用就原地退回
 * settings.conf，不删用户的密钥、也不让功能不可用。降级期间保存的新密钥会带 fallback 标记，
 * 下次启动先把它迁进钥匙串；清空时钥匙串删不掉的带 delete 标记，恢复可用后补删，旧密钥不会复活。 */
void afe_ai_key_init(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return;
    const char *conf = afe_settings_get(a, "ai.key");
    bool have_conf = conf && *conf;
    const char *pending = afe_settings_get(a, AI_KEY_PENDING);
    bool had_pending = pending && *pending;
    bool pending_fallback = pending && !strcmp(pending, "fallback");
    bool pending_delete = pending && !strcmp(pending, "delete");

    if (pending_delete) {
        bool kc_ok = afe_keychain_delete(AI_KEYCHAIN_ACCOUNT) == AFE_KEYCHAIN_OK;
        if (kc_ok)
            (void)afe_settings_set_pair_keep(a, AI_KEY_PENDING, "", "ai.key", "");
        else
            (void)afe_settings_set_pair_keep(a, AI_KEY_PENDING, "delete", "ai.key", "");
        ai->key[0] = 0;
        ai->key_loaded = true;
        ai->key_degraded = !kc_ok;
        snprintf(ai->key_src, sizeof ai->key_src, "none");
        return;
    }
    if (pending_fallback && have_conf) {
        if (afe_keychain_set(AI_KEYCHAIN_ACCOUNT, conf) == AFE_KEYCHAIN_OK) {
            snprintf(ai->key, sizeof ai->key, "%s", conf);
            ai->key_loaded = true;
            ai->key_degraded = false;
            snprintf(ai->key_src, sizeof ai->key_src, "keychain");
            (void)afe_settings_set_pair_keep(a, AI_KEY_PENDING, "", "ai.key", "");
        } else {
            snprintf(ai->key, sizeof ai->key, "%s", conf);
            ai->key_loaded = true;
            ai->key_degraded = true;
            snprintf(ai->key_src, sizeof ai->key_src, "settings");
        }
        return;
    }
    if (pending_fallback && !have_conf) {          /* 标记还在、回退值已经没了：清掉陈旧标记，按正常顺序读 */
        (void)afe_settings_set(a, AI_KEY_PENDING, "");
        had_pending = false;
    }

    char kc[AFE_AI_KEY_MAX] = "";
    int got = afe_keychain_get(AI_KEYCHAIN_ACCOUNT, kc, sizeof kc);
    if (got == AFE_KEYCHAIN_OK && kc[0]) {
        snprintf(ai->key, sizeof ai->key, "%s", kc);
        ai->key_degraded = false;
        snprintf(ai->key_src, sizeof ai->key_src, "keychain");
        if (have_conf || had_pending)
            (void)afe_settings_set_pair_keep(a, AI_KEY_PENDING, "", "ai.key", "");
    } else if (got == AFE_KEYCHAIN_UNAVAILABLE) {
        snprintf(ai->key, sizeof ai->key, "%s", have_conf ? conf : "");
        ai->key_degraded = true;
        snprintf(ai->key_src, sizeof ai->key_src, have_conf ? "settings" : "none");
    } else if (have_conf) {
        if (afe_keychain_set(AI_KEYCHAIN_ACCOUNT, conf) == AFE_KEYCHAIN_OK) {
            snprintf(ai->key, sizeof ai->key, "%s", conf);
            ai->key_degraded = false;
            snprintf(ai->key_src, sizeof ai->key_src, "keychain");
            (void)afe_settings_set_pair_keep(a, AI_KEY_PENDING, "", "ai.key", "");   /* 迁移成功：设置文件里不再留明文 */
        } else {
            snprintf(ai->key, sizeof ai->key, "%s", conf);
            ai->key_degraded = true;
            snprintf(ai->key_src, sizeof ai->key_src, "settings");
        }
    } else {
        ai->key[0] = 0;
        ai->key_degraded = false;
        snprintf(ai->key_src, sizeof ai->key_src, "none");
    }
    ai->key_loaded = true;
}

/* 设置框改了密钥。钥匙串能用就只写钥匙串，并把设置文件里的旧值删掉；用不了就退回设置文件，
 * 当前这一趟照常能用，并留下待迁移标记。清空时钥匙串删不掉就留下待删除标记，旧密钥不会在下次
 * 启动时复活；返回 false 表示这一次没能把钥匙串和设置文件都处理完。 */
bool afe_ai_key_store(afe_app *a, const char *key) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return false;
    key = key ? key : "";
    if (!*key) {
        bool kc_ok = afe_keychain_delete(AI_KEYCHAIN_ACCOUNT) == AFE_KEYCHAIN_OK;
        bool saved = afe_settings_set_pair_keep(a, AI_KEY_PENDING, kc_ok ? "" : "delete",
                                                 "ai.key", "");
        ai->key[0] = 0;
        ai->key_loaded = true;
        ai->key_degraded = !kc_ok;
        snprintf(ai->key_src, sizeof ai->key_src, "none");
        return kc_ok && saved;
    }
    snprintf(ai->key, sizeof ai->key, "%s", key);
    ai->key_loaded = true;
    if (afe_keychain_set(AI_KEYCHAIN_ACCOUNT, key) == AFE_KEYCHAIN_OK) {
        (void)afe_settings_set_pair_keep(a, AI_KEY_PENDING, "", "ai.key", "");
        ai->key_degraded = false;
        snprintf(ai->key_src, sizeof ai->key_src, "keychain");
        return true;
    }
    bool saved = afe_settings_set_pair_keep(a, AI_KEY_PENDING, "fallback", "ai.key", key);
    ai->key_degraded = true;
    snprintf(ai->key_src, sizeof ai->key_src, "settings");
    return saved;
}

bool afe_ai_key_degraded(const afe_app *a) {
    return a && a->ai && a->ai->key_degraded;
}

bool afe_ai_ready(const afe_app *a) {
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    return c.enabled && c.key[0] && c.model[0] && afe_ai_url_check(c.url, NULL, 0, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* 模型名单（ai.models：逗号分隔，最多 8 个）。面板和设置里的模型选择器读它；
 * 换过、记住过的模型都在名单里，换模型不用每次把名字重新敲一遍          */
/* ------------------------------------------------------------------ */

#define AI_MODELS_KEY  "ai.models"
#define AI_MODELS_MAX  8

/* 名单正文（逗号分隔）拆开：写到 names（每个 64 字节），返回几个。逗号本身就是
 * 分隔符，带逗号的模型名放不进来（拆开就没法认了） */
static int models_split(const char *csv, char names[][64], int max) {
    int n = 0;
    const char *p = csv;
    while (p && *p && n < max) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len && len < 64) {
            bool dup = false;
            for (int k = 0; k < n; k++)
                if (!strncmp(names[k], p, len) && names[k][len] == 0) { dup = true; break; }
            if (!dup) {
                memcpy(names[n], p, len);
                names[n][len] = 0;
                n++;
            }
        }
        p = comma ? comma + 1 : NULL;
    }
    return n;
}

int afe_ai_models_load(const afe_app *a, char names[][64], int max) {
    if (!a || !names || max <= 0) return 0;
    int n = models_split(afe_settings_get(a, AI_MODELS_KEY), names, max);
    const char *cur = afe_settings_get(a, "ai.model");       /* 当前用的、默认的也认得 */
    const char *cands[2] = { (cur && *cur) ? cur : NULL, AI_MODEL_DEFAULT };
    for (int k = 0; k < 2 && n < max; k++)
        if (cands[k] && *cands[k] && strlen(cands[k]) < 64) {
            bool dup = false;
            for (int i = 0; i < n; i++)
                if (!strcmp(names[i], cands[k])) { dup = true; break; }
            if (!dup) snprintf(names[n++], 64, "%s", cands[k]);
        }
    return n;
}

bool afe_ai_model_remember(afe_app *a, const char *name) {
    if (!a || !name || !*name || strlen(name) >= 64 || strchr(name, ',')) return false;
    char old[8][64];
    int n = models_split(afe_settings_get(a, AI_MODELS_KEY), old, AI_MODELS_MAX);
    for (int k = 0; k < n; k++)
        if (!strcmp(old[k], name)) return true;              /* 已经在名单里 */
    /* 设置的值一行最多 255 字节（AFE_SET_VALUE_MAX）：新的记在最前面，旧的按容量
     * 能装几个装几个，装不下的挤掉——一个截断的残名会变成一个不存在的模型 */
    char csv[256];
    snprintf(csv, sizeof csv, "%s", name);
    for (int k = 0; k < n; k++) {
        if (strlen(csv) + 1 + strlen(old[k]) >= sizeof csv) break;
        snprintf(csv + strlen(csv), sizeof csv - strlen(csv), ",%s", old[k]);
    }
    return afe_settings_set_persistent(a, AI_MODELS_KEY, csv);
}

bool afe_ai_model_use(afe_app *a, const char *name) {
    if (!name || !*name || strlen(name) >= 64) return false;
    afe_ai_model_remember(a, name);
    return afe_settings_set(a, "ai.model", strcmp(name, AI_MODEL_DEFAULT) ? name : "");
}

int afe_ai_timeout(void) {
    const char *e = getenv("AFE_AI_TIMEOUT");        /* 自测把它改短，不用真等一分钟 */
    if (e && *e) {
        int v = atoi(e);
        if (v >= 1 && v <= 600) return v;
    }
    return AI_TIMEOUT_DEFAULT;
}

/* 面板上留几场对话历史（ai.history）：默认 4；0 是不留（一场看完就没）；最多 8 */
int afe_ai_history_max(const afe_app *a) {
    const char *v = afe_settings_get(a, "ai.history");
    if (!v || !*v) return 4;
    int n = atoi(v);
    if (n < 0) return 0;
    return n > 8 ? 8 : n;
}

/* 追问带最近几轮（ai.follow_turns）：默认 8，1 到 20 */
int afe_ai_follow_turns(const afe_app *a) {
    const char *v = afe_settings_get(a, "ai.follow_turns");
    if (!v || !*v) return 8;
    int n = atoi(v);
    if (n < 1) return 1;
    return n > 20 ? 20 : n;
}

/* 接口支不支持图片（ai.vision）：默认支持。关了的话图片类技能不出现在菜单里 */
bool afe_ai_vision(const afe_app *a) {
    return strcmp(afe_settings_get(a, "ai.vision"), "0") != 0;
}

/* 单次回复的 token 上限（ai.max_tokens）：默认 8192，1 到 131072 */
int afe_ai_max_tokens(const afe_app *a) {
    const char *v = afe_settings_get(a, "ai.max_tokens");
    if (!v || !*v) return 8192;
    int n = atoi(v);
    if (n < 256) return 256;
    return n > 131072 ? 131072 : n;
}

/* 上下文长度（ai.context，token 数）：默认 0 是不知道——面板就不画占用的表 */
long afe_ai_context_limit(const afe_app *a) {
    const char *v = afe_settings_get(a, "ai.context");
    if (!v || !*v) return 0;
    long n = strtol(v, NULL, 10);
    return n > 0 ? n : 0;
}

/* 这个主机名是不是本机：127.0.0.0/8、localhost、::1 */
static bool loopback(const char *name) {
    if (!strcmp(name, "localhost") || !strcmp(name, "::1")) return true;
    if (!strncmp(name, "127.", 4)) {
        for (const char *p = name + 4; *p; p++)
            if (!isdigit((unsigned char)*p) && *p != '.') return false;
        return true;
    }
    return false;
}

/* err 可以是 NULL（只想知道合不合规矩的时候）*/
#define SAY(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); } while (0)

bool afe_ai_url_check(const char *url, char *host, size_t hostcap, char *err, size_t errcap) {
    if (host && hostcap) host[0] = 0;
    if (err && errcap) err[0] = 0;
    if (!url || !*url) { SAY("接口地址是空的"); goto bad; }
    size_t n = strlen(url);
    if (n >= 200) { SAY("接口地址太长"); goto bad; }
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)url[i];
        if (ch <= 0x20 || ch == 0x7f) { SAY("接口地址里有空格或者控制字符"); goto bad; }
        if (ch >= 0x80) { SAY("接口地址只能用英文字母、数字和符号"); goto bad; }
    }
    bool https = !strncasecmp(url, "https://", 8), http = !strncasecmp(url, "http://", 7);
    if (!https && !http) {
        SAY("接口地址要以 https:// 开头（本机的测试服务可以是 http://）");
        goto bad;
    }

    /* 「://」后面到第一个 / 之前是主机：主机名[:端口]，或者 [IPv6 地址]:端口 */
    const char *p = url + (https ? 8 : 7), *end = p;
    while (*end && *end != '/') end++;
    if (memchr(p, '@', (size_t)(end - p))) { SAY("接口地址里不要带用户名和密码"); goto bad; }
    if (strchr(p, '?') || strchr(p, '#')) { SAY("接口地址里不要带 ? 或 #，只填到接口的那一段"); goto bad; }
    char auth[256];
    if ((size_t)(end - p) >= sizeof auth) { SAY("接口地址太长"); goto bad; }
    memcpy(auth, p, (size_t)(end - p));
    auth[end - p] = 0;

    char name[256];
    const char *port = NULL;
    if (auth[0] == '[') {
        const char *close = strchr(auth, ']');
        if (!close || close == auth + 1) { SAY("接口地址里的 IPv6 地址没有写全"); goto bad; }
        size_t len = (size_t)(close - (auth + 1));
        memcpy(name, auth + 1, len);
        name[len] = 0;
        if (close[1]) {
            if (close[1] != ':') { SAY("IPv6 地址后面只能跟端口"); goto bad; }
            port = close + 2;
        }
    } else {
        const char *colon = strrchr(auth, ':');
        size_t len = colon ? (size_t)(colon - auth) : strlen(auth);
        if (len >= sizeof name) { SAY("接口地址太长"); goto bad; }
        memcpy(name, auth, len);
        name[len] = 0;
        if (colon) port = colon + 1;
    }
    if (!name[0]) { SAY("接口地址里没有主机名"); goto bad; }
    if (port) {
        long v = 0;
        if (!*port) { SAY("端口是空的"); goto bad; }
        for (const char *q = port; *q; q++) {
            if (!isdigit((unsigned char)*q)) { SAY("端口只能是数字"); goto bad; }
            v = v * 10 + (*q - '0');
            if (v > 65535) { SAY("端口超出范围（1 到 65535）"); goto bad; }
        }
        if (v < 1) { SAY("端口超出范围（1 到 65535）"); goto bad; }
    }
    if (http && !loopback(name)) {
        SAY("不是本机的接口要用 https://（http 只用于本机上的测试服务）");
        goto bad;
    }
    if (host) snprintf(host, hostcap, "%s%s%s", name, port ? ":" : "", port ? port : "");
    return true;
bad:
    return false;
}
