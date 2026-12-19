/*
 * openwith.c —— 打开方式：这类文件用哪个应用打开
 *
 * 两件事：
 *
 *   规则。设置里一行一条：open.txt = /Applications/Visual Studio Code.app（可以手动改）。
 *   双击、「打开」遇到有规则的文件就用那个应用，没规则的照旧交给系统默认的。
 *   只管本程序，不改系统的默认关联。规则按扩展名认（不分大小写）；文件夹不设规则——
 *   双击文件夹是在本程序里进去。
 *
 *   应用目录。右键菜单的「打开方式 ›」列的是「系统说哪些应用能打开这个文件」。问 LaunchServices
 *   平时不到几毫秒，偶尔要上百毫秒（没登记过的东西），所以放在后台线程上问，结果按文件类型
 *   记着，同一种文件第二次直接用。系统不认识的扩展名问不出东西，那就改列常见位置里装了的应用。
 *   隔上一阵再在后台问一遍，中途装了新应用也看得到。
 *
 * 真正打开是在后台任务里跑 open（同 afe_launch_argv）：open -a 应用 路径。
 * 自测里只记下参数，不真的启动。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "alloc.h"
#include "app.h"
#include "platform/native.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define OW_PREFIX   "open."       /* 设置里的键：open.<扩展名> */
#define OW_EXT_MAX  27            /* 扩展名最长这么多字符（设置键 open.<ext> 连同 NUL 最多 33 字节，settings.h 的键有 40）*/
#define OW_STALE    60.0          /* 结果过了这么多秒，下次用到时在后台重新问一遍 */
#define OW_LIST_MAX 128           /* 一种文件最多记这么多应用 */
#define OW_INSTALLED_MAX 256      /* 最多记这么多装了的应用 */
#define OW_ICON_MAX 512           /* 常见位置全列出来也放得下；满了再换掉最久没用的 */

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */
/* 扩展名和规则                                                          */
/* ------------------------------------------------------------------ */

bool afe_open_ext(const char *name, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    const char *dot = afe_name_ext(name);
    if (!dot) return false;
    size_t n = strlen(dot + 1);
    if (n >= cap) return false;
    for (size_t i = 0; i <= n; i++) out[i] = (char)tolower((unsigned char)dot[i + 1]);
    return out[0] != 0;
}

static bool rule_key(char *key, size_t cap, const char *ext) {
    if (!ext || !*ext) return false;
    int n = snprintf(key, cap, "%s%s", OW_PREFIX, ext);
    return n > 0 && (size_t)n < cap;
}

const char *afe_open_rule(const afe_app *a, const char *ext) {
    char key[40];
    if (!rule_key(key, sizeof key, ext)) return NULL;
    const char *v = afe_settings_get(a, key);
    return *v ? v : NULL;
}

bool afe_open_rule_set(afe_app *a, const char *ext, const char *app) {
    char key[40];
    if (!rule_key(key, sizeof key, ext)) return false;
    return afe_settings_set(a, key, app ? app : "");
}

/* 设置表里的第 i 项是不是一条打开方式的规则（键以 open. 开头，值不为空）*/
static bool is_rule(const afe_app *a, int i) {
    size_t n = strlen(OW_PREFIX);
    return a->settings.items[i].key[n] && !strncmp(a->settings.items[i].key, OW_PREFIX, n) && a->settings.items[i].value[0];
}

int afe_open_rule_count(const afe_app *a) {
    int n = 0;
    for (int i = 0; i < a->settings.count; i++) if (is_rule(a, i)) n++;
    return n;
}

bool afe_open_rule_at(const afe_app *a, int index, char *ext, size_t extcap, char *app, size_t appcap) {
    int n = 0;
    for (int i = 0; i < a->settings.count; i++) {
        if (!is_rule(a, i)) continue;
        if (n++ != index) continue;
        snprintf(ext, extcap, "%s", a->settings.items[i].key + strlen(OW_PREFIX));
        snprintf(app, appcap, "%s", a->settings.items[i].value);
        return true;
    }
    return false;
}

void afe_open_app_label(const char *app, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    if (!app || !*app) return;
    afe_native_app_label(app, out, cap);
    if (out[0]) return;
    /* 系统给不出名字（比如路径里有不是 UTF-8 的字节）：取最后一段，去掉 .app */
    snprintf(out, cap, "%s", afe_path_last(app));
    size_t n = strlen(out);
    if (n > 4 && !strcmp(out + n - 4, ".app")) out[n - 4] = 0;
}

/* ------------------------------------------------------------------ */
/* 打开                                                                */
/* ------------------------------------------------------------------ */

