/*
 * identity.c —— 应用包身份、内嵌 helper、已安装应用索引和容器 metadata 校验。
 *
 * 只读、可放到后台线程。这里不依赖 AI，也不依赖界面状态。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#endif
#include <unistd.h>

#define APPCLEAN_SCAN_ROOTS_MAX 16
#define APPCLEAN_IDENTITY_MAX_DEPTH 32

typedef struct {
    uint64_t dev, ino;
} appclean_dir_id;

typedef struct {
    afe_appclean_identity *id;
    appclean_dir_id *seen;
    int seen_count, seen_cap;
    appclean_dir_id *identified;
    int identified_count, identified_cap;
} appclean_identity_scan;

typedef enum {
    IDENTITY_DIR_NEW = 0,
    IDENTITY_DIR_SEEN,
    IDENTITY_DIR_UNAVAILABLE,
} identity_dir_result;

static identity_dir_result identity_dir_enter(afe_appclean_identity *id, appclean_dir_id **seen,
                                              int *count, int *cap, const char *path) {
    if (!id || !seen || !count || !cap || !path || !*path) return IDENTITY_DIR_UNAVAILABLE;
    struct stat st;
    if (stat(path, &st) != 0) {
        if (errno != ENOENT && errno != ENOTDIR) id->helpers_incomplete = true;
        return IDENTITY_DIR_UNAVAILABLE;
    }
    if (!S_ISDIR(st.st_mode)) return IDENTITY_DIR_UNAVAILABLE;
    uint64_t dev = (uint64_t)st.st_dev, ino = (uint64_t)st.st_ino;
    for (int i = 0; i < *count; i++)
        if ((*seen)[i].dev == dev && (*seen)[i].ino == ino) return IDENTITY_DIR_SEEN;
    if (*count == *cap) {
        int ncap = *cap ? *cap * 2 : 32;
        appclean_dir_id *grown = realloc(*seen, (size_t)ncap * sizeof *grown);
        if (!grown) {
            id->helpers_incomplete = true;
            return IDENTITY_DIR_UNAVAILABLE;
        }
        *seen = grown;
        *cap = ncap;
    }
    (*seen)[(*count)++] = (appclean_dir_id){ dev, ino };
    return IDENTITY_DIR_NEW;
}

static identity_dir_result scan_dir_enter(appclean_identity_scan *scan, const char *path) {
    if (!scan || !scan->id) return IDENTITY_DIR_UNAVAILABLE;
    return identity_dir_enter(scan->id, &scan->seen, &scan->seen_count, &scan->seen_cap, path);
}

static identity_dir_result scan_bundle_enter(appclean_identity_scan *scan, const char *path) {
    if (!scan || !scan->id) return IDENTITY_DIR_UNAVAILABLE;
    return identity_dir_enter(scan->id, &scan->identified, &scan->identified_count,
                              &scan->identified_cap, path);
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

static bool ci_token_contains(const char *s, const char *token) {
    if (!s || !token || !*token) return false;
    size_t n = strlen(token);
    for (const char *p = s; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)token[i]))
            i++;
        if (i != n) continue;
        bool left_ok = p == s || !isalnum((unsigned char)p[-1]);
        bool right_ok = !p[n] || !isalnum((unsigned char)p[n]);
        if (left_ok && right_ok) return true;
    }
    return false;
}

static bool has_suffix_ci(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t a = strlen(s), b = strlen(suffix);
    if (b > a) return false;
    return ci_eq(s + a - b, suffix);
}

static void bundle_stem(const char *path, char *out, size_t cap) {
    const char *base = strrchr(path ? path : "", '/');
    base = base ? base + 1 : (path ? path : "");
    size_t n = strlen(base);
    if (n > 4 && has_suffix_ci(base, ".app")) n -= 4;
    if (n >= cap) n = cap - 1;
    memcpy(out, base, n);
    out[n] = 0;
}

void appclean_identity_add_group(char groups[][256], int *count, int max, const char *group) {
    if (!groups || !count || !group || !*group || *count >= max) return;
    for (int i = 0; i < *count; i++)
        if (!strcmp(groups[i], group)) return;
    snprintf(groups[(*count)++], 256, "%s", group);
}

void appclean_identity_add_helper(afe_appclean_identity *id, const char *bundle_id, const char *name,
                                  const char *path) {
    if (!id || !path || !*path) return;
    if (id->helper_count >= AFE_APPCLEAN_MAX_HELPERS) {
        id->helpers_incomplete = true;
        return;
    }
    for (int i = 0; i < id->helper_count; i++) {
        if (!strcmp(id->helpers[i].path, path)) return;
        if (bundle_id && *bundle_id && !strcmp(id->helpers[i].bundle_id, bundle_id)) return;
    }
    afe_appclean_helper *h = &id->helpers[id->helper_count];
    memset(h, 0, sizeof *h);
    if (bundle_id) snprintf(h->bundle_id, sizeof h->bundle_id, "%s", bundle_id);
    if (name) snprintf(h->name, sizeof h->name, "%s", name);
    snprintf(h->path, sizeof h->path, "%s", path);
    struct stat st;
    if (lstat(path, &st) == 0) {
        h->dev = (uint64_t)st.st_dev;
        h->ino = (uint64_t)st.st_ino;
    }
    id->helper_count++;
}

bool appclean_identity_has_id(const afe_appclean_identity *id, const char *bundle_id) {
    if (!id || !bundle_id || !*bundle_id) return false;
    if (id->bundle_id[0] && !strcmp(id->bundle_id, bundle_id)) return true;
    for (int i = 0; i < id->helper_count; i++)
        if (id->helpers[i].bundle_id[0] && !strcmp(id->helpers[i].bundle_id, bundle_id)) return true;
    return false;
}

bool appclean_identity_is_browser(const afe_appclean_identity *id) {
    if (!id) return false;
    static const char *const tokens[] = {
        "chrome", "chromium", "firefox", "safari", "edgemac", "microsoft.edge",
        "brave", "opera", "vivaldi", "arc", "orion", "waterfox", "librewolf",
    };
    for (size_t i = 0; i < sizeof tokens / sizeof tokens[0]; i++) {
        if (ci_token_contains(id->bundle_id, tokens[i])) return true;
        if (ci_token_contains(id->name, tokens[i])) return true;
        if (ci_token_contains(id->bundle_name, tokens[i])) return true;
    }
    return false;
}

void appclean_identity_vendor(const afe_appclean_identity *id, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!id || !id->bundle_id[0]) return;
    char parts[8][128];
    int n = 0;
    const char *p = id->bundle_id;
    while (*p && n < (int)(sizeof parts / sizeof parts[0])) {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len >= sizeof parts[0]) len = sizeof parts[0] - 1;
        memcpy(parts[n], p, len);
        parts[n][len] = 0;
        n++;
        if (!dot) break;
        p = dot + 1;
    }
    static const char *const generic[] = {
        "com", "org", "net", "io", "cn", "app", "apps", "mac", "macos", "osx",
        "desktop", "client", "mobile", "ios", "www", "co", "dev",
    };
    const char *pick = NULL;
    if (n >= 3) {
        bool skip = false;
        for (size_t i = 0; i < sizeof generic / sizeof generic[0]; i++)
            if (ci_eq(parts[1], generic[i])) skip = true;
        if (!skip && strlen(parts[1]) >= 3) pick = parts[1];
    }
    if (!pick && n >= 2 && strlen(parts[n - 1]) >= 3) pick = parts[n - 1];
    if (!pick && n >= 2) pick = parts[n - 2];
    if (pick) snprintf(out, cap, "%s", pick);
}

static void fill_source(const char *path, const char *home, char *out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!path) return;
    if (appclean_path_within(path, "/Applications")) {
        snprintf(out, cap, "Applications");
        return;
    }
    if (appclean_path_within(path, "/System/Applications")) {
        snprintf(out, cap, "系统应用");
        return;
    }
    if (home && *home) {
        char apps[AFE_PATH_MAX];
        appclean_path_join(apps, sizeof apps, home, "Applications");
        if (appclean_path_within(path, apps)) {
            snprintf(out, cap, "用户应用");
            return;
        }
    }
    if (appclean_path_within(path, "/Volumes")) {
        snprintf(out, cap, "外部卷");
        return;
    }
    snprintf(out, cap, "其它");
}

static bool helper_bundle_like(const char *name) {
    return has_suffix_ci(name, ".app") || has_suffix_ci(name, ".appex") ||
           has_suffix_ci(name, ".xpc") || has_suffix_ci(name, ".framework") ||
           has_suffix_ci(name, ".bundle") || has_suffix_ci(name, ".plugin") ||
           has_suffix_ci(name, ".systemextension");
}

static bool helper_app_like(const char *name) {
    return has_suffix_ci(name, ".app") || has_suffix_ci(name, ".appex") ||
           has_suffix_ci(name, ".xpc") || has_suffix_ci(name, ".framework") ||
           has_suffix_ci(name, ".plugin") || has_suffix_ci(name, ".systemextension");
}

static void scan_helpers_dir(appclean_identity_scan *scan, const char *dir, int depth,
                             bool with_signature);
static void scan_bundle_slots(appclean_identity_scan *scan, const char *bundle, int depth,
                              bool with_signature);
static void scan_framework_slots(appclean_identity_scan *scan, const char *framework, int depth,
                                 bool with_signature);

static void scan_helper_bundle(appclean_identity_scan *scan, const char *bundle_path,
                               const char *name, int depth, bool with_signature) {
    if (!scan || !scan->id || !bundle_path || !*bundle_path) return;
    afe_appclean_identity *id = scan->id;
    if (depth > APPCLEAN_IDENTITY_MAX_DEPTH || id->helper_count >= AFE_APPCLEAN_MAX_HELPERS) {
        id->helpers_incomplete = true;
        return;
    }
    if (scan_bundle_enter(scan, bundle_path) != IDENTITY_DIR_NEW) return;
    afe_appclean_bundle_info info;
    if (afe_appclean_platform_read_bundle(bundle_path, &info)) {
        char display[AFE_NAME_MAX];
        snprintf(display, sizeof display, "%s", info.name[0] ? info.name : info.bundle_name);
        if (!display[0]) bundle_stem(bundle_path, display, sizeof display);
        if (info.bundle_id[0] && !appclean_identity_has_id(id, info.bundle_id)) {
            appclean_identity_add_helper(id, info.bundle_id, display, bundle_path);
            for (int i = 0; i < info.app_group_count; i++)
                appclean_identity_add_group(id->app_groups, &id->app_group_count,
                                            AFE_APPCLEAN_MAX_GROUPS, info.app_groups[i]);
            for (int i = 0; i < info.keychain_group_count; i++)
                appclean_identity_add_group(id->keychain_groups, &id->keychain_group_count,
                                            AFE_APPCLEAN_MAX_GROUPS, info.keychain_groups[i]);
        }
    } else {
        static const char *const rels[] = {
            "Contents/Info.plist", "Resources/Info.plist",
            "Versions/Current/Resources/Info.plist",
        };
        bool possible_helper = false;
        for (size_t i = 0; i < sizeof rels / sizeof rels[0]; i++) {
            char plist[AFE_PATH_MAX];
            int n = snprintf(plist, sizeof plist, "%s/%s", bundle_path, rels[i]);
            if (n < 0 || (size_t)n >= sizeof plist) continue;
            possible_helper = true;
            struct stat st;
            if (lstat(plist, &st) == 0) {
                if (!S_ISREG(st.st_mode) || access(plist, R_OK) != 0) id->helpers_incomplete = true;
                break;
            }
            if (errno == EACCES || errno == EPERM) {
                id->helpers_incomplete = true;
                break;
            }
        }
        if (possible_helper && !has_suffix_ci(name, ".bundle"))
            id->helpers_incomplete = true;
    }
    if (with_signature) {
        afe_appclean_bundle_info sig;
        memset(&sig, 0, sizeof sig);
        if (afe_appclean_platform_read_signature(bundle_path, &sig)) {
            for (int i = 0; i < sig.app_group_count; i++)
                appclean_identity_add_group(id->app_groups, &id->app_group_count,
                                            AFE_APPCLEAN_MAX_GROUPS, sig.app_groups[i]);
            for (int i = 0; i < sig.keychain_group_count; i++)
                appclean_identity_add_group(id->keychain_groups, &id->keychain_group_count,
                                            AFE_APPCLEAN_MAX_GROUPS, sig.keychain_groups[i]);
        }
    }
    if (has_suffix_ci(name, ".framework"))
        scan_framework_slots(scan, bundle_path, depth + 1, with_signature);
    else
        scan_bundle_slots(scan, bundle_path, depth + 1, with_signature);
}

static void scan_direct_helpers(appclean_identity_scan *scan, const char *dir, int depth,
                                bool with_signature) {
    if (!scan || !scan->id) return;
    afe_appclean_identity *id = scan->id;
    if (depth > APPCLEAN_IDENTITY_MAX_DEPTH) { id->helpers_incomplete = true; return; }
    if (scan_dir_enter(scan, dir) != IDENTITY_DIR_NEW) return;
    DIR *d = opendir(dir);
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) id->helpers_incomplete = true;
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) id->helpers_incomplete = true;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!helper_app_like(de->d_name)) continue;
        char child[AFE_PATH_MAX];
        appclean_path_join(child, sizeof child, dir, de->d_name);
        struct stat st;
        if (lstat(child, &st) != 0) {
            if (errno == EACCES || errno == EPERM) id->helpers_incomplete = true;
            continue;
        }
        if (!S_ISDIR(st.st_mode)) continue;
        if (id->helper_count >= AFE_APPCLEAN_MAX_HELPERS) {
            id->helpers_incomplete = true;
            continue;
        }
        scan_helper_bundle(scan, child, de->d_name, depth, with_signature);
    }
    closedir(d);
}

static void scan_bundle_slots(appclean_identity_scan *scan, const char *bundle, int depth,
                              bool with_signature) {
    static const char *const dirs[] = {
        "Contents/PlugIns", "Contents/XPCServices", "Contents/Library/LoginItems",
        "Contents/Frameworks", "Contents/Helpers", "Contents/Library/SystemExtensions",
    };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char dir[AFE_PATH_MAX];
        appclean_path_join(dir, sizeof dir, bundle, dirs[i]);
        scan_helpers_dir(scan, dir, depth + 1, with_signature);
    }
    static const char *const direct[] = {
        "Contents/Resources", "Contents/Library", "Contents/Applications",
    };
    for (size_t i = 0; i < sizeof direct / sizeof direct[0]; i++) {
        char dir[AFE_PATH_MAX];
        appclean_path_join(dir, sizeof dir, bundle, direct[i]);
        scan_direct_helpers(scan, dir, depth + 1, with_signature);
    }
}

static void scan_framework_slots(appclean_identity_scan *scan, const char *framework, int depth,
                                 bool with_signature) {
    if (!scan || !scan->id) return;
    afe_appclean_identity *id = scan->id;
    char versions[AFE_PATH_MAX];
    appclean_path_join(versions, sizeof versions, framework, "Versions");
    identity_dir_result vr = scan_dir_enter(scan, versions);
    if (vr == IDENTITY_DIR_SEEN) return;
    if (vr != IDENTITY_DIR_NEW) {
        scan_bundle_slots(scan, framework, depth, with_signature);
        return;
    }
    DIR *d = opendir(versions);
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) id->helpers_incomplete = true;
        scan_bundle_slots(scan, framework, depth, with_signature);
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) id->helpers_incomplete = true;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") ||
            !strcmp(de->d_name, "Current"))
            continue;
        char ver[AFE_PATH_MAX];
        appclean_path_join(ver, sizeof ver, versions, de->d_name);
        struct stat st;
        if (lstat(ver, &st) != 0) {
            if (errno != ENOENT && errno != ENOTDIR) id->helpers_incomplete = true;
            continue;
        }
        if (!S_ISDIR(st.st_mode)) continue;
        static const char *const slots[] = {
            "Helpers", "XPCServices", "PlugIns", "Frameworks", "Library/LoginItems",
        };
        for (size_t i = 0; i < sizeof slots / sizeof slots[0]; i++) {
            char slot[AFE_PATH_MAX];
            appclean_path_join(slot, sizeof slot, ver, slots[i]);
            scan_helpers_dir(scan, slot, depth + 1, with_signature);
        }
    }
    closedir(d);
}

static void scan_helpers_dir(appclean_identity_scan *scan, const char *dir, int depth,
                             bool with_signature) {
    if (!scan || !scan->id) return;
    afe_appclean_identity *id = scan->id;
    if (depth > APPCLEAN_IDENTITY_MAX_DEPTH) { id->helpers_incomplete = true; return; }
    if (scan_dir_enter(scan, dir) != IDENTITY_DIR_NEW) return;
    DIR *d = opendir(dir);
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) id->helpers_incomplete = true;
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) id->helpers_incomplete = true;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[AFE_PATH_MAX];
        appclean_path_join(child, sizeof child, dir, de->d_name);
        struct stat st;
        if (lstat(child, &st) != 0) {
            if (errno == EACCES || errno == EPERM) id->helpers_incomplete = true;
            continue;
        }
        if (!S_ISDIR(st.st_mode)) continue;
        if (helper_bundle_like(de->d_name)) {
            if (id->helper_count >= AFE_APPCLEAN_MAX_HELPERS) {
                id->helpers_incomplete = true;
                continue;
            }
            scan_helper_bundle(scan, child, de->d_name, depth, with_signature);
            continue;
        }
        scan_helpers_dir(scan, child, depth + 1, with_signature);
    }
    closedir(d);
}

static void scan_bundle_helpers(afe_appclean_identity *id, bool with_signature) {
    appclean_identity_scan scan = { .id = id };
    if (scan_dir_enter(&scan, id->path) == IDENTITY_DIR_NEW)
        scan_bundle_slots(&scan, id->path, 0, with_signature);
    free(scan.seen);
    free(scan.identified);
}

bool appclean_read_identity(const char *app_path, afe_appclean_identity *out, bool with_signature) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!app_path || !*app_path) return false;

    char norm[AFE_PATH_MAX];
    afe_path_normalize(app_path, norm, sizeof norm);
    size_t nlen = strlen(norm);
    while (nlen > 1 && norm[nlen - 1] == '/') norm[--nlen] = 0;
    if (!afe_appclean_is_app_bundle_path(norm)) return false;

    struct stat lst;
    if (lstat(norm, &lst) != 0 || S_ISLNK(lst.st_mode) || !S_ISDIR(lst.st_mode)) return false;
    char real[AFE_PATH_MAX];
    if (realpath(norm, real)) snprintf(norm, sizeof norm, "%s", real);
    if (stat(norm, &lst) != 0 || !S_ISDIR(lst.st_mode)) return false;

    snprintf(out->path, sizeof out->path, "%s", norm);
    out->dev = (uint64_t)lst.st_dev;
    out->ino = (uint64_t)lst.st_ino;
    const char *home = getenv("AFE_APPCLEAN_HOME");
    if (!home || !*home) home = getenv("HOME");
    fill_source(norm, home, out->source, sizeof out->source);

    afe_appclean_bundle_info info;
    bool have = afe_appclean_platform_read_bundle(norm, &info);
    if (have) {
        snprintf(out->bundle_id, sizeof out->bundle_id, "%s", info.bundle_id);
        snprintf(out->bundle_name, sizeof out->bundle_name, "%s", info.bundle_name);
        snprintf(out->version, sizeof out->version, "%s", info.version);
        snprintf(out->executable, sizeof out->executable, "%s", info.executable);
        snprintf(out->package_type, sizeof out->package_type, "%s", info.package_type);
        snprintf(out->name, sizeof out->name, "%s",
                 info.localized_name[0] ? info.localized_name :
                 info.name[0] ? info.name : info.bundle_name);
        for (int i = 0; i < info.app_group_count; i++)
            appclean_identity_add_group(out->app_groups, &out->app_group_count,
                                        AFE_APPCLEAN_MAX_GROUPS, info.app_groups[i]);
        for (int i = 0; i < info.keychain_group_count; i++)
            appclean_identity_add_group(out->keychain_groups, &out->keychain_group_count,
                                        AFE_APPCLEAN_MAX_GROUPS, info.keychain_groups[i]);
    }
    if (!out->name[0]) bundle_stem(norm, out->name, sizeof out->name);
    if (!out->bundle_name[0]) snprintf(out->bundle_name, sizeof out->bundle_name, "%s", out->name);
    if (with_signature) {
        afe_appclean_bundle_info sig;
        memset(&sig, 0, sizeof sig);
        if (afe_appclean_platform_read_signature(norm, &sig)) {
            snprintf(out->signing_id, sizeof out->signing_id, "%s", sig.signing_id);
            snprintf(out->team_id, sizeof out->team_id, "%s",
                     sig.team_id[0] ? sig.team_id : info.team_id);
            snprintf(out->application_identifier, sizeof out->application_identifier, "%s",
                     sig.application_identifier);
            out->sandboxed = sig.sandboxed;
            out->adhoc = sig.adhoc;
            for (int i = 0; i < sig.app_group_count; i++)
                appclean_identity_add_group(out->app_groups, &out->app_group_count,
                                            AFE_APPCLEAN_MAX_GROUPS, sig.app_groups[i]);
            for (int i = 0; i < sig.keychain_group_count; i++)
                appclean_identity_add_group(out->keychain_groups, &out->keychain_group_count,
                                            AFE_APPCLEAN_MAX_GROUPS, sig.keychain_groups[i]);
        }
    }
    scan_bundle_helpers(out, with_signature);
    return out->name[0] != 0 || out->bundle_id[0] != 0;
}

bool afe_appclean_parse_identity(const char *app_path, afe_appclean_identity *out) {
    return appclean_read_identity(app_path, out, true);
}

bool appclean_launch_agent_read(const char *plist_path, char *label, size_t label_cap,
                                char *program, size_t program_cap) {
    return afe_appclean_platform_read_launch_agent(plist_path, label, label_cap, program, program_cap);
}

static int container_owner_verdict(const char *container_path, const afe_appclean_identity *app,
                                   const char *expected_id) {
    char base[AFE_NAME_MAX];
    const char *last = strrchr(container_path ? container_path : "", '/');
    snprintf(base, sizeof base, "%s", last ? last + 1 : (container_path ? container_path : ""));
    char id[256];
    if (expected_id && *expected_id) snprintf(id, sizeof id, "%s", expected_id);
    else snprintf(id, sizeof id, "%s", base);
    if (!id[0]) return 0;

    bool name_matches = app && appclean_identity_has_id(app, base);
    if (expected_id && *expected_id && !strcmp(base, expected_id)) name_matches = true;
    if (!name_matches) return 0;

    char meta[AFE_PATH_MAX];
    appclean_path_join(meta, sizeof meta, container_path,
                       ".com.apple.containermanagerd.metadata.plist");
    struct stat st;
    if (lstat(meta, &st) != 0) return 1;

    char metadata_id[256] = "";
    afe_appclean_container_owner owners[8];
    memset(owners, 0, sizeof owners);
    int owner_count = 0;
    if (!afe_appclean_platform_read_container_metadata(meta, metadata_id, sizeof metadata_id,
                                                       owners, 8, &owner_count))
        return 1;
    if (metadata_id[0] && strcmp(metadata_id, id) != 0 && !ci_eq(metadata_id, id)) return 0;
    if (owner_count == 0) return 1;

    for (int i = 0; i < owner_count; i++) {
        const afe_appclean_container_owner *o = &owners[i];
        bool sign_ok = false;
        if (o->signing_id[0]) {
            if (app && app->signing_id[0] && !strcmp(o->signing_id, app->signing_id)) sign_ok = true;
            if (app && app->bundle_id[0] && !strcmp(o->signing_id, app->bundle_id)) sign_ok = true;
            if (expected_id && *expected_id && !strcmp(o->signing_id, expected_id)) sign_ok = true;
            if (!sign_ok && app) {
                for (int h = 0; h < app->helper_count; h++)
                    if (app->helpers[h].bundle_id[0] &&
                        !strcmp(o->signing_id, app->helpers[h].bundle_id))
                        sign_ok = true;
            }
        } else if (o->team_id[0] && app && !strcmp(o->team_id, app->team_id)) {
            sign_ok = true;
        }
        bool team_ok = true;
        if (o->team_id[0] && app && app->team_id[0] && strcmp(o->team_id, app->team_id) != 0)
            team_ok = false;
        if (sign_ok && team_ok) return 2;
    }
    return 0;
}

int appclean_container_metadata_verdict(const char *container_path, const afe_appclean_identity *app,
                                        const char *expected_id) {
    return container_owner_verdict(container_path, app, expected_id);
}

static int installed_find(afe_appclean_installed *apps, int count, uint64_t dev, uint64_t ino) {
    for (int i = 0; i < count; i++)
        if (apps[i].dev == dev && apps[i].ino == ino) return i;
    return -1;
}

typedef struct {
    afe_appclean_installed *apps;
    int count, cap;
    bool incomplete;
    char *reason;
    size_t reason_cap;
} installed_scan;

static void installed_scan_incomplete(installed_scan *s, const char *why) {
    if (!s) return;
    s->incomplete = true;
    if (s->reason && s->reason_cap && !s->reason[0] && why && *why)
        snprintf(s->reason, s->reason_cap, "%s", why);
}

static void installed_add(installed_scan *s, const char *app_path) {
    if (!s || !app_path || !*app_path) return;
    afe_appclean_identity id;
    if (!appclean_read_identity(app_path, &id, false)) {
        installed_scan_incomplete(s, "无法读取已安装应用");
        return;
    }
    if (!id.bundle_id[0]) {
        installed_scan_incomplete(s, "已安装应用缺少 bundle ID");
        return;
    }
    if (id.helpers_incomplete) installed_scan_incomplete(s, "helper 数量超过上限或读取受限");
    if (installed_find(s->apps, s->count, id.dev, id.ino) >= 0) return;
    if (s->count == s->cap) {
        int ncap = s->cap ? s->cap * 2 : 32;
        if (ncap <= s->cap) {
            installed_scan_incomplete(s, "已安装应用索引过大");
            return;
        }
        afe_appclean_installed *grown = realloc(s->apps, (size_t)ncap * sizeof *grown);
        if (!grown) {
            installed_scan_incomplete(s, "内存不足");
            return;
        }
        s->apps = grown;
        s->cap = ncap;
    }
    afe_appclean_installed_helper *helpers = NULL;
    if (id.helper_count > 0) {
        helpers = calloc((size_t)id.helper_count, sizeof *helpers);
        if (!helpers) installed_scan_incomplete(s, "内存不足");
    }
    afe_appclean_installed *e = &s->apps[s->count++];
    memset(e, 0, sizeof *e);
    snprintf(e->path, sizeof e->path, "%s", id.path);
    snprintf(e->name, sizeof e->name, "%s", id.name);
    snprintf(e->bundle_id, sizeof e->bundle_id, "%s", id.bundle_id);
    snprintf(e->signing_id, sizeof e->signing_id, "%s", id.signing_id);
    snprintf(e->team_id, sizeof e->team_id, "%s", id.team_id);
    appclean_identity_vendor(&id, e->vendor, sizeof e->vendor);
    e->dev = id.dev;
    e->ino = id.ino;
    e->helpers = helpers;
    for (int i = 0; helpers && i < id.helper_count; i++) {
        afe_appclean_installed_helper *h = &e->helpers[e->helper_count++];
        snprintf(h->bundle_id, sizeof h->bundle_id, "%s", id.helpers[i].bundle_id);
        snprintf(h->path, sizeof h->path, "%s", id.helpers[i].path);
        h->dev = id.helpers[i].dev;
        h->ino = id.helpers[i].ino;
    }
    for (int i = 0; i < id.app_group_count && i < AFE_APPCLEAN_INDEX_GROUPS; i++)
        snprintf(e->app_groups[e->app_group_count++], 256, "%s", id.app_groups[i]);
}

static void installed_add_resolved(installed_scan *s, const char *app_path, const struct stat *st) {
    if (!st || !S_ISLNK(st->st_mode)) {
        installed_add(s, app_path);
        return;
    }

    char real[AFE_PATH_MAX];
    if (!realpath(app_path, real) || !real[0]) {
        installed_scan_incomplete(s, "无法解析已安装应用符号链接");
        return;
    }
    installed_add(s, real);
}

static void scan_root(installed_scan *s, const char *root, bool nested) {
    if (!root || !*root) return;
    DIR *d = opendir(root);
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) installed_scan_incomplete(s, "无法读取应用目录");
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) installed_scan_incomplete(s, "读取应用目录失败");
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || de->d_name[0] == '.') continue;
        char path[AFE_PATH_MAX];
        appclean_path_join(path, sizeof path, root, de->d_name);
        struct stat st;
        if (lstat(path, &st) != 0) {
            if (errno != ENOENT && errno != ENOTDIR) installed_scan_incomplete(s, "无法读取应用条目");
            continue;
        }
        if (appclean_ends_with_ci(de->d_name, ".app")) {
            if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) continue;
            installed_add_resolved(s, path, &st);
        } else if (nested && S_ISDIR(st.st_mode)) {
            DIR *sub = opendir(path);
            if (!sub) {
                if (errno != ENOENT && errno != ENOTDIR)
                    installed_scan_incomplete(s, "无法读取应用子目录");
                continue;
            }
            for (;;) {
                errno = 0;
                struct dirent *se = readdir(sub);
                if (!se) {
                    if (errno) installed_scan_incomplete(s, "读取应用子目录失败");
                    break;
                }
                if (!strcmp(se->d_name, ".") || !strcmp(se->d_name, "..") || se->d_name[0] == '.')
                    continue;
                if (!appclean_ends_with_ci(se->d_name, ".app")) continue;
                char child[AFE_PATH_MAX];
                appclean_path_join(child, sizeof child, path, se->d_name);
                struct stat cst;
                if (lstat(child, &cst) != 0) {
                    if (errno != ENOENT && errno != ENOTDIR)
                        installed_scan_incomplete(s, "无法读取应用条目");
                    continue;
                }
                if (!S_ISDIR(cst.st_mode) && !S_ISLNK(cst.st_mode)) continue;
                installed_add_resolved(s, child, &cst);
            }
            closedir(sub);
        }
    }
    closedir(d);
}

static bool local_volume_root(const char *path) {
#if defined(__APPLE__)
    struct statfs sfs;
    if (statfs(path, &sfs) != 0) return false;
    if (!(sfs.f_flags & MNT_LOCAL)) return false;
    if (sfs.f_flags & MNT_DONTBROWSE) return false;
    return true;
#else
    (void)path;
    return false;
#endif
}

static void scan_mounted_volumes(installed_scan *s) {
    DIR *d = opendir("/Volumes");
    if (!d) {
        if (errno != ENOENT && errno != ENOTDIR) installed_scan_incomplete(s, "无法读取挂载卷");
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) installed_scan_incomplete(s, "读取挂载卷失败");
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") || de->d_name[0] == '.') continue;
        char vol[AFE_PATH_MAX];
        appclean_path_join(vol, sizeof vol, "/Volumes", de->d_name);
        struct stat st;
        if (lstat(vol, &st) != 0) {
            if (errno != ENOENT && errno != ENOTDIR) installed_scan_incomplete(s, "无法读取卷条目");
            continue;
        }
        if (!S_ISDIR(st.st_mode)) continue;
        if (!local_volume_root(vol)) continue;
        scan_root(s, vol, false);
        char vol_apps[AFE_PATH_MAX];
        appclean_path_join(vol_apps, sizeof vol_apps, vol, "Applications");
        scan_root(s, vol_apps, true);
    }
    closedir(d);
}

int appclean_scan_installed(const afe_appclean_env *env, const afe_appclean_identity *selected,
                            afe_appclean_installed **out, bool *incomplete,
                            char *reason, size_t reason_cap) {
    if (out) *out = NULL;
    if (incomplete) *incomplete = false;
    if (reason && reason_cap) reason[0] = 0;
    if (!env || !out) return 0;

    char roots[APPCLEAN_SCAN_ROOTS_MAX][AFE_PATH_MAX];
    int root_count = 0;
    installed_scan s = { .reason = reason, .reason_cap = reason_cap };
    if (env->installed_roots[0]) {
        const char *p = env->installed_roots;
        while (*p) {
            if (root_count >= APPCLEAN_SCAN_ROOTS_MAX) {
                installed_scan_incomplete(&s, "扫描根数量超过上限");
                break;
            }
            const char *colon = strchr(p, ':');
            size_t len = colon ? (size_t)(colon - p) : strlen(p);
            if (len > 0 && len < AFE_PATH_MAX) {
                memcpy(roots[root_count], p, len);
                roots[root_count][len] = 0;
                afe_path_normalize(roots[root_count], roots[root_count], AFE_PATH_MAX);
                root_count++;
            }
            if (!colon) break;
            p = colon + 1;
        }
    } else {
        snprintf(roots[root_count++], AFE_PATH_MAX, "/Applications");
        if (env->home[0]) {
            appclean_path_join(roots[root_count], AFE_PATH_MAX, env->home, "Applications");
            root_count++;
        }
        snprintf(roots[root_count++], AFE_PATH_MAX, "/System/Applications");
    }

    for (int i = 0; i < root_count; i++)
        scan_root(&s, roots[i], true);
    if (!env->installed_roots[0])
        scan_mounted_volumes(&s);
    char (*running)[AFE_PATH_MAX] = NULL;
    bool run_incomplete = false;
    int running_count = 0;
    if (env->ops.running_apps) {
        running_count = env->ops.running_apps(&running, &run_incomplete);
        if (running_count < 0) {
            running_count = 0;
            run_incomplete = true;
        }
        if (run_incomplete) installed_scan_incomplete(&s, "无法完整枚举运行中的应用");
    }
    if (running && running_count > 0) {
        for (int i = 0; i < running_count; i++) {
            if (appclean_path_within(running[i], "/System")) continue;
            if (selected && (strcmp(running[i], selected->path) == 0 ||
                             appclean_path_within(running[i], selected->path)))
                continue;
            struct stat st;
            if (lstat(running[i], &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            bool nested = false;
            for (int k = 0; k < s.count && !nested; k++)
                if (appclean_path_within(running[i], s.apps[k].path)) nested = true;
            for (int k = 0; k < running_count && !nested; k++)
                if (k != i && appclean_path_within(running[i], running[k])) nested = true;
            if (nested) continue;
            installed_add_resolved(&s, running[i], &st);
        }
    }
    free(running);
    *out = s.apps;
    if (incomplete) *incomplete = s.incomplete;
    return s.count;
}

void appclean_installed_free(afe_appclean_installed *apps, int count) {
    for (int i = 0; i < count; i++) free(apps[i].helpers);
    free(apps);
}
