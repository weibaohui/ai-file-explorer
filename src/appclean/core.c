/*
 * core.c —— 应用关联分析、大小统计和安全清理执行。
 *
 * 这一层只碰磁盘和传入的 env/ops，不碰界面状态，也不依赖 AI。
 * 执行只调用 env->ops.trash（生产里是 afe_op_trash），永远不会永久删除。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../monotonic.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define APPCLEAN_ADMIN_ROOTS_MAX 6
#define APPCLEAN_MEASURE_DEPTH   128

/* ------------------------------------------------------------------ */
/* 路径与字符串工具                                                    */
/* ------------------------------------------------------------------ */

bool appclean_streq(const char *a, const char *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return strcmp(a, b) == 0;
}

bool appclean_ends_with_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t a = strlen(s), b = strlen(suffix);
    if (b > a) return false;
    s += a - b;
    for (size_t i = 0; i < b; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)suffix[i])) return false;
    return true;
}

bool appclean_path_within(const char *path, const char *root) {
    if (!path || !root || path[0] != '/' || root[0] != '/') return false;
    size_t rn = strlen(root);
    while (rn > 1 && root[rn - 1] == '/') rn--;
    if (rn == 1 && root[0] == '/') return path[0] == '/';
    if (strncmp(path, root, rn) != 0) return false;
    return path[rn] == 0 || path[rn] == '/';
}

void appclean_path_parent(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!path || !*path) return;
    if (!afe_path_parent(path, out, cap)) snprintf(out, cap, "/");
}

void appclean_path_join(char *out, size_t cap, const char *dir, const char *name) {
    if (!out || cap == 0) return;
    if (!dir || !*dir) dir = "/";
    if (!name) name = "";
    size_t dl = strlen(dir);
    if (dl && dir[dl - 1] == '/') snprintf(out, cap, "%s%s", dir, name);
    else snprintf(out, cap, "%s/%s", dir, name);
}

void appclean_realpath_or_norm(const char *path, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!path || !*path) return;
    char resolved[AFE_PATH_MAX];
    if (realpath(path, resolved)) snprintf(out, cap, "%s", resolved);
    else afe_path_normalize(path, out, cap);
}

uint64_t appclean_now_ms(void) {
    return (uint64_t)afe_now_ms();
}

static bool ci_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static void copy_trunc(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    snprintf(dst, cap, "%s", src ? src : "");
}

bool afe_appclean_is_app_bundle_path(const char *path) {
    if (!path || !*path) return false;
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    size_t n = strlen(norm);
    while (n > 1 && norm[n - 1] == '/') norm[--n] = 0;
    const char *base = strrchr(norm, '/');
    base = base ? base + 1 : norm;
    return strlen(base) > 4 && appclean_ends_with_ci(base, ".app");
}

/* ------------------------------------------------------------------ */
/* 受保护路径与用户内容边界                                            */
/* ------------------------------------------------------------------ */

static bool component_protected(const char *comp, size_t len) {
    static const char *const hidden[] = {
        ".Trash", ".Trashes", ".timemachine", ".Spotlight-V100", ".fseventsd",
        ".DocumentRevisions-V100", ".MobileBackups",
    };
    for (size_t i = 0; i < sizeof hidden / sizeof hidden[0]; i++) {
        size_t hn = strlen(hidden[i]);
        if (len == hn) {
            bool same = true;
            for (size_t k = 0; k < len; k++)
                if (tolower((unsigned char)comp[k]) != tolower((unsigned char)hidden[i][k]))
                    same = false;
            if (same) return true;
        }
    }
    if ((len >= 10 && strncmp(comp, "com.apple.", 10) == 0) ||
        (len >= 11 && strncmp(comp, ".com.apple.", 11) == 0))
        return true;
    return false;
}

static bool path_has_protected_component(const char *path) {
    if (!path || path[0] != '/') return true;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') return true;
        if (component_protected(start, len)) return true;
    }
    return false;
}

static bool relative_first_component(const char *rel, char *out, size_t cap) {
    while (*rel == '/') rel++;
    const char *end = strchr(rel, '/');
    size_t len = end ? (size_t)(end - rel) : strlen(rel);
    if (len >= cap) len = cap ? cap - 1 : 0;
    memcpy(out, rel, len);
    out[len] = 0;
    return len > 0;
}

static bool user_content_protected(const char *path, const char *home) {
    if (!home || !*home || !appclean_path_within(path, home)) return false;
    const char *rel = path + strlen(home);
    while (*rel == '/') rel++;
    if (!*rel) return true;
    if (!strcmp(rel, "Library") || !strcmp(rel, "Applications")) return true;
    char first[128];
    if (!relative_first_component(rel, first, sizeof first)) return true;
    static const char *const content[] = {
        "Documents", "Desktop", "Downloads", "Pictures", "Movies", "Music", "Public",
        ".ssh", ".gnupg", ".aws", ".kube", ".config", ".docker", ".netrc",
    };
    for (size_t i = 0; i < sizeof content / sizeof content[0]; i++)
        if (ci_eq(first, content[i])) return true;

    if (strncmp(rel, "Library/", 8) == 0) {
        const char *rest = rel + 8;
        static const char *const sensitive[] = {
            "Photos", "Mail", "Messages", "Calendars", "Contacts", "Reminders",
            "Accounts", "Keychains", "Safari", "Cookies", "Suggestions",
            "Mobile Documents", "CloudStorage",
            "Application Support/AddressBook", "Application Support/CallHistoryDB",
            "Application Support/MobileSync",
        };
        for (size_t i = 0; i < sizeof sensitive / sizeof sensitive[0]; i++) {
            size_t n = strlen(sensitive[i]);
            if (strncmp(rest, sensitive[i], n) == 0 && (rest[n] == 0 || rest[n] == '/'))
                return true;
        }
    }
    return false;
}

static bool resolved_home(const char *home, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    if (!home || !*home) return false;
    char norm[AFE_PATH_MAX];
    afe_path_normalize(home, norm, sizeof norm);
    char real[AFE_PATH_MAX];
    if (realpath(norm, real)) snprintf(out, cap, "%s", real);
    else snprintf(out, cap, "%s", norm);
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    return out[0] != 0;
}

static bool path_literal_protected(const char *path) {
    static const char *const roots[] = {
        "/", "/System", "/usr", "/bin", "/sbin", "/etc", "/dev", "/private",
        "/cores", "/opt", "/var", "/tmp", "/Network", "/Users", "/home", "/Library",
    };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        if (!strcmp(roots[i], "/")) {
            if (!strcmp(path, "/")) return true;
            continue;
        }
        if (strcmp(path, roots[i]) == 0 || appclean_path_within(path, roots[i])) return true;
    }
    if (!strcmp(path, "/Applications")) return true;
    if (!strcmp(path, "/Volumes")) return true;
    if (strncmp(path, "/Volumes/", 9) == 0) {
        const char *rest = path + 9;
        if (*rest && !strchr(rest, '/')) return true;   /* 卷根本身 */
    }
    return false;
}

bool afe_appclean_path_protected(const char *path, const char *home, bool selftest) {
    (void)selftest;
    if (!path || path[0] != '/') return true;
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    size_t n = strlen(norm);
    while (n > 1 && norm[n - 1] == '/') norm[--n] = 0;
    if (path_has_protected_component(norm)) return true;

    char resolved[AFE_PATH_MAX];
    const char *check = norm;
    bool have_real = realpath(norm, resolved) != NULL;
    if (have_real) {
        check = resolved;
        if (path_has_protected_component(check)) return true;
    }

    char home_norm[AFE_PATH_MAX] = "";
    char home_buf[AFE_PATH_MAX];
    if (!home || !*home) home = getenv("HOME");
    if (home && *home) {
        afe_path_normalize(home, home_norm, sizeof home_norm);
        size_t hn = strlen(home_norm);
        while (hn > 1 && home_norm[hn - 1] == '/') home_norm[--hn] = 0;
    }
    bool have_home_real = resolved_home(home, home_buf, sizeof home_buf);
    if (strlen(norm) > 1) {
        for (const char *p = strchr(norm + 1, '/'); p; p = strchr(p + 1, '/')) {
            size_t len = (size_t)(p - norm);
            char prefix[AFE_PATH_MAX];
            if (len >= sizeof prefix) return true;
            memcpy(prefix, norm, len);
            prefix[len] = 0;
            if ((home_norm[0] && appclean_path_within(home_norm, prefix)) ||
                (have_home_real && appclean_path_within(home_buf, prefix)))
                continue;
            struct stat st;
            if (lstat(prefix, &st) == 0 && S_ISLNK(st.st_mode)) return true;
        }
    }
    if (have_home_real) {
        if ((home_norm[0] && user_content_protected(norm, home_norm)) ||
            user_content_protected(check, home_buf))
            return true;
        if (have_real) {
            if (strcmp(check, home_buf) != 0 && appclean_path_within(check, home_buf))
                return false;
        } else if (home_norm[0]) {
            if (strcmp(norm, home_norm) != 0 && appclean_path_within(norm, home_norm))
                return false;
        }
    }
    return path_literal_protected(norm) || (strcmp(check, norm) != 0 && path_literal_protected(check));
}

/* ------------------------------------------------------------------ */
/* 默认环境和标签                                                      */
/* ------------------------------------------------------------------ */

const char *afe_appclean_confidence_label(int confidence) {
    switch (confidence) {
    case AFE_APPCLEAN_CONF_DEFINITE: return "确定";
    case AFE_APPCLEAN_CONF_HIGH: return "高可信";
    case AFE_APPCLEAN_CONF_SPECULATIVE: return "推测";
    case AFE_APPCLEAN_CONF_SHARED: return "共享风险";
    default: return "未知";
    }
}