/* 应用在原来的地方就用路径；不在了（挪了地方、换了版本号的文件夹）就按名字找：open -a 认得应用名。
 * 本来就不是路径的（设置里手写的应用名）原样交给它 */
static const char *app_argument(const char *app, char *buf, size_t cap) {
    if (app[0] != '/' || access(app, F_OK) == 0) return app;
    snprintf(buf, cap, "%s", afe_path_last(app));
    size_t n = strlen(buf);
    if (n > 4 && !strcmp(buf + n - 4, ".app")) buf[n - 4] = 0;
    return buf;
}

void afe_open_with(afe_app *a, const char *app, char const *const *paths, int count) {
    const char *argv[62];
    char name[AFE_NAME_MAX], label[AFE_OW_NAME_MAX], what[160];
    bool with = app && *app;
    /* 参数表一共放得下 62 个：命令，加上 -a 和应用，其余是路径 */
    if (count > (with ? 59 : 61)) count = with ? 59 : 61;
    if (count < 1 || !paths) return;
    const char *arg = with ? app_argument(app, name, sizeof name) : NULL;
    int argc = 0;
    argv[argc++] = "/usr/bin/open";
    if (with) {
        argv[argc++] = "-a";
        argv[argc++] = arg;
    }
    for (int i = 0; i < count; i++) argv[argc++] = paths[i];
    if (with) {
        afe_open_app_label(app, label, sizeof label);
        snprintf(what, sizeof what, "用「%s」打开", label[0] ? label : app);
    } else {
        snprintf(what, sizeof what, "打开");
    }
    afe_launch_argv(a, argv, argc, what,
                    with && arg != app ? "。这个应用可能已经被移走或删掉了，可以在设置里换一个" : NULL, false);
}

/* ------------------------------------------------------------------ */
/* 哪些应用能打开这种文件：后台问系统，结果按文件类型记着                    */
/* ------------------------------------------------------------------ */

typedef struct afe_ow_req {
    afe_app *a;
    char key[AFE_NAME_MAX + 8];
    char path[AFE_PATH_MAX];       /* 拿哪个文件去问（系统按它的扩展名和类型判断）*/
    /* 以下是工作线程写的 */
    afe_ow_app def;
    afe_ow_app *apps;
    int count;
} afe_ow_req;

static afe_ow_list *find_list(afe_app *a, const char *key) {
    for (int i = 0; i < a->ow.list_count; i++)
        if (!strcmp(a->ow.lists[i].key, key)) return &a->ow.lists[i];
    return NULL;
}

static void list_work(afe_job *j) {
    afe_ow_req *r = j->user;
    r->apps = xmalloc(OW_LIST_MAX * sizeof *r->apps);
    r->count = afe_native_apps_for(r->path, r->apps, OW_LIST_MAX, &r->def);
    if (r->count < 0) r->count = 0;                /* 问不出来（出了错）就当没有：界面会改去列装了的应用 */
}

static void list_done(afe_job *j) {
    afe_ow_req *r = j->user;
    afe_ow_list *l = find_list(r->a, r->key);      /* 等的时候被挤掉了：结果不要了 */
    if (l) {
        free(l->apps);
        l->apps = r->apps;
        l->count = r->count;
        l->def = r->def;
        l->loading = false;
        l->stamp = now_s();
        if (r->count > 0 && r->count < OW_LIST_MAX) {         /* 用不着一直占着 128 个的位置 */
            afe_ow_app *small = realloc(r->apps, (size_t)r->count * sizeof *small);
            if (small) l->apps = small;
        }
        r->apps = NULL;
    }
    free(r->apps);
    free(r);
}

static void list_start(afe_app *a, afe_ow_list *l, const char *dir, const char *name) {
    afe_ow_req *r = xmalloc(sizeof *r);
    memset(r, 0, sizeof *r);
    r->a = a;
    snprintf(r->key, sizeof r->key, "%s", l->key);
    afe_path_join(r->path, sizeof r->path, dir, name);
    l->loading = true;
    if (!afe_job_run(a, AFE_JOB_LAUNCH, list_work, list_done, r, "打开方式")) { l->loading = false; free(r); }
}

