/* 配置失败时重写最新快照。最多预约三次，避免磁盘不可写时一直唤醒界面。 */
#include "app.h"
#include "monotonic.h"

static const double delays[] = { 1000, 5000, 15000 };

void afe_save_result(afe_app *a, afe_save_kind kind, bool ok) {
    afe_save_retry *r = &a->saves[kind];
    if (ok) { *r = (afe_save_retry){0}; return; }
    if (!r->attempts) {
        static const char *messages[] = {"会话保存失败，将自动重试", "收藏夹保存失败，将自动重试", "设置保存失败，将自动重试"};
        afe_note(a, messages[kind], CUI_TONE_WARNING);
    }
    if (r->attempts < sizeof delays / sizeof delays[0]) {
        r->due = afe_now_ms() + delays[r->attempts++];
    } else {
        r->due = 0;
        afe_note(a, "仍有配置未能保存，请检查磁盘空间和目录权限", CUI_TONE_WARNING);
    }
}

void afe_save_tick(afe_app *a, bool exiting) {
    for (int i = 0; i < SAVE_COUNT; i++) {
        afe_save_retry *r = &a->saves[i];
        if (!r->attempts && !(i == SAVE_SESSION && a->browser.session_dirty)) continue;
        double now = afe_now_ms();
        if (exiting || !r->attempts || (r->due && r->due <= now)) {
            if (i == SAVE_SESSION) afe_session_flush(a);
            else if (i == SAVE_BOOKMARKS) afe_bookmarks_save(a);
            else afe_settings_retry(a);
        }
        if (!exiting && r->due && a->ui)
            cui_request_wakeup(a->ui, (float)((r->due - now) / 1000.0));
    }
}
