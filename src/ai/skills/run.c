/*
 * 「转换为 Markdown」这类技能的执行（afe_skill_run）：选中单个文件 → 后台线程读正文
 * （有界，二进制拒收）→ SKILL.md 当 system、文件信息和正文当 user 发给模型 → 回答就是
 * 转换结果：manifest 没写 output（或写的不是 clipboard）时存成同一个文件夹里的「原名.md」，
 * 同名的一律不盖，换下一个序号；写了 "output":"clipboard" 就只复制进剪贴板，不落盘。
 * 网络和读写都在后台线程上，界面线程只收一句「已生成 xxx.md」或「已复制到剪贴板」。
 *
 * output 写 "panel" 的技能（总结这类）：回答不落盘、不进剪贴板，挂到右边的 AI 面板上
 * （Markdown 渲染，面板里给「复制」），面板打开就是反馈。
 *
 * kind 写 "rename" 的技能是任务型的：回答不当「一段话」，走重命名方案的全套——
 * afe_ai_task_begin 建清单、面板里逐条确认、操作记录、撤销。SKILL.md 就是发给模型的
 * system 提示词（内置契约搬到技能文件里了）。菜单项对「选中 ≥1」显示，和普通技能的
 * 「单选文件」不一样。
 *
 * user 消息默认是程序拼好的那条（文件名、大小、正文）；manifest 里写了 "user" 就照它当模板
 * 渲染：{{filename}} {{ext}} {{size}} {{content}} 四个占位符换成值，认不得的原样保留。
 * 正文读不出来或者看着像二进制的时候，{{content}} 换成一句说明——不装作读过（和默认消息
 * 同一个语义）。技能只是提示词和菜单文案，渲染不出任何执行不了的东西（指南 M4 的红线）。
 *
 * manifest 写了 "input":"image" 的技能走图片这一路：整个文件读进来编成 base64，拼成 data URL
 * 附在请求里（OpenAI 兼容接口的 image_url 那套），模型是真的看着图片回答。只认几种常见图片
 * 扩展名，大小有界；带 user 模板的照旧渲染，只是 {{content}} 对图片没有意义，换的还是那句
 * 「读不出来」。没写 input 的老技能一个字不变。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../../platform/native.h"
#include "input.h"

#include "../conversation/result.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
                                       /* 正文读不出来/像二进制时，{{content}}（和默认消息）用的说明 */
#define SKILL_NO_TEXT "（这个文件的正文读不出来，只能看到上面的信息）"
/* ------------------------------------------------------------------ */
/* 执行：把选中的文件转换成 .md                                          */
/* ------------------------------------------------------------------ */

typedef struct afe_skill_req {
    afe_app *a;
    afe_ai_cfg cfg;                   /* 点下去那一刻的配置 */
    char skill[64];                   /* 技能名（manifest 的 name）：output=panel 时面板标题用它 */
    char skill_slug[AFE_UTF8_NAME_CAP];    /* 技能的文件夹名（重新生成时认它）*/
    int skill_idx;                    /* 跑的时候的技能下标（重新生成再认一遍）*/
    char dir[AFE_PATH_MAX];           /* 源文件所在的文件夹（生成的 .md 也放这里）*/
    char src[AFE_PATH_MAX];           /* 源文件的完整路径 */
    char name[AFE_NAME_MAX];          /* 源文件名 */
    char stem[AFE_NAME_MAX];          /* 去掉扩展名的名字（.md 的名字从这里来）*/
    char prompt[8192];                /* SKILL.md 的任务说明 */
    char user_tpl[8192];              /* manifest 的 user：写了就照它渲染，没写走默认拼法 */
    int out_mode;                     /* manifest 的 output：AFE_SKILL_OUT_* */
    bool in_image;                    /* manifest 的 input=image：源文件整个编成 base64 附在请求里 */
    bool in_dir;                      /* manifest 的 input=dirlisting：选中文件夹，{{dirlisting}} 是目录清单 */
    char *image;                      /* 图片的 data URL（in_image 且读成了才带上，skill_done 放掉）*/
    char *user_msg;                   /* 拼好的 user 消息（output=panel 时存进对话，追问接着用）*/
    afe_ai_result *conv;              /* 对话（跑之前就建好：请求气泡先挂出来）*/
    char *answer;                     /* output=clipboard：回答带回去，主线程上贴进剪贴板（AppKit）*/
    afe_ai_stream stream;          /* 请求持有缓冲区，面板只在请求存活期间借用 */
    bool stream_out;                  /* output=panel：回答走流式（一段一段到，面板上看得见）*/
    char out[AFE_PATH_MAX];           /* 生成的 .md（成功时写上）*/
    char mdname[AFE_NAME_MAX + 8];    /* 生成的 .md 文件名 */
    bool ok;
    char err[192];
} afe_skill_req;