const afe_ow_list *afe_openwith_list(afe_app *a, const char *dir, const char *name, bool is_dir) {
    char key[AFE_NAME_MAX + 8];
    if (is_dir) snprintf(key, sizeof key, "\x01");                 /* 文件夹都算一类 */
    else if (!afe_open_ext(name, key, sizeof key)) snprintf(key, sizeof key, "\x01%s", name);
    /* 没有扩展名的文件：系统按内容判断，一个文件一个类型 */

    afe_ow_list *l = find_list(a, key);
    if (!l) {
        int cap = (int)(sizeof a->ow.lists / sizeof *a->ow.lists);
        if (a->ow.list_count < cap) l = &a->ow.lists[a->ow.list_count++];
        else {
            /* 满了：把最久没问过的那个换掉（它要还在问，问回来的结果就不要了）*/
            l = &a->ow.lists[0];
            for (int i = 1; i < cap; i++) if (a->ow.lists[i].stamp < l->stamp) l = &a->ow.lists[i];
            free(l->apps);
        }
        memset(l, 0, sizeof *l);
        snprintf(l->key, sizeof l->key, "%s", key);
    }
    if (l->loading) return l;                                    /* 正在重新问：给的还是上次的结果 */
    if (l->stamp && now_s() - l->stamp < OW_STALE) return l;
    list_start(a, l, dir, name);
    return l;
}

/* ------------------------------------------------------------------ */
/* 常见位置里装了哪些应用（设置框里的下拉框列的是它；系统不认识的类型也列它）*/
/* ------------------------------------------------------------------ */

typedef struct afe_ow_scan { afe_app *a; afe_ow_app *apps; int count; } afe_ow_scan;

static void scan_work(afe_job *j) {
    afe_ow_scan *s = j->user;
    s->apps = xmalloc(OW_INSTALLED_MAX * sizeof *s->apps);
    s->count = afe_native_apps_installed(s->apps, OW_INSTALLED_MAX);
    if (s->count < 0) s->count = 0;
}

static void scan_done(afe_job *j) {
    afe_ow_scan *s = j->user;
    free(s->a->ow.installed);
    s->a->ow.installed = s->apps;
    s->a->ow.installed_count = s->count;
    s->a->ow.installed_loading = false;
    s->a->ow.installed_stamp = now_s();
    free(s);
}

const afe_ow_app *afe_openwith_installed(afe_app *a, int *count) {
    if (count) *count = 0;
    if (!a->ow.installed_loading && (!a->ow.installed_stamp || now_s() - a->ow.installed_stamp > OW_STALE)) {
        afe_ow_scan *s = xmalloc(sizeof *s);
        memset(s, 0, sizeof *s);
        s->a = a;
        a->ow.installed_loading = true;
        if (!afe_job_run(a, AFE_JOB_LAUNCH, scan_work, scan_done, s, "打开方式")) { a->ow.installed_loading = false; free(s); }
    }
    if (count) *count = a->ow.installed_count;
    return a->ow.installed;
}

/* 规则整理成设置框里画的那些行。只在打开设置框和规则变了的时候调（要看应用还在不在，得碰磁盘）*/
void afe_openwith_refresh(afe_app *a) {
    int n = afe_open_rule_count(a);
    if (n > AFE_SETTINGS_MAX) n = AFE_SETTINGS_MAX;
    for (int i = 0; i < n; i++) {
        char app[AFE_PATH_MAX];
        if (!afe_open_rule_at(a, i, a->ow.rows[i].ext, sizeof a->ow.rows[i].ext, app, sizeof app)) break;
        afe_open_app_label(app, a->ow.rows[i].label, sizeof a->ow.rows[i].label);
        a->ow.rows[i].missing = app[0] == '/' && access(app, F_OK) != 0;
    }
    a->ow.rows_n = n;
}

/* ------------------------------------------------------------------ */
/* 应用图标：按路径缓存，后台取图，界面线程上传贴图                          */
/* ------------------------------------------------------------------ */

static afe_ow_icon *find_icon(afe_openwith *ow, const char *path) {
    /* 上限 512 条，只在菜单打开时按可见项查。本机实测常见应用路径（约 80 字节）512 条
     * 线性扫一次约 2 微秒，一屏 128 个应用约 0.25 毫秒；4KB 长路径的最坏情况下约 60 微秒/次。
     * 这个量级不值得再引入路径哈希和额外的失效维护，保留线性查找。 */
    for (int i = 0; i < ow->icon_count; i++) {
        if (!strcmp(ow->icons[i].path, path)) return &ow->icons[i];
    }
    return NULL;
}

static afe_ow_icon *reusable_icon(afe_openwith *ow) {
    afe_ow_icon *best = NULL;
    for (int i = 0; i < ow->icon_count; i++) {
        afe_ow_icon *e = &ow->icons[i];
        if (e->loading || e->job) continue;
        if (!best || e->used < best->used) best = e;
    }
    return best;
}

#define OW_ICON_RETRY 1.0              /* 后台任务提交失败后先等等，别跟着菜单刷新不停重试 */

typedef struct { afe_app *a; afe_ow_icon *entry; char path[AFE_PATH_MAX]; afe_bitmap bitmap; } ow_icon_req;

