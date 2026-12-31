/*
 * watch.c —— 文件夹的自动刷新：盯住每个页签的目录，有变动就重扫
 *
 * 应用自己的增删改（新建、重命名、粘贴、删除、AI 改名……）在各自的操作里
 * 就刷新了列表；看不见的是「别的程序」的改动：在访达里解压、终端里 touch、
 * 别的编辑器存盘……以前只能手动 ⌘R。这里用系统的文件监听（FSEvents）盯着
 * 所有开着的页签的文件夹。直接子项事件先按名字合并，防抖后逐个 lstat 核对
 * 最终状态并增量补进快照；RootChanged、事件丢失和身份对不上这类拿不准的
 * 情况仍然记成「列表过期」，整目录重读。只有存在未处理的变动时才预约唤醒。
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
#include "test_hooks.h"
#include "platform/native.h"

#ifdef __APPLE__

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static FSEventStreamRef g_stream;                     /* 现在的监听流，NULL 没有 */
static afe_app *g_app;                                /* 回调找回页签用的应用指针 */
static char g_paths[AFE_MAX_TABS][AFE_PATH_MAX];      /* 监听着的真实路径（realpath 规范化过，去重后）*/
static int g_count;                                   /* g_paths 里有几个 */
static uint64_t g_uid[AFE_MAX_TABS];                  /* 按页签顺序记的身份，g_real 与页签一一对应 */
static char g_real[AFE_MAX_TABS][AFE_PATH_MAX];       /* 每个页签目录的真实路径（事件路径是规范化的，得对得上）*/
static int g_tab_n;
static long g_reloads;                                /* 监听触发过几次重扫（自测的转储用）*/
static long g_patches;                                /* 其中几次按直接子项事件增量补 */
static long g_fallbacks;                              /* 其中几次拿不准一致性、整目录重载 */
static int g_fallback_reason;                         /* 最近一次回退：1丢失 2根 3节流 4补丁 */
static uint64_t g_throttled;                          /* 超过合并上限后要求整刷的事件数 */
static uint64_t g_events;
static int g_test_flood_seq;                          /* 自测专用：造不重名的模拟事件 */
static double g_debounce_ms;
static bool g_bench_armed;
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
    return strncmp(e, w, wn) == 0 && (wn == 1 || e[wn] == '/') &&
           !strchr(e + wn + 1, '/');
}

#define WATCH_PENDING_MAX 4096
#define WATCH_REFRESH_LINKS_MAX 256

static void mark_dirty(afe_pane *p, double now, bool fallback) {
    if (!p->watch_dirty) p->watch_first = now;
    p->watch_last = now;
    p->watch_dirty = true;
    if (fallback) p->watch_fallback = true;
}

/* 事件丢了：所有页签的待补名字都不作数，记成整目录重载。 */
static void mark_all_lost(afe_app *a, double now) {
    for (int j = 0; j < a->browser.count; j++) {
        afe_job_detach(&a->browser.tabs[j].patch_job);
        afe_pane_watch_clear(&a->browser.tabs[j]);
        a->browser.tabs[j].watch_fallback_reason = 1;
        mark_dirty(&a->browser.tabs[j], now, true);
    }
}

static bool child_name(const char *event, const char *root, char **name) {
    size_t root_len = strlen(root);
    if (strncmp(event, root, root_len) != 0) return false;
    const char *slash = event + root_len;
    if (root_len == 1) slash = event;
    if (*slash != '/') return false;
    *name = (char *)slash + 1;
    return **name && !strchr(*name, '/');
}

