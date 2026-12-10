/*
 * ui_ai_settings.c —— 设置框里的「AI」那一栏
 *
 * 四样：开不开、接口地址、模型、API 密钥。改了就存盘（同「在终端中打开」的命令框那一项）。
 *
 * 接口地址填得不合规矩（不是 https；是 http 却不是本机的地址；带着用户名密码、? 或 #）当场写在
 * 输入框下面。存是照存的：存下来的值不合规矩时 AI 就当没配好，不会拿着它去发请求。
 *
 * 密钥第一版明文存在设置文件里（那个文件只有本人读得到），输入框默认画成点，这里直说放在哪儿。
 * 「测试连接」发一次最短的对话，在后台做：连没连上、密钥对不对、有没有这个模型，一句话说清楚。
 * 这一栏排在设置框的最后，所以从右键菜单的「AI 设置…」进来时，要把它滚进可见范围
 * （afe_ai_settings_reveal：按上一帧的布局，把最底下那一行滚进视野，上面几行就都在了；
 * 设置框的滚动区和 CUI 给对话框内容套的那层都要叫到，哪层在滚就哪层滚）。
 */
#include "ai/ai_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct afe_ai_ping_req {
    afe_app *a;
    afe_ai_cfg cfg;               /* 点下去那一刻的配置 */
    bool ok;
    char msg[192];
} afe_ai_ping_req;

static void ping_work(afe_job *j) {
    afe_ai_ping_req *x = j->user;
    x->ok = afe_ai_ping(&x->cfg, &j->cancel, x->msg, sizeof x->msg);
    if (x->ok) {
        char host[256] = "";
        (void)afe_ai_url_check(x->cfg.url, host, sizeof host, NULL, 0);
        snprintf(x->msg, sizeof x->msg, "已连接 %s（模型 %s）", host[0] ? host : x->cfg.url, x->cfg.model);
    }
}

static void ping_done(afe_job *j) {
    afe_ai_ping_req *x = j->user;
    afe_app *a = x->a;
    if (a->ai) {                                  /* 退出以后才回来：模块已经放掉了 */
        if (a->ai->ping == j) a->ai->ping = NULL;
        a->ai->ping_ok = x->ok;
        snprintf(a->ai->ping_msg, sizeof a->ai->ping_msg, "%s", x->msg);
    }
    free(x);
    free(j);
}

/* 存一项。同默认值一样的就不存（省得占设置表的格子）；表满了由提示条说 */
static void store(afe_app *a, const char *key, const char *value, const char *def) {
    if (afe_settings_set(a, key, def && !strcmp(value, def) ? "" : value)) return;
    afe_note(a, "设置存满了，这一项没有存上", CUI_TONE_WARNING);
}

void afe_ai_settings_open(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    afe_skills_rescan(a);                         /* 打开设置时扫一遍：技能的数量是最新的 */
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);
    snprintf(ai->s_url, sizeof ai->s_url, "%s", c.url);
    snprintf(ai->s_model, sizeof ai->s_model, "%s", c.model);
    snprintf(ai->s_key, sizeof ai->s_key, "%s", c.key);
    ai->s_filled = true;
}

void afe_ai_settings_scroll_to(afe_app *a) {
    if (a->ai) a->ai->reveal = true;
}

void afe_ai_settings_reveal(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->reveal) return;
    if (ai->dbg_sec.h <= 0) return;               /* 上一帧还没画到那一栏：等画到了再滚 */
    /* 设置框自己的滚动区（setbody）以外，有的 CUI 版本还给对话框的内容套了一层滚动区（#dialog-body）：
     * 那时候装不下是外层在滚，setbody 的高度就是内容自己的高度，滚不动。两层都叫一声——
     * 没有这一层、或者滚不动的那层，什么都不做 */
    cui_scroll_reveal(ui, "setbody", ai->sec_id);
    cui_scroll_reveal(ui, "#dialog-body", ai->sec_id);
    ai->reveal = false;
}