/* ------------------------------------------------------------------ */
/* user 消息模板：manifest 里的 "user"。四个占位符换成值，认不得的原样保留；            */
/* 渲染结果 malloc 出来，调用方放掉。分配不出来返回 NULL（err 里已说明），不发半条请求   */
/* ------------------------------------------------------------------ */

/* 认占位符：name 是 {{ 和 }} 之间的那一段。认得的返回它该换成什么，认不得返回 NULL */
static const char *skill_var(const char *name, size_t n, const char *filename, const char *ext,
                             const char *size_txt, const char *content, const char *dirlisting) {
    if (n == 8 && !memcmp(name, "filename", 8)) return filename;
    if (n == 3 && !memcmp(name, "ext", 3)) return ext;
    if (n == 4 && !memcmp(name, "size", 4)) return size_txt;
    if (n == 7 && !memcmp(name, "content", 7)) return content;
    if (n == 10 && !memcmp(name, "dirlisting", 10)) return dirlisting;
    return NULL;
}

/* 模板渲染出来会有多长（不含收尾的空字符）：和渲染走同一套认法，每个认得的占位符换成它的值。
 * 不能靠「文件名、扩展名、大小都短，留一点余量」：模板里把 {{filename}} 写上两遍，再碰上一个
 * 200 字节的长名字，就写出去了。占位符有多少个、每个换成多长，这儿都算进去 */
static size_t skill_render_len(const char *tpl, const char *filename, const char *ext,
                               const char *size_txt, const char *content, const char *dirlisting) {
    size_t o = strlen(tpl);
    const char *p = tpl;
    while ((p = strstr(p, "{{")) != NULL) {
        const char *e = strstr(p, "}}");
        if (!e) break;                                   /* 没收口的 {{：到结尾原样保留 */
        size_t seg = (size_t)(e + 2 - p);
        const char *v = skill_var(p + 2, seg - 4, filename, ext, size_txt, content, dirlisting);
        o = o - seg + (v ? strlen(v) : seg);             /* 认得的换成值；认不得的原样留着 */
        p = e + 2;
    }
    return o;
}

static char *skill_render_user(const char *tpl, const char *filename, const char *ext,
                               const char *size_txt, const char *content, const char *dirlisting,
                               char *err, size_t errcap) {
    /* 模板 ≤ 8K、正文 ≤ 256K、清单 ≤ 16K，怎么写都有界；只有内存真的不够才发不出去，
     * 明说一声，不悄悄发半条 */
    size_t cap = skill_render_len(tpl, filename, ext, size_txt, content, dirlisting) + 1;
    char *out = malloc(cap);
    if (!out) { snprintf(err, errcap, "内存不够，user 消息拼不出来"); return NULL; }
    size_t o = 0;
    const char *p = tpl;
    while (*p) {
        const char *b = strstr(p, "{{");
        if (!b) { size_t n = strlen(p); memcpy(out + o, p, n); o += n; break; }   /* 后面没有占位符了 */
        size_t head = (size_t)(b - p);
        memcpy(out + o, p, head); o += head;
        const char *e = strstr(b, "}}");
        if (!e) { size_t n = strlen(b); memcpy(out + o, b, n); o += n; break; }   /* 没收口的 {{：到结尾原样保留 */
        size_t seg = (size_t)(e + 2 - b);
        const char *v = skill_var(b + 2, seg - 4, filename, ext, size_txt, content, dirlisting);
        if (v) { size_t vn = strlen(v); memcpy(out + o, v, vn); o += vn; }
        else   { memcpy(out + o, b, seg); o += seg; }    /* 不认识的占位符原样保留（连 {{ }} 一起）*/
        p = e + 2;
    }
    out[o] = 0;
    return out;
}