static bool pending_add(afe_pane *p, const char *name, uint32_t flags, double now) {
    for (int i = 0; i < p->watch_n; i++) {
        if (strcmp(p->watch_names[i], name)) continue;
        p->watch_flags[i] |= flags;
        mark_dirty(p, now, false);
        return true;
    }
    /* 这一轮防抖已经决定整目录重载（节流、丢事件、根变化）：后续名字并进同一次重载，
     * 不再累计节流计数，也不继续攒名字。 */
    if (p->watch_fallback) {
        mark_dirty(p, now, false);
        return false;
    }
    if (p->watch_n == WATCH_PENDING_MAX) {
        g_throttled++;
        afe_pane_watch_clear(p);
        p->watch_fallback_reason = 3;
        mark_dirty(p, now, true);
        return false;
    }
    if (p->watch_n == p->watch_cap) {
        int cap = p->watch_cap ? p->watch_cap * 2 : 64;
        char **names = realloc(p->watch_names, (size_t)cap * sizeof *names);
        if (!names) {
            afe_pane_watch_clear(p);
            p->watch_fallback_reason = 3;
            mark_dirty(p, now, true);
            return false;
        }
        p->watch_names = names;
        uint32_t *flags_out = realloc(p->watch_flags, (size_t)cap * sizeof *flags_out);
        if (!flags_out) {
            afe_pane_watch_clear(p);
            p->watch_fallback_reason = 3;
            mark_dirty(p, now, true);
            return false;
        }
        p->watch_flags = flags_out;
        p->watch_cap = cap;
    }
    p->watch_names[p->watch_n] = strdup(name);
    if (!p->watch_names[p->watch_n]) {
        afe_pane_watch_clear(p);
        p->watch_fallback_reason = 3;
        mark_dirty(p, now, true);
        return false;
    }
    p->watch_flags[p->watch_n++] = flags;
    mark_dirty(p, now, false);
    return true;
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
        if (f & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped |
                 kFSEventStreamEventFlagMustScanSubDirs)) {
            /* 事件丢了来不及说哪里变了：所有页签都当过期，宁多刷不漏刷 */
            mark_all_lost(a, now);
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
            if (!p || strcmp(p->watch_path, g_real[j])) continue;
            char *name = NULL;
            if (strcmp(paths[k], g_real[j]) == 0 ||
                (f & kFSEventStreamEventFlagRootChanged) || !child_name(paths[k], g_real[j], &name)) {
                afe_job_detach(&p->patch_job);
                afe_pane_watch_clear(p);
                p->watch_fallback_reason = 2;
                mark_dirty(p, now, true);
            } else {
                uint32_t patch_flags = 0;
                if (f & (kFSEventStreamEventFlagItemRemoved |
                         kFSEventStreamEventFlagItemRenamed))
                    patch_flags |= AFE_WATCH_CHILD_REMOVE;
                if (pending_add(p, name, patch_flags, now)) hits++;
            }
            dirty = true;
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
    const char *bench = getenv("AFE_BENCH_MODE");
    if (bench) {
        if (strcmp(bench, "watch") != 0) { g_disabled = 1; return; }
        if (!g_bench_armed) return;
        g_disabled = 0;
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
    FSEventStreamSetDispatchQueue(s, dispatch_get_main_queue());
    if (!FSEventStreamStart(s)) {
        FSEventStreamSetDispatchQueue(s, NULL); FSEventStreamInvalidate(s); FSEventStreamRelease(s); return;
    }
    g_stream = s;
}

/* 直接子项事件先在这里按名字记下；去抖结束后把 lstat 交给后台任务，界面线程只收结果改快照。 */
typedef struct {
    afe_app *app;
    uint64_t uid, gen;
    char path[AFE_PATH_MAX];
    uint64_t root_dev, root_inode;
    char **names;
    uint32_t *flags;
    afe_child_stat *stats;
    int n;
    uint64_t stat_calls;
    double work_ms;
    bool fallback;
    double first_ms;
} watch_patch_req;

static void patch_req_free(watch_patch_req *r) {
    if (!r) return;
    for (int i = 0; i < r->n; i++) free(r->names[i]);
    free(r->names);
    free(r->flags);
    free(r->stats);
    free(r);
}

static void patch_work(afe_job *j) {
    watch_patch_req *r = j->user;
    bool diag = afe_diagnostics();
    double t0 = diag ? afe_now_ms() : 0;
    int fd = open(r->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        r->fallback = true;
        return;
    }
    struct stat root_st;
    if (fstat(fd, &root_st) != 0 ||
        r->root_dev != (uint64_t)root_st.st_dev ||
        r->root_inode != (uint64_t)root_st.st_ino) {
        close(fd);
        r->fallback = true;
        return;
    }
    for (int i = 0; i < r->n; i++) {
        if (afe_job_cancelled(j)) break;
        afe_child_stat *cs = &r->stats[i];
        r->stat_calls++;
        if (fstatat(fd, r->names[i], &cs->st, AT_SYMLINK_NOFOLLOW) == 0) {
            cs->exists = true;
            if (S_ISLNK(cs->st.st_mode)) {
                r->stat_calls++;
                if (fstatat(fd, r->names[i], &cs->target, 0) == 0) cs->target_valid = true;
            }
        } else {
            cs->err = errno;
        }
    }
    if (diag) r->work_ms = afe_now_ms() - t0;
    close(fd);
}

static void patch_publish(double first_ms) {
    if (!afe_diagnostics() || first_ms <= 0) return;
    g_debounce_ms = afe_now_ms() - first_ms;
    afe_diag_watch(g_events, (uint64_t)g_reloads, (uint64_t)g_patches,
                   (uint64_t)g_fallbacks, g_throttled, g_debounce_ms);
}

static void patch_done(afe_job *j) {
    watch_patch_req *r = j->user;
    afe_app *a = r->app;
    afe_pane *p = afe_pane_by_uid(a, r->uid);
    if (p && p->patch_job == j) p->patch_job = NULL;
    bool current = p && p->load_gen == r->gen && !afe_job_cancelled(j);
    if (current) {
        afe_diag_io_patch(r->stat_calls, r->work_ms);
        bool fallback = r->fallback ||
                        !afe_pane_apply_children(a, p, (const char *const *)r->names,
                                                 r->flags, r->stats, r->n);
        g_reloads++;
        if (fallback) {
            g_fallbacks++;
            g_fallback_reason = 4;
        } else {
            g_patches++;
        }
        patch_publish(r->first_ms);
        if (fallback) {
            afe_pane_watch_clear(p);
            p->watch_fallback_reason = 0;
            afe_pane_reload(a, p, NULL);
        }
    }
    patch_req_free(r);
}

static bool patch_submit(afe_app *a, afe_pane *p) {
    /* 替身条目显示的是目标的属性，目标变了不一定有替身自己的事件。链接不多时整批顺带
     * 重 stat 一遍；链接太多就退回整目录重读，别在界面线程上逐个拼名字。 */
    if (p->dir.n_links > WATCH_REFRESH_LINKS_MAX) return false;
    watch_patch_req *r = calloc(1, sizeof *r);
    if (!r) return false;
    int cap = p->watch_n + p->dir.n_links;
    r->stats = calloc((size_t)cap, sizeof *r->stats);
    if (!r->stats) { free(r); return false; }
    r->app = a;
    r->uid = p->uid;
    r->gen = p->load_gen;
    snprintf(r->path, sizeof r->path, "%s", p->dir.path);
    r->root_dev = p->dir.root_dev;
    r->root_inode = p->dir.root_inode;
    r->names = p->watch_names;
    r->flags = p->watch_flags;
    r->n = p->watch_n;
    r->first_ms = p->watch_first;
    p->watch_names = NULL;
    p->watch_flags = NULL;
    p->watch_n = p->watch_cap = 0;
    if (p->dir.n_links > 0) {
        char **names = calloc((size_t)cap, sizeof *names);
        uint32_t *flags = calloc((size_t)cap, sizeof *flags);
        if (!names || !flags) {
            free(names);
            free(flags);
            patch_req_free(r);
            return false;
        }
        for (int i = 0; i < r->n; i++) {
            names[i] = r->names[i];
            flags[i] = r->flags[i];
        }
        free(r->names);
        free(r->flags);
        r->names = names;
        r->flags = flags;
        for (int i = 0; i < p->dir.count; i++) {
            if (!p->dir.items[i].is_link) continue;
            const char *nm = afe_entry_name(&p->dir, i);
            bool dup = false;
            for (int j = 0; j < r->n; j++)
                if (!strcmp(r->names[j], nm)) { dup = true; break; }
            if (dup) continue;
            r->names[r->n] = strdup(nm);
            if (!r->names[r->n]) {
                patch_req_free(r);
                return false;
            }
            r->flags[r->n] = 0;
            r->n++;
        }
    }
    p->patch_job = afe_job_run(a, AFE_JOB_SCAN, patch_work, patch_done, r, "更新目录");
    if (!p->patch_job) {
        patch_req_free(r);
        return false;
    }
    afe_job_set_detail(p->patch_job, p->dir.path);
    afe_job_set_target(p->patch_job, p->uid, p->dir.path);
    return true;
}

/* 每帧调：上一帧里监听报过变动的页签重扫一遍。正在后台读的页签留着记号，读完下一帧再刷 */
void afe_watch_tick(afe_app *a) {
    for (int i = 0; i < a->browser.count; i++) {
        afe_pane *p = &a->browser.tabs[i];
        if (!p->watch_dirty || p->loading || p->patch_job) continue;
        /* 最后一次变化后等 150ms，持续写入时至多等 1 秒。 */
        double now = afe_now_ms();
        double wait = p->watch_last + 150 - now;
        if (wait > p->watch_first + 1000 - now) wait = p->watch_first + 1000 - now;
        if (wait > 0) { cui_request_wakeup(a->ui, (float)(wait / 1000)); continue; }
        p->watch_dirty = false;
        if (p->watch_fallback) {
            g_fallback_reason = p->watch_fallback_reason ? p->watch_fallback_reason : 4;
            afe_pane_watch_clear(p);
            p->watch_fallback_reason = 0;
            g_reloads++;
            g_fallbacks++;
            patch_publish(p->watch_first);
            afe_pane_reload(a, p, NULL);
            continue;
        }
        if (p->watch_n > 0 && patch_submit(a, p)) continue;
        /* 交不出去（没内存/任务队列满）：只能整目录重读。 */
        afe_pane_watch_clear(p);
        g_reloads++;
        g_fallbacks++;
        g_fallback_reason = 4;
        patch_publish(p->watch_first);
        afe_pane_reload(a, p, NULL);
    }
}

void afe_watch_release(afe_app *a) {
    for (int i = 0; a && i < a->browser.count; i++) {
        afe_job_detach(&a->browser.tabs[i].patch_job);
        afe_pane_watch_clear(&a->browser.tabs[i]);
    }
    stream_stop();
    g_count = 0;
    g_tab_n = 0;
    g_bench_armed = false;
}

void afe_watch_bench_arm(bool enabled) {
    g_bench_armed = enabled;
    if (!enabled) {
        stream_stop();
        g_count = 0;
        g_tab_n = 0;
        return;
    }
    g_events = 0;
    g_reloads = 0;
    g_patches = 0;
    g_fallbacks = 0;
    g_throttled = 0;
    g_fallback_reason = 0;
    g_debounce_ms = 0.0;
}

/* 自测专用：模拟系统报事件丢失（MustScanSubDirs / dropped），走同一条回退路。 */
void afe_watch_test_lost(afe_app *a) {
    if (!a || g_disabled) return;
    mark_all_lost(a, afe_now_ms());
    afe_native_wake();
}

/* 自测专用：把 count 个直接子项事件喂进和回调相同的 pending_add 路径。unique=false 时
 * 全用同一个名字，专门验证去重不会把事件数算进节流计数。 */
void afe_watch_test_flood(afe_app *a, int count, bool unique) {
    if (!a || g_disabled || count <= 0 || a->browser.count <= 0) return;
    afe_pane *p = afe_active(a);
    if (!p) return;
    double now = afe_now_ms();
    uint64_t hits = 0;
    char name[64];
    for (int i = 0; i < count; i++) {
        if (unique) snprintf(name, sizeof name, ".afe-watch-test-%d", g_test_flood_seq++);
        else snprintf(name, sizeof name, ".afe-watch-test-dup");
        if (pending_add(p, name, 0, now)) hits++;
    }
    g_events += hits;
    afe_native_wake();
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
            if (p) {
                afe_job_detach(&p->patch_job);
                afe_pane_watch_clear(p);
                p->watch_dirty = false;
                p->watch_fallback = false;
                p->watch_fallback_reason = 0;
                p->watch_first = p->watch_last = 0;
            }
        }
    }
}