void afe_ai_settings(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (!ai->s_filled) afe_ai_settings_open(a);
    afe_ai_cfg c;
    afe_ai_cfg_load(a, &c);

    /* 这一栏最底下那一行（「测试连接」）的编号和矩形：reveal 按它算滚到哪儿。编号要在进到这一行以前算
     * （行里面的编号多套着一层），矩形是上一帧的 */
    ai->sec_id = cui_make_id(ui, "aitest");
    ai->dbg_sec = (cui_rect){ 0, 0, 0, 0 };
    cui_box(ui, .height = CUI_PX(8));
    cui_label(ui, "AI");

    bool on = c.enabled;
    if (cui_switch(ui, "启用 AI 功能", &on))
        afe_settings_set(a, "ai.enabled", on ? "1" : "");
    ai->dbg_switch = cui_get_rect(ui, cui_last_id(ui));    /* 上一帧的矩形（自测要去点它）*/
    if (ai->skill_n) {                                /* 声明式技能：装了几个就说几个，没有就不提 */
        char sk[96];
        snprintf(sk, sizeof sk, "已加载 %d 个技能（skills 文件夹里，一个技能一个子文件夹）", ai->skill_n);
        cui_text(ui, sk, .size = 12, .color = CUI_COLOR_TEXT_MUTED);
    }

    char why[200];
    bool url_ok = afe_ai_url_check(ai->s_url, NULL, 0, why, sizeof why);
    int f = cui_input(ui, "aiurl", ai->s_url, sizeof ai->s_url, .label = "接口地址",
                      .placeholder = afe_ai_default_url(),
                      .error = ai->s_url[0] && !url_ok ? why : NULL);
    if (f & (CUI_CHANGED | CUI_SUBMITTED)) store(a, "ai.url", ai->s_url, afe_ai_default_url());
    ai->dbg_url = cui_get_rect(ui, cui_last_id(ui));

    f = cui_input(ui, "aimodel", ai->s_model, sizeof ai->s_model, .label = "模型", .placeholder = afe_ai_default_model());
    if (f & (CUI_CHANGED | CUI_SUBMITTED)) store(a, "ai.model", ai->s_model, afe_ai_default_model());

    bool key_long = strlen(ai->s_key) >= AFE_SET_VALUE_MAX - 1;
    f = cui_input(ui, "aikey", ai->s_key, sizeof ai->s_key, .label = "API 密钥", .password = true,
                  .error = key_long ? "密钥太长了（最多 255 个字符）" : NULL);
    if ((f & (CUI_CHANGED | CUI_SUBMITTED)) && !key_long) afe_settings_set(a, "ai.key", ai->s_key);

    cui_row(ui, .id = "aitest", .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (cui_button(ui, "测试连接", .icon = CUI_ICON_ZAP, .loading = ai->ping != NULL) && !ai->ping) {
            afe_ai_cfg now;
            afe_ai_cfg_load(a, &now);              /* 按存下来的值测：输入框里的每一下改动都已经存了 */
            char err[200];
            if (!now.key[0]) {
                ai->ping_ok = false;
                snprintf(ai->ping_msg, sizeof ai->ping_msg, "还没有填密钥");
            } else if (!afe_ai_url_check(now.url, NULL, 0, err, sizeof err)) {
                ai->ping_ok = false;
                snprintf(ai->ping_msg, sizeof ai->ping_msg, "%s", err);
            } else {
                afe_ai_ping_req *x = calloc(1, sizeof *x);
                if (x) {
                    x->a = a;
                    x->cfg = now;
                    snprintf(x->msg, sizeof x->msg, "正在连…");
                    ai->ping_msg[0] = 0;
                    afe_job *j = afe_job_run_async(a, ping_work, ping_done, x, "AI 测试连接");
                    if (j) {
                        j->kind = AFE_JOB_AI;
                        j->wake_ms = 120;
                        ai->ping = j;
                    } else free(x);
                }
            }
        }
        ai->dbg_test = cui_get_rect(ui, cui_make_id(ui, "测试连接"));
        if (ai->ping_msg[0])
            cui_text(ui, ai->ping_msg, .size = 12, .color = ai->ping_ok ? CUI_COLOR_SUCCESS : CUI_COLOR_DANGER);
    }
    ai->dbg_sec = cui_get_rect(ui, ai->sec_id);
}
