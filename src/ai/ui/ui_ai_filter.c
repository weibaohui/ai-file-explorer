/*
 * ui_ai_filter.c —— AI 自然语言筛选：一句话描述想找的文件，模型把它翻译成筛选条件
 *
 * 模型只输出条件的 JSON（类型、扩展名、大小、日期，全是程序里已有的那几档），本地解析、
 * 逐项校验（认不得的回落「不限」），然后 afe_set_filter 一次生效——筛选本身完全是本地的，
 * 不把任何文件内容发给模型。条件同步进漏斗面板的草稿：打开漏斗就能看到、能改、能重置。
 * 模型没答上来或者答得不像话：原地说明，文件列表一个不动。
 */
#include "../ai_internal.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yyjson.h>

#define AIFILTER_POPOVER "aifilter"

static const char AI_FILTER_SYSTEM[] =
    "你是文件管理器里的筛选助手。用户用一句话描述想找的文件，请把它变成一个筛选条件。\n"
    "只输出一个 JSON 对象，字段用这些词（不需要的写 \"any\" 或省略）：\n"
    "{\"type\":\"folder|file|document|image|audio|video|archive|installer|any\",\n"
    " \"extension\":\"pdf\",\n"
    " \"size\":\"under1mb|1to10mb|10to100mb|100mbto1gb|1gbup|any\",\n"
    " \"min_mb\":10,\"max_mb\":100,\n"
    " \"date\":\"today|yesterday|week|month|year|any\",\n"
    " \"start\":\"2026-12-01\",\"end\":\"2026-12-13\"}\n"
    "type/size/date 只能用上面列出的词。自定义大小用 min_mb/max_mb（MB 整数），"
    "自定义日期用 start/end（YYYY-MM-DD，都给才有效）。不要解释，不要 Markdown。";

typedef struct {
    afe_app *a;
    uint64_t seq;
    uint64_t pane_uid;             /* 问的是哪个页签：回来还给谁 */
    afe_ai_cfg cfg;
    char q[256];
    afe_filter f;                  /* 解析出来的条件（ok 才有效）*/
    bool ok, cancelled;
    char err[192];
    char summary[160];             /* 条件的人话（应用成功后给用户看）*/
} filter_req;

static void filter_req_free(filter_req *x) { free(x); }

static int type_of(const char *s) {
    if (!s) return AFE_TYPE_ANY;
    if (!strcmp(s, "folder")) return AFE_TYPE_FOLDER;
    if (!strcmp(s, "file")) return AFE_TYPE_FILE;
    if (!strcmp(s, "document")) return AFE_TYPE_DOCUMENT;
    if (!strcmp(s, "image")) return AFE_TYPE_IMAGE;
    if (!strcmp(s, "audio")) return AFE_TYPE_AUDIO;
    if (!strcmp(s, "video")) return AFE_TYPE_VIDEO;
    if (!strcmp(s, "archive")) return AFE_TYPE_ARCHIVE;
    if (!strcmp(s, "installer")) return AFE_TYPE_INSTALLER;
    return AFE_TYPE_ANY;
}

static int size_of(const char *s) {
    if (!s) return AFE_SIZE_ANY;
    if (!strcmp(s, "under1mb")) return AFE_SIZE_UNDER_1MB;
    if (!strcmp(s, "1to10mb")) return AFE_SIZE_1_TO_10MB;
    if (!strcmp(s, "10to100mb")) return AFE_SIZE_10_TO_100MB;
    if (!strcmp(s, "100mbto1gb")) return AFE_SIZE_100MB_TO_1GB;
    if (!strcmp(s, "1gbup")) return AFE_SIZE_1GB_UP;
    return AFE_SIZE_ANY;
}

static int date_of(const char *s) {
    if (!s) return AFE_DATE_ANY;
    if (!strcmp(s, "today")) return AFE_DATE_TODAY;
    if (!strcmp(s, "yesterday")) return AFE_DATE_YESTERDAY;
    if (!strcmp(s, "week")) return AFE_DATE_WEEK;
    if (!strcmp(s, "month")) return AFE_DATE_MONTH;
    if (!strcmp(s, "year")) return AFE_DATE_YEAR;
    return AFE_DATE_ANY;
}