int afe_watch_pending_reloads(const char *path) {
    if (!g_app) return -1;
    char real[AFE_PATH_MAX];
    afe_watch_resolve(path, real, sizeof real);
    for (int i = 0; i < g_tab_n; i++) {
        if (strcmp(g_real[i], real)) continue;
        afe_pane *p = afe_pane_by_uid(g_app, g_uid[i]);
        if (p) return p->watch_dirty || p->patch_job ? 1 : 0;
    }
    return -1;
}

long afe_watch_reload_count(void) { return g_reloads; }
long afe_watch_patch_count(void) { return g_patches; }
long afe_watch_fallback_count(void) { return g_fallbacks; }
int afe_watch_fallback_reason(void) { return g_fallback_reason; }
long afe_watch_throttled_count(void) { return (long)g_throttled; }

#else   /* 非 macOS：没有 FSEvents，整块功能空着 */

void afe_watch_resolve(const char *path, char *out, size_t cap) { (void)path; (void)cap; *out = 0; }
void afe_watch_update(afe_app *a) { (void)a; }
void afe_watch_tick(afe_app *a)   { (void)a; }
void afe_watch_release(afe_app *a) { (void)a; }
bool afe_watch_tracking(const char *path) { (void)path; return false; }
void afe_watch_reset(const char *path) { (void)path; }
int afe_watch_pending_reloads(const char *path) { (void)path; return -1; }
void afe_watch_bench_arm(bool enabled) { (void)enabled; }
void afe_watch_test_lost(afe_app *a) { (void)a; }
void afe_watch_test_flood(afe_app *a, int count, bool unique) { (void)a; (void)count; (void)unique; }
long afe_watch_reload_count(void) { return 0; }
long afe_watch_patch_count(void) { return 0; }
long afe_watch_fallback_count(void) { return 0; }
int afe_watch_fallback_reason(void) { return 0; }
long afe_watch_throttled_count(void) { return 0; }

#endif
