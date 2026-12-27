/*
 * appclean_test.c —— 应用清理的核心/身份/执行回归测试。
 *
 * 全部夹具都在 mktemp 的沙盒里；执行测试的 ops.trash 是假的，只 rename 到沙盒的
 * fake trash，不碰真实废纸篓。--scan 模式只读，用于 Phase 0 真机验证。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "../src/appclean/appclean.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static int checks;

#define CHECK(expr) do { \
    checks++; \
    if (!(expr)) { \
        failures++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    } \
} while (0)

static void mkdirs(const char *path) {
    char buf[AFE_PATH_MAX];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(buf, 0755) != 0 && errno != EEXIST) { *p = '/'; return; }
        *p = '/';
    }
    (void)mkdir(buf, 0755);
}

static void parent_of(const char *path, char *out, size_t cap) {
    snprintf(out, cap, "%s", path);
    char *slash = strrchr(out, '/');
    if (slash && slash != out) *slash = 0;
}

static void write_text(const char *path, const char *text) {
    char dir[AFE_PATH_MAX];
    parent_of(path, dir, sizeof dir);
    if (dir[0]) mkdirs(dir);
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "cannot write %s: %s\n", path, strerror(errno));
        failures++;
        return;
    }
    fwrite(text, 1, strlen(text), fp);
    fclose(fp);
}

static void write_repeat(const char *path, size_t bytes) {
    char *buf = malloc(bytes);
    if (!buf) return;
    memset(buf, 'x', bytes);
    char dir[AFE_PATH_MAX];
    parent_of(path, dir, sizeof dir);
    mkdirs(dir);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        fwrite(buf, 1, bytes, fp);
        fclose(fp);
    }
    free(buf);
}

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void make_app(const char *path, const char *bundle_id, const char *name, const char *version) {
    char plist[AFE_PATH_MAX], bin[AFE_PATH_MAX], s[4096];
    snprintf(plist, sizeof plist, "%s/Contents/Info.plist", path);
    snprintf(s, sizeof s,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\"><dict>\n"
             "  <key>CFBundleIdentifier</key><string>%s</string>\n"
             "  <key>CFBundleName</key><string>%s</string>\n"
             "  <key>CFBundleDisplayName</key><string>%s</string>\n"
             "  <key>CFBundleExecutable</key><string>%s</string>\n"
             "  <key>CFBundleShortVersionString</key><string>%s</string>\n"
             "  <key>CFBundleVersion</key><string>%s</string>\n"
             "  <key>CFBundlePackageType</key><string>APPL</string>\n"
             "</dict></plist>\n",
             bundle_id, name, name, name, version, version);
    write_text(plist, s);
    snprintf(bin, sizeof bin, "%s/Contents/MacOS/%s", path, name);
    write_text(bin, "#!/bin/sh\nexit 0\n");
    chmod(bin, 0755);
}

static void make_app_plist_only(const char *path, const char *bundle_id, const char *name) {
    char plist[AFE_PATH_MAX], s[2048];
    snprintf(plist, sizeof plist, "%s/Contents/Info.plist", path);
    snprintf(s, sizeof s,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\"><dict>\n"
             "  <key>CFBundleIdentifier</key><string>%s</string>\n"
             "  <key>CFBundleName</key><string>%s</string>\n"
             "  <key>CFBundleDisplayName</key><string>%s</string>\n"
             "</dict></plist>\n",
             bundle_id, name, name);
    write_text(plist, s);
}

static void make_metadata(const char *container, const char *identifier, const char *team) {
    char path[AFE_PATH_MAX], s[2048];
    snprintf(path, sizeof path, "%s/.com.apple.containermanagerd.metadata.plist", container);
    snprintf(s, sizeof s,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\"><dict>\n"
             "  <key>MCMMetadataIdentifier</key><string>%s</string>\n"
             "  <key>MCMMetadataInfo</key><dict>\n"
             "    <key>Owners</key><string>[{\"teamIdentifier\":\"%s\","
             "\"signingIdentifier\":\"%s\"}]</string>\n"
             "  </dict>\n"
             "</dict></plist>\n",
             identifier, team, identifier);
    write_text(path, s);
}

static void make_launch_agent(const char *plist_path, const char *label, const char *program) {
    char s[4096];
    snprintf(s, sizeof s,
             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
             "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
             "<plist version=\"1.0\"><dict>\n"
             "  <key>Label</key><string>%s</string>\n"
             "  <key>ProgramArguments</key><array><string>%s</string></array>\n"
             "</dict></plist>\n",
             label, program);
    write_text(plist_path, s);
}

static void make_launch_agent_fields(const char *plist_path, const char *label,
                                     const char *program, const char *arg0) {
    char s[8192];
    int off = snprintf(s, sizeof s,
                       "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                       "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                       "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                       "<plist version=\"1.0\"><dict>\n"
                       "  <key>Label</key><string>%s</string>\n",
                       label);
    if (program && *program)
        off += snprintf(s + off, sizeof s - (size_t)off,
                        "  <key>Program</key><string>%s</string>\n", program);
    if (arg0 && *arg0)
        off += snprintf(s + off, sizeof s - (size_t)off,
                        "  <key>ProgramArguments</key><array><string>%s</string></array>\n",
                        arg0);
    snprintf(s + off, sizeof s - (size_t)off, "</dict></plist>\n");
    write_text(plist_path, s);
}

static bool copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    char dir[AFE_PATH_MAX];
    parent_of(dst, dir, sizeof dir);
    if (dir[0]) mkdirs(dir);
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, got, out) != got) {
            fclose(in);
            fclose(out);
            return false;
        }
    }
    fclose(in);
    bool ok = fclose(out) == 0;
    return ok;
}

static void bump_mtime(const char *path) {
    struct timespec ts[2];
    if (clock_gettime(CLOCK_REALTIME, &ts[0]) != 0) return;
    ts[1] = ts[0];
    ts[1].tv_sec += 5;
    (void)utimensat(AT_FDCWD, path, ts, 0);
}

typedef struct {
    char root[AFE_PATH_MAX];
    char home[AFE_PATH_MAX];
    char apps[AFE_PATH_MAX];
    char app[AFE_PATH_MAX];
    char log_path[AFE_PATH_MAX];
    char trash_dir[AFE_PATH_MAX];
} fixture;

static void join(char *out, size_t cap, const char *a, const char *b) {
    if (out == a) {
        size_t n = strlen(out);
        if (n + 1 < cap) snprintf(out + n, cap - n, "/%s", b);
        return;
    }
    snprintf(out, cap, "%s/%s", a, b);
}

static void fixture_setup(fixture *f, const char *root, const char *tag,
                          bool with_sibling, bool with_symlink) {
    memset(f, 0, sizeof *f);
    snprintf(f->root, sizeof f->root, "%s/%s", root, tag);
    join(f->home, sizeof f->home, f->root, "home");
    join(f->apps, sizeof f->apps, f->home, "Applications");
    join(f->app, sizeof f->app, f->apps, "Notes.app");
    join(f->log_path, sizeof f->log_path, f->root, "appclean.log");
    join(f->trash_dir, sizeof f->trash_dir, f->root, "fake-trash");
    mkdirs(f->apps);
    make_app(f->app, "com.acme.Notes", "Notes", "1.2.3");
    char helper[AFE_PATH_MAX], helper_plist[AFE_PATH_MAX], helper_bin[AFE_PATH_MAX];
    join(helper, sizeof helper, f->app, "Contents/XPCServices/NotesHelper.xpc");
    make_app(helper, "com.acme.Notes.helper", "NotesHelper", "1.0");
    (void)helper_plist;
    join(helper_bin, sizeof helper_bin, f->app, "Contents/Helpers/notes-agent");
    write_text(helper_bin, "#!/bin/sh\nexit 0\n");

    char path[AFE_PATH_MAX];
    join(path, sizeof path, f->apps, "Reader.app");
    make_app(path, "com.acme.Reader", "Reader", "2.0");
    if (with_sibling) {
        join(path, sizeof path, f->apps, "Notes Copy.app");
        make_app(path, "com.acme.Notes", "Notes Copy", "1.2.3");
    }

    mkdirs(f->home);
    snprintf(path, sizeof path, "%s/Library", f->home);
    mkdirs(path);
    snprintf(path, sizeof path, "%s/Library/Application Support/com.acme.Notes", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "notes.txt");
    write_text(path, "user notes data");
    snprintf(path, sizeof path, "%s/Library/Application Support/Acme/ReaderData", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "data.txt");
    write_text(path, "reader data");

    snprintf(path, sizeof path, "%s/Library/Caches/com.acme.Notes", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "cache.bin");
    write_repeat(path, 2048);

    snprintf(path, sizeof path, "%s/Library/Preferences/com.acme.Notes.plist", f->home);
    write_text(path, "prefs");
    char byhost[AFE_PATH_MAX], linkpath[AFE_PATH_MAX];
    snprintf(byhost, sizeof byhost, "%s/Library/Preferences/ByHost", f->home);
    mkdirs(byhost);
    join(linkpath, sizeof linkpath, byhost, "com.acme.Notes.ABC.plist");
    (void)link(path, linkpath);

    snprintf(path, sizeof path, "%s/Library/Saved Application State/com.acme.Notes.savedState", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "state.bin");
    write_text(path, "state");
    snprintf(path, sizeof path, "%s/Library/WebKit/com.acme.Notes", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "wk.bin");
    write_text(path, "webkit");
    snprintf(path, sizeof path, "%s/Library/HTTPStorages/com.acme.Notes", f->home);
    if (with_symlink) {
        char target[AFE_PATH_MAX];
        snprintf(target, sizeof target, "%s/Library/Application Support/com.acme.Notes", f->home);
        (void)symlink(target, path);
    } else {
        mkdirs(path);
        join(path, sizeof path, path, "http.bin");
        write_text(path, "http");
    }
    snprintf(path, sizeof path, "%s/Library/Logs/com.acme.Notes", f->home);
    if (with_symlink) {
        char outside[AFE_PATH_MAX];
        join(outside, sizeof outside, f->root, "outside");
        mkdirs(outside);
        (void)symlink(outside, path);
    } else {
        mkdirs(path);
        join(path, sizeof path, path, "run.log");
        write_text(path, "log");
    }
    snprintf(path, sizeof path, "%s/Library/Containers/com.acme.Notes", f->home);
    mkdirs(path);
    make_metadata(path, "com.acme.Notes", "TEAM123456");
    join(path, sizeof path, path, "container.bin");
    write_text(path, "container");
    snprintf(path, sizeof path, "%s/Library/Containers/com.acme.Notes.helper", f->home);
    mkdirs(path);
    make_metadata(path, "com.acme.Notes.helper", "TEAM123456");
    join(path, sizeof path, path, "helper.bin");
    write_text(path, "helper");
    snprintf(path, sizeof path, "%s/Library/Containers/com.other.App", f->home);
    mkdirs(path);
    make_metadata(path, "com.other.App", "OTHER12345");

    snprintf(path, sizeof path, "%s/Library/Group Containers/group.com.acme.Notes", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "shared.bin");
    write_text(path, "group");
    snprintf(path, sizeof path, "%s/Library/Application Scripts/com.acme.Notes", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "script.sh");
    write_text(path, "#!/bin/sh\n");

    char agent_program[AFE_PATH_MAX], agent_plist[AFE_PATH_MAX];
    join(agent_program, sizeof agent_program, f->app, "Contents/Helpers/notes-agent");
    snprintf(path, sizeof path, "%s/Library/LaunchAgents", f->home);
    mkdirs(path);
    join(agent_plist, sizeof agent_plist, path, "com.acme.Notes.agent.plist");
    make_launch_agent(agent_plist, "com.acme.Notes.agent", agent_program);
    char other_plist[AFE_PATH_MAX];
    join(other_plist, sizeof other_plist, path, "com.other.agent.plist");
    make_launch_agent(other_plist, "com.other.agent", "/usr/bin/true");

    snprintf(path, sizeof path, "%s/Documents/com.acme.Notes", f->home);
    mkdirs(path);
    snprintf(path, sizeof path, "%s/.ssh", f->home);
    mkdirs(path);
    join(path, sizeof path, path, "id_rsa");
    write_text(path, "secret");
}

/* ------------------------------------------------------------------ */
/* 假 ops                                                              */
/* ------------------------------------------------------------------ */

