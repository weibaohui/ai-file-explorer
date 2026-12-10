/*
 * ai_config.c —— AI 的设置从哪里来、接口地址合不合规矩
 *
 * 设置都在 settings.conf 里（settings.c），一共五项：
 *   ai.enabled   1 是开着。默认是关的：没开就不发任何请求、不起任何后台任务
 *   ai.url       接口地址，默认 https://api.minimax.cn/v1
 *   ai.model     模型的名字，默认 MiniMax-M4
 *   ai.key       密钥。第一版明文存在设置文件里（那个文件只有本人读得到，权限 600），
 *                以后再换成钥匙串
 *   ai.effort    模型思考的力度，默认 low（起名字这件事不用想太久，快很多）；none 是不传
 */
#include "ai_internal.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define AI_URL_DEFAULT    "https://api.minimax.cn/v1"
#define AI_MODEL_DEFAULT  "MiniMax-M4"
#define AI_EFFORT_DEFAULT "low"
#define AI_TIMEOUT_DEFAULT 60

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
    snprintf(c->key, sizeof c->key, "%s", afe_settings_get(a, "ai.key"));
    c->enabled = !strcmp(afe_settings_get(a, "ai.enabled"), "1");
}

bool afe_ai_ready(const afe_app *a) {
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    return c.enabled && c.key[0] && c.model[0] && afe_ai_url_check(c.url, NULL, 0, NULL, 0);
}

int afe_ai_timeout(void) {
    const char *e = getenv("AFE_AI_TIMEOUT");        /* 自测把它改短，不用真等一分钟 */
    if (e && *e) {
        int v = atoi(e);
        if (v >= 1 && v <= 600) return v;
    }
    return AI_TIMEOUT_DEFAULT;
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
