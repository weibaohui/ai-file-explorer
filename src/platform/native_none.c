/*
 * native_none.c —— 不是 macOS 的时候：这一层的原生助手还没有实现（接口在 native.h）
 *
 * native_mac.m 里那些「只有 AppKit 才办得了的事」，别的平台一件都还没接。这里先把
 * 技能回答进剪贴板这一件补上（skills/run.c 的 output=clipboard 用到它），同 ai_http_none.c
 * 的分文件模式：函数照常编进去，一调就返回失败，界面上报一句「复制不进剪贴板」，不会崩。
 * 技能想去剪贴板又不落盘的话，在这类平台上等于什么都没发生——明说，不装作成功了。
 */
#include "native.h"
#include "../quicklook.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char g_app_version[64];

int afe_native_fonts_installed(afe_native_font *out, int max) {
    (void)out;
    (void)max;
    return 0;
}

const char *afe_native_app_version(void) {
    if (g_app_version[0]) return g_app_version;
#ifdef AFE_VERSION
    snprintf(g_app_version, sizeof g_app_version, "%s", AFE_VERSION);
#endif
    if (!g_app_version[0]) snprintf(g_app_version, sizeof g_app_version, "dev");
    return g_app_version;
}

bool afe_native_clipboard_set(const char *text) {
    (void)text;
    return false;
}

bool afe_native_open_disk_access(void) {
    return false;
}

bool afe_native_open_privacy_pane(afe_native_privacy_pane pane) {
    (void)pane;
    return false;
}

int afe_native_mounted_volumes(afe_native_volume_kind kind, char out[][AFE_PATH_MAX], int max) {
    (void)kind;
    (void)out;
    (void)max;
    return 0;
}

bool afe_native_request_file_access(const char *path) {
    return afe_native_path_access_error(path) == 0;
}

int afe_native_path_access_error(const char *path) {
    if (!path || !*path) return EINVAL;
    return access(path, R_OK) == 0 ? 0 : errno;
}

/* 别的平台没有 IOPS：按接电源算（同 native_mac.m 查不到时的保守做法）*/
bool afe_native_on_power(void) { return true; }

bool afe_native_reduce_motion(void) { return false; }

/* 别的平台还没有接入系统输入状态：让调用方退回本应用记录的活动时间 */
double afe_native_system_idle_sec(void) { return -1; }

/* 原生快速预览面板（macOS 的 QLPreviewPanel）：别的平台没有，一调就返回失败——
 * afe_quicklook_toggle 看到不支持就走自绘面板（ui_quicklook.c），按键照旧归 afe_quicklook_keys */
bool afe_native_ql_supported(void) { return false; }
void afe_native_ql_open(void) {}
void afe_native_ql_close(void) {}
bool afe_native_ql_visible(void) { return false; }
int  afe_native_ql_index(void) { return -1; }
void afe_native_ql_set_index(int row) { (void)row; }
void afe_native_ql_reload(void) {}

bool afe_native_eject_volume(const char *path, char *err, size_t errcap) {
    (void)path;
    if (err && errcap) snprintf(err, errcap, "这个平台还不支持推出卷");
    return false;
}

/* 自测钩子的空实现（接口在 native.h，⌘H 场景用）：不是 macOS 就说不上身份，返回 -1 */
int afe_native_activation_policy(void) { return -1; }
void afe_native_test_status_show(void) {}
void afe_native_test_hide_app(void) {}
void afe_native_test_unhide_app(void) {}

/* 系统级的窗口调出和「打开文件夹」默认处理人：别的平台没有这件事（没有 LaunchServices，
 * 也没有系统发来的打开事件），明说做不了，不装作成功 */
void afe_native_show_window(void) {}
void afe_native_register_open_events(void) {}
bool afe_native_default_folder_app(void) { return false; }
bool afe_native_set_default_folder_app(bool ours) {
    (void)ours;
    return false;
}

bool afe_native_app_icon(const char *path, int px, afe_bitmap *out) {
    if (out) memset(out, 0, sizeof *out);
    (void)path;
    (void)px;
    return false;
}
