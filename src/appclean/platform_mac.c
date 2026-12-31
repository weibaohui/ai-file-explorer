/*
 * appclean 的 macOS 平台层：Info.plist / 本地化名字、签名和 entitlements、
 * 容器 metadata、LaunchAgent plist、运行进程和 launchctl bootout。
 * 只读；不发送 SIGKILL，不提权。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../test_hooks.h"

#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <yyjson.h>

extern char **environ;

#define APPLECLEAN_PLIST_MAX (8u << 20)

static bool cf_to_utf8(CFStringRef s, char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    if (!s || CFGetTypeID(s) != CFStringGetTypeID()) return false;
    return CFStringGetCString(s, out, (CFIndex)cap, kCFStringEncodingUTF8);
}

static bool cf_string_value(CFDictionaryRef dict, CFStringRef key, char *out, size_t cap) {
    if (!dict || !out || cap == 0) return false;
    out[0] = 0;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return false;
    return cf_to_utf8((CFStringRef)v, out, cap);
}

static bool cf_bool_value(CFDictionaryRef dict, CFStringRef key) {
    if (!dict) return false;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)v);
}

static void cf_string_array(CFDictionaryRef dict, CFStringRef key, char out[][256], int *count, int max) {
    if (!dict || !count) return;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v || CFGetTypeID(v) != CFArrayGetTypeID()) return;
    CFArrayRef arr = (CFArrayRef)v;
    CFIndex n = CFArrayGetCount(arr);
    for (CFIndex i = 0; i < n && *count < max; i++) {
        CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
        char buf[256];
        if (item && CFGetTypeID(item) == CFStringGetTypeID() && cf_to_utf8((CFStringRef)item, buf, sizeof buf) && buf[0])
            snprintf(out[(*count)++], 256, "%s", buf);
    }
}

static bool copy_file_bytes(const char *path, uint8_t **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    if (!path || !*path) return false;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > APPLECLEAN_PLIST_MAX) {
        close(fd);
        return false;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = malloc(len ? len : 1);
    if (!buf) {
        close(fd);
        return false;
    }
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return false;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    close(fd);
    *out = buf;
    *out_len = got;
    return true;
}

static CFPropertyListRef read_plist_file(const char *path) {
    uint8_t *buf = NULL;
    size_t len = 0;
    if (!copy_file_bytes(path, &buf, &len)) return NULL;
    CFDataRef data = CFDataCreate(NULL, buf, (CFIndex)len);
    free(buf);
    if (!data) return NULL;
    CFPropertyListRef plist = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
    CFRelease(data);
    return plist;
}

static bool read_localized_strings(const char *bundle_path, const char *lang,
                                   afe_appclean_bundle_info *out) {
    char path[AFE_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/Contents/Resources/%s.lproj/InfoPlist.strings",
                     bundle_path, lang);
    if (n < 0 || (size_t)n >= sizeof path) return false;
    CFPropertyListRef plist = read_plist_file(path);
    if (!plist) return false;
    if (CFGetTypeID(plist) == CFDictionaryGetTypeID()) {
        CFDictionaryRef dict = (CFDictionaryRef)plist;
        if (!cf_string_value(dict, CFSTR("CFBundleDisplayName"), out->localized_name,
                             sizeof out->localized_name))
            (void)cf_string_value(dict, CFSTR("CFBundleName"), out->localized_name,
                                  sizeof out->localized_name);
    }
    CFRelease(plist);
    return out->localized_name[0] != 0;
}

static void read_localized_name(const char *bundle_path, afe_appclean_bundle_info *out) {
    CFArrayRef langs = CFLocaleCopyPreferredLanguages();
    if (langs) {
        CFIndex count = CFArrayGetCount(langs);
        for (CFIndex i = 0; i < count && !out->localized_name[0]; i++) {
            CFTypeRef lv = CFArrayGetValueAtIndex(langs, i);
            if (!lv || CFGetTypeID(lv) != CFStringGetTypeID()) continue;
            char lang[64];
            if (!cf_to_utf8((CFStringRef)lv, lang, sizeof lang) || !lang[0]) continue;
            if (read_localized_strings(bundle_path, lang, out)) break;
            char *cut = strpbrk(lang, "-_");
            if (cut && cut != lang) {
                *cut = 0;
                (void)read_localized_strings(bundle_path, lang, out);
            }
        }
        CFRelease(langs);
    }
    if (!out->localized_name[0])
        (void)read_localized_strings(bundle_path, "Base", out);
}

static bool parse_bundle_plist(const char *plist_path, afe_appclean_bundle_info *out) {
    CFPropertyListRef plist = read_plist_file(plist_path);
    if (!plist) return false;
    if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return false;
    }
    CFDictionaryRef dict = (CFDictionaryRef)plist;
    cf_string_value(dict, CFSTR("CFBundleIdentifier"), out->bundle_id, sizeof out->bundle_id);
    cf_string_value(dict, CFSTR("CFBundleName"), out->bundle_name, sizeof out->bundle_name);
    cf_string_value(dict, CFSTR("CFBundleDisplayName"), out->name, sizeof out->name);
    cf_string_value(dict, CFSTR("CFBundleExecutable"), out->executable, sizeof out->executable);
    cf_string_value(dict, CFSTR("CFBundleShortVersionString"), out->version, sizeof out->version);
    cf_string_value(dict, CFSTR("CFBundleVersion"), out->bundle_version, sizeof out->bundle_version);
    cf_string_value(dict, CFSTR("CFBundlePackageType"), out->package_type, sizeof out->package_type);
    CFRelease(plist);
    return true;
}

bool afe_appclean_platform_read_bundle(const char *bundle_path, afe_appclean_bundle_info *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!bundle_path || !*bundle_path) return false;
    static const char *const rels[] = {
        "Contents/Info.plist",
        "Resources/Info.plist",
        "Versions/Current/Resources/Info.plist",
    };
    bool loaded = false;
    for (size_t i = 0; i < sizeof rels / sizeof rels[0] && !loaded; i++) {
        char plist_path[AFE_PATH_MAX];
        int n = snprintf(plist_path, sizeof plist_path, "%s/%s", bundle_path, rels[i]);
        if (n > 0 && (size_t)n < sizeof plist_path)
            loaded = parse_bundle_plist(plist_path, out);
    }
    if (!loaded) {
        char versions[AFE_PATH_MAX];
        int n = snprintf(versions, sizeof versions, "%s/Versions", bundle_path);
        if (n > 0 && (size_t)n < sizeof versions) {
            DIR *d = opendir(versions);
            if (d) {
                struct dirent *de;
                while (!loaded && (de = readdir(d)) != NULL) {
                    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..") ||
                        !strcmp(de->d_name, "Current"))
                        continue;
                    char plist_path[AFE_PATH_MAX];
                    n = snprintf(plist_path, sizeof plist_path, "%s/%s/Resources/Info.plist",
                                 versions, de->d_name);
                    if (n > 0 && (size_t)n < sizeof plist_path)
                        loaded = parse_bundle_plist(plist_path, out);
                }
                closedir(d);
            }
        }
    }
    if (!loaded) return false;
    read_localized_name(bundle_path, out);
    if (!out->name[0]) snprintf(out->name, sizeof out->name, "%s", out->localized_name);
    if (!out->name[0]) snprintf(out->name, sizeof out->name, "%s", out->bundle_name);
    out->found = out->bundle_id[0] || out->name[0] || out->executable[0];
    return out->found;
}

static void read_entitlements_from_dict(CFDictionaryRef ents, afe_appclean_bundle_info *out) {
    if (!ents || CFGetTypeID(ents) != CFDictionaryGetTypeID()) return;
    out->sandboxed = cf_bool_value(ents, CFSTR("com.apple.security.app-sandbox"));
    cf_string_array(ents, CFSTR("com.apple.security.application-groups"), out->app_groups,
                    &out->app_group_count, AFE_APPCLEAN_MAX_GROUPS);
    cf_string_array(ents, CFSTR("keychain-access-groups"), out->keychain_groups,
                    &out->keychain_group_count, AFE_APPCLEAN_MAX_GROUPS);
    if (!cf_string_value(ents, CFSTR("com.apple.application-identifier"), out->application_identifier,
                         sizeof out->application_identifier) &&
        !cf_string_value(ents, CFSTR("application-identifier"), out->application_identifier,
                         sizeof out->application_identifier)) {
        out->application_identifier[0] = 0;
    }
    if (!out->team_id[0]) {
        if (!cf_string_value(ents, CFSTR("com.apple.developer.team-identifier"), out->team_id, sizeof out->team_id))
            (void)cf_string_value(ents, CFSTR("team-identifier"), out->team_id, sizeof out->team_id);
    }
}

bool afe_appclean_platform_read_signature(const char *bundle_path, afe_appclean_bundle_info *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!bundle_path || !*bundle_path) return false;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)bundle_path,
                                                           (CFIndex)strlen(bundle_path), true);
    if (!url) return false;
    SecStaticCodeRef code = NULL;
    OSStatus st = SecStaticCodeCreateWithPath(url, kSecCSDefaultFlags, &code);
    CFRelease(url);
    if (st != errSecSuccess || !code) return false;
    CFDictionaryRef info = NULL;
    st = SecCodeCopySigningInformation(code, kSecCSDefaultFlags | kSecCSSigningInformation, &info);
    CFRelease(code);
    if (st != errSecSuccess || !info) return false;
    cf_string_value(info, kSecCodeInfoIdentifier, out->signing_id, sizeof out->signing_id);
    cf_string_value(info, kSecCodeInfoTeamIdentifier, out->team_id, sizeof out->team_id);
    CFTypeRef flags = CFDictionaryGetValue(info, kSecCodeInfoFlags);
    if (flags && CFGetTypeID(flags) == CFNumberGetTypeID()) {
        SInt64 f = 0;
        if (CFNumberGetValue((CFNumberRef)flags, kCFNumberSInt64Type, &f))
            out->adhoc = (f & 0x2) != 0;   /* kSecCodeSignatureAdhoc */
    }
    CFTypeRef ents = CFDictionaryGetValue(info, kSecCodeInfoEntitlementsDict);
    if (ents && CFGetTypeID(ents) == CFDictionaryGetTypeID())
        read_entitlements_from_dict((CFDictionaryRef)ents, out);
    CFRelease(info);
    return true;
}