const char *afe_appclean_result_status_label(int status) {
    switch (status) {
    case AFE_APPCLEAN_STATUS_PENDING: return "待处理";
    case AFE_APPCLEAN_STATUS_OK: return "已移到废纸篓";
    case AFE_APPCLEAN_STATUS_SKIPPED: return "已跳过";
    case AFE_APPCLEAN_STATUS_FAILED: return "失败";
    default: return "未知";
    }
}

void afe_appclean_default_env(afe_appclean_env *env) {
    if (!env) return;
    memset(env, 0, sizeof *env);
    const char *home = getenv("AFE_APPCLEAN_HOME");
    if (!home || !*home) home = getenv("HOME");
    if (home && *home) {
        afe_path_normalize(home, env->home, sizeof env->home);
        size_t n = strlen(env->home);
        while (n > 1 && env->home[n - 1] == '/') env->home[--n] = 0;
    }
    const char *roots = getenv("AFE_APPCLEAN_INSTALLED_ROOTS");
    if (roots) copy_trunc(env->installed_roots, sizeof env->installed_roots, roots);
    const char *log = getenv("AFE_APPCLEAN_LOG");
    if (log && *log) copy_trunc(env->log_path, sizeof env->log_path, log);
    else if (env->home[0])
        appclean_path_join(env->log_path, sizeof env->log_path, env->home,
                           "Library/Logs/FileExplorer/appclean.log");
    const char *selftest = getenv("AFE_SELFTEST");
    env->selftest = selftest && *selftest;
    afe_appclean_platform_ops(&env->ops);
    /* 显式给定了安装根时，按隔离夹具处理，不把本机正在运行的真实应用混进索引。 */
    if (env->installed_roots[0]) env->ops.running_apps = NULL;
}

/* ------------------------------------------------------------------ */
/* 结果与候选项                                                        */
/* ------------------------------------------------------------------ */

void afe_appclean_result_init(afe_appclean_result *r) {
    if (!r) return;
    memset(r, 0, sizeof *r);
}

void afe_appclean_result_free(afe_appclean_result *r) {
    if (!r) return;
    free(r->items);
    memset(r, 0, sizeof *r);
}

bool afe_appclean_result_copy(const afe_appclean_result *src, afe_appclean_result *dst) {
    if (!src || !dst) return false;
    *dst = *src;
    dst->items = NULL;
    dst->cap = 0;
    if (src->count > 0 && src->items) {
        dst->items = calloc((size_t)src->count, sizeof *dst->items);
        if (!dst->items) {
            dst->count = 0;
            return false;
        }
        memcpy(dst->items, src->items, (size_t)src->count * sizeof *dst->items);
        dst->cap = src->count;
    }
    return true;
}

static void result_mark_incomplete(afe_appclean_result *r, const char *path) {
    if (!r) return;
    if (!r->incomplete) {
        r->incomplete = true;
        snprintf(r->incomplete_reason, sizeof r->incomplete_reason, "无法完整读取：%s",
                 path ? path : "");
    }
}

static bool item_selectable(const afe_appclean_item *it) {
    return it && !it->locked && !it->shared && !it->needs_admin &&
           it->confidence != AFE_APPCLEAN_CONF_SHARED;
}

static void result_recount(afe_appclean_result *r) {
    if (!r) return;
    r->selected_count = 0;
    r->shared_count = 0;
    r->locked_count = 0;
    r->selected_bytes = 0;
    for (int i = 0; i < r->count; i++) {
        afe_appclean_item *it = &r->items[i];
        if (it->shared || it->confidence == AFE_APPCLEAN_CONF_SHARED) r->shared_count++;
        if (it->locked || it->shared || it->needs_admin) r->locked_count++;
        if (it->selected) {
            r->selected_count++;
            if (it->size_known) r->selected_bytes += it->size;
        }
    }
}

void afe_appclean_relock_incomplete(afe_appclean_result *r) {
    if (!r || !r->incomplete) return;
    for (int i = 0; i < r->count; i++) {
        afe_appclean_item *it = &r->items[i];
        if (it->is_app) continue;
        it->shared = true;
        it->locked = true;
        it->confidence = AFE_APPCLEAN_CONF_SHARED;
        it->selected = false;
    }
    result_recount(r);
}

typedef struct {
    const afe_appclean_env *env;
    const afe_appclean_identity *id;
    afe_appclean_result *r;
    const afe_appclean_installed *installed;
    int installed_count;
    int name_matches;
    bool cancelled;
} scan_ctx;

static bool scan_cancelled(scan_ctx *ctx) {
    if (ctx->cancelled) return true;
    if (ctx->env->cancelled && ctx->env->cancelled(ctx->env->progress_ctx)) ctx->cancelled = true;
    return ctx->cancelled;
}

typedef struct {
    const char *path;
    const char *category;
    const char *evidence;
    const char *matched_id;
    const char *launch_label;
    const char *launch_program;
    int confidence;
    bool is_app, shared, personal, admin, locked, bootout, running;
    bool allow_admin_path;
} cand_spec;

static void candidate_merge(afe_appclean_item *it, const cand_spec *spec) {
    it->shared = it->shared || spec->shared;
    it->locked = it->locked || spec->locked;
    it->personal_data = it->personal_data || spec->personal;
    it->needs_admin = it->needs_admin || spec->admin;
    it->needs_bootout = it->needs_bootout || spec->bootout;
    it->running = it->running || spec->running;
    it->is_app = it->is_app || spec->is_app;
    if (spec->confidence < it->confidence) {
        it->confidence = spec->confidence;
        copy_trunc(it->category, sizeof it->category, spec->category);
        copy_trunc(it->evidence, sizeof it->evidence, spec->evidence);
        copy_trunc(it->matched_id, sizeof it->matched_id, spec->matched_id);
        copy_trunc(it->launch_label, sizeof it->launch_label, spec->launch_label);
        copy_trunc(it->launch_program, sizeof it->launch_program, spec->launch_program);
    }
    if (it->shared) {
        it->locked = true;
        it->confidence = AFE_APPCLEAN_CONF_SHARED;
    }
}

static void add_candidate(scan_ctx *ctx, const cand_spec *spec) {
    if (!ctx || !ctx->r || !spec || !spec->path || !*spec->path) return;
    if (ctx->r->count >= AFE_APPCLEAN_MAX_ITEMS) {
        result_mark_incomplete(ctx->r, "候选数量超过上限");
        return;
    }
    char norm[AFE_PATH_MAX];
    afe_path_normalize(spec->path, norm, sizeof norm);
    size_t nn = strlen(norm);
    while (nn > 1 && norm[nn - 1] == '/') norm[--nn] = 0;
    if (!spec->is_app) {
        /* 不在应用包内部，也不把应用的上级目录当候选项。 */
        if (appclean_path_within(norm, ctx->id->path) ||
            appclean_path_within(ctx->id->path, norm))
            return;
    }
    bool protected_path = afe_appclean_path_protected(norm, ctx->env->home, ctx->env->selftest);
    if (protected_path) {
        if (!spec->allow_admin_path) return;
        if (!appclean_path_within(norm, "/Library") || !strcmp(norm, "/Library")) return;
    }
    struct stat st;
    if (lstat(norm, &st) != 0) {
        if (errno == EACCES || errno == EPERM) result_mark_incomplete(ctx->r, norm);
        return;
    }
    if (S_ISLNK(st.st_mode)) return;
    char real[AFE_PATH_MAX];
    if (realpath(norm, real)) {
        if (spec->allow_admin_path) {
            if (!appclean_path_within(real, "/Library")) return;
        } else if (real[0] && strcmp(real, norm) != 0 &&
                   afe_appclean_path_protected(real, ctx->env->home, ctx->env->selftest)) {
            return;
        }
    } else {
        snprintf(real, sizeof real, "%s", norm);
    }

    uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino;
    for (int i = 0; i < ctx->r->count; i++) {
        if (ctx->r->items[i].dev == dev && ctx->r->items[i].ino == ino) {
            candidate_merge(&ctx->r->items[i], spec);
            return;
        }
    }
    if (ctx->r->count == ctx->r->cap) {
        int ncap = ctx->r->cap ? ctx->r->cap * 2 : 32;
        if (ncap > AFE_APPCLEAN_MAX_ITEMS) ncap = AFE_APPCLEAN_MAX_ITEMS;
        afe_appclean_item *grown = realloc(ctx->r->items, (size_t)ncap * sizeof *grown);
        if (!grown) {
            result_mark_incomplete(ctx->r, "内存不足");
            return;
        }
        ctx->r->items = grown;
        ctx->r->cap = ncap;
    }
    afe_appclean_item *it = &ctx->r->items[ctx->r->count++];
    memset(it, 0, sizeof *it);
    copy_trunc(it->path, sizeof it->path, norm);
    copy_trunc(it->realpath, sizeof it->realpath, real);
    const char *base = strrchr(norm, '/');
    copy_trunc(it->name, sizeof it->name, base ? base + 1 : norm);
    copy_trunc(it->category, sizeof it->category, spec->category);
    copy_trunc(it->evidence, sizeof it->evidence, spec->evidence);
    copy_trunc(it->matched_id, sizeof it->matched_id, spec->matched_id);
    copy_trunc(it->launch_label, sizeof it->launch_label, spec->launch_label);
    copy_trunc(it->launch_program, sizeof it->launch_program, spec->launch_program);
    it->confidence = spec->confidence;
    it->is_dir = S_ISDIR(st.st_mode);
    it->is_app = spec->is_app;
    it->shared = spec->shared;
    it->personal_data = spec->personal;
    it->needs_admin = spec->admin;
    it->locked = spec->locked;
    it->needs_bootout = spec->bootout;
    it->running = spec->running;
    it->dev = dev;
    it->ino = ino;
    it->mtime_sec = (int64_t)st.st_mtime;
#if defined(__APPLE__)
    it->mtime_nsec = st.st_mtimespec.tv_nsec;
#else
    it->mtime_nsec = st.st_mtim.tv_nsec;
#endif
    if (it->shared) {
        it->locked = true;
        it->confidence = AFE_APPCLEAN_CONF_SHARED;
    }
    if (it->needs_admin) it->locked = true;
}