static struct {
    char trash_dir[AFE_PATH_MAX];
    char fail_substr[256];
    char bootout_fail_label[256];
    int trash_calls, bootout_calls, quit_calls;
    char events[256][512];
    int event_count;
    int running_count;
    bool includes_self;
    int quit_return;
    bool bootout_fail;
    int running_apps_count;
    bool running_apps_incomplete;
    char running_apps[64][AFE_PATH_MAX];
    char quit_touch[AFE_PATH_MAX];
} g;

static void reset_fake(const fixture *f) {
    memset(&g, 0, sizeof g);
    snprintf(g.trash_dir, sizeof g.trash_dir, "%s", f->trash_dir);
}

static void record_event(const char *fmt, ...) {
    if (g.event_count >= (int)(sizeof g.events / sizeof g.events[0])) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g.events[g.event_count++], sizeof g.events[0], fmt, ap);
    va_end(ap);
}

static bool fake_trash(const char *path, char *err, size_t cap) {
    g.trash_calls++;
    record_event("trash %s", path);
    if (g.fail_substr[0] && strstr(path, g.fail_substr)) {
        snprintf(err, cap, "模拟失败：%s", path);
        return false;
    }
    mkdirs(g.trash_dir);
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char dst[AFE_PATH_MAX];
    snprintf(dst, sizeof dst, "%s/%s", g.trash_dir, base);
    struct stat st;
    for (int n = 1; lstat(dst, &st) == 0 && n < 100; n++)
        snprintf(dst, sizeof dst, "%s/%s.%d", g.trash_dir, base, n);
    if (rename(path, dst) != 0) {
        snprintf(err, cap, "模拟移到废纸篓失败：%s", strerror(errno));
        return false;
    }
    return true;
}

static bool fake_bootout(const char *label, char *err, size_t cap) {
    g.bootout_calls++;
    record_event("bootout %s", label);
    if (g.bootout_fail && (!g.bootout_fail_label[0] || strstr(label, g.bootout_fail_label))) {
        snprintf(err, cap, "模拟 bootout 失败");
        return false;
    }
    return true;
}

static int fake_running(const char *path, int *pids, int cap, bool *includes_self) {
    (void)path;
    if (includes_self) *includes_self = g.includes_self;
    if (pids && cap > 0 && g.running_count > 0) pids[0] = 99999;
    return g.running_count;
}

static int fake_running_apps(char (**paths)[AFE_PATH_MAX], bool *incomplete) {
    if (paths) *paths = NULL;
    if (incomplete) *incomplete = g.running_apps_incomplete;
    if (g.running_apps_count <= 0) return 0;
    char (*out)[AFE_PATH_MAX] = calloc((size_t)g.running_apps_count, sizeof *out);
    if (!out) {
        if (incomplete) *incomplete = true;
        return 0;
    }
    for (int i = 0; i < g.running_apps_count; i++)
        snprintf(out[i], AFE_PATH_MAX, "%s", g.running_apps[i]);
    if (paths) *paths = out;
    else free(out);
    return g.running_apps_count;
}

static int fake_quit(const char *path, int wait_ms) {
    (void)path;
    (void)wait_ms;
    g.quit_calls++;
    record_event("quit");
    if (g.quit_touch[0]) {
        char marker[AFE_PATH_MAX];
        snprintf(marker, sizeof marker, "%s/preflight-change.txt", g.quit_touch);
        write_text(marker, "changed");
        bump_mtime(g.quit_touch);
    }
    return g.quit_return;
}

static void fixture_env(const fixture *f, afe_appclean_env *env) {
    memset(env, 0, sizeof *env);
    snprintf(env->home, sizeof env->home, "%s", f->home);
    snprintf(env->installed_roots, sizeof env->installed_roots, "%s", f->apps);
    snprintf(env->log_path, sizeof env->log_path, "%s", f->log_path);
    env->selftest = true;
    env->ops.trash = fake_trash;
    env->ops.bootout = fake_bootout;
    env->ops.running_pids = fake_running;
    env->ops.quit_running = fake_quit;
}

static int find_item_exact(const afe_appclean_result *r, const char *path) {
    for (int i = 0; i < r->count; i++)
        if (!strcmp(r->items[i].path, path)) return i;
    return -1;
}

static int item_rel(const afe_appclean_result *r, const fixture *f, const char *rel) {
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s/%s", f->home, rel);
    return find_item_exact(r, path);
}

static bool file_exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                char child[AFE_PATH_MAX];
                snprintf(child, sizeof child, "%s/%s", path, de->d_name);
                remove_tree(child);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void make_symlink_app(const char *link_path, const char *target_path,
                             const char *bundle_id, const char *name, const char *version) {
    make_app(target_path, bundle_id, name, version);
    char dir[AFE_PATH_MAX];
    parent_of(link_path, dir, sizeof dir);
    if (dir[0]) mkdirs(dir);
    symlink(target_path, link_path);
}

/* ------------------------------------------------------------------ */
/* 测试                                                                */
/* ------------------------------------------------------------------ */