bool afe_appclean_platform_read_launch_agent(const char *plist_path, char *label, size_t label_cap,
                                             char *program, size_t program_cap) {
    if (label && label_cap) label[0] = 0;
    if (program && program_cap) program[0] = 0;
    CFPropertyListRef plist = read_plist_file(plist_path);
    if (!plist) return false;
    if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return false;
    }
    CFDictionaryRef dict = (CFDictionaryRef)plist;
    if (label && label_cap) cf_string_value(dict, CFSTR("Label"), label, label_cap);
    bool got_program = false;
    if (program && program_cap)
        got_program = cf_string_value(dict, CFSTR("Program"), program, program_cap);
    if (!got_program) {
        CFTypeRef args = CFDictionaryGetValue(dict, CFSTR("ProgramArguments"));
        if (args && CFGetTypeID(args) == CFArrayGetTypeID() && CFArrayGetCount((CFArrayRef)args) > 0) {
            CFTypeRef first = CFArrayGetValueAtIndex((CFArrayRef)args, 0);
            if (first && CFGetTypeID(first) == CFStringGetTypeID() && program && program_cap)
                got_program = cf_to_utf8((CFStringRef)first, program, program_cap);
        }
    }
    CFRelease(plist);
    return got_program || (label && label[0]);
}

static void owner_from_json_value(yyjson_val *obj, afe_appclean_container_owner *owners, int max, int *count) {
    if (!obj || !yyjson_is_obj(obj) || !owners || !count) return;
    const char *sign = NULL, *team = NULL;
    yyjson_val *s = yyjson_obj_get(obj, "signingIdentifier");
    if (s && yyjson_is_str(s)) sign = yyjson_get_str(s);
    yyjson_val *t = yyjson_obj_get(obj, "teamIdentifier");
    if (t && yyjson_is_str(t)) team = yyjson_get_str(t);
    if (!sign && !team) return;
    if (*count < max) {
        afe_appclean_container_owner *o = &owners[(*count)++];
        memset(o, 0, sizeof *o);
        if (sign) snprintf(o->signing_id, sizeof o->signing_id, "%s", sign);
        if (team) snprintf(o->team_id, sizeof o->team_id, "%s", team);
    }
}

