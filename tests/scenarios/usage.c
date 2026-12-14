#include "internal.h"

bool selftest_usage(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    if (strncmp(what, "usage", 5)) return false;
    bool panel = !strcmp(what, "usagepanel");
    bool manual = !strcmp(what, "usagemanual");
    if (frame == 5) {
        a->test.dump_after = 1000000;
        afe_settings_set(a, "usage.enabled", "1");
        if (manual) {
            /* 窗口故意设在两分钟以后：手动重新分析不该被窗口或刚发生的点击取消 */
            time_t t = time(NULL);
            struct tm lt;
            localtime_r(&t, &lt);
            int now = lt.tm_hour * 60 + lt.tm_min;
            int start = (now + 2) % (24 * 60), end = (start + 1) % (24 * 60);
            char win[16];
            snprintf(win, sizeof win, "%02d:%02d-%02d:%02d",
                     start / 60, start % 60, end / 60, end % 60);
            afe_settings_set(a, "usage.window", win);
        } else {
            afe_settings_set(a, "usage.window", "00:00-00:00");
        }
        afe_settings_set(a, "usage.stale_days", "7");
        if (panel) afe_usage_open(a);
        if (manual) {
            a->usage.dbg_scans = 0;
            afe_usage_reanalyze(a);
            afe_usage_tick(ui, a);
            a->usage.dbg_manual_cancel =
                a->usage.job && afe_job_cancelled(a->usage.job) ? 1 : 0;
        }
    }
    if (!a->test.dumped) {
        bool ready = a->usage.dbg_scans > 0 && !a->usage.job;
        if (panel) ready = ready && a->usage.view_state == 2 && a->usage.row_count > 0;
        if (ready && frame > 10) a->test.dump_after = frame + 2;
        if (a->usage.job || a->usage.view_state == 1) cui_request_wakeup(ui, 0.02f);
    }
    return true;
}