/* 扩展名的规矩和漏斗面板一个口径：无点、无空白和 ./\ */
static bool ext_ok(const char *s, char *out, size_t cap) {
    while (*s == '.') s++;
    size_t n = strlen(s);
    if (!n || n >= cap) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (isspace(c) || c == '.' || c == '/' || c == '\\') return false;
        out[i] = (char)tolower(c);
    }
    out[n] = 0;
    return true;
}

static long date_key(afe_date d) { return (long)d.year * 10000 + d.month * 100 + d.day; }

/* 整个字符串得是 YYYY-MM-DD，日子还得真的存在（2 月 30 日、带着尾巴的都不认）*/
static bool parse_ymd(const char *s, afe_date *d) {
    int y = 0, m = 0, day = 0;
    char tail[2];
    if (sscanf(s, "%d-%d-%d%1s", &y, &m, &day, tail) != 3) return false;
    if (y < 1970 || y > 2999 || m < 1 || m > 12 || day < 1) return false;
    static const int mdays[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int limit = mdays[m - 1];
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) limit = 29;
    if (day > limit) return false;
    *d = (afe_date){ y, m, day };
    return true;
}

/* 往摘要后面接一段：放得下才接。snprintf 截断时返回的是「本来要写的长度」，直接拿它累加会让 o 越过 cap */
static void summary_put(char *out, size_t cap, size_t *o, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *o) { out[*o] = 0; return; }
    *o += (size_t)n;
}

static void filter_summary(const afe_filter *f, char *out, size_t cap) {
    static const char *const types[] = { NULL, "文件夹", "文件", "文档", "图片", "音频", "视频", "压缩包", "安装包" };
    static const char *const dates[] = { NULL, "今天", "昨天", "近 7 天", "近 30 天", "近 365 天" };
    out[0] = 0;
    size_t o = 0;
    if (f->type == AFE_TYPE_EXTENSION) summary_put(out, cap, &o, "扩展名 %s", f->extension);
    else if (f->type != AFE_TYPE_ANY && f->type < (int)(sizeof types / sizeof types[0]) && types[f->type])
        summary_put(out, cap, &o, "类型：%s", types[f->type]);
    if (f->size == AFE_SIZE_CUSTOM) {
        /* 自定义范围：两端都可以只给一头，给到哪儿说到哪儿 */
        if (f->min_bytes && f->max_bytes != UINT64_MAX)
            summary_put(out, cap, &o, "%s大小：%llu–%llu MB", o ? " · " : "",
                        (unsigned long long)(f->min_bytes / 1000000u), (unsigned long long)(f->max_bytes / 1000000u));
        else if (f->min_bytes)
            summary_put(out, cap, &o, "%s大小：%llu MB 及以上", o ? " · " : "", (unsigned long long)(f->min_bytes / 1000000u));
        else if (f->max_bytes != UINT64_MAX)
            summary_put(out, cap, &o, "%s大小：%llu MB 及以下", o ? " · " : "", (unsigned long long)(f->max_bytes / 1000000u));
        else
            summary_put(out, cap, &o, "%s大小：不限", o ? " · " : "");
    } else if (f->size != AFE_SIZE_ANY) {
        static const char *const sizes[] = { NULL, "小于 1 MB", "1–10 MB", "10–100 MB", "100 MB–1 GB", "1 GB 及以上" };
        if (f->size < (int)(sizeof sizes / sizeof sizes[0]) && sizes[f->size])
            summary_put(out, cap, &o, "%s大小：%s", o ? " · " : "", sizes[f->size]);
    }
    if (f->date == AFE_DATE_CUSTOM)
        summary_put(out, cap, &o, "%s时间：%04d-%02d-%02d 至 %04d-%02d-%02d", o ? " · " : "",
                    f->start.year, f->start.month, f->start.day, f->end.year, f->end.month, f->end.day);
    else if (f->date != AFE_DATE_ANY && f->date < (int)(sizeof dates / sizeof dates[0]) && dates[f->date])
        summary_put(out, cap, &o, "%s时间：%s", o ? " · " : "", dates[f->date]);
    if (!out[0]) snprintf(out, cap, "没有可用的筛选条件");
}