static void owners_from_plist_value(CFTypeRef value, afe_appclean_container_owner *owners, int max, int *count) {
    if (!value || !count) return;
    if (CFGetTypeID(value) == CFStringGetTypeID()) {
        char json[8192];
        if (!cf_to_utf8((CFStringRef)value, json, sizeof json)) return;
        yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
        yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
        if (root && yyjson_is_arr(root)) {
            yyjson_val *item;
            yyjson_arr_iter it;
            yyjson_arr_iter_init(root, &it);
            while ((item = yyjson_arr_iter_next(&it)) != NULL)
                owner_from_json_value(item, owners, max, count);
        }
        yyjson_doc_free(doc);
    } else if (CFGetTypeID(value) == CFArrayGetTypeID()) {
        CFArrayRef arr = (CFArrayRef)value;
        CFIndex n = CFArrayGetCount(arr);
        for (CFIndex i = 0; i < n && *count < max; i++) {
            CFTypeRef item = CFArrayGetValueAtIndex(arr, i);
            if (!item || CFGetTypeID(item) != CFDictionaryGetTypeID()) continue;
            CFDictionaryRef d = (CFDictionaryRef)item;
            afe_appclean_container_owner *o = &owners[(*count)++];
            memset(o, 0, sizeof *o);
            cf_string_value(d, CFSTR("signingIdentifier"), o->signing_id, sizeof o->signing_id);
            cf_string_value(d, CFSTR("teamIdentifier"), o->team_id, sizeof o->team_id);
        }
    }
}