static void test_path_protection(const char *root) {
    fixture f;
    fixture_setup(&f, root, "protect", false, false);
    char p[AFE_PATH_MAX];

    CHECK(afe_appclean_path_protected("/", f.home, false));
    CHECK(afe_appclean_path_protected("/System/Applications/Calculator.app", f.home, false));
    CHECK(afe_appclean_path_protected("/usr/bin/true", f.home, false));
    CHECK(afe_appclean_path_protected("/Applications", f.home, false));
    CHECK(!afe_appclean_path_protected("/Applications/Foo.app", f.home, false));
    CHECK(afe_appclean_path_protected("/Library", f.home, false));
    CHECK(afe_appclean_path_protected("/Library/LaunchAgents/foo.plist", f.home, false));
    CHECK(afe_appclean_path_protected("/Volumes", f.home, false));
    CHECK(afe_appclean_path_protected("/Volumes/Disk", f.home, false));
    CHECK(!afe_appclean_path_protected("/Volumes/Disk/Applications/Foo.app", f.home, false));
    CHECK(afe_appclean_path_protected("/Users", f.home, false));
    CHECK(!afe_appclean_path_protected("/Applications/Foo.app", f.home, true));
    CHECK(afe_appclean_path_protected("/Applications/.Trash/Foo.app", f.home, false));
    CHECK(afe_appclean_path_protected("/Applications/foo.app/Contents/com.apple.x", f.home, false));

    snprintf(p, sizeof p, "%s/Documents/com.acme.Notes", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    snprintf(p, sizeof p, "%s/.ssh/id_rsa", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    snprintf(p, sizeof p, "%s/Library/Keychains/login.keychain-db", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    snprintf(p, sizeof p, "%s/Library/Cookies/com.acme.Notes.binarycookies", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    snprintf(p, sizeof p, "%s/Library/Mobile Documents/com~apple~CloudDocs/Notes.app", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    snprintf(p, sizeof p, "%s/Library/CloudStorage/Provider/Notes.app", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(!afe_appclean_path_protected(p, f.home, true));
    CHECK(!afe_appclean_path_protected(p, f.home, false));
    snprintf(p, sizeof p, "%s/Library", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, false));
    snprintf(p, sizeof p, "%s/Applications", f.home);
    CHECK(afe_appclean_path_protected(p, f.home, false));
    snprintf(p, sizeof p, "%s/Library/Caches/escape", f.home);
    (void)symlink("/System/Library", p);
    CHECK(afe_appclean_path_protected(p, f.home, true));
    char linkhome[AFE_PATH_MAX], linkpath[AFE_PATH_MAX];
    snprintf(linkhome, sizeof linkhome, "%s/home-link", f.root);
    (void)symlink(f.home, linkhome);
    snprintf(linkpath, sizeof linkpath, "%s/Library/Caches/com.acme.Notes", linkhome);
    CHECK(!afe_appclean_path_protected(linkpath, linkhome, false));

    CHECK(afe_appclean_is_app_bundle_path("/Applications/Notes.app"));
    CHECK(afe_appclean_is_app_bundle_path("/Applications/Notes.APP/"));
    CHECK(!afe_appclean_is_app_bundle_path("/Applications/Notes"));
    CHECK(!afe_appclean_is_app_bundle_path("/Applications/.app"));
}

static void test_analyze_fixture(const char *root) {
    fixture f;
    fixture_setup(&f, root, "analyze", false, true);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(!r.app_rejected);
    CHECK(!strcmp(r.app.bundle_id, "com.acme.Notes"));
    CHECK(!strcmp(r.app.name, "Notes"));
    CHECK(!strcmp(r.app.version, "1.2.3"));
    CHECK(r.app.helper_count >= 1);
    CHECK(!strcmp(r.app.helpers[0].bundle_id, "com.acme.Notes.helper"));
    CHECK(r.dbg_installed_apps == 2);
    CHECK(r.elapsed_ms >= 0);
    CHECK(r.dbg_name_matches >= 1);
    CHECK(!r.incomplete);

    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    if (app >= 0) {
        CHECK(r.items[app].is_app);
        CHECK(r.items[app].confidence == AFE_APPCLEAN_CONF_DEFINITE);
        CHECK(r.items[app].selected);
        CHECK(!r.items[app].locked);
    }

    int caches = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(caches >= 0);
    if (caches >= 0) {
        CHECK(r.items[caches].confidence == AFE_APPCLEAN_CONF_HIGH);
        CHECK(r.items[caches].selected);
        CHECK(!r.items[caches].personal_data);
    }
    /* HTTPStorages 是指向 Application Support 的符号链接：跳过，不重复。 */
    CHECK(item_rel(&r, &f, "Library/HTTPStorages/com.acme.Notes") < 0);
    /* Logs 是指向沙盒外的符号链接：跳过，不得逃逸。 */
    CHECK(item_rel(&r, &f, "Library/Logs/com.acme.Notes") < 0);
    /* Preferences 与 ByHost 硬链接到同一个 inode：只留一条。 */
    int prefs = item_rel(&r, &f, "Library/Preferences/com.acme.Notes.plist");
    int byhost = item_rel(&r, &f, "Library/Preferences/ByHost/com.acme.Notes.ABC.plist");
    CHECK(prefs >= 0 && byhost < 0);
    if (prefs >= 0) {
        CHECK(r.items[prefs].confidence == AFE_APPCLEAN_CONF_HIGH);
        CHECK(r.items[prefs].personal_data);
        CHECK(!r.items[prefs].selected);
    }
    int support = item_rel(&r, &f, "Library/Application Support/com.acme.Notes");
    CHECK(support >= 0);
    if (support >= 0) {
        CHECK(r.items[support].confidence == AFE_APPCLEAN_CONF_HIGH);
        CHECK(r.items[support].personal_data);
        CHECK(!r.items[support].selected);
    }
    int vendor = item_rel(&r, &f, "Library/Application Support/Acme");
    CHECK(vendor >= 0);
    if (vendor >= 0) {
        CHECK(r.items[vendor].shared);
        CHECK(r.items[vendor].locked);
        CHECK(r.items[vendor].confidence == AFE_APPCLEAN_CONF_SHARED);
        CHECK(!r.items[vendor].selected);
    }
    int container = item_rel(&r, &f, "Library/Containers/com.acme.Notes");
    CHECK(container >= 0);
    if (container >= 0) {
        CHECK(r.items[container].confidence == AFE_APPCLEAN_CONF_DEFINITE);
        CHECK(r.items[container].personal_data);
        CHECK(!r.items[container].selected);
    }
    int helper_container = item_rel(&r, &f, "Library/Containers/com.acme.Notes.helper");
    CHECK(helper_container >= 0);
    if (helper_container >= 0)
        CHECK(r.items[helper_container].confidence == AFE_APPCLEAN_CONF_DEFINITE);
    int group = item_rel(&r, &f, "Library/Group Containers/group.com.acme.Notes");
    CHECK(group >= 0);
    if (group >= 0) {
        CHECK(r.items[group].shared);
        CHECK(r.items[group].locked);
        CHECK(r.items[group].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    int scripts = item_rel(&r, &f, "Library/Application Scripts/com.acme.Notes");
    CHECK(scripts >= 0);
    if (scripts >= 0) {
        CHECK(r.items[scripts].confidence == AFE_APPCLEAN_CONF_HIGH);
        CHECK(r.items[scripts].personal_data);
        CHECK(!r.items[scripts].selected);
    }
    int agent = item_rel(&r, &f, "Library/LaunchAgents/com.acme.Notes.agent.plist");
    CHECK(agent >= 0);
    if (agent >= 0) {
        CHECK(r.items[agent].confidence == AFE_APPCLEAN_CONF_DEFINITE);
        CHECK(r.items[agent].needs_bootout);
        CHECK(!strcmp(r.items[agent].launch_label, "com.acme.Notes.agent"));
        CHECK(r.items[agent].selected);
    }
    CHECK(item_rel(&r, &f, "Library/LaunchAgents/com.other.agent.plist") < 0);

    for (int i = 0; i < r.count; i++) {
        const afe_appclean_item *it = &r.items[i];
        CHECK(!strstr(it->path, "/Documents/"));
        CHECK(!strstr(it->path, "/.ssh/"));
        CHECK(!strstr(it->path, "com.other.App"));
        if (it->selected) {
            CHECK(!it->locked && !it->shared && !it->needs_admin);
            CHECK(it->confidence != AFE_APPCLEAN_CONF_SPECULATIVE);
            CHECK(!it->personal_data);
        }
    }
    CHECK(r.selected_count > 0 && r.selected_count < r.count);
    CHECK(r.shared_count >= 2);
    CHECK(r.locked_count >= 2);

    CHECK(afe_appclean_measure_sizes(&env, &r));
    uint64_t sum = 0;
    int sized = 0;
    for (int i = 0; i < r.count; i++) {
        CHECK(r.items[i].size_known);
        if (r.items[i].size_known) sized++;
        if (r.items[i].size_known && r.items[i].selected) sum += r.items[i].size;
    }
    CHECK(sized == r.count);
    CHECK(r.selected_bytes == sum);
    CHECK(app >= 0 && r.items[app].size > 0);
    int cache_path = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    if (cache_path >= 0) CHECK(r.items[cache_path].size >= 2048);

    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_shared_sibling(const char *root) {
    fixture f;
    fixture_setup(&f, root, "sibling", true, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.dbg_installed_apps == 3);
    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    if (app >= 0) CHECK(r.items[app].selected);
    int caches = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(caches >= 0);
    if (caches >= 0) {
        CHECK(r.items[caches].shared);
        CHECK(r.items[caches].locked);
        CHECK(r.items[caches].confidence == AFE_APPCLEAN_CONF_SHARED);
        CHECK(!r.items[caches].selected);
    }
    int support = item_rel(&r, &f, "Library/Application Support/com.acme.Notes");
    CHECK(support >= 0);
    if (support >= 0) CHECK(r.items[support].shared && r.items[support].locked);
    int agent = item_rel(&r, &f, "Library/LaunchAgents/com.acme.Notes.agent.plist");
    CHECK(agent >= 0);
    if (agent >= 0) CHECK(r.items[agent].shared && r.items[agent].locked);
    CHECK(r.selected_count == 1);   /* 只有用户明确选中的 .app 本体还能勾 */
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_shared_external_root(const char *root) {
    fixture f;
    fixture_setup(&f, root, "external-root", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char volume[AFE_PATH_MAX], copy_app[AFE_PATH_MAX];
    snprintf(volume, sizeof volume, "%s/volume", f.root);
    mkdirs(volume);
    join(copy_app, sizeof copy_app, volume, "Notes.app");
    make_app(copy_app, "com.acme.Notes", "Notes", "1.2.3");
    size_t used = strlen(env.installed_roots);
    snprintf(env.installed_roots + used, sizeof env.installed_roots - used, ":%s", volume);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.dbg_installed_apps == 3);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(r.items[cache].confidence == AFE_APPCLEAN_CONF_SHARED);
        CHECK(!r.items[cache].selected);
    }
    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    if (app >= 0) CHECK(r.items[app].selected);
    afe_appclean_result_free(&r);
    remove_tree(volume);
    remove_tree(f.root);
}

static void test_shared_volume_symlink(const char *root) {
    fixture f;
    fixture_setup(&f, root, "volume-symlink", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char volume[AFE_PATH_MAX], real_app[AFE_PATH_MAX], link_app[AFE_PATH_MAX];
    snprintf(volume, sizeof volume, "%s/volume-symlink", f.root);
    snprintf(real_app, sizeof real_app, "%s/real/Linked.app", f.root);
    mkdirs(volume);
    join(link_app, sizeof link_app, volume, "Linked.app");
    make_symlink_app(link_app, real_app, "com.acme.Notes", "Linked", "1.2.3");
    struct stat lst;
    if (lstat(link_app, &lst) != 0 || !S_ISLNK(lst.st_mode)) {
        CHECK(false);
        remove_tree(f.root);
        return;
    }
    size_t used = strlen(env.installed_roots);
    snprintf(env.installed_roots + used, sizeof env.installed_roots - used, ":%s", volume);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.dbg_installed_apps == 3);
    CHECK(!r.incomplete);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
    }
    int app = find_item_exact(&r, f.app);
    if (app >= 0) CHECK(r.items[app].selected);
    afe_appclean_result_free(&r);
    remove_tree(volume);

    char broken_volume[AFE_PATH_MAX], broken_link[AFE_PATH_MAX];
    snprintf(broken_volume, sizeof broken_volume, "%s/broken-volume", f.root);
    mkdirs(broken_volume);
    snprintf(broken_link, sizeof broken_link, "%s/Dangling.app", broken_volume);
    if (symlink("/nonexistent/afe-appclean-target.app", broken_link) != 0) {
        CHECK(false);
    } else {
        fixture_env(&f, &env);
        used = strlen(env.installed_roots);
        snprintf(env.installed_roots + used, sizeof env.installed_roots - used,
                 ":%s", broken_volume);
        afe_appclean_result broken;
        CHECK(afe_appclean_analyze(&env, f.app, &broken));
        CHECK(broken.incomplete);
        CHECK(broken.dbg_installed_apps == 2);
        int broken_cache = item_rel(&broken, &f, "Library/Caches/com.acme.Notes");
        CHECK(broken_cache >= 0);
        if (broken_cache >= 0) {
            CHECK(broken.items[broken_cache].shared);
            CHECK(broken.items[broken_cache].locked);
            CHECK(!broken.items[broken_cache].selected);
        }
        afe_appclean_result_free(&broken);
    }
    remove_tree(f.root);
}

static void test_byhost_full_ids(const char *root) {
    fixture f;
    fixture_setup(&f, root, "byhost", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char main_plist[AFE_PATH_MAX], editor_plist[AFE_PATH_MAX], helper_plist[AFE_PATH_MAX];
    snprintf(main_plist, sizeof main_plist,
             "%s/Library/Preferences/ByHost/com.acme.Notes.ABC.plist", f.home);
    unlink(main_plist);
    write_text(main_plist, "main");
    snprintf(editor_plist, sizeof editor_plist,
             "%s/Library/Preferences/ByHost/com.acme.Notes.Editor.ABC.plist", f.home);
    write_text(editor_plist, "editor");
    snprintf(helper_plist, sizeof helper_plist,
             "%s/Library/Preferences/ByHost/com.acme.Notes.helper.ABC.plist", f.home);
    write_text(helper_plist, "helper");
    char editor_app[AFE_PATH_MAX];
    join(editor_app, sizeof editor_app, f.apps, "Editor.app");
    make_app(editor_app, "com.acme.Notes.Editor", "Editor", "1.0");

    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int main_item = find_item_exact(&r, main_plist);
    CHECK(main_item >= 0);
    if (main_item >= 0) CHECK(!strcmp(r.items[main_item].matched_id, "com.acme.Notes"));
    int helper_item = find_item_exact(&r, helper_plist);
    CHECK(helper_item >= 0);
    if (helper_item >= 0)
        CHECK(!strcmp(r.items[helper_item].matched_id, "com.acme.Notes.helper"));
    CHECK(find_item_exact(&r, editor_plist) < 0);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_launch_agent_priority(const char *root) {
    fixture f;
    fixture_setup(&f, root, "agent-priority", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char agent_plist[AFE_PATH_MAX], program[AFE_PATH_MAX];
    snprintf(agent_plist, sizeof agent_plist,
             "%s/Library/LaunchAgents/com.acme.Notes.agent.plist", f.home);
    snprintf(program, sizeof program, "%s/Contents/Helpers/notes-agent", f.app);

    make_launch_agent_fields(agent_plist, "com.acme.Notes.agent", "/usr/bin/true", program);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int item = find_item_exact(&r, agent_plist);
    CHECK(item >= 0);
    if (item >= 0) {
        CHECK(r.items[item].shared);
        CHECK(r.items[item].locked);
        CHECK(!r.items[item].selected);
        CHECK(!r.items[item].needs_bootout);
        CHECK(r.items[item].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    afe_appclean_result_free(&r);

    make_launch_agent_fields(agent_plist, "com.acme.Notes.agent", program, "/usr/bin/true");
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    item = find_item_exact(&r, agent_plist);
    CHECK(item >= 0);
    if (item >= 0) {
        CHECK(!r.items[item].shared);
        CHECK(!r.items[item].locked);
        CHECK(r.items[item].needs_bootout);
        CHECK(r.items[item].selected);
        CHECK(r.items[item].confidence == AFE_APPCLEAN_CONF_DEFINITE);
        CHECK(strstr(r.items[item].launch_program, program) != NULL);
    }
    afe_appclean_result_free(&r);

    char editor[AFE_PATH_MAX], editor_bin[AFE_PATH_MAX];
    join(editor, sizeof editor, f.apps, "Editor.app");
    make_app(editor, "com.acme.Notes.Editor", "Editor", "1.0");
    snprintf(editor_bin, sizeof editor_bin, "%s/Contents/MacOS/Editor", editor);
    make_launch_agent_fields(agent_plist, "com.acme.Notes.agent", editor_bin, program);
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    item = find_item_exact(&r, agent_plist);
    CHECK(item >= 0);
    if (item >= 0) {
        CHECK(r.items[item].shared);
        CHECK(r.items[item].locked);
        CHECK(!r.items[item].selected);
        CHECK(!r.items[item].needs_bootout);
        CHECK(strstr(r.items[item].launch_program, "Editor.app") != NULL);
    }
    afe_appclean_result_free(&r);

    char label_plist[AFE_PATH_MAX];
    snprintf(label_plist, sizeof label_plist,
             "%s/Library/LaunchAgents/com.acme.Notes.labelonly.plist", f.home);
    make_launch_agent_fields(label_plist, "com.acme.Notes.labelonly", "/usr/bin/true", NULL);
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    item = find_item_exact(&r, label_plist);
    CHECK(item >= 0);
    if (item >= 0) {
        CHECK(r.items[item].shared);
        CHECK(r.items[item].locked);
        CHECK(!r.items[item].selected);
        CHECK(!r.items[item].needs_bootout);
        CHECK(r.items[item].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    afe_appclean_result_free(&r);

    char other_plist[AFE_PATH_MAX];
    snprintf(other_plist, sizeof other_plist,
             "%s/Library/LaunchAgents/com.acme.Notes.Editor.agent.plist", f.home);
    make_launch_agent_fields(other_plist, "com.acme.Notes.Editor.agent", "/usr/bin/true", NULL);
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(find_item_exact(&r, other_plist) < 0);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_large_installed_index(const char *root) {
    fixture f;
    fixture_setup(&f, root, "large-installed", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char volume[AFE_PATH_MAX], copy_app[AFE_PATH_MAX];
    snprintf(volume, sizeof volume, "%s/volume", f.root);
    mkdirs(volume);
    join(copy_app, sizeof copy_app, volume, "Notes.app");
    make_app_plist_only(copy_app, "com.acme.Notes", "Notes");
    size_t used = strlen(env.installed_roots);
    snprintf(env.installed_roots + used, sizeof env.installed_roots - used, ":%s", volume);
    for (int i = 0; i < 512; i++) {
        char app[AFE_PATH_MAX], bid[64];
        snprintf(app, sizeof app, "%s/Dummy%03d.app", f.apps, i);
        snprintf(bid, sizeof bid, "com.acme.Dummy%03d", i);
        make_app_plist_only(app, bid, "Dummy");
    }
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.dbg_installed_apps == 515);
    CHECK(!r.incomplete);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
        CHECK(r.items[cache].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    if (app >= 0) CHECK(r.items[app].selected);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_installed_helper_index(const char *root) {
    fixture f;
    fixture_setup(&f, root, "helper-index", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    for (int i = 0; i < 33; i++) {
        char helper[AFE_PATH_MAX], bid[256], container[AFE_PATH_MAX];
        snprintf(bid, sizeof bid, "com.acme.Notes.h%02d", i);
        snprintf(helper, sizeof helper, "%s/Contents/XPCServices/H%02d.xpc", f.app, i);
        make_app_plist_only(helper, bid, "H");
        snprintf(container, sizeof container, "%s/Library/Containers/%s", f.home, bid);
        mkdirs(container);
    }
    char big[AFE_PATH_MAX];
    join(big, sizeof big, f.apps, "BigHelper.app");
    make_app_plist_only(big, "com.acme.Other", "BigHelper");
    for (int i = 0; i < 33; i++) {
        char helper[AFE_PATH_MAX], bid[256];
        snprintf(bid, sizeof bid, "com.acme.Notes.h%02d", i);
        snprintf(helper, sizeof helper, "%s/Contents/XPCServices/H%02d.xpc", big, i);
        make_app_plist_only(helper, bid, "H");
    }
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(!r.incomplete);
    for (int i = 0; i < 33; i++) {
        char container[AFE_PATH_MAX];
        snprintf(container, sizeof container, "%s/Library/Containers/com.acme.Notes.h%02d",
                 f.home, i);
        int item = find_item_exact(&r, container);
        CHECK(item >= 0);
        if (item >= 0) {
            CHECK(r.items[item].shared);
            CHECK(r.items[item].locked);
            CHECK(!r.items[item].selected);
            CHECK(r.items[item].confidence == AFE_APPCLEAN_CONF_SHARED);
        }
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_installed_candidate_path_ref(const char *root) {
    fixture f;
    fixture_setup(&f, root, "path-ref", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char support[AFE_PATH_MAX], nested[AFE_PATH_MAX];
    snprintf(support, sizeof support,
             "%s/Library/Application Support/com.acme.Notes", f.home);
    snprintf(nested, sizeof nested, "%s/NestedTool.app", support);
    make_app_plist_only(nested, "com.acme.NestedTool", "NestedTool");
    size_t used = strlen(env.installed_roots);
    snprintf(env.installed_roots + used, sizeof env.installed_roots - used, ":%s", support);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.dbg_installed_apps == 3);
    int item = find_item_exact(&r, support);
    CHECK(item >= 0);
    if (item >= 0) {
        CHECK(r.items[item].shared);
        CHECK(r.items[item].locked);
        CHECK(r.items[item].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    if (app >= 0) CHECK(r.items[app].selected);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_running_apps_index(const char *root) {
    fixture f;
    fixture_setup(&f, root, "running-index", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    env.ops.running_apps = fake_running_apps;
    char rundir[AFE_PATH_MAX], copy_app[AFE_PATH_MAX];
    snprintf(rundir, sizeof rundir, "%s/running", f.root);
    mkdirs(rundir);
    snprintf(copy_app, sizeof copy_app, "%s/NotesRunning.app", rundir);
    make_app_plist_only(copy_app, "com.acme.Notes", "NotesRunning");
    for (int i = 0; i < 39; i++)
        snprintf(g.running_apps[i], AFE_PATH_MAX, "/nonexistent-runtime-%02d.app", i);
    snprintf(g.running_apps[39], AFE_PATH_MAX, "%s", copy_app);
    g.running_apps_count = 40;

    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(!r.incomplete);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
    }
    afe_appclean_result_free(&r);

    g.running_apps_count = 0;
    g.running_apps_incomplete = true;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.incomplete);
    cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
        CHECK(r.items[cache].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    afe_appclean_result_free(&r);

    setenv("AFE_APPCLEAN_HOME", f.home, 1);
    setenv("AFE_APPCLEAN_INSTALLED_ROOTS", f.apps, 1);
    afe_appclean_env isolated;
    afe_appclean_default_env(&isolated);
    CHECK(isolated.ops.running_apps == NULL);
    unsetenv("AFE_APPCLEAN_HOME");
    unsetenv("AFE_APPCLEAN_INSTALLED_ROOTS");
    remove_tree(f.root);
}

static void test_deep_nested_helpers(const char *root) {
    fixture f;
    fixture_setup(&f, root, "deep-helpers", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char framework[AFE_PATH_MAX], fw_plist[AFE_PATH_MAX], tool[AFE_PATH_MAX];
    char bundle[AFE_PATH_MAX], agent[AFE_PATH_MAX], xpc[AFE_PATH_MAX], container[AFE_PATH_MAX];
    snprintf(framework, sizeof framework,
             "%s/Contents/Frameworks/Deep.framework", f.app);
    snprintf(fw_plist, sizeof fw_plist, "%s/Versions/A/Resources/Info.plist", framework);
    mkdirs(framework);
    write_text(fw_plist,
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<plist version=\"1.0\"><dict>\n"
               "  <key>CFBundleIdentifier</key><string>com.acme.Tools.DeepFramework</string>\n"
               "  <key>CFBundleName</key><string>DeepFramework</string>\n"
               "</dict></plist>\n");
    snprintf(tool, sizeof tool, "%s/Versions/A/Helpers/DeepTool.app", framework);
    make_app_plist_only(tool, "com.acme.Tools.DeepTool", "DeepTool");
    snprintf(bundle, sizeof bundle, "%s/Contents/Helpers/Deep.bundle", tool);
    make_app_plist_only(bundle, "com.acme.Tools.DeepBundle", "DeepBundle");
    snprintf(agent, sizeof agent, "%s/Contents/Resources/DeepAgent.app", bundle);
    make_app_plist_only(agent, "com.acme.Tools.DeepAgent", "DeepAgent");
    snprintf(xpc, sizeof xpc, "%s/Contents/PlugIns/DeepX.xpc", agent);
    make_app_plist_only(xpc, "com.acme.Tools.DeepX", "DeepX");
    snprintf(container, sizeof container,
             "%s/Library/Containers/com.acme.Tools.DeepX", f.home);
    mkdirs(container);

    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(!r.incomplete);
    int deep = find_item_exact(&r, container);
    CHECK(deep >= 0);
    if (deep >= 0) {
        CHECK(!strcmp(r.items[deep].matched_id, "com.acme.Tools.DeepX"));
        CHECK(!r.items[deep].shared);
        CHECK(!r.items[deep].locked);
        CHECK(!r.items[deep].selected);
        CHECK(r.items[deep].confidence == AFE_APPCLEAN_CONF_HIGH);
    }
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(!r.items[cache].locked);
        CHECK(r.items[cache].selected);
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_helper_cycle(const char *root) {
    fixture f;
    fixture_setup(&f, root, "helper-cycle", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char app[AFE_PATH_MAX], slots[AFE_PATH_MAX], helper[AFE_PATH_MAX], helper_slots[AFE_PATH_MAX];
    snprintf(app, sizeof app, "%s/Cycle.app", f.root);
    mkdirs(app);
    make_app_plist_only(app, "com.acme.Cycle", "Cycle");
    snprintf(slots, sizeof slots, "%s/Contents/XPCServices", app);
    mkdirs(slots);
    snprintf(helper, sizeof helper, "%s/LoopHelper.xpc", slots);
    make_app_plist_only(helper, "com.acme.Cycle.loop", "LoopHelper");
    snprintf(helper_slots, sizeof helper_slots, "%s/Contents/XPCServices", helper);
    if (symlink(slots, helper_slots) != 0) {
        CHECK(false);
        remove_tree(f.root);
        return;
    }
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, app, &r));
    CHECK(!r.app.helpers_incomplete);
    CHECK(r.app.helper_count == 1);
    if (r.app.helper_count == 1)
        CHECK(!strcmp(r.app.helpers[0].bundle_id, "com.acme.Cycle.loop"));
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_alias_shared_helper(const char *root) {
    fixture f;
    fixture_setup(&f, root, "alias-shared-helper", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char owner[AFE_PATH_MAX], shared[AFE_PATH_MAX], plugins[AFE_PATH_MAX];
    join(owner, sizeof owner, f.apps, "AliasOwner.app");
    make_app_plist_only(owner, "com.acme.AliasOwner", "AliasOwner");
    snprintf(shared, sizeof shared, "%s/Contents/XPCServices/SharedHelper.xpc", owner);
    make_app_plist_only(shared, "com.acme.Notes", "SharedHelper");
    snprintf(plugins, sizeof plugins, "%s/Contents/PlugIns", owner);
    if (symlink("XPCServices/SharedHelper.xpc", plugins) != 0) {
        CHECK(false);
        remove_tree(f.root);
        return;
    }
    afe_appclean_result owner_r;
    CHECK(afe_appclean_analyze(&env, owner, &owner_r));
    CHECK(!owner_r.incomplete);
    CHECK(!owner_r.app.helpers_incomplete);
    CHECK(owner_r.app.helper_count == 1);
    if (owner_r.app.helper_count == 1)
        CHECK(!strcmp(owner_r.app.helpers[0].bundle_id, "com.acme.Notes"));
    afe_appclean_result_free(&owner_r);

    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(!r.incomplete);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
        CHECK(r.items[cache].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_framework_versions_permission(const char *root) {
    fixture f;
    fixture_setup(&f, root, "framework-perm", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char other[AFE_PATH_MAX], fw[AFE_PATH_MAX], fw_plist[AFE_PATH_MAX];
    char versions[AFE_PATH_MAX], helper[AFE_PATH_MAX];
    join(other, sizeof other, f.apps, "Other.app");
    make_app(other, "com.acme.Other", "Other", "1.0");
    snprintf(fw, sizeof fw, "%s/Contents/Frameworks/Fw.framework", other);
    snprintf(fw_plist, sizeof fw_plist, "%s/Resources/Info.plist", fw);
    write_text(fw_plist,
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<plist version=\"1.0\"><dict>\n"
               "  <key>CFBundleIdentifier</key><string>com.acme.Other.Framework</string>\n"
               "  <key>CFBundleName</key><string>Fw</string>\n"
               "</dict></plist>\n");
    snprintf(versions, sizeof versions, "%s/Versions", fw);
    snprintf(helper, sizeof helper, "%s/A/XPCServices/H.xpc", versions);
    make_app_plist_only(helper, "com.acme.Notes", "H");

    CHECK(chmod(versions, 0444) == 0);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(r.incomplete);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        sel[cache] = true;
        char summary[256], err[256];
        (void)afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(g.trash_calls == 0);
        CHECK(r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        char cache_path[AFE_PATH_MAX];
        snprintf(cache_path, sizeof cache_path,
                 "%s/Library/Caches/com.acme.Notes/cache.bin", f.home);
        CHECK(file_exists(cache_path));
        free(sel);
    }
    CHECK(chmod(versions, 0755) == 0);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_incomplete_index_conservative(const char *root) {
    {
        fixture f;
        fixture_setup(&f, root, "incomplete-invalid", false, false);
        reset_fake(&f);
        afe_appclean_env env;
        fixture_env(&f, &env);
        char broken[AFE_PATH_MAX];
        snprintf(broken, sizeof broken, "%s/Broken.app/Contents", f.apps);
        mkdirs(broken);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        CHECK(r.incomplete);
        CHECK(r.incomplete_reason[0] != 0);
        for (int i = 0; i < r.count; i++) {
            const afe_appclean_item *it = &r.items[i];
            if (it->is_app) continue;
            CHECK(it->shared && it->locked && !it->selected);
            CHECK(it->confidence == AFE_APPCLEAN_CONF_SHARED);
        }
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(cache >= 0);
        if (cache >= 0) {
            bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
            sel[cache] = true;
            char summary[256], err[256];
            (void)afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
            CHECK(g.trash_calls == 0);
            CHECK(r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
            char cache_path[AFE_PATH_MAX];
            snprintf(cache_path, sizeof cache_path,
                     "%s/Library/Caches/com.acme.Notes/cache.bin", f.home);
            CHECK(file_exists(cache_path));
            free(sel);
        }
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "incomplete-helpers", false, false);
        reset_fake(&f);
        afe_appclean_env env;
        fixture_env(&f, &env);
        char many[AFE_PATH_MAX];
        join(many, sizeof many, f.apps, "ManyHelper.app");
        make_app_plist_only(many, "com.acme.Many", "ManyHelper");
        for (int i = 0; i < 65; i++) {
            char helper[AFE_PATH_MAX], bid[256];
            snprintf(helper, sizeof helper, "%s/Contents/XPCServices/H%02d.xpc", many, i);
            snprintf(bid, sizeof bid, "com.acme.Many.h%02d", i);
            make_app_plist_only(helper, bid, "H");
        }
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        CHECK(r.incomplete);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(cache >= 0);
        if (cache >= 0) {
            CHECK(r.items[cache].shared);
            CHECK(r.items[cache].locked);
            CHECK(!r.items[cache].selected);
        }
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "incomplete-roots", false, false);
        reset_fake(&f);
        afe_appclean_env env;
        fixture_env(&f, &env);
        env.installed_roots[0] = 0;
        for (int i = 0; i < 17; i++) {
            size_t used = strlen(env.installed_roots);
            if (used > 0 && used + 1 < sizeof env.installed_roots)
                env.installed_roots[used++] = ':';
            snprintf(env.installed_roots + used, sizeof env.installed_roots - used, "%s", f.apps);
        }
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        CHECK(r.incomplete);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(cache >= 0);
        if (cache >= 0) {
            CHECK(r.items[cache].shared);
            CHECK(r.items[cache].locked);
            CHECK(!r.items[cache].selected);
        }
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
}

static void test_fifo_info_plist(const char *root) {
    fixture f;
    fixture_setup(&f, root, "fifo-plist", false, false);
    reset_fake(&f);
    char fifo_dir[AFE_PATH_MAX], fifo[AFE_PATH_MAX];
    snprintf(fifo_dir, sizeof fifo_dir, "%s/Fifo.app/Contents", f.apps);
    mkdirs(fifo_dir);
    snprintf(fifo, sizeof fifo, "%s/Fifo.app/Contents/Info.plist", f.apps);
    CHECK(mkfifo(fifo, 0600) == 0);
    afe_appclean_env env;
    fixture_env(&f, &env);
    alarm(5);
    afe_appclean_result r;
    bool ok = afe_appclean_analyze(&env, f.app, &r);
    alarm(0);
    CHECK(ok);
    CHECK(!r.app_rejected);
    CHECK(r.incomplete);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(cache >= 0);
    if (cache >= 0) {
        CHECK(r.items[cache].shared);
        CHECK(r.items[cache].locked);
        CHECK(!r.items[cache].selected);
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_intermediate_symlink(const char *root) {
    fixture f;
    fixture_setup(&f, root, "mid-symlink", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char caches[AFE_PATH_MAX], work[AFE_PATH_MAX], target[AFE_PATH_MAX], file[AFE_PATH_MAX];
    snprintf(caches, sizeof caches, "%s/Library/Caches", f.home);
    remove_tree(caches);
    snprintf(work, sizeof work, "%s/WorkData", f.home);
    snprintf(target, sizeof target, "%s/com.acme.Notes", work);
    mkdirs(target);
    snprintf(file, sizeof file, "%s/data.txt", target);
    write_text(file, "user data");
    CHECK(symlink(work, caches) == 0);
    char candidate[AFE_PATH_MAX];
    snprintf(candidate, sizeof candidate, "%s/com.acme.Notes", caches);
    CHECK(afe_appclean_path_protected(candidate, f.home, false));
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(find_item_exact(&r, candidate) < 0);
    CHECK(find_item_exact(&r, target) < 0);
    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    if (app >= 0) CHECK(r.items[app].selected);
    CHECK(file_exists(file));
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

#if defined(__APPLE__)
static void test_helper_entitlements(const char *root) {
    fixture f;
    fixture_setup(&f, root, "helper-entitlements", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char helper[AFE_PATH_MAX], exe[AFE_PATH_MAX], ents[AFE_PATH_MAX];
    snprintf(helper, sizeof helper, "%s/Contents/XPCServices/GroupHelper.xpc", f.app);
    make_app(helper, "com.acme.Notes.GroupHelper", "GroupHelper", "1.0");
    snprintf(exe, sizeof exe, "%s/Contents/MacOS/GroupHelper", helper);
    CHECK(copy_file("/usr/bin/true", exe));
    CHECK(chmod(exe, 0755) == 0);
    snprintf(ents, sizeof ents, "%s/helper-entitlements.plist", f.root);
    write_text(ents,
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
               "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
               "<plist version=\"1.0\"><dict>\n"
               "  <key>com.apple.security.application-groups</key>\n"
               "  <array><string>group.com.acme.shared</string></array>\n"
               "</dict></plist>\n");
    char cmd[AFE_PATH_MAX * 2];
    snprintf(cmd, sizeof cmd,
             "/usr/bin/codesign --force --sign - --entitlements '%s' '%s' >/dev/null 2>&1",
             ents, helper);
    int rc = system(cmd);
    CHECK(rc != -1 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0);
    char group[AFE_PATH_MAX];
    snprintf(group, sizeof group,
             "%s/Library/Group Containers/group.com.acme.shared", f.home);
    mkdirs(group);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    bool have_group = false;
    for (int i = 0; i < r.app.app_group_count; i++)
        if (!strcmp(r.app.app_groups[i], "group.com.acme.shared")) have_group = true;
    CHECK(have_group);
    int item = find_item_exact(&r, group);
    CHECK(item >= 0);
    if (item >= 0) {
        CHECK(r.items[item].shared);
        CHECK(r.items[item].locked);
        CHECK(r.items[item].confidence == AFE_APPCLEAN_CONF_SHARED);
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}
#endif

static void test_browser_detection(const char *root) {
    fixture f;
    fixture_setup(&f, root, "browser", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;

    char parcel_app[AFE_PATH_MAX], parcel_dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
    join(parcel_app, sizeof parcel_app, f.apps, "Parcel.app");
    make_app(parcel_app, "com.acme.Parcel", "Parcel", "1.0");
    snprintf(parcel_dir, sizeof parcel_dir,
             "%s/Library/Application Support/com.acme.Parcel", f.home);
    mkdirs(parcel_dir);
    join(file, sizeof file, parcel_dir, "prefs.txt");
    write_text(file, "user data");
    CHECK(afe_appclean_analyze(&env, parcel_app, &r));
    int parcel = find_item_exact(&r, parcel_dir);
    CHECK(parcel >= 0);
    if (parcel >= 0) {
        CHECK(r.items[parcel].confidence == AFE_APPCLEAN_CONF_HIGH);
        CHECK(r.items[parcel].personal_data);
        CHECK(!r.items[parcel].shared);
        CHECK(!r.items[parcel].locked);
    }
    afe_appclean_result_free(&r);

    char chrome_app[AFE_PATH_MAX], chrome_dir[AFE_PATH_MAX];
    join(chrome_app, sizeof chrome_app, f.apps, "Chrome.app");
    make_app(chrome_app, "com.google.Chrome", "Google Chrome", "1.0");
    snprintf(chrome_dir, sizeof chrome_dir,
             "%s/Library/Application Support/com.google.Chrome", f.home);
    mkdirs(chrome_dir);
    CHECK(afe_appclean_analyze(&env, chrome_app, &r));
    int chrome = find_item_exact(&r, chrome_dir);
    CHECK(chrome >= 0);
    if (chrome >= 0) {
        CHECK(r.items[chrome].confidence == AFE_APPCLEAN_CONF_SHARED);
        CHECK(r.items[chrome].shared);
        CHECK(r.items[chrome].locked);
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_resources_helper(const char *root) {
    fixture f;
    fixture_setup(&f, root, "resources-helper", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    char helper[AFE_PATH_MAX];
    snprintf(helper, sizeof helper, "%s/Contents/Resources/NotesMenu.app", f.app);
    make_app(helper, "com.acme.Notes.menu", "NotesMenu", "1.0");
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    bool found = false;
    for (int i = 0; i < r.app.helper_count; i++)
        if (!strcmp(r.app.helpers[i].bundle_id, "com.acme.Notes.menu") &&
            !strcmp(r.app.helpers[i].path, helper))
            found = true;
    CHECK(found);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_rejected_system_app(const char *root) {
    fixture f;
    fixture_setup(&f, root, "reject", false, false);
    char system_app[AFE_PATH_MAX];
    join(system_app, sizeof system_app, f.apps, "SystemThing.app");
    make_app(system_app, "com.apple.SystemThing", "SystemThing", "1.0");
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, system_app, &r));
    CHECK(r.app_rejected);
    CHECK(strstr(r.app_reject_reason, "系统应用") != NULL);
    CHECK(r.count == 0);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_rejected_boundaries(const char *root) {
    fixture f;
    fixture_setup(&f, root, "boundaries", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(!afe_appclean_analyze(&env, "/tmp/not-an-app", &r));
    CHECK(r.app_rejected);
    CHECK(strstr(r.app_reject_reason, "不是 .app") != NULL);
    afe_appclean_result_free(&r);

    char docs_app[AFE_PATH_MAX];
    snprintf(docs_app, sizeof docs_app, "%s/Documents/Evil.app", f.home);
    make_app(docs_app, "com.acme.Evil", "Evil", "1.0");
    CHECK(afe_appclean_analyze(&env, docs_app, &r));
    CHECK(r.app_rejected);
    CHECK(strstr(r.app_reject_reason, "受保护路径") != NULL);
    CHECK(r.count == 0);
    afe_appclean_result_free(&r);

    char icloud_app[AFE_PATH_MAX];
    snprintf(icloud_app, sizeof icloud_app,
             "%s/Library/Mobile Documents/com~apple~CloudDocs/Evil.app", f.home);
    make_app(icloud_app, "com.acme.CloudDrive", "Evil", "1.0");
    CHECK(afe_appclean_analyze(&env, icloud_app, &r));
    CHECK(r.app_rejected);
    CHECK(strstr(r.app_reject_reason, "受保护路径") != NULL);
    CHECK(r.count == 0);
    afe_appclean_result_free(&r);

    snprintf(icloud_app, sizeof icloud_app,
             "%s/Library/CloudStorage/Provider/Evil.app", f.home);
    make_app(icloud_app, "com.acme.CloudProvider", "Evil", "1.0");
    CHECK(afe_appclean_analyze(&env, icloud_app, &r));
    CHECK(r.app_rejected);
    CHECK(strstr(r.app_reject_reason, "受保护路径") != NULL);
    CHECK(r.count == 0);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static char *read_file(const char *path, size_t *len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    if (n < 0) { fclose(fp); return NULL; }
    rewind(fp);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, fp);
    buf[got] = 0;
    fclose(fp);
    if (len) *len = got;
    return buf;
}

static int event_index(const char *needle, int start) {
    for (int i = start; i < g.event_count; i++)
        if (strstr(g.events[i], needle)) return i;
    return -1;
}

static void build_selection(const afe_appclean_result *r, bool *sel, bool defaults) {
    for (int i = 0; i < r->count; i++) sel[i] = defaults ? r->items[i].selected : false;
}

static int prog_calls, prog_done, prog_total;

static void fake_progress(void *ctx, int done, int total) {
    (void)ctx;
    prog_calls++;
    prog_done = done;
    prog_total = total;
}

static void test_execute_happy(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-happy", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    prog_calls = prog_done = prog_total = 0;
    env.progress = fake_progress;
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(afe_appclean_measure_sizes(&env, &r));
    int app = find_item_exact(&r, f.app);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    int prefs = item_rel(&r, &f, "Library/Preferences/com.acme.Notes.plist");
    int support = item_rel(&r, &f, "Library/Application Support/com.acme.Notes");
    int agent = item_rel(&r, &f, "Library/LaunchAgents/com.acme.Notes.agent.plist");
    int vendor = item_rel(&r, &f, "Library/Application Support/Acme");
    int group = item_rel(&r, &f, "Library/Group Containers/group.com.acme.Notes");
    CHECK(app >= 0 && cache >= 0 && prefs >= 0 && support >= 0 && agent >= 0 && vendor >= 0 && group >= 0);
    int log_seed = open(f.log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(log_seed >= 0);
    if (log_seed >= 0) close(log_seed);
    CHECK(chmod(f.log_path, 0644) == 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (app >= 0) sel[app] = true;
    if (cache >= 0) sel[cache] = true;
    if (prefs >= 0) sel[prefs] = true;
    if (support >= 0) sel[support] = true;
    if (agent >= 0) sel[agent] = true;
    if (vendor >= 0) sel[vendor] = true;     /* 强制勾共享项：复核时必须跳过 */
    if (group >= 0) sel[group] = true;

    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(ok);
    CHECK(err[0] == 0);
    CHECK(strstr(summary, "已移到废纸篓") != NULL);
    CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(prefs >= 0 && r.items[prefs].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(support >= 0 && r.items[support].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(agent >= 0 && r.items[agent].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(vendor >= 0 && r.items[vendor].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(group >= 0 && r.items[group].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(g.trash_calls == 5);
    CHECK(g.bootout_calls == 1);
    CHECK(g.quit_calls == 0);
    CHECK(event_index("trash ", 0) == 0);
    CHECK(strstr(g.events[0], "Notes.app") != NULL);
    CHECK(prog_calls >= 2);
    CHECK(prog_total == 7);
    CHECK(prog_done == 7);
    int boot = event_index("bootout com.acme.Notes.agent", 0);
    int agent_trash = event_index("trash ", 0);
    while (agent_trash >= 0 && !strstr(g.events[agent_trash], "com.acme.Notes.agent.plist"))
        agent_trash = event_index("trash ", agent_trash + 1);
    CHECK(boot >= 0 && agent_trash >= 0 && boot < agent_trash);

    CHECK(!file_exists(f.app));
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(!file_exists(p));
    snprintf(p, sizeof p, "%s/Library/Application Support/com.acme.Notes", f.home);
    CHECK(!file_exists(p));
    snprintf(p, sizeof p, "%s/Library/Preferences/com.acme.Notes.plist", f.home);
    CHECK(!file_exists(p));
    snprintf(p, sizeof p, "%s/Library/LaunchAgents/com.acme.Notes.agent.plist", f.home);
    CHECK(!file_exists(p));
    snprintf(p, sizeof p, "%s/Library/Application Support/Acme", f.home);
    CHECK(file_exists(p));
    snprintf(p, sizeof p, "%s/Library/Group Containers/group.com.acme.Notes", f.home);
    CHECK(file_exists(p));

    size_t log_len = 0;
    char *log = read_file(f.log_path, &log_len);
    CHECK(log != NULL && log_len > 0);
    if (log) {
        CHECK(strstr(log, "\"event\":\"start\"") != NULL);
        CHECK(strstr(log, "\"action\":\"trash\"") != NULL);
        CHECK(strstr(log, "\"event\":\"plan\"") != NULL);
        CHECK(strstr(log, "\"event\":\"result\"") != NULL);
        CHECK(strstr(log, "\"event\":\"summary\"") != NULL);
        CHECK(strstr(log, "\"ok\":5") != NULL);
        CHECK(strstr(log, "\"skipped\":2") != NULL);
        CHECK(strstr(log, "com.acme.Notes.agent") != NULL);
        free(log);
    }
    struct stat lst;
    CHECK(stat(f.log_path, &lst) == 0 && (lst.st_mode & 0777) == 0600);
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_app_failure(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-appfail", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    int agent = item_rel(&r, &f, "Library/LaunchAgents/com.acme.Notes.agent.plist");
    CHECK(app >= 0 && cache >= 0 && agent >= 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (app >= 0) sel[app] = true;
    if (cache >= 0) sel[cache] = true;
    if (agent >= 0) sel[agent] = true;
    snprintf(g.fail_substr, sizeof g.fail_substr, "Notes.app");
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(!ok);
    CHECK(strstr(err, "模拟失败") != NULL);
    CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_FAILED);
    CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(agent >= 0 && r.items[agent].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(g.trash_calls == 1);
    CHECK(g.bootout_calls == 0);
    CHECK(file_exists(f.app));
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(file_exists(p));
    size_t log_len = 0;
    char *log = read_file(f.log_path, &log_len);
    CHECK(log != NULL);
    if (log) {
        CHECK(strstr(log, "\"ok\":0") != NULL);
        CHECK(strstr(log, "\"failed\":1") != NULL);
        CHECK(strstr(log, "\"skipped\":2") != NULL);
        free(log);
    }
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_partial_failure(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-partial", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    int logitem = item_rel(&r, &f, "Library/Logs/com.acme.Notes");
    CHECK(app >= 0 && cache >= 0 && logitem >= 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (app >= 0) sel[app] = true;
    if (cache >= 0) sel[cache] = true;
    if (logitem >= 0) sel[logitem] = true;
    snprintf(g.fail_substr, sizeof g.fail_substr, "Library/Caches/com.acme.Notes");
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(ok);
    CHECK(err[0] == 0);
    CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_FAILED);
    CHECK(logitem >= 0 && r.items[logitem].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(strstr(summary, "失败 1") != NULL);
    CHECK(g.trash_calls == 3);
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(file_exists(p));
    snprintf(p, sizeof p, "%s/Library/Logs/com.acme.Notes", f.home);
    CHECK(!file_exists(p));
    size_t log_len = 0;
    char *log = read_file(f.log_path, &log_len);
    CHECK(log != NULL);
    if (log) {
        CHECK(strstr(log, "\"status\":\"failed\"") != NULL);
        CHECK(strstr(log, "\"ok\":2") != NULL);
        CHECK(strstr(log, "\"failed\":1") != NULL);
        free(log);
    }
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_preflight_changes(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-preflight", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    CHECK(afe_appclean_measure_sizes(&env, &r));
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    int logitem = item_rel(&r, &f, "Library/Logs/com.acme.Notes");
    CHECK(cache >= 0 && logitem >= 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (cache >= 0) sel[cache] = true;
    if (logitem >= 0) sel[logitem] = true;

    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes/added.txt", f.home);
    write_text(p, "changed after analysis");
    snprintf(p, sizeof p, "%s/Library/Logs/com.acme.Notes", f.home);
    remove_tree(p);

    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(ok);
    CHECK(g.trash_calls == 0);
    CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(logitem >= 0 && r.items[logitem].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(strstr(summary, "跳过 2") != NULL);
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(file_exists(p));
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_log_failure(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-logfail", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    CHECK(app >= 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (app >= 0) sel[app] = true;
    char dir_as_log[AFE_PATH_MAX];
    snprintf(dir_as_log, sizeof dir_as_log, "%s/logdir", f.root);
    mkdirs(dir_as_log);
    snprintf(env.log_path, sizeof env.log_path, "%s", dir_as_log);
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(!ok);
    CHECK(strstr(err, "无法写入操作日志") != NULL);
    CHECK(g.trash_calls == 0);
    CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(file_exists(f.app));
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_identity_changed(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-idchange", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(app >= 0 && cache >= 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (app >= 0) sel[app] = true;
    if (cache >= 0) sel[cache] = true;

    char plist[AFE_PATH_MAX];
    snprintf(plist, sizeof plist, "%s/Contents/Info.plist", f.app);
    write_text(plist,
               "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
               "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
               "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
               "<plist version=\"1.0\"><dict>\n"
               "  <key>CFBundleIdentifier</key><string>com.acme.Other</string>\n"
               "  <key>CFBundleName</key><string>Notes</string>\n"
               "  <key>CFBundleExecutable</key><string>Notes</string>\n"
               "</dict></plist>\n");
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(!ok);
    CHECK(strstr(err, "应用身份已变化") != NULL);
    CHECK(g.trash_calls == 0);
    CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(file_exists(f.app));
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(file_exists(p));
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static int cancel_calls;
static int cancel_after;

static bool cancel_on_nth_call(void *ctx) {
    (void)ctx;
    cancel_calls++;
    return cancel_calls >= cancel_after;
}

static void test_measure_cancel_recursion(const char *root) {
    fixture f;
    fixture_setup(&f, root, "measure-cancel", false, false);
    reset_fake(&f);
    char tree[AFE_PATH_MAX];
    snprintf(tree, sizeof tree, "%s/tree/level1/level2/level3", f.root);
    mkdirs(tree);
    char file[AFE_PATH_MAX];
    snprintf(file, sizeof file, "%s/one.txt", tree);
    write_text(file, "one");
    snprintf(file, sizeof file, "%s/two.txt", tree);
    write_text(file, "two");
    afe_appclean_env env;
    fixture_env(&f, &env);
    env.cancelled = cancel_on_nth_call;
    cancel_calls = 0;
    cancel_after = 2;
    afe_appclean_result r;
    afe_appclean_result_init(&r);
    r.items = calloc(1, sizeof *r.items);
    r.cap = 1;
    r.count = 1;
    CHECK(r.items != NULL);
    if (r.items) {
        snprintf(r.items[0].path, sizeof r.items[0].path, "%s", tree);
        snprintf(r.items[0].realpath, sizeof r.items[0].realpath, "%s", tree);
        r.items[0].is_dir = true;
        r.items[0].confidence = AFE_APPCLEAN_CONF_HIGH;
        CHECK(!afe_appclean_measure_sizes(&env, &r));
        CHECK(cancel_calls >= 2);
        CHECK(!r.items[0].size_known);
    }
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_app_preflight_failure(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-app-preflight", false, false);
    reset_fake(&f);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    int agent = item_rel(&r, &f, "Library/LaunchAgents/com.acme.Notes.agent.plist");
    CHECK(app >= 0 && cache >= 0 && agent >= 0);
    if (app < 0 || cache < 0 || agent < 0) {
        afe_appclean_result_free(&r);
        remove_tree(f.root);
        return;
    }
    r.items[app].locked = true;
    bool *sel = calloc((size_t)r.count, sizeof *sel);
    build_selection(&r, sel, false);
    sel[app] = true;
    sel[cache] = true;
    sel[agent] = true;
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(!ok);
    CHECK(g.trash_calls == 0);
    CHECK(g.bootout_calls == 0);
    CHECK(r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(r.items[agent].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(file_exists(f.app));
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(file_exists(p));
    snprintf(p, sizeof p, "%s/Library/LaunchAgents/com.acme.Notes.agent.plist", f.home);
    CHECK(file_exists(p));
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_app_final_change(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-app-final", false, false);
    reset_fake(&f);
    g.running_count = 1;
    g.quit_return = 0;
    snprintf(g.quit_touch, sizeof g.quit_touch, "%s", f.app);
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
    CHECK(app >= 0 && cache >= 0);
    if (app < 0 || cache < 0) {
        afe_appclean_result_free(&r);
        remove_tree(f.root);
        return;
    }
    bool *sel = calloc((size_t)r.count, sizeof *sel);
    build_selection(&r, sel, false);
    sel[app] = true;
    sel[cache] = true;
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(!ok);
    CHECK(g.quit_calls == 1);
    CHECK(g.trash_calls == 0);
    CHECK(r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
    CHECK(strstr(r.items[cache].result_error, "应用本体未能移动") != NULL);
    CHECK(strstr(err, "应用本体") != NULL);
    CHECK(file_exists(f.app));
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
    CHECK(file_exists(p));
    size_t log_len = 0;
    char *log = read_file(f.log_path, &log_len);
    CHECK(log != NULL && log_len > 0);
    if (log) {
        CHECK(strstr(log, "\"event\":\"summary\"") != NULL);
        CHECK(strstr(log, "\"ok\":0") != NULL);
        CHECK(strstr(log, "应用本体未能移动") != NULL);
        free(log);
    }
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static void test_execute_running(const char *root) {
    {
        fixture f;
        fixture_setup(&f, root, "exec-run-ok", false, false);
        reset_fake(&f);
        g.running_count = 1;
        g.quit_return = 0;
        afe_appclean_env env;
        fixture_env(&f, &env);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        int app = find_item_exact(&r, f.app);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(app >= 0 && r.items[app].running);
        CHECK(cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (app >= 0) sel[app] = true;
        if (cache >= 0) sel[cache] = true;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(ok);
        CHECK(g.quit_calls == 1);
        int quit = event_index("quit", 0);
        int trash = event_index("trash ", 0);
        CHECK(quit >= 0 && trash >= 0 && quit < trash);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "exec-run-fail", false, false);
        reset_fake(&f);
        g.running_count = 1;
        g.quit_return = 1;
        afe_appclean_env env;
        fixture_env(&f, &env);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        int app = find_item_exact(&r, f.app);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(app >= 0 && cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (app >= 0) sel[app] = true;
        if (cache >= 0) sel[cache] = true;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(!ok);
        CHECK(strstr(err, "应用仍在运行") != NULL);
        CHECK(g.quit_calls == 1);
        CHECK(g.trash_calls == 0);
        CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "exec-run-cache-only", false, false);
        reset_fake(&f);
        g.running_count = 1;
        g.quit_return = 1;
        afe_appclean_env env;
        fixture_env(&f, &env);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (cache >= 0) sel[cache] = true;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(ok);
        CHECK(g.quit_calls == 0);
        CHECK(g.trash_calls == 1);
        CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_OK);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "exec-run-self", false, false);
        reset_fake(&f);
        g.includes_self = true;
        afe_appclean_env env;
        fixture_env(&f, &env);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        CHECK(r.running_self);
        int app = find_item_exact(&r, f.app);
        CHECK(app >= 0 && r.items[app].locked && !r.items[app].selected);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (app >= 0) sel[app] = true;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(!ok);
        CHECK(strstr(err, "当前程序正在运行") != NULL);
        CHECK(g.trash_calls == 0);
        CHECK(g.quit_calls == 0);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "exec-run-unknown", false, false);
        reset_fake(&f);
        g.running_count = -1;
        afe_appclean_env env;
        fixture_env(&f, &env);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        CHECK(r.running_count < 0);
        int app = find_item_exact(&r, f.app);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(app >= 0 && cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (app >= 0) sel[app] = true;
        if (cache >= 0) sel[cache] = true;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(!ok);
        CHECK(strstr(err, "无法确认应用运行状态") != NULL);
        CHECK(g.quit_calls == 0);
        CHECK(g.trash_calls == 0);
        CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "exec-run-unknown-cache", false, false);
        reset_fake(&f);
        g.running_count = -1;
        afe_appclean_env env;
        fixture_env(&f, &env);
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (cache >= 0) sel[cache] = true;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(ok);
        CHECK(g.quit_calls == 0);
        CHECK(g.trash_calls == 1);
        CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_OK);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
}

static void test_execute_bootout_failure(const char *root) {
    fixture f;
    fixture_setup(&f, root, "exec-bootout", false, false);
    reset_fake(&f);
    g.bootout_fail = true;
    afe_appclean_env env;
    fixture_env(&f, &env);
    afe_appclean_result r;
    CHECK(afe_appclean_analyze(&env, f.app, &r));
    int app = find_item_exact(&r, f.app);
    int agent = item_rel(&r, &f, "Library/LaunchAgents/com.acme.Notes.agent.plist");
    CHECK(app >= 0 && agent >= 0);
    bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
    build_selection(&r, sel, false);
    if (app >= 0) sel[app] = true;
    if (agent >= 0) sel[agent] = true;
    char summary[256], err[256];
    bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
    CHECK(ok);
    CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_OK);
    CHECK(agent >= 0 && r.items[agent].result_status == AFE_APPCLEAN_STATUS_FAILED);
    CHECK(agent >= 0 && strstr(r.items[agent].result_error, "无法注销 LaunchAgent") != NULL);
    CHECK(g.bootout_calls == 1);
    CHECK(g.trash_calls == 1);
    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/Library/LaunchAgents/com.acme.Notes.agent.plist", f.home);
    CHECK(file_exists(p));
    free(sel);
    afe_appclean_result_free(&r);
    remove_tree(f.root);
}

static int cancel_trash_calls;

static bool cancel_after_first_trash(void *ctx) {
    (void)ctx;
    return g.trash_calls >= cancel_trash_calls;
}

static void test_execute_cancel(const char *root) {
    {
        fixture f;
        fixture_setup(&f, root, "exec-cancel-before", false, false);
        reset_fake(&f);
        afe_appclean_env env;
        fixture_env(&f, &env);
        cancel_trash_calls = 0;
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        int app = find_item_exact(&r, f.app);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(app >= 0 && cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (app >= 0) sel[app] = true;
        if (cache >= 0) sel[cache] = true;
        env.cancelled = cancel_after_first_trash;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(!ok);
        CHECK(strstr(err, "已取消") != NULL);
        CHECK(g.trash_calls == 0);
        CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
    {
        fixture f;
        fixture_setup(&f, root, "exec-cancel-after", false, false);
        reset_fake(&f);
        afe_appclean_env env;
        fixture_env(&f, &env);
        cancel_trash_calls = 1;
        /* analyze 也要用未取消的 env，分析完后才挂取消回调 */
        afe_appclean_result r;
        CHECK(afe_appclean_analyze(&env, f.app, &r));
        int app = find_item_exact(&r, f.app);
        int cache = item_rel(&r, &f, "Library/Caches/com.acme.Notes");
        CHECK(app >= 0 && cache >= 0);
        bool *sel = calloc((size_t)(r.count > 0 ? r.count : 1), sizeof *sel);
        build_selection(&r, sel, false);
        if (app >= 0) sel[app] = true;
        if (cache >= 0) sel[cache] = true;
        env.cancelled = cancel_after_first_trash;
        char summary[256], err[256];
        bool ok = afe_appclean_execute(&env, &r, sel, summary, sizeof summary, err, sizeof err);
        CHECK(ok);
        CHECK(g.trash_calls == 1);
        CHECK(app >= 0 && r.items[app].result_status == AFE_APPCLEAN_STATUS_OK);
        CHECK(cache >= 0 && r.items[cache].result_status == AFE_APPCLEAN_STATUS_SKIPPED);
        CHECK(strstr(summary, "已取消") != NULL);
        char p[AFE_PATH_MAX];
        snprintf(p, sizeof p, "%s/Library/Caches/com.acme.Notes", f.home);
        CHECK(file_exists(p));
        free(sel);
        afe_appclean_result_free(&r);
        remove_tree(f.root);
    }
}

/* ------------------------------------------------------------------ */
/* Phase 0 只读探针：--scan <app> [--sizes]                           */
/* ------------------------------------------------------------------ */

static int scan_mode(int argc, char **argv) {
    const char *app = NULL;
    bool sizes = false;
    const char *home = NULL, *roots = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--scan") && i + 1 < argc) app = argv[++i];
        else if (!strcmp(argv[i], "--sizes")) sizes = true;
        else if (!strcmp(argv[i], "--home") && i + 1 < argc) home = argv[++i];
        else if (!strcmp(argv[i], "--roots") && i + 1 < argc) roots = argv[++i];
    }
    if (!app) {
        fprintf(stderr, "usage: %s --scan <app> [--sizes] [--home <dir>] [--roots <colon-list>]\n", argv[0]);
        return 2;
    }
    afe_appclean_env env;
    afe_appclean_default_env(&env);
    env.selftest = false;
    if (home) snprintf(env.home, sizeof env.home, "%s", home);
    if (roots) {
        snprintf(env.installed_roots, sizeof env.installed_roots, "%s", roots);
        env.ops.running_apps = NULL;
    }
    afe_appclean_result r;
    uint64_t t0 = now_ms();
    bool ok = afe_appclean_analyze(&env, app, &r);
    uint64_t analyze_ms = now_ms() - t0;
    printf("SCAN_MODE read_only\n");
    printf("APP %s\n", app);
    printf("ANALYZE_OK %d\n", ok ? 1 : 0);
    printf("ANALYZE_MS %llu\n", (unsigned long long)analyze_ms);
    if (r.app_rejected) {
        printf("REJECTED %d %s\n", r.app_rejected ? 1 : 0, r.app_reject_reason);
        afe_appclean_result_free(&r);
        return 1;
    }
    printf("APP_PATH %s\n", r.app.path);
    printf("BUNDLE_ID %s\n", r.app.bundle_id);
    printf("NAME %s\n", r.app.name);
    printf("VERSION %s\n", r.app.version);
    printf("SIGNING %s\n", r.app.signing_id[0] ? r.app.signing_id : "-");
    printf("TEAM %s\n", r.app.team_id[0] ? r.app.team_id : "-");
    printf("SANDBOX %d\n", r.app.sandboxed ? 1 : 0);
    printf("HELPERS %d\n", r.app.helper_count);
    printf("INSTALLED_APPS %d\n", r.dbg_installed_apps);
    printf("NAME_MATCHES %d\n", r.dbg_name_matches);
    printf("INCOMPLETE %d %s\n", r.incomplete ? 1 : 0, r.incomplete_reason);
    int definite = 0, high = 0, speculative = 0;
    for (int i = 0; i < r.count; i++) {
        if (r.items[i].confidence == AFE_APPCLEAN_CONF_DEFINITE) definite++;
        else if (r.items[i].confidence == AFE_APPCLEAN_CONF_HIGH) high++;
        else if (r.items[i].confidence == AFE_APPCLEAN_CONF_SPECULATIVE) speculative++;
    }
    printf("COUNTS total=%d definite=%d high=%d speculative=%d shared=%d locked=%d selected=%d\n",
           r.count, definite, high, speculative, r.shared_count,
           r.locked_count, r.selected_count);
    for (int i = 0; i < r.count; i++) {
        const afe_appclean_item *it = &r.items[i];
        char flags[256] = "";
        const char *sep = "";
#define ADDFLAG(name, cond) do { \
            if (cond) { \
                snprintf(flags + strlen(flags), sizeof flags - strlen(flags), "%s%s", sep, name); \
                sep = ","; \
            } \
        } while (0)
        ADDFLAG("selected", it->selected);
        ADDFLAG("personal", it->personal_data);
        ADDFLAG("shared", it->shared);
        ADDFLAG("locked", it->locked);
        ADDFLAG("admin", it->needs_admin);
        ADDFLAG("running", it->running);
        ADDFLAG("bootout", it->needs_bootout);
        ADDFLAG("app", it->is_app);
#undef ADDFLAG
        printf("ITEM conf=%s conf_n=%d flags=%s category=%s evidence=%s path=%s\n",
               afe_appclean_confidence_label(it->confidence), it->confidence,
               flags[0] ? flags : "-", it->category, it->evidence, it->path);
    }
    if (sizes && ok) {
        uint64_t t1 = now_ms();
        bool measured = afe_appclean_measure_sizes(&env, &r);
        uint64_t size_ms = now_ms() - t1;
        uint64_t total = 0;
        for (int i = 0; i < r.count; i++) total += r.items[i].size;
        printf("SIZES_OK %d\n", measured ? 1 : 0);
        printf("SIZE_MS %llu\n", (unsigned long long)size_ms);
        printf("TOTAL_BYTES %llu\n", (unsigned long long)total);
        printf("SELECTED_BYTES %llu\n", (unsigned long long)r.selected_bytes);
    }
    afe_appclean_result_free(&r);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "--scan")) return scan_mode(argc, argv);

    char tmpl[] = "/tmp/afe-appclean-test.XXXXXX";
    char *tmp = mkdtemp(tmpl);
    if (!tmp) {
        fprintf(stderr, "mkdtemp failed: %s\n", strerror(errno));
        return 1;
    }
    char root[AFE_PATH_MAX];
    if (!realpath(tmp, root)) snprintf(root, sizeof root, "%s", tmp);

    test_path_protection(root);
    test_analyze_fixture(root);
    test_shared_sibling(root);
    test_shared_external_root(root);
    test_shared_volume_symlink(root);
    test_byhost_full_ids(root);
    test_launch_agent_priority(root);
    test_large_installed_index(root);
    test_installed_helper_index(root);
    test_installed_candidate_path_ref(root);
    test_running_apps_index(root);
    test_deep_nested_helpers(root);
    test_helper_cycle(root);
    test_alias_shared_helper(root);
    test_framework_versions_permission(root);
    test_incomplete_index_conservative(root);
    test_fifo_info_plist(root);
    test_intermediate_symlink(root);
#if defined(__APPLE__)
    test_helper_entitlements(root);
#endif
    test_browser_detection(root);
    test_resources_helper(root);
    test_rejected_system_app(root);
    test_rejected_boundaries(root);
    test_execute_happy(root);
    test_execute_app_failure(root);
    test_execute_partial_failure(root);
    test_execute_preflight_changes(root);
    test_execute_log_failure(root);
    test_execute_identity_changed(root);
    test_measure_cancel_recursion(root);
    test_execute_app_preflight_failure(root);
    test_execute_app_final_change(root);
    test_execute_running(root);
    test_execute_bootout_failure(root);
    test_execute_cancel(root);

    remove_tree(root);
    printf("appclean tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