/* ------------------------------------------------------------------ */
/* 名称/ID 匹配                                                        */
/* ------------------------------------------------------------------ */

enum { MATCH_NONE = 0, MATCH_MAIN, MATCH_HELPER, MATCH_NAME, MATCH_PRODUCT, MATCH_VENDOR };

static void strip_known_suffix(const char *name, char *out, size_t cap) {
    static const char *const suffixes[] = { ".plist", ".savedState", ".binarycookies", ".log" };
    if (!out || cap == 0) return;
    snprintf(out, cap, "%s", name ? name : "");
    for (size_t i = 0; i < sizeof suffixes / sizeof suffixes[0]; i++) {
        size_t n = strlen(out), sn = strlen(suffixes[i]);
        if (n > sn && appclean_ends_with_ci(out, suffixes[i])) {
            out[n - sn] = 0;
            return;
        }
    }
}

static int match_entry(const afe_appclean_identity *id, const char *base, char *matched_id,
                       size_t matched_cap) {
    if (matched_id && matched_cap) matched_id[0] = 0;
    if (!id || !base || !*base) return MATCH_NONE;
    char stem[AFE_NAME_MAX];
    strip_known_suffix(base, stem, sizeof stem);
    if (!stem[0]) return MATCH_NONE;
    if (id->bundle_id[0] && !strcmp(stem, id->bundle_id)) {
        if (matched_id && matched_cap) copy_trunc(matched_id, matched_cap, id->bundle_id);
        return MATCH_MAIN;
    }
    for (int i = 0; i < id->helper_count; i++) {
        if (id->helpers[i].bundle_id[0] && !strcmp(stem, id->helpers[i].bundle_id)) {
            if (matched_id && matched_cap) copy_trunc(matched_id, matched_cap, id->helpers[i].bundle_id);
            return MATCH_HELPER;
        }
    }
    if (ci_eq(stem, id->name) || ci_eq(stem, id->bundle_name)) return MATCH_NAME;
    const char *dot = strrchr(id->bundle_id, '.');
    if (dot && dot[1] && strlen(dot + 1) >= 3 && ci_eq(stem, dot + 1)) return MATCH_PRODUCT;
    char vendor[128];
    appclean_identity_vendor(id, vendor, sizeof vendor);
    if (vendor[0] && strlen(vendor) >= 3 && ci_eq(stem, vendor)) return MATCH_VENDOR;
    return MATCH_NONE;
}

static void describe_match(int kind, char *evidence, size_t cap, const char *prefix) {
    const char *what = "";
    switch (kind) {
    case MATCH_MAIN: what = "bundle ID 精确匹配"; break;
    case MATCH_HELPER: what = "helper bundle ID 匹配"; break;
    case MATCH_NAME: what = "应用名匹配"; break;
    case MATCH_PRODUCT: what = "产品名匹配"; break;
    case MATCH_VENDOR: what = "厂商目录名匹配"; break;
    default: what = "匹配"; break;
    }
    if (prefix && *prefix) snprintf(evidence, cap, "%s%s", prefix, what);
    else snprintf(evidence, cap, "%s", what);
}

static int count_dir_children(const char *dir, int max) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || de->d_name[0] == '.') continue;
        if (++n >= max) break;
    }
    closedir(d);
    return n;
}

static bool installed_is_selected(const afe_appclean_installed *app,
                                  const afe_appclean_identity *sel) {
    return app && sel && app->dev == sel->dev && app->ino == sel->ino &&
           !strcmp(app->path, sel->path);
}

static bool vendor_shared_with_other(scan_ctx *ctx, const char *dir_path, const char *entry_name) {
    if (count_dir_children(dir_path, 8) > 1) return true;
    for (int i = 0; i < ctx->installed_count; i++) {
        const afe_appclean_installed *o = &ctx->installed[i];
        if (installed_is_selected(o, ctx->id)) continue;
        if (o->vendor[0] && ci_eq(o->vendor, entry_name)) return true;
    }
    return false;
}

static DIR *open_scan_dir(scan_ctx *ctx, const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) result_mark_incomplete(ctx->r, path);
        return NULL;
    }
    return d;
}

/* ------------------------------------------------------------------ */
/* 固定用户库目录扫描                                                  */
/* ------------------------------------------------------------------ */