bool afe_appclean_platform_read_container_metadata(const char *plist_path, char *identifier, size_t id_cap,
                                                   afe_appclean_container_owner *owners, int max_owners,
                                                   int *owner_count) {
    if (identifier && id_cap) identifier[0] = 0;
    if (owner_count) *owner_count = 0;
    CFPropertyListRef plist = read_plist_file(plist_path);
    if (!plist) return false;
    if (CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return false;
    }
    CFDictionaryRef dict = (CFDictionaryRef)plist;
    if (identifier && id_cap)
        cf_string_value(dict, CFSTR("MCMMetadataIdentifier"), identifier, id_cap);
    CFTypeRef info = CFDictionaryGetValue(dict, CFSTR("MCMMetadataInfo"));
    if (info && CFGetTypeID(info) == CFDictionaryGetTypeID()) {
        CFTypeRef owners_v = CFDictionaryGetValue((CFDictionaryRef)info, CFSTR("Owners"));
        owners_from_plist_value(owners_v, owners, max_owners, owner_count);
    }
    /* 有的系统版本把 Owners 放在顶层。 */
    if (owner_count && *owner_count == 0) {
        CFTypeRef owners_v = CFDictionaryGetValue(dict, CFSTR("Owners"));
        owners_from_plist_value(owners_v, owners, max_owners, owner_count);
    }
    CFRelease(plist);
    return true;
}

static bool proc_path_in_bundle(const char *exec_path, const char *app_real) {
    if (!exec_path || !*exec_path || !app_real || !*app_real) return false;
    char real[AFE_PATH_MAX];
    const char *check = exec_path;
    if (realpath(exec_path, real)) check = real;
    return appclean_path_within(check, app_real);
}