static void skill_work(afe_job *j) {
    if (afe_job_cancelled(j)) return;
    afe_skill_req *r = j->user;
    char *content = NULL;
    size_t content_n = 0;
    bool binary = false;
    bool have_text = false;
    char *dirlisting = NULL;                        /* 文件夹技能的目录清单（{{dirlisting}} 用）*/

    char ext[16];
    afe_skill_item_ext(ext, sizeof ext, r->name);
    if (r->in_dir) {
        /* 文件夹这一路：清单就是「正文」。读不成（打不开）错误已经在 r->err 里：
         * 不请求模型、不建文件 */
        if (!afe_skill_read_dirlisting(r->src, &dirlisting, r->err, sizeof r->err)) return;
    } else if (r->in_image) {
        /* 图片这一路：没有「正文」的概念，整个文件就是附件。读不成（打不开、太大……）错误
         * 已经在 r->err 里：不请求模型、不建文件 */
        if (!afe_skill_read_image(r->src, ext, &r->image, r->err, sizeof r->err)) return;
    } else {
        have_text = afe_skill_read_text(r->src, &content, &content_n, &binary, r->err, sizeof r->err);
        if (!have_text && !binary) return;                /* 真的读不了：错误已经在 r->err 里，不请求模型、不建文件 */
    }

    /* 大小：老拼法给默认消息用（历史行为，一个字不动）；{{size}} 用 afe_fmt_size 的原话。
     * 文件夹的 stat 大小（4096 那种）没有意义：{{size}} 直接给「文件夹」 */
    char size_line[64] = "大小读不出来";
    char size_txt[48] = "读不出来";
    struct stat st;
    if (r->in_dir) snprintf(size_txt, sizeof size_txt, "文件夹");
    else if (stat(r->src, &st) == 0) {
        char sz[32];
        afe_fmt_size((uint64_t)st.st_size, sz, sizeof sz);
        snprintf(size_line, sizeof size_line, "%s 字节", sz);
        snprintf(size_txt, sizeof size_txt, "%s", sz);
    }

    /* user 消息：写了模板的照模板渲染（认得的占位符换掉，认不得的原样保留）；没写的走老拼法，
     * 一个字都不改。二进制的没有正文，换成一句说明，不装作读过。图片这一路没有正文，
     * {{content}}（和默认消息里的正文段）都换不成值——图片本身附在请求里，模板只管说话。
     * 文件夹的清单算正文：{{content}} 和 {{dirlisting}} 都换成清单 */
    const char *body = r->in_dir ? dirlisting : have_text ? content : SKILL_NO_TEXT;
    size_t body_n = r->in_dir ? (dirlisting ? strlen(dirlisting) : 0)
                              : have_text ? content_n : strlen(SKILL_NO_TEXT);
    char *user = NULL;
    if (r->user_tpl[0]) {
        user = skill_render_user(r->user_tpl, r->name, ext, size_txt, body, dirlisting,
                                 r->err, sizeof r->err);
        if (!user) { free(content); free(dirlisting); return; }   /* err 里已说明，不请求模型、不建文件 */
    } else if (r->in_dir) {
        size_t cap = body_n + sizeof r->name + 256;         /* 文件夹名最长 512 字节：地方按它留足，别把名字截在半个字上 */
        user = malloc(cap);
        if (!user) { snprintf(r->err, sizeof r->err, "内存不够，转换没发出去"); free(dirlisting); return; }
        snprintf(user, cap, "文件夹名：%s\n\n目录清单（名字、种类、大小、修改时间）：\n%s",
                 r->name, dirlisting ? dirlisting : "");
    } else if (r->in_image) {
        size_t cap = 512;
        user = malloc(cap);
        if (!user) { snprintf(r->err, sizeof r->err, "内存不够，转换没发出去"); free(content); return; }
        snprintf(user, cap, "文件名：%s\n大小：%s\n\n请看附带的这张图片。", r->name, size_line);
    } else {
        size_t cap = content_n + 1024;
        user = malloc(cap);
        if (!user) { snprintf(r->err, sizeof r->err, "内存不够，转换没发出去"); free(content); return; }
        snprintf(user, cap,
                 "文件名：%s\n大小：%s\n\n正文：\n%s",
                 r->name, size_line, body);
    }
    free(dirlisting);                                 /* 清单已经拼进 user 消息（或根本没用上）*/

    char *md = NULL;
    if (r->stream_out) {
        /* 面板这一路走流式：回答一段一段写进请求自己的缓冲区（界面线程随时读快照），
         * 收工时 skill_done 把全文接过去挂成对话 */
        r->ok = r->in_image
            ? afe_ai_chat_stream(&r->cfg, r->prompt, user, r->image, r->cfg.max_tokens, &j->cancel, &r->stream, r->err, sizeof r->err)
            : afe_ai_chat_stream(&r->cfg, r->prompt, user, NULL, r->cfg.max_tokens, &j->cancel, &r->stream, r->err, sizeof r->err);
        r->user_msg = user, user = NULL;               /* user 消息交给对话留着（追问要用），失败收尾也要留 */
    } else {
        r->ok = r->in_image
            ? afe_ai_chat_image(&r->cfg, r->prompt, user, r->image, r->cfg.max_tokens, &j->cancel, &md, r->err, sizeof r->err)
            : afe_ai_chat(&r->cfg, r->prompt, user, r->cfg.max_tokens, &j->cancel, &md, r->err, sizeof r->err);
    }
    if (r->ok && md && md[0]) {
        if (r->out_mode == AFE_SKILL_OUT_CLIPBOARD) {
            /* 进剪贴板的：回答整个带回去，主线程上再安置（AppKit 在界面线程上用最稳当），不落盘 */
            r->answer = md;
            md = NULL;
        } else {
            /* 落盘的：同名的一律不盖，排他创建（O_EXCL）挑一个空名字，绝不断开已有文件的连接 */
            int out_fd = -1;
            for (int seq = 1; seq < 100 && out_fd < 0; seq++) {
                if (seq == 1) snprintf(r->mdname, sizeof r->mdname, "%s.md", r->stem);
                else snprintf(r->mdname, sizeof r->mdname, "%s %d.md", r->stem, seq);
                snprintf(r->out, sizeof r->out, "%s/%s", r->dir, r->mdname);
                out_fd = open(r->out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (out_fd < 0 && errno != EEXIST) {      /* 不是重名（是权限之类的）：直接失败 */
                    snprintf(r->err, sizeof r->err, "建不了 %s（%s）", r->mdname, strerror(errno));
                    break;
                }
            }
            if (out_fd >= 0) {
                size_t mn = strlen(md), written = 0;
                bool wok = true;
                while (written < mn) {
                    ssize_t k = write(out_fd, md + written, mn - written);
                    if (k < 0 && errno == EINTR) continue;
                    if (k <= 0) { wok = false; break; }
                    written += (size_t)k;
                }
                if (close(out_fd) != 0) wok = false;
                if (!wok) {                               /* 半截文件拿掉，不留下假的成果 */
                    r->ok = false;
                    snprintf(r->err, sizeof r->err, "写 %s 中途出错", r->mdname);
                    unlink(r->out);
                }
            } else {
                r->ok = false;
                snprintf(r->err, sizeof r->err, "同名文档太多了，没有空名字可用");
            }
        }
    } else if (!r->stream_out && (r->ok || !r->err[0])) {
        r->ok = false;
        snprintf(r->err, sizeof r->err, "模型的回答是空的");
    }
    free(md);
    free(content);
    free(user);
}

static void skill_done(afe_job *j) {
    afe_skill_req *r = j->user;
    afe_app *a = r->a;
    afe_ai *ai = a->ai;
    if (ai && ai->stream == &r->stream) ai->stream = NULL;
    if (!ai || ai->skill_job != j) goto cleanup;
    ai->skill_job = NULL;
    ai->live_skill[0] = 0;
    if (r->stream_out) {
        /* 对话在跑之前就建好了（请求气泡先挂着）。收工时把回答追加为下一轮；
         * 失败就留着问题——用户可以「重新生成」再问一遍。user 消息这会儿才拼好，
         * 补进对话里（追问的上下文要用） */
        char *answer = r->ok ? afe_ai_stream_take(&r->stream) : NULL;
        if (r->ok && (!answer || !answer[0])) {           /* 流完了却没字：按失败说 */
            free(answer);
            answer = NULL;
            r->ok = false;
            snprintf(r->err, sizeof r->err, "模型的回答是空的");
        }
        if (r->conv && ai->result == r->conv) {
            if (!r->conv->user0) {                        /* user 消息成功失败都要留：失败后的追问也带着文件上下文 */
                r->conv->user0 = r->user_msg;
                r->user_msg = NULL;
            }
            if (r->ok) {
                if (!afe_result_push(r->conv, false, answer, r->cfg.model)) {
                    afe_note(a, "内存不够，无法保存回答", CUI_TONE_DANGER);
                    goto cleanup;
                }
                answer = NULL;
                long ptok = 0, ctok = 0;
                afe_ai_stream_usage(&r->stream, &ptok, &ctok);
                r->conv->turns[r->conv->turn_n - 1].tokens = ctok;   /* 这条回答的 token 消耗 */
                r->conv->ctx_used = ptok + ctok;          /* 最近一次请求的总量 ≈ 当前上下文占用 */
                ai->result_version++;                     /* 新的一轮有自己的滚动位置 */
            } else {
                free(answer);
                if (r->err[0]) afe_note(a, r->err, CUI_TONE_DANGER);
            }
        } else {
            free(answer);                                 /* 对话没了（异常场合）：回答只能扔掉 */
            if (!r->ok && r->err[0]) afe_note(a, r->err, CUI_TONE_DANGER);
        }
    } else if (r->ok && r->answer) {
        /* output=clipboard：回答进剪贴板，不落盘也不刷新页签。贴不进去按失败说，不谎报成 */
        if (afe_native_clipboard_set(r->answer)) afe_note(a, "已复制到剪贴板", CUI_TONE_SUCCESS);
        else afe_note(a, "复制不进剪贴板", CUI_TONE_DANGER);
    } else if (r->ok) {
        char msg[AFE_PATH_MAX + 32];
        snprintf(msg, sizeof msg, "已生成 %s", r->mdname);
        afe_note(a, msg, CUI_TONE_SUCCESS);
        /* 生成的 .md 落在源文件的那个文件夹里：哪个页签开着它就刷新哪个（按页签身份找回，
         * 同 jobs.c 后台任务做完同步现场的既有机制），新文件马上出现在列表里 */
        afe_pane *src = afe_pane_by_path(a, r->dir);
        if (src) afe_pane_reload_uid(a, src->uid);
    } else {
        afe_note(a, r->err, CUI_TONE_DANGER);
    }
cleanup:
    if (r->stream_out) afe_ai_stream_free(&r->stream);
    free(r->answer);
    free(r->user_msg);
    free(r->image);
    free(r);
}

void afe_skill_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->skill_job) return;
    afe_job_detach(&ai->skill_job);
}

