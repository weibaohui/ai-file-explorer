/*
 * watch.c —— 文件夹的自动刷新：盯住每个页签的目录，有变动就重扫
 *
 * 应用自己的增删改（新建、重命名、粘贴、删除、AI 改名……）在各自的操作里
 * 就刷新了列表；看不见的是「别的程序」的改动：在访达里解压、终端里 touch、
 * 别的编辑器存盘……以前只能手动 ⌘R。这里用系统的文件监听（FSEvents）盯着
 * 所有开着的页签的文件夹，一有变动就把那个页签记成「列表过期」，界面线程
 * 按页签合并短时间内的多次回调，只有存在未处理的变动时才预约唤醒。
 *
 * 为什么中间要绕一下（读懂这一段就明白整个机制）：
 *   空闲时主循环阻塞在 NSApp「取下一个事件」里睡死了，事后改 CUI 的唤醒
 *   时间戳（cui_request_wakeup）吵不醒它。但取事件的等待期间系统会运行主
 *   runloop，所以把 FSEventStream 挂到主队列上（主队列跟着主 runloop 走），
 *   回调会准时送到——而且就在主线程上。回调里不改任何界面状态，只给页签
 *   做记号，再投一个合成的空事件把「取事件」的等待打断，下一帧马上就来。
 *
 * 粒度：开 FileEvents 拿逐文件的事件路径，认两种：父目录正好是页签目录的（页签里
 * 直接增删、改名、内容变化都落在这个范围内），以及事件路径与页签目录本身相等的。
 * 后一种不能省：FSEvents 高负载聚合时可能只报变动文件的某个祖先目录（最坏就是
 * 页签目录自己），监听目录被改名、删除、又出现（RootChanged）报的也是页签目录
 * 自己，丢了这一路就漏刷。子文件夹里面的变化报的是更深一层，天然不会误伤上级。
 */
#include "app.h"
#include "monotonic.h"
#include "platform/native.h"

#ifdef __APPLE__

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

static FSEventStreamRef g_stream;                     /* 现在的监听流，NULL 没有 */
static afe_app *g_app;                                /* 回调找回页签用的应用指针 */
static char g_paths[AFE_MAX_TABS][AFE_PATH_MAX];      /* 监听着的真实路径（realpath 规范化过，去重后）*/
static int g_count;                                   /* g_paths 里有几个 */
static uint64_t g_uid[AFE_MAX_TABS];                  /* 按页签顺序记的身份，g_real 与页签一一对应 */
static char g_real[AFE_MAX_TABS][AFE_PATH_MAX];       /* 每个页签目录的真实路径（事件路径是规范化的，得对得上）*/
static int g_tab_n;
static long g_reloads;                                /* 监听触发过几次重扫（自测的转储用）*/
static uint64_t g_events;
static double g_debounce_ms;
static bool g_bench_serial;
static dispatch_queue_t g_benchmark_queue;
static uint64_t g_bench_expected_events;
static int g_disabled = -1;                           /* AFE_WATCH=0：整个功能关掉（调试用）*/

/* 系统报上来的路径是规范化过的（/tmp 是 /private/tmp 的替身，替身目录也指到本尊），
 * 页签里的路径是用户走进去时原样的，得先换算成真实路径才对得上。目录不在了 realpath
 * 换算不了整条，就往上找还存在的祖先换算，再把余下的尾巴接回去——监听的目录被改名
 * 走、又改回来的那阵子正是这样：监听流还盯着原来的真实路径，恢复时的事件报的也是它，
 * 这里要是一退回原样路径，集合看着变了白白重建流不说，恢复事件就和记录对不上了 */
void afe_watch_resolve(const char *path, char *out, size_t cap) {
    char buf[PATH_MAX];
    if (realpath(path, buf) && strlen(buf) < cap) { snprintf(out, cap, "%s", buf); return; }
    char walk[PATH_MAX];
    snprintf(walk, sizeof walk, "%s", path);
    for (;;) {
        char *slash = strrchr(walk, '/');
        if (!slash || slash == walk) break;              /* 到根还没有存在的：整条换算不了，用原路径 */
        *slash = 0;                                       /* walk 变成去掉尾段的父目录 */
        if (realpath(walk, buf)) {                        /* 祖先在：真实路径 + 原路径剩下的整段尾巴 */
            /* 尾巴从原始 path 上取（walk 只是截短了的前缀）：缺的不止一层时，
             * 最后截掉的那段只是尾巴的开头，拿它当尾巴会把更深的段丢掉 */
            const char *tail = path + strlen(walk);
            if (strlen(buf) + strlen(tail) + 1 < cap) { snprintf(out, cap, "%s%s", buf, tail); return; }
            break;
        }
    }
    snprintf(out, cap, "%s", path);
}