static void icon_work(afe_job *j) {
    ow_icon_req *r = j->user;
    if (!afe_job_cancelled(j)) (void)afe_native_app_icon(r->path, 32, &r->bitmap);
}

static void icon_done(afe_job *j) {
    ow_icon_req *r = j->user;
    afe_ow_icon *e = r->entry;
    afe_app *a = r->a;
    bool live = a && e && e->token && e->job == j && e->token == j->seq;
    if (live) {
        e->job = NULL;
        e->loading = false;
        if (r->bitmap.pixels) {
            cui_texture tex = cui_image_create(a->ui, r->bitmap.w, r->bitmap.h, r->bitmap.pixels);
            free(r->bitmap.pixels);
            if (tex) {
                e->tex = tex;
                a->ow.icon_loaded++;
            } else {
                e->missing = true;
                a->ow.icon_failed++;
            }
        } else {
            e->missing = true;
            a->ow.icon_failed++;
            a->ow.icon_denied++;
        }
    } else if (r->bitmap.pixels) {
        free(r->bitmap.pixels);
    }
    if (live) cui_request_redraw(a->ui);
    free(r);
}

afe_ow_icon_status afe_ow_icon_query(afe_app *a, const char *path) {
    if (!path || !*path) return AFE_OW_ICON_MISSING;
    afe_ow_icon *e = find_icon(&a->ow, path);
    if (e) {
        e->used = now_s();
        if (e->tex) { a->ow.icon_live = a->ow.icon_count; return AFE_OW_ICON_READY; }
        if (e->loading || e->missing) {
            a->ow.icon_live = a->ow.icon_count;
            return e->missing ? AFE_OW_ICON_MISSING : AFE_OW_ICON_LOADING;
        }
        if (e->next_retry && now_s() < e->next_retry) {
            a->ow.icon_live = a->ow.icon_count;
            return AFE_OW_ICON_LOADING;   /* 起不来只是暂时取不到，别当成应用不在了 */
        }
    }
    if (!e) {
        if (a->ow.icon_count < AFE_OW_ICON_MAX) {
            e = &a->ow.icons[a->ow.icon_count++];
            memset(e, 0, sizeof *e);
        } else {
            e = reusable_icon(&a->ow);
            if (!e) {
                a->ow.icon_live = a->ow.icon_count;
                return AFE_OW_ICON_MISSING;
            }
            if (e->tex) cui_image_destroy(a->ui, e->tex);
            memset(e, 0, sizeof *e);
            a->ow.icon_evicted++;
        }
    }
    {
        snprintf(e->path, sizeof e->path, "%s", path);
        e->used = now_s();
        e->token = 0;
        ow_icon_req *r = xmalloc(sizeof *r);
        memset(r, 0, sizeof *r);
        r->a = a;
        r->entry = e;
        snprintf(r->path, sizeof r->path, "%s", path);
        e->loading = true;
        e->missing = false;
        e->tex = 0;
        a->ow.icon_jobs++;
        afe_job *job = afe_job_run(a, AFE_JOB_LAUNCH, icon_work, icon_done, r, "应用图标");
        if (!job) {
            e->loading = false;
            e->token = 0;
            e->next_retry = now_s() + OW_ICON_RETRY;
            a->ow.icon_jobs--;
            a->ow.icon_denied++;
            a->ow.icon_retries++;
            free(r);
            a->ow.icon_live = a->ow.icon_count;
            return AFE_OW_ICON_MISSING;
        }
        e->job = job;
        e->token = job->seq;
        e->loads++;
        a->ow.icon_live = a->ow.icon_count;
        return AFE_OW_ICON_LOADING;
    }
}

void afe_defer_openwith_settings(afe_app *a, const char *ext) {
    a->pending.kind = AFE_PEND_OPENWITH_SETTINGS;
    snprintf(a->pending.name, sizeof a->pending.name, "%s", ext ? ext : "");
}

void afe_openwith_release(afe_app *a) {
    for (int i = 0; i < a->ow.icon_count; i++) {
        afe_ow_icon *e = &a->ow.icons[i];
        if (e->job) { afe_job_detach(&e->job); e->token = 0; }
        if (e->tex) cui_image_destroy(a->ui, e->tex);
    }
    a->ow.icon_count = 0;
    a->ow.icon_jobs = a->ow.icon_loaded = a->ow.icon_failed = 0;
    a->ow.icon_denied = a->ow.icon_evicted = a->ow.icon_retries = 0;
    for (int i = 0; i < a->ow.list_count; i++) free(a->ow.lists[i].apps);
    a->ow.list_count = 0;
    free(a->ow.installed);
    a->ow.installed = NULL;
    a->ow.installed_count = 0;
}