void afe_skill_run(afe_app *a, int i) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (i < 0 || i >= ai->catalog.skill_n) { afe_note(a, "没有这个技能", CUI_TONE_WARNING); return; }

    /* kind=rename 的任务型技能：不建转换任务，走重命名方案的全套。SKILL.md 是发给模型的
     * system 提示词，技能的 prompt 数组就有 8 KB，正好整个放下 */
    if (ai->catalog.skills[i].is_rename) {
        if (afe_ai_busy(a)) { afe_note(a, "AI 正在改名字", CUI_TONE_WARNING); return; }
        if (!afe_ai_ready(a)) { afe_note(a, "还没有启用 AI", CUI_TONE_WARNING); return; }
        afe_pane *p = afe_active(a);
        /* 能改名的项（替身不算）一个都没有：和菜单灰着时那句说明一个意思 */
        bool any = false;
        for (int r = 0; r < p->dir.view_count && !any; r++) {
            int idx = p->dir.view[r];
            any = idx >= 0 && idx < p->dir.count && p->sel.flags && p->sel.flags[idx] && !p->dir.items[idx].is_link;
        }
        if (!any) { afe_note(a, "没有能改名的项目（替身不改名）", CUI_TONE_WARNING); return; }
        afe_ai_task_begin(a, p);                  /* 清单建好了、面板打开了：把 system 换成 SKILL.md */
        if (ai->task) snprintf(ai->task->system, sizeof ai->task->system, "%s", ai->catalog.skills[i].prompt);
        return;
    }

    if (ai->skill_job) { afe_note(a, "上一次转换还在跑", CUI_TONE_WARNING); return; }
    if (ai->result && ai->result->follow) { afe_note(a, "上一次回答还在生成", CUI_TONE_WARNING); return; }
    if (!afe_ai_ready(a)) { afe_note(a, "还没有启用 AI", CUI_TONE_WARNING); return; }

    afe_pane *p = afe_active(a);
    /* 选中的必须是一个文件（文件夹不走技能；多选不是属性面板这一路的事，这里只认一个）*/
    int sel = -1;
    for (int k = 0; k < p->dir.view_count && sel < 0; k++) {
        int idx = p->dir.view[k];
        if (idx >= 0 && idx < p->dir.count && p->sel.flags[idx]) sel = idx;
    }
    if (sel < 0 || p->sel.count != 1) { afe_note(a, "先选中一个文件", CUI_TONE_WARNING); return; }
    const afe_entry *e = &p->dir.items[sel];
    bool want_dir = ai->catalog.skills[i].dir_input;
    /* 文件夹技能只要一个文件夹；普通技能只认文件（文件夹和替身不走）*/
    if (want_dir && !e->is_dir) { afe_note(a, "这个技能要选中一个文件夹", CUI_TONE_WARNING); return; }
    if (!want_dir && (e->is_dir || e->is_link)) { afe_note(a, "技能只认文件（文件夹和替身不走）", CUI_TONE_WARNING); return; }

    char ext[16];
    afe_skill_item_ext(ext, sizeof ext, afe_entry_name(&p->dir, sel));
    /* accept 是给文件用的：文件夹没有有意义的扩展名，文件夹技能不做这道过滤 */
    if (!want_dir && !afe_skills_accepts(a, i, ext)) { afe_note(a, "这个技能不适用于这类文件", CUI_TONE_WARNING); return; }
    /* input=image 的技能还得是真图片：accept 写漏了在这儿兜底，别把正文那一路糊弄过去 */
    if (ai->catalog.skills[i].in_image && !afe_skill_image_mime(ext)) {
        afe_note(a, "这个技能只认图片（png、jpg、gif、webp、bmp）", CUI_TONE_WARNING); return;
    }
    if (ai->catalog.skills[i].in_image && !afe_ai_vision(a)) {   /* 设置里关了图片识别（直接入口也拦）*/
        afe_note(a, "设置里没有开图片识别", CUI_TONE_WARNING); return;
    }

    afe_skill_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    snprintf(r->skill, sizeof r->skill, "%s", ai->catalog.skills[i].name);
    snprintf(ai->live_skill, sizeof ai->live_skill, "%s", ai->catalog.skills[i].name);
    snprintf(ai->live_src, sizeof ai->live_src, "%s", afe_entry_name(&p->dir, sel));
    snprintf(r->skill_slug, sizeof r->skill_slug, "%s", ai->catalog.skills[i].slug);
    r->skill_idx = i;
    afe_ai_cfg_load(a, &r->cfg);                      /* 点下去那一刻的配置 */
    afe_path_join(r->src, sizeof r->src, p->dir.path, afe_entry_name(&p->dir, sel));
    afe_path_parent(r->src, r->dir, sizeof r->dir);
    snprintf(r->name, sizeof r->name, "%s", afe_entry_name(&p->dir, sel));
    /* 落盘的名字拿「去掉扩展名」的那一段当底：文件夹的名字整个都是名字（project.v2 就叫 project.v2，
     * 该落成 project.v2.md），不去点 */
    const char *dot = want_dir ? NULL : strrchr(r->name, '.');
    size_t stem_len = dot && dot != r->name ? (size_t)(dot - r->name) : strlen(r->name);
    if (stem_len > 255 - 8) {                        /* 卷上一个名字最多 255 字节：给「.md」和撞名的「 99.md」
                                                      * 留地方，超长的截短（截在字的开头上，不把一个字劈成两半）；
                                                      * 短名字照旧整个保留（连里面的点一起） */
        stem_len = 255 - 8;
        while (stem_len > 0 && ((unsigned char)r->name[stem_len] & 0xc0) == 0x80) stem_len--;
    }
    memcpy(r->stem, r->name, stem_len); r->stem[stem_len] = 0;
    snprintf(r->prompt, sizeof r->prompt, "%s", ai->catalog.skills[i].prompt);
    snprintf(r->user_tpl, sizeof r->user_tpl, "%s", ai->catalog.skills[i].user_tpl);
    r->out_mode = ai->catalog.skills[i].out_mode;
    r->in_image = ai->catalog.skills[i].in_image;
    r->in_dir = ai->catalog.skills[i].dir_input;
    r->stream_out = r->out_mode == AFE_SKILL_OUT_PANEL;   /* 面板那一路走流式：回答一段一段到，面板上看得见 */

    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "%s：%s", ai->catalog.skills[i].name, r->name);
    if (r->stream_out) afe_ai_stream_init(&r->stream);
    afe_job *job = afe_job_run(a, AFE_JOB_AI, skill_work, skill_done, r, title);
    if (!job) {
        if (r->stream_out) afe_ai_stream_free(&r->stream);
        free(r);
        afe_note(a, "系统这会儿起不了新的线程，转换没发出去", CUI_TONE_WARNING);
        return;
    }
    ai->skill_job = job;
    ai->stream = r->stream_out ? &r->stream : NULL;
    if (r->stream_out) {
        /* 面板马上打开，对话当场建好：请求气泡先挂出来（像真实对话一样，先有你的话，
         * 再是打字三点、流式的回答）。回答收工时 skill_done 把 turn 追加到这场对话上 */
        afe_ai_result *res = calloc(1, sizeof *res);
        if (res) {
            char req[160];
            snprintf(res->skill, sizeof res->skill, "%s", r->skill);
            snprintf(res->src, sizeof res->src, "%s", r->name);
            snprintf(res->src_path, sizeof res->src_path, "%s", r->src);
            snprintf(res->model, sizeof res->model, "%s", r->cfg.model);
            res->skill_idx = r->skill_idx;
            res->in_image = r->in_image;               /* 重新生成第一轮时要重新读图 */
            snprintf(res->skill_slug, sizeof res->skill_slug, "%s", r->skill_slug);
            snprintf(res->system, sizeof res->system, "%s", r->prompt);
            snprintf(req, sizeof req, "%s：%s", r->skill, r->name);
            afe_result_push(res, true, strdup(req), NULL);
            /* 同一文件重跑：替换重开；换了文件：原来那场收进历史（能切回来） */
            afe_ai_result *old = ai->result;
            if (old && !strcmp(old->src_path, r->src)) afe_ai_result_release(a);
            else afe_result_archive(a, old);
            ai->result = res;
            ai->result_version++;
            ai->panel = true;
            r->conv = res;
        }
    }
}