/* 事件的路径 e（变化了的那个文件/文件夹本身）是不是页签目录 w 的直接子项 */
static bool event_hits(const char *e, const char *w) {
    size_t en = strlen(e), wn = strlen(w);
    if (en <= wn) return false;
    return strncmp(e, w, wn) == 0 && e[wn] == '/' && !strchr(e + wn + 1, '/');
}

static void mark_dirty(afe_pane *p, double now) {
    if (!p->watch_dirty) p->watch_first = now;
    p->watch_last = now;
    p->watch_dirty = true;
}

static void watch_cb(ConstFSEventStreamRef stream, void *info, size_t n,
                     void *event_paths, const FSEventStreamEventFlags *flags,
                     const FSEventStreamEventId *ids) {
    (void)stream; (void)ids;
    afe_app *a = info;
    const char **paths = event_paths;    /* 没开 UseCFTypes：paths 是 C 字符串数组 */
    double now = afe_now_ms();
    bool dirty = false;
    uint64_t hits = 0;
    for (size_t k = 0; k < n; k++) {
        uint32_t f = flags[k];
        if (f & kFSEventStreamEventFlagHistoryDone) continue;   /* 开场报告，不是变化 */
        if (f & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped)) {
            /* 事件丢了来不及说哪里变了：所有页签都当过期，宁多刷不漏刷 */
            for (int j = 0; j < a->browser.count; j++) mark_dirty(&a->browser.tabs[j], now);
            dirty = true;
            continue;
        }
        if (f & kFSEventStreamEventFlagEventIdsWrapped) continue;
        for (int j = 0; j < g_tab_n; j++) {
            /* 两种算命中：直接子项，以及事件路径与监听目录相等——高负载聚合时可能只报
             * 变动文件的某个祖先目录（最坏就是监听目录自己），监听目录被改名、删除、
             * 又出现（RootChanged）报的也是监听目录自己，少了这一路就漏刷 */
            if (!event_hits(paths[k], g_real[j]) && strcmp(paths[k], g_real[j]) != 0) continue;
            afe_pane *p = afe_pane_by_uid(a, g_uid[j]);
            if (p && !strcmp(p->watch_path, g_real[j])) { mark_dirty(p, now); dirty = true; hits++; }
        }
    }
    if (hits) g_events += hits;
    if (dirty) afe_native_wake();    /* 投个合成事件把「取下一个事件」的等待打断：下一帧马上就来 */
}

/* 把现在的监听流停掉 */
static void stream_stop(void) {
    if (!g_stream) return;
    FSEventStreamStop(g_stream);
    FSEventStreamInvalidate(g_stream);
    FSEventStreamRelease(g_stream);
    g_stream = NULL;
}

/* 每帧调：页签集合变了才重建监听流，没变就只把「页签 → 真实路径」的对照表刷一遍 */
void afe_watch_update(afe_app *a) {
    if (g_disabled < 0) {
        const char *env = getenv("AFE_WATCH");
        g_disabled = env && !strcmp(env, "0") ? 1 : 0;
    }
    if (g_disabled) return;
    if (getenv("AFE_BENCH_MODE") && strcmp(getenv("AFE_BENCH_MODE"), "watch") != 0) {
        g_disabled = 1;
        return;
    }
    if (getenv("AFE_BENCH_MODE")) {
        g_disabled = 0;
        g_bench_serial = true;
        if (!g_benchmark_queue)
            g_benchmark_queue = dispatch_queue_create("afe.bench.fs-events", DISPATCH_QUEUE_SERIAL);
    }

    /* 这一帧该盯哪些：所有页签的目录，规范化、去重。空路径和非绝对路径（不该有）跳过 */
    char paths[AFE_MAX_TABS][AFE_PATH_MAX];
    g_tab_n = 0;
    int n = 0;
    for (int i = 0; i < a->browser.count && g_tab_n < AFE_MAX_TABS; i++) {
        const char *path = a->browser.tabs[i].watch_path;
        if (path[0] != '/') continue;
        snprintf(g_real[g_tab_n], sizeof g_real[0], "%s", path);
        g_uid[g_tab_n] = a->browser.tabs[i].uid;
        g_tab_n++;
        bool seen = false;
        for (int k = 0; k < n; k++) if (!strcmp(paths[k], g_real[g_tab_n - 1])) { seen = true; break; }
        if (!seen) snprintf(paths[n++], sizeof paths[0], "%s", g_real[g_tab_n - 1]);
    }
    /* 集合没变：流不用动 */
    if (n == g_count) {
        bool same = true;
        for (int k = 0; k < n; k++) if (strcmp(paths[k], g_paths[k])) { same = false; break; }
        if (same) return;
    }

    stream_stop();
    g_count = n;
    for (int k = 0; k < n; k++) snprintf(g_paths[k], sizeof g_paths[0], "%s", paths[k]);
    if (!n) return;

    /* kCFTypeArrayCallBacks：数组自己持有成员，建完流放掉这份引用，流手里的还是活的 */
    CFStringRef cf[AFE_MAX_TABS];
    for (int k = 0; k < n; k++) cf[k] = CFStringCreateWithCString(NULL, g_paths[k], kCFStringEncodingUTF8);
    CFArrayRef list = CFArrayCreate(NULL, (const void **)cf, n, &kCFTypeArrayCallBacks);
    FSEventStreamContext ctx = {0, a, NULL, NULL, NULL};
    g_app = a;
    FSEventStreamRef s = FSEventStreamCreate(NULL, watch_cb, &ctx, list, kFSEventStreamEventIdSinceNow,
                                             0.3, kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagWatchRoot);
    for (int k = 0; k < n; k++) CFRelease(cf[k]);
    CFRelease(list);
    if (!s) return;                    /* 建不起来（比如磁盘不支持）：退回手动刷新，不影响别的 */
    /* 挂到主队列上：回调到主线程，而主队列跟着主 runloop 走——主循环空闲时阻塞在
     * 「取下一个事件」里，等待期间 runloop 照样泵，回调就是在那个时候送到的 */
    FSEventStreamSetDispatchQueue(s, g_bench_serial ? g_benchmark_queue : dispatch_get_main_queue());
    if (!FSEventStreamStart(s)) {
        FSEventStreamSetDispatchQueue(s, NULL); FSEventStreamInvalidate(s); FSEventStreamRelease(s); return;
    }
    g_stream = s;
}