/* JSON → afe_filter。逐项校验：认不得的回落「不限」，没有一项有效就当它没答上来 */
static bool filter_parse(const char *text, afe_filter *f, char *err, size_t errcap) {
    *f = (afe_filter){ 0 };
    yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
    if (!doc) { snprintf(err, errcap, "模型的回答不是 JSON，列表没有动"); return false; }
    yyjson_val *root = yyjson_doc_get_root(doc);
    bool ok = false;
    if (yyjson_is_obj(root)) {
        f->type = (afe_filter_type)type_of(yyjson_get_str(yyjson_obj_get(root, "type")));
        f->size = (afe_filter_size)size_of(yyjson_get_str(yyjson_obj_get(root, "size")));
        f->date = (afe_filter_date)date_of(yyjson_get_str(yyjson_obj_get(root, "date")));
        /* 扩展名比「类型」具体：类型、扩展名都给了就用扩展名（「文件 + pdf」就是要 pdf 的文件）。
         * 文件夹和扩展名说不到一块儿：这种矛盾的条件整份不认 */
        const char *ext = yyjson_get_str(yyjson_obj_get(root, "extension"));
        char low[32];
        bool have_ext = ext && *ext && ext_ok(ext, low, sizeof low);
        if (have_ext && f->type == AFE_TYPE_FOLDER) {
            yyjson_doc_free(doc);
            snprintf(err, errcap, "模型给的条件说不到一块儿（文件夹按扩展名筛不了），列表没有动");
            return false;
        }
        if (have_ext) {
            f->type = AFE_TYPE_EXTENSION;
            snprintf(f->extension, sizeof f->extension, "%s", low);
        }
        /* 自定义大小：两端都可以只给一头（「100 MB 以上的视频」只给下限）。乘 1000000 以前先看会不会绕回去 */
        yyjson_val *mn = yyjson_obj_get(root, "min_mb"), *mx = yyjson_obj_get(root, "max_mb");
        if (f->size == AFE_SIZE_ANY && (yyjson_is_int(mn) || yyjson_is_int(mx))) {
            int64_t lo = yyjson_is_int(mn) ? yyjson_get_int(mn) : 0;
            int64_t hi = yyjson_is_int(mx) ? yyjson_get_int(mx) : -1;
            bool lo_ok = !yyjson_is_int(mn) || (lo >= 0 && (uint64_t)lo <= UINT64_MAX / 1000000u);
            bool hi_ok = !yyjson_is_int(mx) || (hi >= 0 && (uint64_t)hi <= UINT64_MAX / 1000000u);
            if (lo_ok && hi_ok) {
                uint64_t minb = yyjson_is_int(mn) ? (uint64_t)lo * 1000000u : 0;
                uint64_t maxb = yyjson_is_int(mx) ? (uint64_t)hi * 1000000u : UINT64_MAX;
                if (minb <= maxb) {                       /* 反过来的范围不是条件 */
                    f->size = AFE_SIZE_CUSTOM;
                    f->min_bytes = minb;
                    f->max_bytes = maxb;
                }
            }
        }
        /* 自定义日期：两头都给才有效，还得是正着的（开始晚于结束的列表必然是空的，不认）*/
        const char *s1 = yyjson_get_str(yyjson_obj_get(root, "start")), *s2 = yyjson_get_str(yyjson_obj_get(root, "end"));
        if (f->date == AFE_DATE_ANY && s1 && s2) {
            afe_date a, b;
            if (parse_ymd(s1, &a) && parse_ymd(s2, &b)) {
                if (date_key(a) > date_key(b)) {
                    yyjson_doc_free(doc);
                    snprintf(err, errcap, "模型给的日期范围是反的（开始晚于结束），列表没有动");
                    return false;
                }
                f->start = a;
                f->end = b;
                f->date = AFE_DATE_CUSTOM;
            }
        }
        ok = f->type != AFE_TYPE_ANY || f->size != AFE_SIZE_ANY || f->date != AFE_DATE_ANY;
    }
    yyjson_doc_free(doc);
    if (!ok) snprintf(err, errcap, "模型没有给出有效的筛选条件，列表没有动");
    return ok;
}

static void filter_work(afe_job *j) {
    filter_req *x = j->user;
    char *text = NULL;
    char err[192];
    x->ok = afe_ai_chat(&x->cfg, AI_FILTER_SYSTEM, x->q, 1024, &j->cancel, &text, err, sizeof err);
    if (afe_job_cancelled(j)) { free(text); x->cancelled = true; return; }
    if (!x->ok) { snprintf(x->err, sizeof x->err, "%s", err); free(text); return; }
    x->ok = filter_parse(text, &x->f, x->err, sizeof x->err);
    free(text);
    if (x->ok) filter_summary(&x->f, x->summary, sizeof x->summary);
}

