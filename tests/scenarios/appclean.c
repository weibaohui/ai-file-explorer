#include "internal.h"

#include <limits.h>
#include <stdlib.h>

/* 应用关联清理：打开面板 → 后台分析/大小统计 → 默认勾选与勾选限制 →
 * 执行前改动一项触发复核跳过 → 移到沙盒废纸篓 → 转储结果给 selftest.sh 核对。 */

static int appclean_item_index(const afe_appclean_result *r, const char *needle) {
    for (int i = 0; i < r->count; i++)
        if (strstr(r->items[i].path, needle)) return i;
    return -1;
}

static void appclean_append_bytes(const char *path, const char *text) {
    if (!path || !*path) return;
    FILE *fp = fopen(path, "ab");
    if (!fp) return;
    fwrite(text, 1, strlen(text), fp);
    fclose(fp);
}

static bool appclean_has_dotdot(const char *path) {
    if (!path) return true;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/') p++;
        if (p - start == 2 && start[0] == '.' && start[1] == '.') return true;
    }
    return false;
}

static bool appclean_resolve_path(const char *path, char *out, size_t cap) {
    if (!path || path[0] != '/' || appclean_has_dotdot(path) || !out || cap == 0) return false;
    char real[PATH_MAX];
    if (realpath(path, real)) {
        snprintf(out, cap, "%s", real);
        return true;
    }
    char parent[PATH_MAX];
    snprintf(parent, sizeof parent, "%s", path);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return false;
    *slash = 0;
    const char *base = slash + 1;
    if (!*base || !strcmp(base, ".") || !strcmp(base, "..") || appclean_has_dotdot(parent))
        return false;
    char parent_real[PATH_MAX];
    if (!realpath(parent, parent_real)) return false;
    snprintf(out, cap, "%s/%s", parent_real, base);
    return true;
}

