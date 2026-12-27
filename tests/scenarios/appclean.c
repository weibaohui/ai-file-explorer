#include "internal.h"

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

bool selftest_appclean(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame,
                       const selftest_paths *paths) {
    if (strcmp(what, "appclean")) return false;
    (void)paths;
    static int stage, printed;
    static int app_i, cache_i, prefs_i, support_i, vendor_i, agent_i, group_i, container_i;
    static int counts_total, counts_selected, counts_shared, counts_locked, counts_definite, counts_high;
    static int default_app, default_cache, default_prefs, default_support, default_vendor;
    static int default_agent, default_group, default_container;
    static int toggle_prefs_on, toggle_prefs_off, toggle_vendor_stays_off;
    static int confirm_opened, exec_ok, exec_failed, exec_skipped;
    static int st_app, st_cache, st_logs, st_agent, st_vendor, st_support, st_prefs, st_group, st_container;

    if (frame == 5) {
        stage = 0;
        printed = 0;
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
        if (app && *app) afe_appclean_open(a, app);
    }

    if (stage == 0) {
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
            appclean_append_bytes(getenv("AFE_SELFTEST_APPCLEAN_MUTATE"), "changed-after-size");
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