/* 每帧调：上一帧里监听报过变动的页签重扫一遍。正在后台读的页签留着记号，读完下一帧再刷 */
void afe_watch_tick(afe_app *a) {
    for (int i = 0; i < a->browser.count; i++) {
        afe_pane *p = &a->browser.tabs[i];
        if (!p->watch_dirty || p->loading) continue;
        /* 最后一次变化后等 150ms，持续写入时至多等 1 秒。 */
        double now = afe_now_ms();
        double wait = p->watch_last + 150 - now;
        if (wait > p->watch_first + 1000 - now) wait = p->watch_first + 1000 - now;
        if (wait > 0) { cui_request_wakeup(a->ui, (float)(wait / 1000)); continue; }
        p->watch_dirty = false;
        g_reloads++;
        if (afe_diagnostics() && p->watch_first > 0) {
            g_debounce_ms = afe_now_ms() - p->watch_first;
            afe_diag_watch(g_events, (uint64_t)g_reloads, g_debounce_ms);
        }
        afe_pane_reload(a, p, NULL);
    }
}

void afe_watch_release(afe_app *a) {
    (void)a;
    stream_stop();
    g_count = 0;
    g_tab_n = 0;
    if (g_benchmark_queue) { dispatch_release(g_benchmark_queue); g_benchmark_queue = NULL; }
    g_bench_serial = false;
}

bool afe_watch_tracking(const char *path) {
    char real[AFE_PATH_MAX];
    afe_watch_resolve(path, real, sizeof real);
    for (int i = 0; i < g_tab_n; i++)
        if (!strcmp(g_real[i], real) && g_stream) return true;
    return false;
}

void afe_watch_reset(const char *path) {
    char real[AFE_PATH_MAX];
    afe_watch_resolve(path, real, sizeof real);
    for (int i = 0; i < g_tab_n; i++) {
        if (!strcmp(g_real[i], real)) {
            afe_pane *p = g_app ? afe_pane_by_uid(g_app, g_uid[i]) : NULL;
            if (p) { p->watch_dirty = false; p->watch_first = p->watch_last = 0; }
        }
    }
}

void afe_watch_expect_churn(uint64_t count) {
    if (!g_bench_serial) return;
    g_events += g_bench_expected_events;
    g_bench_expected_events = count;
}

bool afe_watch_using_benchmark_queue(void) { return g_bench_serial && g_benchmark_queue != NULL; }

int afe_watch_pending_reloads(const char *path) {
    if (!g_app) return -1;
    char real[AFE_PATH_MAX];
    afe_watch_resolve(path, real, sizeof real);
    for (int i = 0; i < g_tab_n; i++) {
        if (strcmp(g_real[i], real)) continue;
        afe_pane *p = afe_pane_by_uid(g_app, g_uid[i]);
        if (p) return p->watch_dirty ? 1 : 0;
    }
    return -1;
}

long afe_watch_reload_count(void) { return g_reloads; }

#else   /* 非 macOS：没有 FSEvents，整块功能空着 */

void afe_watch_resolve(const char *path, char *out, size_t cap) { (void)path; (void)cap; *out = 0; }
void afe_watch_update(afe_app *a) { (void)a; }
void afe_watch_tick(afe_app *a)   { (void)a; }
void afe_watch_release(afe_app *a) { (void)a; }
bool afe_watch_tracking(const char *path) { (void)path; return false; }
void afe_watch_reset(const char *path) { (void)path; }
int afe_watch_pending_reloads(const char *path) { (void)path; return -1; }
long afe_watch_reload_count(void) { return 0; }

#endif