static bool appclean_path_within(const char *path, const char *root) {
    if (!path || !*path || !root || !*root) return false;
    size_t n = strlen(root);
    while (n > 1 && root[n - 1] == '/') n--;
    if (n == 1 && root[0] == '/') return path[0] == '/';
    return !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

static bool appclean_path_inside(const char *path, const char *root) {
    char path_real[PATH_MAX], root_real[PATH_MAX];
    if (!appclean_resolve_path(path, path_real, sizeof path_real) ||
        !appclean_resolve_path(root, root_real, sizeof root_real))
        return false;
    return appclean_path_within(path_real, root_real);
}

static bool appclean_sandbox_check(afe_app *a, const selftest_paths *paths,
                                   char *sandbox_out, size_t sandbox_cap) {
    if (!a || !paths || !paths->in || !paths->in_src) return false;
    const char *app = getenv("AFE_SELFTEST_APPCLEAN_APP");
    const char *mutate = getenv("AFE_SELFTEST_APPCLEAN_MUTATE");
    const char *home = getenv("AFE_APPCLEAN_HOME");
    const char *roots = getenv("AFE_APPCLEAN_INSTALLED_ROOTS");
    const char *log = getenv("AFE_APPCLEAN_LOG");
    const char *trash = getenv("AFE_TRASH_DIR");
    if (!app || !*app || !mutate || !*mutate || !home || !*home || !roots || !*roots ||
        !log || !*log || !trash || !*trash)
        return false;
    if (!appclean_path_inside(afe_active(a)->dir.path, paths->in)) return false;

    char in_real[PATH_MAX], roots_real[PATH_MAX], home_real[PATH_MAX];
    if (!appclean_resolve_path(paths->in, in_real, sizeof in_real)) return false;
    if (!appclean_resolve_path(roots, roots_real, sizeof roots_real) ||
        strcmp(in_real, roots_real) != 0)
        return false;
    if (!appclean_resolve_path(home, home_real, sizeof home_real)) return false;
    char parent[PATH_MAX];
    if (!afe_path_parent(in_real, parent, sizeof parent) || strcmp(parent, home_real) != 0)
        return false;
    char sandbox[PATH_MAX];
    if (!afe_path_parent(home_real, sandbox, sizeof sandbox) || strlen(sandbox) < 2)
        return false;
    if (!strcmp(sandbox, "/Users") || !strcmp(sandbox, "/Applications") ||
        !strcmp(sandbox, "/Library") || !strcmp(sandbox, "/System") ||
        !strcmp(sandbox, "/Volumes"))
        return false;
    const char *user_home = getenv("HOME");
    if (user_home && *user_home) {
        char user_home_real[PATH_MAX], user_parent[PATH_MAX];
        if (appclean_resolve_path(user_home, user_home_real, sizeof user_home_real)) {
            if (appclean_path_within(sandbox, user_home_real) ||
                (afe_path_parent(user_home_real, user_parent, sizeof user_parent) &&
                 !strcmp(sandbox, user_parent)))
                return false;
        }
    }
    if (!appclean_path_inside(app, in_real)) return false;
    if (!appclean_path_inside(mutate, sandbox)) return false;
    if (!appclean_path_inside(log, sandbox)) return false;
    if (!appclean_path_inside(trash, sandbox)) return false;
    if (sandbox_out && sandbox_cap) snprintf(sandbox_out, sandbox_cap, "%s", sandbox);
    return true;
}

static int release_stage;
static int release_checks;
static int release_printed;
static int release_cancel_printed;
static int release_cancel_started;
static int release_cancel_seen;
static int release_cancel_checks;
static volatile int release_block_started;
static volatile int release_block_cancelled;

static void release_block_work(afe_job *j) {
    __atomic_add_fetch(&release_block_started, 1, __ATOMIC_RELAXED);
    double start = afe_now_ms();
    while (afe_now_ms() - start < 4000.0) {
        if (!afe_job_pause_point(j)) {
            __atomic_add_fetch(&release_block_cancelled, 1, __ATOMIC_RELAXED);
            return;
        }
        usleep(2000);
    }
}

static void release_block_done(afe_job *j) {
    (void)j;
}

static bool selftest_appclean_release_cancel(cui_ctx *ui, afe_app *a, uint64_t frame,
                                             const selftest_paths *paths) {
    if (frame == 5) {
        release_cancel_printed = 0;
        release_cancel_started = 0;
        release_cancel_seen = 0;
        release_cancel_checks = 0;
        release_stage = 0;
        a->test.dump_after = 1000000;
        const char *app = getenv("AFE_SELFTEST_APPCLEAN_APP");
        char sandbox[PATH_MAX];
        if (app && *app && appclean_sandbox_check(a, paths, sandbox, sizeof sandbox)) {
            afe_appclean_open(a, app);
            release_stage = 1;
        } else {
            release_stage = 3;
            a->test.dump_after = frame + 2;
        }
    }
    if (release_stage == 1) {
        afe_appclean_state *s = &a->appclean;
        if (s->has_result && !s->analyzing && !a->jobs && s->result.selected_count > 0) {
            __atomic_store_n(&release_block_started, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&release_block_cancelled, 0, __ATOMIC_RELAXED);
            for (int i = 0; i < 4; i++)
                if (!afe_job_run(a, AFE_JOB_TRANSFER, release_block_work, release_block_done,
                                 NULL, "release blocker"))
                    break;
            for (int i = 0; i < 1000 &&
                            __atomic_load_n(&release_block_started, __ATOMIC_ACQUIRE) < 4; i++)
                usleep(1000);
            release_cancel_started = __atomic_load_n(&release_block_started, __ATOMIC_ACQUIRE);
            afe_appclean_confirm_trash(a);
            if (s->exec_job) {
                double t0 = afe_now_ms();
                afe_appclean_release(a);
                double elapsed = afe_now_ms() - t0;
                release_cancel_seen = __atomic_load_n(&release_block_cancelled, __ATOMIC_ACQUIRE);
                release_cancel_checks = release_cancel_started == 4 &&
                                        release_cancel_seen == 4 && elapsed < 1500.0;
                release_stage = 2;
                a->test.dump_after = frame + 2;
            } else {
                release_stage = 3;
                a->test.dump_after = frame + 2;
            }
        }
    }
    if ((release_stage == 2 || release_stage == 3) && a->test.dumped && !release_cancel_printed) {
        release_cancel_printed = 1;
        printf("SET appclean_release_cancel=%d|%d|%d\n",
               release_cancel_started, release_cancel_seen, release_cancel_checks);
    }
    cui_request_wakeup(ui, 0.02f);
    return true;
}

static bool selftest_appclean_release(cui_ctx *ui, afe_app *a, uint64_t frame,
                                      const selftest_paths *paths) {
    if (frame == 5) {
        release_stage = 0;
        release_checks = 0;
        release_printed = 0;
        a->test.dump_after = 1000000;
        const char *app = getenv("AFE_SELFTEST_APPCLEAN_APP");
        char sandbox[PATH_MAX];
        if (app && *app && appclean_sandbox_check(a, paths, sandbox, sizeof sandbox)) {
            const char *home = getenv("AFE_APPCLEAN_HOME");
            a->usage.meta.dirty = false;
            a->usage.view_meta.dirty = false;
            a->globalsearch.enabled = true;
            a->globalsearch.root_count = 1;
            snprintf(a->globalsearch.roots[0].path, sizeof a->globalsearch.roots[0].path,
                     "%s", home ? home : "");
            a->globalsearch.roots[0].available = true;
            a->globalsearch.roots[0].identity_changed = false;
            a->globalsearch.stat_events = 0;
            a->globalsearch.dirty_count = 0;
            afe_appclean_open(a, app);
            release_stage = 1;
        } else {
            release_stage = 3;
            a->test.dump_after = frame + 2;
        }
    }
    if (release_stage == 1) {
        afe_appclean_state *s = &a->appclean;
        if (s->has_result && !s->analyzing && !a->jobs && s->result.selected_count > 0) {
            afe_appclean_confirm_trash(a);
            afe_job *job = s->exec_job;
            bool finished = false;
            for (int i = 0; job && i < 5000; i++) {
                if (afe_job_state_of(job) == AFE_JOB_STATE_DONE) {
                    finished = true;
                    break;
                }
                nanosleep(&(struct timespec){0, 1000000}, NULL);
            }
            if (finished) {
                char old_settings[PATH_MAX];
                const char *settings_env = getenv("AFE_SETTINGS_FILE");
                snprintf(old_settings, sizeof old_settings, "%s", settings_env ? settings_env : "");
                setenv("AFE_SETTINGS_FILE", "/nonexistent-afe-appclean/settings.conf", 1);
                afe_appclean_release(a);
                if (old_settings[0]) setenv("AFE_SETTINGS_FILE", old_settings, 1);
                else unsetenv("AFE_SETTINGS_FILE");
                if (a->usage.meta.dirty && a->usage.view_meta.dirty &&
                    a->globalsearch.stat_events > 0)
                    release_checks = 1;
                a->globalsearch.enabled = false;
                a->globalsearch.root_count = 0;
                a->globalsearch.dirty_count = 0;
                a->globalsearch.stat_events = 0;
                release_stage = 2;
                a->test.dump_after = frame + 2;
            }
        }
    }
    if ((release_stage == 2 || release_stage == 3) && a->test.dumped && !release_printed) {
        release_printed = 1;
        printf("SET appclean_release=%d\n", release_checks);
    }
    cui_request_wakeup(ui, 0.02f);
    return true;
}

bool selftest_appclean(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame,
                       const selftest_paths *paths) {
    if (!strcmp(what, "appcleanreleasecancel"))
        return selftest_appclean_release_cancel(ui, a, frame, paths);
    if (!strcmp(what, "appcleanrelease")) return selftest_appclean_release(ui, a, frame, paths);
    if (strcmp(what, "appclean")) return false;
    static int stage, printed;
    static int app_i, cache_i, prefs_i, support_i, vendor_i, agent_i, group_i, container_i;
    static int counts_total, counts_selected, counts_shared, counts_locked, counts_definite, counts_high;
    static int default_app, default_cache, default_prefs, default_support, default_vendor;
    static int default_agent, default_group, default_container;
    static int toggle_prefs_on, toggle_prefs_off, toggle_vendor_stays_off;
    static int confirm_opened, exec_ok, exec_failed, exec_skipped;
    static int st_app, st_cache, st_logs, st_agent, st_vendor, st_support, st_prefs, st_group, st_container;
    static bool sandbox_ok;
    static char sandbox_root[PATH_MAX];

    if (frame == 5) {
        stage = 0;
        printed = 0;
        sandbox_ok = false;
        sandbox_root[0] = 0;
        app_i = cache_i = prefs_i = support_i = vendor_i = agent_i = group_i = container_i = -1;
        counts_total = counts_selected = counts_shared = counts_locked = 0;
        counts_definite = counts_high = 0;
        default_app = default_cache = default_prefs = default_support = default_vendor = 0;
        default_agent = default_group = default_container = 0;
        toggle_prefs_on = toggle_prefs_off = toggle_vendor_stays_off = 0;
        confirm_opened = exec_ok = exec_failed = exec_skipped = 0;
        st_app = st_cache = st_logs = st_agent = st_vendor = st_support = 0;
        st_prefs = st_group = st_container = 0;
        a->test.dump_after = 1000000;
        const char *app = getenv("AFE_SELFTEST_APPCLEAN_APP");
        sandbox_ok = appclean_sandbox_check(a, paths, sandbox_root, sizeof sandbox_root);
        if (sandbox_ok) afe_appclean_open(a, app);
    }

    if (stage == 0 && sandbox_ok) {
        afe_appclean_state *s = &a->appclean;
        if (s->has_result && !s->analyzing && !s->sizes_running && !a->jobs &&
            !s->result.app_rejected && s->dbg_size_done == s->result.count) {
            afe_appclean_result *r = &s->result;
            app_i = appclean_item_index(r, "CleanNotes.app");
            cache_i = appclean_item_index(r, "Library/Caches/com.acme.cleannotes");
            prefs_i = appclean_item_index(r, "Library/Preferences/com.acme.cleannotes.plist");
            support_i = appclean_item_index(r, "Library/Application Support/com.acme.cleannotes");
            vendor_i = appclean_item_index(r, "Library/Application Support/Acme");
            agent_i = appclean_item_index(r, "Library/LaunchAgents/com.acme.cleannotes.agent.plist");
            group_i = appclean_item_index(r, "Library/Group Containers/group.com.acme.cleannotes");
            container_i = appclean_item_index(r, "Library/Containers/com.acme.cleannotes");
            counts_total = r->count;
            counts_selected = r->selected_count;
            counts_shared = r->shared_count;
            counts_locked = r->locked_count;
            counts_definite = s->dbg_definite;
            counts_high = s->dbg_high;
            default_app = app_i >= 0 && r->items[app_i].selected;
            default_cache = cache_i >= 0 && r->items[cache_i].selected;
            default_prefs = prefs_i >= 0 && r->items[prefs_i].selected;
            default_support = support_i >= 0 && r->items[support_i].selected;
            default_vendor = vendor_i >= 0 && r->items[vendor_i].selected;
            default_agent = agent_i >= 0 && r->items[agent_i].selected;
            default_group = group_i >= 0 && r->items[group_i].selected;
            default_container = container_i >= 0 && r->items[container_i].selected;

            if (prefs_i >= 0) {
                afe_appclean_toggle(a, prefs_i);
                toggle_prefs_on = r->items[prefs_i].selected;
                afe_appclean_toggle(a, prefs_i);
                toggle_prefs_off = r->items[prefs_i].selected;
            }
            if (vendor_i >= 0) {
                afe_appclean_toggle(a, vendor_i);
                toggle_vendor_stays_off = !r->items[vendor_i].selected;
            }
            afe_appclean_request_trash(a);
            confirm_opened = s->confirm_open ? 1 : 0;
            const char *mutate = getenv("AFE_SELFTEST_APPCLEAN_MUTATE");
            if (sandbox_ok && mutate && *mutate &&
                appclean_path_inside(mutate, sandbox_root))
                appclean_append_bytes(mutate, "changed-after-size");
            afe_appclean_confirm_trash(a);
            stage = 1;
        }
    } else if (stage == 1) {
        afe_appclean_state *s = &a->appclean;
        if (s->has_exec_result && !s->executing && !s->exec_job && !a->jobs) {
            afe_appclean_result *r = &s->result;
            exec_ok = s->exec_ok;
            exec_failed = s->exec_failed;
            exec_skipped = s->exec_skipped;
            if (app_i >= 0) st_app = r->items[app_i].result_status;
            if (cache_i >= 0) st_cache = r->items[cache_i].result_status;
            if (agent_i >= 0) st_agent = r->items[agent_i].result_status;
            int logs_i = appclean_item_index(r, "Library/Logs/com.acme.cleannotes");
            if (logs_i >= 0) st_logs = r->items[logs_i].result_status;
            if (vendor_i >= 0) st_vendor = r->items[vendor_i].result_status;
            if (support_i >= 0) st_support = r->items[support_i].result_status;
            if (prefs_i >= 0) st_prefs = r->items[prefs_i].result_status;
            if (group_i >= 0) st_group = r->items[group_i].result_status;
            if (container_i >= 0) st_container = r->items[container_i].result_status;
            a->test.dump_after = frame + 3;
            stage = 2;
        }
    } else if (stage == 2) {
        if (a->test.dumped && !printed) {
            printed = 1;
            printf("SET appclean_counts=%d|%d|%d|%d|%d|%d\n",
                   counts_total, counts_selected, counts_shared, counts_locked,
                   counts_definite, counts_high);
            printf("SET appclean_defaults=%d|%d|%d|%d|%d|%d|%d|%d\n",
                   default_app, default_cache, default_prefs, default_support,
                   default_vendor, default_agent, default_group, default_container);
            printf("SET appclean_toggle=%d|%d|%d\n",
                   toggle_prefs_on, toggle_prefs_off, toggle_vendor_stays_off);
            printf("SET appclean_confirm=%d\n", confirm_opened);
            printf("SET appclean_exec=%d|%d|%d\n", exec_ok, exec_failed, exec_skipped);
            printf("SET appclean_status=%d|%d|%d|%d|%d|%d|%d|%d|%d\n",
                   st_app, st_cache, st_logs, st_agent, st_vendor, st_support,
                   st_prefs, st_group, st_container);
        }
    }

    cui_request_wakeup(ui, 0.02f);
    return true;
}