/* 条件同步进漏斗面板的草稿：打开漏斗就能看到同样的条件 */
static void filter_sync_draft(afe_app *a, const afe_filter *f) {
    a->filter.draft = *f;
    a->filter.min[0] = a->filter.max[0] = '\0';
    if (f->size == AFE_SIZE_CUSTOM) {
        /* 和漏斗自己的 open_filter 一个口径：两端都没写它当无效条件。只有上限的（0 到上限），
         * 下限也要写个「0」进去，别让两个框都空着 */
        if (f->min_bytes || f->max_bytes == UINT64_MAX)
            snprintf(a->filter.min, sizeof a->filter.min, "%llu", (unsigned long long)(f->min_bytes / 1000000u));
        if (f->max_bytes != UINT64_MAX)
            snprintf(a->filter.max, sizeof a->filter.max, "%llu", (unsigned long long)(f->max_bytes / 1000000u));
    }
}

static void filter_done(afe_job *j) {
    filter_req *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai) {
        if (ai->filter_job == j) ai->filter_job = NULL;     /* 不看序号也得清：失效的那份回来时不许占着「正在问」*/
        if (ai->filter_seq == x->seq) {
            if (x->cancelled) {
                snprintf(ai->filter_msg, sizeof ai->filter_msg, "叫停了");
            } else if (!x->ok) {
                snprintf(ai->filter_msg, sizeof ai->filter_msg, "%s", x->err);
            } else {
                afe_pane *p = afe_pane_by_uid(a, x->pane_uid);
                if (!p) {
                    snprintf(ai->filter_msg, sizeof ai->filter_msg, "那个页签已经关了，条件没有地方应用");
                } else {
                    /* 落在发请求的那个页签上（一次调用即生效，大目录自动转后台）。等回答的这一两秒里
                     * 用户可能切到了别的页签：条件是照着原来那个页签问的，不能放到碰巧开着的这个上 */
                    afe_pane_set_filter(a, p, &x->f);
                    if (afe_active(a) == p) filter_sync_draft(a, &x->f);   /* 漏斗面板的草稿说的是当前页签：它不是当前页签就别动 */
                    ai->filter_pane = p->uid;
                    snprintf(ai->filter_summary, sizeof ai->filter_summary, "%s · 已应用", x->summary);
                    ai->filter_msg[0] = 0;
                    ai->filter_applied = true;
                }
            }
        }
    }
    filter_req_free(x);
}

void afe_ai_filter_ask(afe_app *a, const char *q) {
    afe_ai *ai = a->ai;
    if (!ai || ai->filter_job) return;
    afe_pane *p = afe_active(a);
    if (!p) return;
    ai->err[0] = 0;
    ai->filter_msg[0] = 0;
    afe_ai_cfg cfg;
    afe_ai_cfg_load(a, &cfg);
    if (!cfg.enabled) { snprintf(ai->filter_msg, sizeof ai->filter_msg, "AI 功能没有启用"); return; }
    if (!cfg.key[0]) { snprintf(ai->filter_msg, sizeof ai->filter_msg, "还没有填 API 密钥"); return; }
    if (!cfg.model[0]) { snprintf(ai->filter_msg, sizeof ai->filter_msg, "还没有填模型的名字"); return; }

    filter_req *x = calloc(1, sizeof *x);
    if (!x) return;
    x->a = a;
    x->seq = ++ai->filter_seq;
    x->pane_uid = p->uid;
    x->cfg = cfg;
    snprintf(x->q, sizeof x->q, "%s", q);
    afe_job *j = afe_job_run(a, AFE_JOB_AI, filter_work, filter_done, x, "AI 正在理解筛选条件");
    if (!j) { filter_req_free(x); snprintf(ai->filter_msg, sizeof ai->filter_msg, "起不了后台任务，稍后再试"); return; }
    ai->filter_job = j;
}

bool afe_ai_filter_busy(const afe_app *a) {
    return a->ai && a->ai->filter_job != NULL;
}