static void scan_application_support(scan_ctx *ctx, const char *root) {
    DIR *d = open_scan_dir(ctx, root);
    if (!d) return;
    bool browser = appclean_identity_is_browser(ctx->id);
    int seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if ((++seen & 31) == 0 && scan_cancelled(ctx)) break;
        char full[AFE_PATH_MAX], matched[256];
        appclean_path_join(full, sizeof full, root, de->d_name);
        int kind = match_entry(ctx->id, de->d_name, matched, sizeof matched);
        if (kind == MATCH_NONE) continue;
        char evidence[96];
        describe_match(kind, evidence, sizeof evidence, NULL);
        int confidence = (kind == MATCH_MAIN || kind == MATCH_HELPER)
                         ? AFE_APPCLEAN_CONF_HIGH : AFE_APPCLEAN_CONF_SPECULATIVE;
        if (kind == MATCH_NAME || kind == MATCH_PRODUCT || kind == MATCH_VENDOR) ctx->name_matches++;
        bool shared = false, locked = false;
        if (browser) {
            confidence = AFE_APPCLEAN_CONF_SHARED;
            shared = locked = true;
            snprintf(evidence, sizeof evidence, "浏览器配置（共享风险）");
        } else if (kind == MATCH_VENDOR) {
            char stem[AFE_NAME_MAX];
            strip_known_suffix(de->d_name, stem, sizeof stem);
            if (vendor_shared_with_other(ctx, full, stem)) {
                confidence = AFE_APPCLEAN_CONF_SHARED;
                shared = locked = true;
                snprintf(evidence, sizeof evidence, "厂商目录（共享风险）");
            }
        }
        cand_spec spec = {
            .path = full,
            .category = "应用数据",
            .evidence = evidence,
            .matched_id = (kind == MATCH_MAIN || kind == MATCH_HELPER) ? matched : NULL,
            .confidence = confidence,
            .shared = shared,
            .locked = locked,
            .personal = true,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static void scan_named_root(scan_ctx *ctx, const char *root, const char *category,
                            bool personal, int exact_conf, bool allow_vendor) {
    DIR *d = open_scan_dir(ctx, root);
    if (!d) return;
    int seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if ((++seen & 31) == 0 && scan_cancelled(ctx)) break;
        char full[AFE_PATH_MAX], matched[256];
        appclean_path_join(full, sizeof full, root, de->d_name);
        int kind = match_entry(ctx->id, de->d_name, matched, sizeof matched);
        if (kind == MATCH_NONE) continue;
        if (kind == MATCH_VENDOR && !allow_vendor) continue;
        char evidence[96];
        describe_match(kind, evidence, sizeof evidence, NULL);
        int confidence = exact_conf;
        bool shared = false, locked = false;
        if (kind == MATCH_NAME || kind == MATCH_PRODUCT || kind == MATCH_VENDOR) {
            confidence = AFE_APPCLEAN_CONF_SPECULATIVE;
            ctx->name_matches++;
        }
        if (kind == MATCH_VENDOR) {
            char stem[AFE_NAME_MAX];
            strip_known_suffix(de->d_name, stem, sizeof stem);
            if (vendor_shared_with_other(ctx, full, stem)) {
                confidence = AFE_APPCLEAN_CONF_SHARED;
                shared = locked = true;
                snprintf(evidence, sizeof evidence, "厂商目录（共享风险）");
            }
        }
        cand_spec spec = {
            .path = full,
            .category = category,
            .evidence = evidence,
            .matched_id = (kind == MATCH_MAIN || kind == MATCH_HELPER) ? matched : NULL,
            .confidence = confidence,
            .shared = shared,
            .locked = locked,
            .personal = personal,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static bool name_has_id_prefix(const char *name, const char *id) {
    if (!name || !id || !*id) return false;
    size_t n = strlen(id);
    return strncmp(name, id, n) == 0 && name[n] == '.';
}

static bool byhost_owner(const char *filename, const char *id, size_t id_len) {
    if (!filename || !id || !id_len) return false;
    if (!strcmp(filename, id)) return true;
    if (strncmp(filename, id, id_len) != 0 || filename[id_len] != '.') return false;
    const char *host = filename + id_len + 1;
    return *host && !strchr(host, '.');
}

static bool byhost_matches_id(scan_ctx *ctx, const char *filename, const char *id, bool *other_owner) {
    if (byhost_owner(filename, id, strlen(id))) {
        *other_owner = false;
        return true;
    }
    for (int i = 0; i < ctx->installed_count; i++) {
        const afe_appclean_installed *o = &ctx->installed[i];
        if (installed_is_selected(o, ctx->id)) continue;
        if (byhost_owner(filename, o->bundle_id, strlen(o->bundle_id))) {
            *other_owner = true;
            return false;
        }
        for (int h = 0; h < o->helper_count; h++) {
            const afe_appclean_installed_helper *helper = &o->helpers[h];
            if (byhost_owner(filename, helper->bundle_id, strlen(helper->bundle_id))) {
                *other_owner = true;
                return false;
            }
        }
    }
    return false;
}

static void scan_preferences_byhost(scan_ctx *ctx, const char *prefs_root) {
    char root[AFE_PATH_MAX];
    appclean_path_join(root, sizeof root, prefs_root, "ByHost");
    DIR *d = open_scan_dir(ctx, root);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!appclean_ends_with_ci(de->d_name, ".plist")) continue;
        char full[AFE_PATH_MAX];
        appclean_path_join(full, sizeof full, root, de->d_name);
        char stem[AFE_NAME_MAX];
        snprintf(stem, sizeof stem, "%s", de->d_name);
        size_t stem_len = strlen(stem);
        if (stem_len > 6 && appclean_ends_with_ci(stem, ".plist")) stem[stem_len - 6] = 0;
        const char *matched = NULL;
        bool other_owner = false;
        if (ctx->id->bundle_id[0] && byhost_matches_id(ctx, stem, ctx->id->bundle_id, &other_owner))
            matched = ctx->id->bundle_id;
        for (int i = 0; !matched && !other_owner && i < ctx->id->helper_count; i++) {
            if (!ctx->id->helpers[i].bundle_id[0]) continue;
            if (byhost_matches_id(ctx, stem, ctx->id->helpers[i].bundle_id, &other_owner))
                matched = ctx->id->helpers[i].bundle_id;
        }
        if (!matched || other_owner) continue;
        cand_spec spec = {
            .path = full,
            .category = "偏好设置",
            .evidence = "bundle ID 匹配",
            .matched_id = matched,
            .confidence = AFE_APPCLEAN_CONF_HIGH,
            .personal = true,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static void scan_containers(scan_ctx *ctx, const char *root) {
    DIR *d = open_scan_dir(ctx, root);
    if (!d) return;
    int seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if ((++seen & 31) == 0 && scan_cancelled(ctx)) break;
        char full[AFE_PATH_MAX], matched[256];
        appclean_path_join(full, sizeof full, root, de->d_name);
        int kind = match_entry(ctx->id, de->d_name, matched, sizeof matched);
        if (kind != MATCH_MAIN && kind != MATCH_HELPER) continue;
        char meta[AFE_PATH_MAX];
        appclean_path_join(meta, sizeof meta, full,
                           ".com.apple.containermanagerd.metadata.plist");
        struct stat mst;
        if (lstat(meta, &mst) == 0 && access(meta, R_OK) != 0 &&
            (errno == EACCES || errno == EPERM))
            result_mark_incomplete(ctx->r, full);
        int verdict = appclean_container_metadata_verdict(full, ctx->id, matched);
        if (verdict == 0) continue;
        cand_spec spec = {
            .path = full,
            .category = "应用容器",
            .evidence = verdict >= 2 ? "容器 metadata 匹配" : "容器目录名匹配",
            .matched_id = matched,
            .confidence = verdict >= 2 ? AFE_APPCLEAN_CONF_DEFINITE : AFE_APPCLEAN_CONF_HIGH,
            .personal = true,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static bool group_container_matches(const afe_appclean_identity *id, const char *entry,
                                    char *matched, size_t cap) {
    char cands[3][256];
    int nc = 0;
    snprintf(cands[nc++], 256, "%s", entry);
    if (id->team_id[0]) {
        size_t tl = strlen(id->team_id);
        if (!strncmp(entry, id->team_id, tl) && entry[tl] == '.') {
            snprintf(cands[nc++], 256, "%s", entry + tl + 1);
        }
    }
    const char *grp = strstr(entry, ".group.");
    if (grp && nc < 3) snprintf(cands[nc++], 256, "%s", grp + 1);
    for (int c = 0; c < nc; c++) {
        const char *cand = cands[c];
        for (int g = 0; g < id->app_group_count; g++) {
            if (!strcmp(cand, id->app_groups[g])) {
                copy_trunc(matched, cap, cand);
                return true;
            }
        }
        const char *rest = NULL;
        if (strncmp(cand, "group.", 6) == 0) rest = cand + 6;
        if (id->bundle_id[0] && ((rest && !strcmp(rest, id->bundle_id)) ||
                                 !strcmp(cand, id->bundle_id))) {
            copy_trunc(matched, cap, cand);
            return true;
        }
        for (int h = 0; h < id->helper_count; h++) {
            if (!id->helpers[h].bundle_id[0]) continue;
            if ((rest && !strcmp(rest, id->helpers[h].bundle_id)) ||
                !strcmp(cand, id->helpers[h].bundle_id)) {
                copy_trunc(matched, cap, cand);
                return true;
            }
        }
    }
    return false;
}

static void scan_group_containers(scan_ctx *ctx, const char *root) {
    DIR *d = open_scan_dir(ctx, root);
    if (!d) return;
    int seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if ((++seen & 31) == 0 && scan_cancelled(ctx)) break;
        char matched[256] = "";
        if (!group_container_matches(ctx->id, de->d_name, matched, sizeof matched)) continue;
        char full[AFE_PATH_MAX];
        appclean_path_join(full, sizeof full, root, de->d_name);
        cand_spec spec = {
            .path = full,
            .category = "App Group 容器",
            .evidence = "App Group（共享风险）",
            .matched_id = matched,
            .confidence = AFE_APPCLEAN_CONF_SHARED,
            .shared = true,
            .locked = true,
            .personal = true,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static bool label_for_identity(const afe_appclean_identity *id, const char *label) {
    if (!label || !*label) return false;
    if (id->bundle_id[0] && (strcmp(label, id->bundle_id) == 0 || name_has_id_prefix(label, id->bundle_id)))
        return true;
    for (int i = 0; i < id->helper_count; i++)
        if (id->helpers[i].bundle_id[0] &&
            (strcmp(label, id->helpers[i].bundle_id) == 0 ||
             name_has_id_prefix(label, id->helpers[i].bundle_id)))
            return true;
    return false;
}

static void scan_launch_agents(scan_ctx *ctx, const char *root, bool admin) {
    DIR *d = admin ? opendir(root) : open_scan_dir(ctx, root);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!appclean_ends_with_ci(de->d_name, ".plist")) continue;
        char full[AFE_PATH_MAX], label[256] = "", program[AFE_PATH_MAX] = "";
        appclean_path_join(full, sizeof full, root, de->d_name);
        if (!appclean_launch_agent_read(full, label, sizeof label, program, sizeof program)) continue;
        if (!label[0] && !program[0]) continue;
        char program_real[AFE_PATH_MAX] = "";
        if (program[0]) appclean_realpath_or_norm(program, program_real, sizeof program_real);
        bool program_in_app = program_real[0] && appclean_path_within(program_real, ctx->id->path);
        bool label_match = label_for_identity(ctx->id, label);
        if (!program_in_app && label_match) {
            for (int a = 0; a < ctx->installed_count; a++) {
                const afe_appclean_installed *o = &ctx->installed[a];
                if (installed_is_selected(o, ctx->id)) continue;
                if (!strcmp(o->bundle_id, label) || name_has_id_prefix(label, o->bundle_id)) {
                    label_match = false;
                    break;
                }
                for (int h = 0; h < o->helper_count; h++) {
                    const afe_appclean_installed_helper *helper = &o->helpers[h];
                    if (!strcmp(helper->bundle_id, label) ||
                        name_has_id_prefix(label, helper->bundle_id)) {
                        label_match = false;
                        break;
                    }
                }
                if (!label_match) break;
            }
        }
        if (!program_in_app && !label_match) continue;
        if (admin) {
            cand_spec spec = {
                .path = full,
                .category = "系统登录项",
                .evidence = "系统 LaunchAgent（需管理员）",
                .matched_id = label,
                .launch_label = label,
                .launch_program = program_real,
                .confidence = AFE_APPCLEAN_CONF_SHARED,
                .shared = true,
                .locked = true,
                .admin = true,
                .allow_admin_path = true,
            };
            add_candidate(ctx, &spec);
            continue;
        }
        cand_spec spec = {
            .path = full,
            .category = "登录项",
            .evidence = program_in_app ? "LaunchAgent 程序位于应用包内"
                                       : "LaunchAgent 标签匹配（程序不在应用内）",
            .matched_id = label,
            .launch_label = label,
            .launch_program = program_real,
            .confidence = program_in_app ? AFE_APPCLEAN_CONF_DEFINITE
                                         : AFE_APPCLEAN_CONF_SHARED,
            .shared = !program_in_app,
            .locked = !program_in_app,
            .bootout = program_in_app,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static bool helper_name_matches(const afe_appclean_identity *id, const char *name) {
    if (!name || !*name) return false;
    if (id->bundle_id[0] &&
        (strcmp(name, id->bundle_id) == 0 || name_has_id_prefix(name, id->bundle_id)))
        return true;
    for (int i = 0; i < id->helper_count; i++)
        if (id->helpers[i].bundle_id[0] &&
            (strcmp(name, id->helpers[i].bundle_id) == 0 ||
             name_has_id_prefix(name, id->helpers[i].bundle_id)))
            return true;
    return false;
}

static void scan_admin_library(scan_ctx *ctx) {
    if (ctx->env->selftest || ctx->env->installed_roots[0]) return;
    scan_launch_agents(ctx, "/Library/LaunchAgents", true);
    scan_launch_agents(ctx, "/Library/LaunchDaemons", true);

    static const struct { const char *path; const char *category; bool vendor; } dirs[] = {
        { "/Library/Application Support", "系统应用数据", true },
        { "/Library/Preferences", "系统偏好设置", false },
    };
    for (size_t r = 0; r < sizeof dirs / sizeof dirs[0]; r++) {
        DIR *d = opendir(dirs[r].path);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char matched[256], full[AFE_PATH_MAX];
            int kind = match_entry(ctx->id, de->d_name, matched, sizeof matched);
            if (kind == MATCH_NONE || (kind == MATCH_PRODUCT && !dirs[r].vendor)) continue;
            if (kind == MATCH_VENDOR && !dirs[r].vendor) continue;
            appclean_path_join(full, sizeof full, dirs[r].path, de->d_name);
            cand_spec spec = {
                .path = full,
                .category = dirs[r].category,
                .evidence = "系统目录匹配（需管理员）",
                .matched_id = (kind == MATCH_MAIN || kind == MATCH_HELPER) ? matched : NULL,
                .confidence = AFE_APPCLEAN_CONF_SHARED,
                .shared = true,
                .locked = true,
                .admin = true,
                .personal = true,
                .allow_admin_path = true,
            };
            add_candidate(ctx, &spec);
        }
        closedir(d);
    }

    DIR *d = opendir("/Library/PrivilegedHelperTools");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!helper_name_matches(ctx->id, de->d_name)) continue;
        char full[AFE_PATH_MAX];
        appclean_path_join(full, sizeof full, "/Library/PrivilegedHelperTools", de->d_name);
        cand_spec spec = {
            .path = full,
            .category = "特权辅助工具",
            .evidence = "系统辅助工具（需管理员）",
            .matched_id = de->d_name,
            .confidence = AFE_APPCLEAN_CONF_SHARED,
            .shared = true,
            .locked = true,
            .admin = true,
            .allow_admin_path = true,
        };
        add_candidate(ctx, &spec);
    }
    closedir(d);
}

static void scan_user_library(scan_ctx *ctx) {
    if (!ctx->env->home[0]) {
        result_mark_incomplete(ctx->r, "找不到主目录");
        return;
    }
    char lib[AFE_PATH_MAX], root[AFE_PATH_MAX];
    appclean_path_join(lib, sizeof lib, ctx->env->home, "Library");

    appclean_path_join(root, sizeof root, lib, "Application Support");
    scan_application_support(ctx, root);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Caches");
    scan_named_root(ctx, root, "缓存", false, AFE_APPCLEAN_CONF_HIGH, true);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Preferences");
    scan_named_root(ctx, root, "偏好设置", true, AFE_APPCLEAN_CONF_HIGH, false);
    scan_preferences_byhost(ctx, root);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Logs");
    scan_named_root(ctx, root, "日志", false, AFE_APPCLEAN_CONF_HIGH, true);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Saved Application State");
    scan_named_root(ctx, root, "恢复状态", false, AFE_APPCLEAN_CONF_HIGH, false);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "WebKit");
    scan_named_root(ctx, root, "WebKit", false, AFE_APPCLEAN_CONF_HIGH, false);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "HTTPStorages");
    scan_named_root(ctx, root, "HTTP 存储", false, AFE_APPCLEAN_CONF_HIGH, false);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Application Scripts");
    scan_named_root(ctx, root, "应用脚本", true, AFE_APPCLEAN_CONF_HIGH, false);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Containers");
    scan_containers(ctx, root);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "Group Containers");
    scan_group_containers(ctx, root);
    if (scan_cancelled(ctx)) return;
    appclean_path_join(root, sizeof root, lib, "LaunchAgents");
    scan_launch_agents(ctx, root, false);
}

/* ------------------------------------------------------------------ */
/* 共享引用、去重和默认勾选                                            */
/* ------------------------------------------------------------------ */

static bool installed_references_id(const afe_appclean_installed *apps, int count,
                                    const afe_appclean_identity *sel, const char *id) {
    if (!id || !*id) return false;
    for (int i = 0; i < count; i++) {
        const afe_appclean_installed *o = &apps[i];
        if (installed_is_selected(o, sel)) continue;
        if (strcmp(o->bundle_id, id) == 0) return true;
        for (int h = 0; h < o->helper_count; h++)
            if (strcmp(o->helpers[h].bundle_id, id) == 0) return true;
    }
    return false;
}

static bool installed_references_label(const afe_appclean_installed *apps, int count,
                                       const afe_appclean_identity *sel, const char *label) {
    if (!label || !*label) return false;
    for (int i = 0; i < count; i++) {
        const afe_appclean_installed *o = &apps[i];
        if (installed_is_selected(o, sel)) continue;
        if (strcmp(o->bundle_id, label) == 0 || name_has_id_prefix(label, o->bundle_id)) return true;
        for (int h = 0; h < o->helper_count; h++) {
            if (strcmp(o->helpers[h].bundle_id, label) == 0 ||
                name_has_id_prefix(label, o->helpers[h].bundle_id))
                return true;
        }
    }
    return false;
}

static bool installed_references_item(const afe_appclean_installed *apps, int count,
                                      const afe_appclean_identity *sel,
                                      const afe_appclean_item *it) {
    char path_real[AFE_PATH_MAX] = "";
    if (!it->realpath[0] || !realpath(it->realpath, path_real))
        snprintf(path_real, sizeof path_real, "%s", it->realpath[0] ? it->realpath : it->path);
    for (int i = 0; i < count; i++) {
        const afe_appclean_installed *o = &apps[i];
        if (installed_is_selected(o, sel)) continue;
        char app_real[AFE_PATH_MAX];
        if (realpath(o->path, app_real) &&
            (appclean_path_within(path_real, app_real) ||
             appclean_path_within(app_real, path_real)))
            return true;
        for (int h = 0; h < o->helper_count; h++) {
            const afe_appclean_installed_helper *helper = &o->helpers[h];
            if ((it->matched_id[0] && !strcmp(helper->bundle_id, it->matched_id)) ||
                (helper->dev && helper->ino && helper->dev == it->dev && helper->ino == it->ino))
                return true;
            char helper_real[AFE_PATH_MAX];
            if (realpath(helper->path, helper_real) &&
                (appclean_path_within(path_real, helper_real) ||
                 appclean_path_within(helper_real, path_real)))
                return true;
        }
    }
    return false;
}

static void post_scan_shared(scan_ctx *ctx) {
    for (int i = 0; i < ctx->r->count; i++) {
        afe_appclean_item *it = &ctx->r->items[i];
        if (it->is_app) continue;
        bool shared = it->shared;
        if (!shared && it->matched_id[0] &&
            installed_references_id(ctx->installed, ctx->installed_count, ctx->id, it->matched_id))
            shared = true;
        if (!shared && !it->is_app)
            shared = installed_references_item(ctx->installed, ctx->installed_count, ctx->id, it);
        if (!shared && it->launch_label[0] &&
            installed_references_label(ctx->installed, ctx->installed_count, ctx->id, it->launch_label))
            shared = true;
        if (!shared && it->launch_program[0]) {
            for (int a = 0; a < ctx->installed_count; a++) {
                const afe_appclean_installed *o = &ctx->installed[a];
                if (installed_is_selected(o, ctx->id)) continue;
                if (appclean_path_within(it->launch_program, o->path)) {
                    shared = true;
                    break;
                }
            }
        }
        if (shared) {
            it->shared = true;
            it->locked = true;
            it->confidence = AFE_APPCLEAN_CONF_SHARED;
        }
    }
}

static void item_merge_into(afe_appclean_item *dst, const afe_appclean_item *src) {
    dst->shared = dst->shared || src->shared;
    dst->locked = dst->locked || src->locked;
    dst->personal_data = dst->personal_data || src->personal_data;
    dst->needs_admin = dst->needs_admin || src->needs_admin;
    dst->needs_bootout = dst->needs_bootout || src->needs_bootout;
    dst->running = dst->running || src->running;
    if (dst->shared) {
        dst->locked = true;
        dst->confidence = AFE_APPCLEAN_CONF_SHARED;
    }
    if (dst->needs_admin) dst->locked = true;
}

static void eliminate_overlaps(afe_appclean_result *r) {
    for (int i = 0; i < r->count; i++) {
        for (int j = 0; j < r->count; j++) {
            if (i == j) continue;
            if (!appclean_path_within(r->items[j].path, r->items[i].path)) continue;
            if (!strcmp(r->items[j].path, r->items[i].path)) continue;
            item_merge_into(&r->items[i], &r->items[j]);
            memmove(&r->items[j], &r->items[j + 1], (size_t)(r->count - j - 1) * sizeof *r->items);
            r->count--;
            if (j < i) i--;
            j--;
        }
    }
}

static int item_cmp(const void *pa, const void *pb) {
    const afe_appclean_item *a = pa, *b = pb;
    if (a->is_app != b->is_app) return a->is_app ? -1 : 1;
    if (a->confidence != b->confidence) return a->confidence - b->confidence;
    int c = strcmp(a->category, b->category);
    if (c) return c;
    return strcmp(a->path, b->path);
}

static void apply_defaults(afe_appclean_result *r) {
    for (int i = 0; i < r->count; i++) {
        afe_appclean_item *it = &r->items[i];
        if (it->shared || it->confidence == AFE_APPCLEAN_CONF_SHARED) {
            it->shared = true;
            it->locked = true;
            it->confidence = AFE_APPCLEAN_CONF_SHARED;
        }
        if (it->needs_admin) it->locked = true;
        it->selected = item_selectable(it) &&
                       it->confidence != AFE_APPCLEAN_CONF_SPECULATIVE &&
                       !it->personal_data;
    }
    result_recount(r);
}

static void add_app_body(scan_ctx *ctx) {
    char parent[AFE_PATH_MAX];
    appclean_path_parent(ctx->id->path, parent, sizeof parent);
    bool parent_writable = parent[0] && access(parent, W_OK) == 0;
    int pids[64];
    bool includes_self = false;
    int running = 0;
    if (ctx->env->ops.running_pids) {
        running = ctx->env->ops.running_pids(ctx->id->path, pids, 64, &includes_self);
    }
    ctx->r->running_count = running;
    ctx->r->running_self = includes_self;
    cand_spec spec = {
        .path = ctx->id->path,
        .category = "应用本体",
        .evidence = "选中的 .app",
        .matched_id = ctx->id->bundle_id,
        .confidence = AFE_APPCLEAN_CONF_DEFINITE,
        .is_app = true,
        .running = running > 0 || includes_self,
    };
    if (!parent_writable) {
        spec.admin = true;
        spec.locked = true;
        spec.evidence = "应用目录不可写（需管理员）";
    }
    if (includes_self) {
        spec.locked = true;
        spec.evidence = "当前程序运行中";
    }
    add_candidate(ctx, &spec);
}

bool afe_appclean_analyze(const afe_appclean_env *env, const char *app_path, afe_appclean_result *out) {
    if (!env || !out) return false;
    afe_appclean_result_init(out);
    uint64_t start = appclean_now_ms();
    if (!app_path || !*app_path) {
        out->app_rejected = true;
        snprintf(out->app_reject_reason, sizeof out->app_reject_reason, "没有选择应用");
        out->elapsed_ms = (double)(appclean_now_ms() - start);
        return false;
    }
    char norm[AFE_PATH_MAX];
    afe_path_normalize(app_path, norm, sizeof norm);
    size_t nn = strlen(norm);
    while (nn > 1 && norm[nn - 1] == '/') norm[--nn] = 0;
    if (!afe_appclean_is_app_bundle_path(norm)) {
        out->app_rejected = true;
        snprintf(out->app_reject_reason, sizeof out->app_reject_reason, "不是 .app 应用包");
        out->elapsed_ms = (double)(appclean_now_ms() - start);
        return false;
    }
    afe_appclean_identity id;
    if (!appclean_read_identity(norm, &id, true)) {
        out->app_rejected = true;
        snprintf(out->app_reject_reason, sizeof out->app_reject_reason, "无法读取应用信息");
        out->elapsed_ms = (double)(appclean_now_ms() - start);
        return false;
    }
    out->app = id;
    if ((id.bundle_id[0] && strncmp(id.bundle_id, "com.apple.", 10) == 0) ||
        appclean_path_within(id.path, "/System")) {
        out->app_rejected = true;
        snprintf(out->app_reject_reason, sizeof out->app_reject_reason, "系统应用");
        out->elapsed_ms = (double)(appclean_now_ms() - start);
        return true;
    }
    if (afe_appclean_path_protected(id.path, env->home, env->selftest)) {
        out->app_rejected = true;
        snprintf(out->app_reject_reason, sizeof out->app_reject_reason, "应用位于受保护路径");
        out->elapsed_ms = (double)(appclean_now_ms() - start);
        return true;
    }

    afe_appclean_installed *installed = NULL;
    bool install_incomplete = false;
    char install_why[256] = "";
    int inst_count = appclean_scan_installed(env, &id, &installed, &install_incomplete,
                                             install_why, sizeof install_why);
    if (install_incomplete)
        result_mark_incomplete(out, install_why[0] ? install_why : "已安装应用索引不完整");
    if (id.helpers_incomplete)
        result_mark_incomplete(out, "helper 扫描不完整");
    out->dbg_installed_apps = inst_count;

    scan_ctx ctx = {
        .env = env,
        .id = &id,
        .r = out,
        .installed = installed,
        .installed_count = inst_count,
    };
    add_app_body(&ctx);
    scan_user_library(&ctx);
    if (!ctx.cancelled) scan_admin_library(&ctx);
    if (ctx.cancelled || scan_cancelled(&ctx)) {
        appclean_installed_free(installed, inst_count);
        afe_appclean_result_free(out);
        return false;
    }
    post_scan_shared(&ctx);
    eliminate_overlaps(out);
    afe_appclean_relock_incomplete(out);
    if (out->count > 1) qsort(out->items, (size_t)out->count, sizeof *out->items, item_cmp);
    apply_defaults(out);
    out->dbg_name_matches = ctx.name_matches;
    appclean_installed_free(installed, inst_count);
    out->elapsed_ms = (double)(appclean_now_ms() - start);
    return true;
}

/* ------------------------------------------------------------------ */
/* 大小统计                                                            */
/* ------------------------------------------------------------------ */

static bool measure_tree(const char *path, const afe_appclean_env *env, int depth,
                         uint64_t *bytes, bool *partial) {
    if (env->cancelled && env->cancelled(env->progress_ctx)) return false;
    struct stat st;
    if (lstat(path, &st) != 0) {
        *partial = true;
        return true;
    }
    if (S_ISLNK(st.st_mode)) return true;
    if (!S_ISDIR(st.st_mode)) {
        if (st.st_size > 0) *bytes += (uint64_t)st.st_size;
        return true;
    }
    if (depth >= APPCLEAN_MEASURE_DEPTH) {
        *partial = true;
        return true;
    }
    DIR *d = opendir(path);
    if (!d) {
        *partial = true;
        return true;
    }
    int seen = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if ((++seen & 127) == 0 && env->cancelled && env->cancelled(env->progress_ctx)) {
            closedir(d);
            return false;
        }
        char child[AFE_PATH_MAX];
        appclean_path_join(child, sizeof child, path, de->d_name);
        if (!measure_tree(child, env, depth + 1, bytes, partial)) {
            closedir(d);
            return false;
        }
    }
    closedir(d);
    return true;
}

bool afe_appclean_measure_sizes(const afe_appclean_env *env, afe_appclean_result *r) {
    if (!env || !r) return false;
    if (env->progress) env->progress(env->progress_ctx, 0, r->count);
    for (int i = 0; i < r->count; i++) {
        if (env->cancelled && env->cancelled(env->progress_ctx)) return false;
        afe_appclean_item *it = &r->items[i];
        if (!it->size_known) {
            uint64_t bytes = 0;
            bool partial = false;
            const char *path = it->realpath[0] ? it->realpath : it->path;
            if (!measure_tree(path, env, 0, &bytes, &partial)) return false;
            it->size = bytes;
            it->size_known = true;
            if (partial) result_mark_incomplete(r, path);
            afe_appclean_relock_incomplete(r);
        }
        if (env->progress) env->progress(env->progress_ctx, i + 1, r->count);
    }
    result_recount(r);
    return true;
}

/* ------------------------------------------------------------------ */
/* 操作日志                                                            */
/* ------------------------------------------------------------------ */

static void log_timestamp(char *out, size_t cap) {
    if (!out || cap == 0) return;
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    if (strftime(out, cap, "%Y-%m-%dT%H:%M:%S%z", &tm) == 0) snprintf(out, cap, "unknown");
}

static bool json_escape(const char *s, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    size_t used = 0;
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        const char *rep = NULL;
        char tmp[8];
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c == '\n') rep = "\\n";
        else if (c == '\r') rep = "\\r";
        else if (c == '\t') rep = "\\t";
        else if (c < 0x20) {
            snprintf(tmp, sizeof tmp, "\\u%04x", c);
            rep = tmp;
        }
        if (rep) {
            size_t n = strlen(rep);
            if (used + n + 1 > cap) {
                out[used] = 0;
                return false;
            }
            memcpy(out + used, rep, n);
            used += n;
        } else {
            if (used + 2 > cap) {
                out[used] = 0;
                return false;
            }
            out[used++] = (char)c;
        }
    }
    out[used] = 0;
    return true;
}

static bool log_write_all(int fd, const char *s) {
    size_t n = strlen(s);
    const char *p = s;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

static bool log_write_start(int fd, const afe_appclean_identity *id, int selected) {
    char app[AFE_PATH_MAX * 2], bundle[512], signing[512], team[256], ts[64];
    if (!json_escape(id->path, app, sizeof app) ||
        !json_escape(id->bundle_id, bundle, sizeof bundle) ||
        !json_escape(id->signing_id, signing, sizeof signing) ||
        !json_escape(id->team_id, team, sizeof team))
        return false;
    log_timestamp(ts, sizeof ts);
    char line[AFE_PATH_MAX * 2 + 2048];
    int n = snprintf(line, sizeof line,
                     "{\"time\":\"%s\",\"event\":\"start\",\"action\":\"trash\","
                     "\"app\":\"%s\",\"bundle_id\":\"%s\",\"signing_id\":\"%s\","
                     "\"team_id\":\"%s\",\"selected\":%d}\n",
                     ts, app, bundle, signing, team, selected);
    if (n < 0 || (size_t)n >= sizeof line) return false;
    return log_write_all(fd, line);
}

static bool log_write_item(int fd, const char *kind, int index, const afe_appclean_item *it,
                           const char *status, const char *error) {
    char path[AFE_PATH_MAX * 2], cat[256], ev[256], mid[512], er[512];
    if (!json_escape(it->path, path, sizeof path) ||
        !json_escape(it->category, cat, sizeof cat) ||
        !json_escape(it->evidence, ev, sizeof ev) ||
        !json_escape(it->matched_id, mid, sizeof mid) ||
        !json_escape(error ? error : "", er, sizeof er))
        return false;
    char line[AFE_PATH_MAX * 2 + 2048];
    int n = snprintf(line, sizeof line,
                     "{\"event\":\"%s\",\"index\":%d,\"path\":\"%s\",\"category\":\"%s\","
                     "\"evidence\":\"%s\",\"confidence\":\"%s\",\"matched_id\":\"%s\","
                     "\"dev\":%llu,\"ino\":%llu,\"size\":%llu,\"size_known\":%s,"
                     "\"status\":\"%s\",\"error\":\"%s\"}\n",
                     kind, index, path, cat, ev, afe_appclean_confidence_label(it->confidence),
                     mid, (unsigned long long)it->dev, (unsigned long long)it->ino,
                     (unsigned long long)it->size, it->size_known ? "true" : "false",
                     status, er);
    if (n < 0 || (size_t)n >= sizeof line) return false;
    return log_write_all(fd, line);
}

static bool log_write_summary(int fd, int ok, int failed, int skipped, bool cancelled) {
    char ts[64];
    log_timestamp(ts, sizeof ts);
    char line[512];
    int n = snprintf(line, sizeof line,
                     "{\"time\":\"%s\",\"event\":\"summary\",\"ok\":%d,\"failed\":%d,"
                     "\"skipped\":%d,\"cancelled\":%s}\n",
                     ts, ok, failed, skipped, cancelled ? "true" : "false");
    if (n < 0 || (size_t)n >= sizeof line) return false;
    return log_write_all(fd, line);
}

static bool ensure_parent_dirs(const char *file, char *err, size_t cap) {
    char dir[AFE_PATH_MAX];
    appclean_path_parent(file, dir, sizeof dir);
    if (!dir[0] || !strcmp(dir, "/")) return true;
    size_t len = strlen(dir);
    if (len >= AFE_PATH_MAX) {
        snprintf(err, cap, "日志路径过长");
        return false;
    }
    char walk[AFE_PATH_MAX];
    memcpy(walk, dir, len + 1);
    for (char *p = walk + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(walk, 0755) != 0 && errno != EEXIST) {
            snprintf(err, cap, "无法创建日志目录：%s", strerror(errno));
            *p = '/';
            return false;
        }
        *p = '/';
    }
    if (mkdir(walk, 0755) != 0 && errno != EEXIST) {
        snprintf(err, cap, "无法创建日志目录：%s", strerror(errno));
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 执行前复核与移到废纸篓                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    bool active;
    bool skip;
    int index;
    afe_appclean_item snap;
    char reason[256];
} exec_plan;

static bool exec_identity_ok(const afe_appclean_item *snap) {
    struct stat st;
    if (lstat(snap->path, &st) != 0 || S_ISLNK(st.st_mode)) return false;
    if ((uint64_t)st.st_dev != snap->dev || (uint64_t)st.st_ino != snap->ino) return false;
    int64_t sec = (int64_t)st.st_mtime;
#if defined(__APPLE__)
    long nsec = st.st_mtimespec.tv_nsec;
#else
    long nsec = st.st_mtim.tv_nsec;
#endif
    if (snap->mtime_sec && (sec != snap->mtime_sec || nsec != snap->mtime_nsec)) return false;
    return true;
}

static bool exec_check_item(const afe_appclean_env *env, const afe_appclean_result *fresh,
                            const afe_appclean_item *snap, char *reason, size_t cap,
                            bool *cancelled) {
    if (!item_selectable(snap)) {
        snprintf(reason, cap, "已锁定");
        return false;
    }
    if (fresh->incomplete && !snap->is_app) {
        snprintf(reason, cap, "引用索引不完整");
        return false;
    }
    const afe_appclean_item *fi = NULL;
    for (int i = 0; i < fresh->count; i++) {
        if (!strcmp(fresh->items[i].path, snap->path)) {
            fi = &fresh->items[i];
            break;
        }
    }
    if (!fi) {
        snprintf(reason, cap, "已不存在或不再匹配");
        return false;
    }
    if (!item_selectable(fi)) {
        snprintf(reason, cap, "共享引用或权限限制");
        return false;
    }
    if (fi->dev != snap->dev || fi->ino != snap->ino) {
        snprintf(reason, cap, "项目身份已变化");
        return false;
    }
    if (snap->needs_admin || snap->shared || snap->locked ||
        afe_appclean_path_protected(snap->path, env->home, env->selftest)) {
        snprintf(reason, cap, "受保护路径");
        return false;
    }
    struct stat st;
    if (lstat(snap->path, &st) != 0) {
        snprintf(reason, cap, "已不存在");
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        snprintf(reason, cap, "路径已变为符号链接");
        return false;
    }
    if ((uint64_t)st.st_dev != snap->dev || (uint64_t)st.st_ino != snap->ino) {
        snprintf(reason, cap, "项目身份已变化");
        return false;
    }
    char cur_real[AFE_PATH_MAX];
    if (!realpath(snap->path, cur_real) || strcmp(cur_real, snap->realpath) != 0) {
        snprintf(reason, cap, "真实路径已变化");
        return false;
    }
    if (!exec_identity_ok(snap)) {
        snprintf(reason, cap, "修改时间已变化");
        return false;
    }
    if (snap->size_known) {
        uint64_t bytes = 0;
        bool partial = false;
        if (!measure_tree(snap->path, env, 0, &bytes, &partial)) {
            *cancelled = true;
            snprintf(reason, cap, "已取消");
            return false;
        }
        if (partial) {
            snprintf(reason, cap, "无法复核大小");
            return false;
        }
        if (bytes != snap->size) {
            snprintf(reason, cap, "大小已变化");
            return false;
        }
    }
    char parent[AFE_PATH_MAX];
    appclean_path_parent(snap->path, parent, sizeof parent);
    if (!parent[0] || access(parent, W_OK) != 0) {
        snprintf(reason, cap, "没有写入权限");
        return false;
    }
    return true;
}

static bool abort_execution(afe_appclean_result *work, const bool *sel, const char *reason,
                            char *summary, size_t summary_cap, char *err, size_t err_cap) {
    for (int i = 0; i < work->count; i++) {
        if (!sel[i]) continue;
        work->items[i].result_status = AFE_APPCLEAN_STATUS_SKIPPED;
        copy_trunc(work->items[i].result_error, sizeof work->items[i].result_error, reason);
    }
    if (summary && summary_cap) snprintf(summary, summary_cap, "未移动任何项目");
    if (err && err_cap) snprintf(err, err_cap, "%s", reason ? reason : "执行已中止");
    return false;
}

static void report_exec_progress(const afe_appclean_env *env, int done, int total) {
    if (env && env->progress) env->progress(env->progress_ctx, done, total);
}

bool afe_appclean_execute(const afe_appclean_env *env, afe_appclean_result *work,
                          const bool *selected, char *summary, size_t summary_cap,
                          char *err, size_t err_cap) {
    if (summary && summary_cap) summary[0] = 0;
    if (err && err_cap) err[0] = 0;
    if (!env || !work || !env->ops.trash) {
        if (err && err_cap) snprintf(err, err_cap, "当前无法移到废纸篓");
        return false;
    }
    for (int i = 0; i < work->count; i++) {
        work->items[i].result_status = AFE_APPCLEAN_STATUS_PENDING;
        work->items[i].result_error[0] = 0;
    }
    bool *sel = calloc((size_t)(work->count > 0 ? work->count : 1), sizeof *sel);
    if (!sel) {
        if (err && err_cap) snprintf(err, err_cap, "内存不足");
        return false;
    }
    int selected_total = 0;
    for (int i = 0; i < work->count; i++) {
        sel[i] = selected ? selected[i] : work->items[i].selected;
        if (sel[i]) selected_total++;
    }
    if (selected_total == 0) {
        free(sel);
        if (err && err_cap) snprintf(err, err_cap, "没有选择项目");
        return false;
    }
    report_exec_progress(env, 0, selected_total);

    afe_appclean_result fresh;
    afe_appclean_result_init(&fresh);
    bool analyzed = afe_appclean_analyze(env, work->app.path, &fresh);
    if (env->cancelled && env->cancelled(env->progress_ctx)) {
        bool ok = abort_execution(work, sel, "已取消", summary, summary_cap, err, err_cap);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    if (!analyzed || fresh.app_rejected ||
        strcmp(fresh.app.path, work->app.path) != 0 ||
        strcmp(fresh.app.bundle_id, work->app.bundle_id) != 0 ||
        strcmp(fresh.app.signing_id, work->app.signing_id) != 0 ||
        strcmp(fresh.app.team_id, work->app.team_id) != 0 ||
        fresh.app.dev != work->app.dev || fresh.app.ino != work->app.ino) {
        const char *why = fresh.app_rejected && fresh.app_reject_reason[0]
                          ? fresh.app_reject_reason : "应用身份已变化，请重新分析";
        bool ok = abort_execution(work, sel, why, summary, summary_cap, err, err_cap);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    if (fresh.running_self) {
        bool ok = abort_execution(work, sel, "当前程序正在运行", summary, summary_cap, err, err_cap);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    if (env->cancelled && env->cancelled(env->progress_ctx)) {
        bool ok = abort_execution(work, sel, "已取消", summary, summary_cap, err, err_cap);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }

    exec_plan *plans = calloc((size_t)(work->count > 0 ? work->count : 1), sizeof *plans);
    if (!plans) {
        bool ok = abort_execution(work, sel, "内存不足", summary, summary_cap, err, err_cap);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    int eligible = 0, active = 0;
    char abort_reason[256] = "";
    bool cancelled = false;
    bool app_active = false;
    bool app_preflight_failed = false;
    for (int i = 0; i < work->count; i++) {
        if (!sel[i]) continue;
        exec_plan *pl = &plans[i];
        pl->active = true;
        pl->index = i;
        pl->snap = work->items[i];
        if (pl->snap.is_app) app_active = true;
        bool item_cancelled = false;
        if (!exec_check_item(env, &fresh, &pl->snap, pl->reason, sizeof pl->reason, &item_cancelled)) {
            pl->skip = true;
            if (item_cancelled) cancelled = true;
        } else {
            eligible++;
        }
        active++;
        if (pl->snap.is_app && pl->skip) {
            app_preflight_failed = true;
            if (!abort_reason[0]) {
                if (item_cancelled || cancelled)
                    snprintf(abort_reason, sizeof abort_reason, "已取消");
                else
                    snprintf(abort_reason, sizeof abort_reason, "应用本体无法移动：%s", pl->reason);
            }
        }
    }
    if (app_preflight_failed && !abort_reason[0])
        snprintf(abort_reason, sizeof abort_reason, "应用本体无法移动");
    if (!abort_reason[0] && cancelled)
        snprintf(abort_reason, sizeof abort_reason, "已取消");
    if (!abort_reason[0] && (env->cancelled && env->cancelled(env->progress_ctx)))
        snprintf(abort_reason, sizeof abort_reason, "已取消");
    if (!abort_reason[0] && eligible > 0 && fresh.running_count < 0 && app_active)
        snprintf(abort_reason, sizeof abort_reason, "无法确认应用运行状态");
    if (!abort_reason[0] && eligible > 0 && fresh.running_count > 0 && app_active) {
        if (!env->ops.quit_running)
            snprintf(abort_reason, sizeof abort_reason, "应用仍在运行，无法退出");
        else {
            int left = env->ops.quit_running(fresh.app.path, 3000);
            if (left > 0)
                snprintf(abort_reason, sizeof abort_reason, "应用仍在运行");
        }
    }
    if (!abort_reason[0] && env->cancelled && env->cancelled(env->progress_ctx))
        snprintf(abort_reason, sizeof abort_reason, "已取消");
    if (abort_reason[0]) {
        bool ok = abort_execution(work, sel, abort_reason, summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }

    int ok_count = 0, failed = 0, skipped = 0;
    int processed = 0;
    if (eligible == 0) {
        for (int i = 0; i < work->count; i++) {
            if (!plans[i].active) continue;
            work->items[i].result_status = AFE_APPCLEAN_STATUS_SKIPPED;
            copy_trunc(work->items[i].result_error, sizeof work->items[i].result_error,
                       plans[i].reason[0] ? plans[i].reason : "已跳过");
            skipped++;
            report_exec_progress(env, ++processed, selected_total);
        }
        if (summary && summary_cap)
            snprintf(summary, summary_cap, "已移到废纸篓 0 项，失败 0 项，跳过 %d 项", skipped);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return true;
    }

    if (!env->log_path[0]) {
        bool ok = abort_execution(work, sel, "没有操作日志路径", summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    char log_err[256] = "";
    if (!ensure_parent_dirs(env->log_path, log_err, sizeof log_err)) {
        bool ok = abort_execution(work, sel, log_err, summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    int log_fd = open(env->log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (log_fd < 0) {
        char why[384];
        snprintf(why, sizeof why, "无法写入操作日志：%s", strerror(errno));
        bool ok = abort_execution(work, sel, why, summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    struct stat log_st;
    if (fstat(log_fd, &log_st) != 0 || !S_ISREG(log_st.st_mode)) {
        close(log_fd);
        bool ok = abort_execution(work, sel, "操作日志不是普通文件", summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    if (fchmod(log_fd, 0600) != 0) {
        close(log_fd);
        bool ok = abort_execution(work, sel, "无法设置操作日志权限", summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }
    bool log_ok = log_write_start(log_fd, &fresh.app, active);
    for (int i = 0; log_ok && i < work->count; i++) {
        if (!plans[i].active) continue;
        log_ok = log_write_item(log_fd, "plan", i, &plans[i].snap,
                                plans[i].skip ? "skipped" : "planned",
                                plans[i].skip ? plans[i].reason : "");
    }
    if (log_ok && fsync(log_fd) != 0) log_ok = false;
    if (!log_ok) {
        close(log_fd);
        bool ok = abort_execution(work, sel, "无法写入操作日志", summary, summary_cap, err, err_cap);
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return ok;
    }

    bool app_failed = false;
    bool cancelled_now = false;
    char app_fail_err[256] = "";
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < work->count; i++) {
            exec_plan *pl = &plans[i];
            if (!pl->active) continue;
            if ((pass == 0) != (pl->snap.is_app)) continue;
            afe_appclean_item *out = &work->items[i];
            if (pl->skip) {
                out->result_status = AFE_APPCLEAN_STATUS_SKIPPED;
                copy_trunc(out->result_error, sizeof out->result_error, pl->reason);
                skipped++;
                log_write_item(log_fd, "result", i, &pl->snap, "skipped", pl->reason);
                report_exec_progress(env, ++processed, selected_total);
                continue;
            }
            if (cancelled_now || (env->cancelled && env->cancelled(env->progress_ctx))) {
                cancelled_now = true;
                out->result_status = AFE_APPCLEAN_STATUS_SKIPPED;
                copy_trunc(out->result_error, sizeof out->result_error, "已取消");
                skipped++;
                log_write_item(log_fd, "result", i, &pl->snap, "skipped", "已取消");
                report_exec_progress(env, ++processed, selected_total);
                continue;
            }
            if (app_failed) {
                out->result_status = AFE_APPCLEAN_STATUS_SKIPPED;
                copy_trunc(out->result_error, sizeof out->result_error, "应用本体未能移动");
                skipped++;
                log_write_item(log_fd, "result", i, &pl->snap, "skipped", "应用本体未能移动");
                report_exec_progress(env, ++processed, selected_total);
                continue;
            }
            char item_err[256] = "";
            if (pl->snap.needs_bootout && pl->snap.launch_label[0]) {
                if (!env->ops.bootout) {
                    snprintf(item_err, sizeof item_err, "无法注销 LaunchAgent");
                } else {
                    char berr[256] = "";
                    if (!env->ops.bootout(pl->snap.launch_label, berr, sizeof berr))
                        snprintf(item_err, sizeof item_err, "无法注销 LaunchAgent：%s",
                                 berr[0] ? berr : "失败");
                }
                if (item_err[0]) {
                    out->result_status = AFE_APPCLEAN_STATUS_FAILED;
                    copy_trunc(out->result_error, sizeof out->result_error, item_err);
                    failed++;
                    log_write_item(log_fd, "result", i, &pl->snap, "failed", item_err);
                    if (pl->snap.is_app) {
                        app_failed = true;
                        copy_trunc(app_fail_err, sizeof app_fail_err, item_err);
                    }
                    report_exec_progress(env, ++processed, selected_total);
                    continue;
                }
            }
            if (!exec_identity_ok(&pl->snap)) {
                out->result_status = AFE_APPCLEAN_STATUS_SKIPPED;
                copy_trunc(out->result_error, sizeof out->result_error, "移动前项目已变化");
                skipped++;
                log_write_item(log_fd, "result", i, &pl->snap, "skipped", "移动前项目已变化");
                if (pl->snap.is_app) {
                    app_failed = true;
                    if (!app_fail_err[0])
                        copy_trunc(app_fail_err, sizeof app_fail_err, "应用本体移动前已变化");
                }
                report_exec_progress(env, ++processed, selected_total);
                continue;
            }
            const char *move_path = pl->snap.realpath[0] ? pl->snap.realpath : pl->snap.path;
            char terr[256] = "";
            bool moved = env->ops.trash(move_path, terr, sizeof terr);
            if (moved) {
                out->result_status = AFE_APPCLEAN_STATUS_OK;
                ok_count++;
                log_write_item(log_fd, "result", i, &pl->snap, "ok", "");
            } else {
                out->result_status = AFE_APPCLEAN_STATUS_FAILED;
                copy_trunc(out->result_error, sizeof out->result_error,
                           terr[0] ? terr : "移到废纸篓失败");
                failed++;
                log_write_item(log_fd, "result", i, &pl->snap, "failed", out->result_error);
                if (pl->snap.is_app) {
                    app_failed = true;
                    copy_trunc(app_fail_err, sizeof app_fail_err, out->result_error);
                }
            }
            report_exec_progress(env, ++processed, selected_total);
        }
    }
    bool final_log_ok = log_write_summary(log_fd, ok_count, failed, skipped, cancelled_now);
    if (final_log_ok && fsync(log_fd) != 0) final_log_ok = false;
    close(log_fd);

    if (summary && summary_cap)
        snprintf(summary, summary_cap, "已移到废纸篓 %d 项，失败 %d 项，跳过 %d 项%s",
                 ok_count, failed, skipped, cancelled_now ? "（已取消）" : "");
    if (app_failed) {
        if (err && err_cap) snprintf(err, err_cap, "%s", app_fail_err[0] ? app_fail_err : "应用本体未能移动");
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return false;
    }
    if (!final_log_ok && err && err_cap && !err[0])
        snprintf(err, err_cap, "操作日志写入不完整");
    if (cancelled_now && ok_count == 0) {
        if (err && err_cap && !err[0]) snprintf(err, err_cap, "已取消");
        free(plans);
        free(sel);
        afe_appclean_result_free(&fresh);
        return false;
    }
    free(plans);
    free(sel);
    afe_appclean_result_free(&fresh);
    return true;
}