static bool bundle_from_exec_path(const char *exec, char *out, size_t cap) {
    if (!exec || !*exec || !out || cap == 0) return false;
    char cur[AFE_PATH_MAX];
    char found[AFE_PATH_MAX] = "";
    snprintf(cur, sizeof cur, "%s", exec);
    for (;;) {
        size_t n = strlen(cur);
        while (n > 1 && cur[n - 1] == '/') cur[--n] = 0;
        const char *base = strrchr(cur, '/');
        base = base ? base + 1 : cur;
        if (strlen(base) > 4 && appclean_ends_with_ci(base, ".app"))
            snprintf(found, sizeof found, "%s", cur);
        char *slash = strrchr(cur, '/');
        if (!slash || slash == cur) break;
        *slash = 0;
    }
    if (!found[0]) return false;
    char real[AFE_PATH_MAX];
    if (realpath(found, real)) snprintf(out, cap, "%s", real);
    else snprintf(out, cap, "%s", found);
    return out[0] != 0;
}

static int proc_all_pids(pid_t **out, bool *incomplete) {
    if (out) *out = NULL;
    if (incomplete) *incomplete = false;
    errno = 0;
    int need = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (need <= 0) {
        if (incomplete) *incomplete = true;
        return 0;
    }
    for (int attempt = 0; attempt < 4; attempt++) {
        size_t cap = (size_t)need / sizeof(pid_t) + 64 + (size_t)attempt * 64;
        if (cap > (size_t)INT_MAX / sizeof(pid_t)) {
            if (incomplete) *incomplete = true;
            return 0;
        }
        pid_t *pids = malloc(cap * sizeof *pids);
        if (!pids) {
            if (incomplete) *incomplete = true;
            return 0;
        }
        int bytes = (int)(cap * sizeof *pids);
        errno = 0;
        int got = proc_listpids(PROC_ALL_PIDS, 0, pids, bytes);
        if (got <= 0) {
            free(pids);
            if (got < 0 || errno != 0) {
                if (incomplete) *incomplete = true;
            }
            return 0;
        }
        int n = got / (int)sizeof(pid_t);
        if (got < bytes) {
            if (out) *out = pids;
            else free(pids);
            return n;
        }
        need = got + 64 * (int)sizeof(pid_t);
        free(pids);
    }
    if (incomplete) *incomplete = true;
    return 0;
}