void afe_ai_filter_clear(afe_app *a) {
    afe_ai *ai = a->ai;
    /* 清的是上次应用条件的那个页签（还开着的话）；那个页签关了才退到当前页签 */
    afe_pane *p = ai ? afe_pane_by_uid(a, ai->filter_pane) : NULL;
    afe_pane_set_filter(a, p ? p : afe_active(a), &(afe_filter){0});
    filter_sync_draft(a, &(afe_filter){0});
    if (ai) {
        ai->filter_applied = false;
        ai->filter_summary[0] = 0;
        ai->filter_pane = 0;
        /* 还在路上的一份答案就地作废（序号对不上，回来不再应用）：刚清掉的条件不能又被它盖回来 */
        ai->filter_seq++;
        if (ai->filter_job) {
            afe_job_cancel(ai->filter_job);
            afe_job_detach(&ai->filter_job);
            ai->filter_job = NULL;
        }
    }
}

/* ------------------------------------------------------------------ */
/* 工具栏：✦ 按钮和它的弹层（在搜索框旁边调）                             */
/* ------------------------------------------------------------------ */

void afe_ai_filter_toolbar(cui_ctx *ui, afe_app *a, afe_pane *p) {
    afe_ai *ai = a->ai;
    if (!ai) return;                                      /* 不带 AI 的构建：a->ai 是 NULL */

    if (cui_icon_button(ui, CUI_ICON_SPARKLES, .tooltip = "AI 筛选：用一句话描述想找的文件",
                        .variant = CUI_BUTTON_GHOST, .selected = cui_popover_is_open(ui, AIFILTER_POPOVER))) {
        if (!cui_popover_is_open(ui, AIFILTER_POPOVER)) {
            ai->filter_msg[0] = 0;
            if (p) {                                      /* 打开时把当前条件抄进草稿，清除按钮知道有没有 */
                a->filter.uid = p->uid;
                snprintf(a->filter.path, sizeof a->filter.path, "%s", p->dir.path);
            }
        }
        cui_popover_toggle(ui, AIFILTER_POPOVER);
    }
    ai->dbg_filter_btn = cui_get_rect(ui, cui_last_id(ui));

    cui_popover(ui, AIFILTER_POPOVER, .placement = CUI_PLACE_BOTTOM_END, .width = 340, .pad = 14, .gap = 8) {
        cui_text(ui, "AI 筛选", .font = CUI_FONT_MEDIUM);
        cui_text(ui, "用一句话描述想找的文件，例如「上周改过的 PDF」", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        (void)cui_input(ui, "aifilter-q", ai->filter_q, sizeof ai->filter_q,
                        .placeholder = "想找什么…", .width = CUI_FILL, .clearable = true);
        ai->dbg_filter_input = cui_get_rect(ui, cui_last_id(ui));
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            if (cui_button(ui, "筛选", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_SEARCH,
                           .disabled = !ai->filter_q[0] || afe_ai_filter_busy(a)))
                afe_ai_filter_ask(a, ai->filter_q);
            ai->dbg_filter_go = cui_get_rect(ui, cui_last_id(ui));
            cui_spacer(ui);
            /* 清除按钮和 afe_ai_filter_clear 的目标得是同一个页签：上次应用条件的那个（还开着），
             * 关了才退到当前页签。按当前页签亮、却清了别的页签的话，看到的条件清不掉 */
            afe_pane *tp = ai->filter_pane ? afe_pane_by_uid(a, ai->filter_pane) : NULL;
            tp = tp ? tp : p;
            bool active = tp && afe_filter_active(&tp->filter);
            if (cui_button(ui, "清除筛选", .variant = CUI_BUTTON_GHOST, .disabled = !active))
                afe_ai_filter_clear(a);
        }
        if (afe_ai_filter_busy(a)) cui_text(ui, "正在问模型…", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        if (ai->filter_msg[0]) cui_text(ui, ai->filter_msg, .size = 12, .color = CUI_COLOR_DANGER);
        else if (ai->filter_summary[0]) cui_text(ui, ai->filter_summary, .size = 12, .color = CUI_COLOR_SUCCESS);
    }
    ai->filter_open = cui_popover_is_open(ui, AIFILTER_POPOVER);
}

cui_rect afe_ai_filter_button_rect(const afe_app *a) {
    return a->ai ? a->ai->dbg_filter_btn : (cui_rect){ 0, 0, 0, 0 };
}

bool afe_ai_filter_open(const afe_app *a) {
    return a->ai && a->ai->filter_open;
}