int afe_appclean_platform_running_apps(char (**out)[AFE_PATH_MAX], bool *incomplete) {
    if (out) *out = NULL;
    if (incomplete) *incomplete = false;
    pid_t *all = NULL;
    int n = proc_all_pids(&all, incomplete);
    char (*paths)[AFE_PATH_MAX] = NULL;
    int count = 0, cap = 0;
    for (int i = 0; i < n; i++) {
        int pid = all[i];
        if (pid <= 0) continue;
        char exec[PROC_PIDPATHINFO_MAXSIZE];
        errno = 0;
        int r = proc_pidpath(pid, exec, sizeof exec);
        if (r <= 0) {
            int err = errno;
            if (err != ENOENT && err != ESRCH && incomplete) *incomplete = true;
            continue;
        }
        char bundle[AFE_PATH_MAX];
        if (!bundle_from_exec_path(exec, bundle, sizeof bundle)) continue;
        bool dup = false;
        for (int k = 0; k < count; k++) {
            if (!strcmp(paths[k], bundle)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (count == cap) {
            int ncap = cap ? cap * 2 : 32;
            char (*grown)[AFE_PATH_MAX] = realloc(paths, (size_t)ncap * sizeof *grown);
            if (!grown) {
                if (incomplete) *incomplete = true;
                break;
            }
            paths = grown;
            cap = ncap;
        }
        snprintf(paths[count++], AFE_PATH_MAX, "%s", bundle);
    }
    free(all);
    if (out) *out = paths;
    else free(paths);
    return count;
}

int afe_appclean_platform_running_pids(const char *app_path, int *pids, int cap, bool *includes_self) {
    if (includes_self) *includes_self = false;
    if (!app_path || !*app_path) return 0;
    char app_real[AFE_PATH_MAX];
    if (!realpath(app_path, app_real)) snprintf(app_real, sizeof app_real, "%s", app_path);
    pid_t *all = NULL;
    bool incomplete = false;
    int n = proc_all_pids(&all, &incomplete);
    if (incomplete) return -1;
    int count = 0;
    pid_t self = getpid();
    for (int i = 0; i < n; i++) {
        int pid = all[i];
        if (pid <= 0) continue;
        char exec[PROC_PIDPATHINFO_MAXSIZE];
        errno = 0;
        int r = proc_pidpath(pid, exec, sizeof exec);
        if (r <= 0) {
            int err = errno;
            if (err != ENOENT && err != ESRCH) {
                free(all);
                return -1;
            }
            continue;
        }
        if (!proc_path_in_bundle(exec, app_real)) continue;
        if (pid == self) {
            if (includes_self) *includes_self = true;
            continue;
        }
        if (pids && count < cap) pids[count] = pid;
        count++;
    }
    free(all);
    return count;
}

int afe_appclean_platform_quit_running(const char *app_path, int wait_ms) {
    bool includes_self = false;
    int total = afe_appclean_platform_running_pids(app_path, NULL, 0, &includes_self);
    if (total < 0) return 1;
    if (total > 0) {
        int *pids = calloc((size_t)total, sizeof *pids);
        if (!pids) return 1;
        int n = afe_appclean_platform_running_pids(app_path, pids, total, &includes_self);
        if (n < 0 || n > total) {
            free(pids);
            return 1;
        }
        for (int i = 0; i < n; i++) {
            if (pids[i] > 0 && pids[i] != (int)getpid()) kill(pids[i], SIGTERM);
        }
        free(pids);
    }
    if (wait_ms < 0) wait_ms = 0;
    int remaining = 0;
    for (int waited = 0; waited <= wait_ms; waited += 50) {
        remaining = afe_appclean_platform_running_pids(app_path, NULL, 0, &includes_self);
        if (remaining < 0) return 1;
        if (!remaining) break;
        if (waited == wait_ms) break;
        usleep(50 * 1000);
    }
    if (includes_self) remaining++;
    return remaining;
}

static bool launchctl_bootout_command(const char *label, char *err, size_t cap) {
    if (!label || !*label) {
        if (err && cap) snprintf(err, cap, "LaunchAgent 标签为空");
        return false;
    }
    if (afe_test_appclean_bootout()) return true;
    char target[512];
    snprintf(target, sizeof target, "gui/%u/%s", (unsigned)getuid(), label);
    int fds[2];
    if (pipe(fds) != 0) {
        if (err && cap) snprintf(err, cap, "无法创建管道：%s", strerror(errno));
        return false;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&fa, fds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    char *const argv[] = { (char *)"launchctl", (char *)"bootout", target, NULL };
    pid_t pid = 0;
    int rc = posix_spawn(&pid, "/bin/launchctl", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) {
        close(fds[0]);
        if (err && cap) snprintf(err, cap, "无法启动 launchctl");
        return false;
    }
    char out[512];
    size_t used = 0;
    for (;;) {
        ssize_t r = read(fds[0], out + used, sizeof out - 1 - used);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        used += (size_t)r;
        if (used >= sizeof out - 1) break;
    }
    close(fds[0]);
    out[used] = 0;
    int status = 0;
    pid_t waited_pid;
    while ((waited_pid = waitpid(pid, &status, 0)) < 0 && errno == EINTR) {}
    if (waited_pid == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
    /* 服务本来就没加载：不算失败，删掉 plist 就够了。 */
    if (strstr(out, "Could not find") || strstr(out, "No such process") ||
        strstr(out, "not loaded") || strstr(out, "No such file"))
        return true;
    if (err && cap) {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
        snprintf(err, cap, "%s", n ? out : "launchctl bootout 失败");
    }
    return false;
}

bool afe_appclean_platform_bootout(const char *label, char *err, size_t cap) {
    if (err && cap) err[0] = 0;
    return launchctl_bootout_command(label, err, cap);
}

void afe_appclean_platform_ops(afe_appclean_ops *ops) {
    if (!ops) return;
    memset(ops, 0, sizeof *ops);
    ops->bootout = afe_appclean_platform_bootout;
    ops->running_pids = afe_appclean_platform_running_pids;
    ops->running_apps = afe_appclean_platform_running_apps;
    ops->quit_running = afe_appclean_platform_quit_running;
}
