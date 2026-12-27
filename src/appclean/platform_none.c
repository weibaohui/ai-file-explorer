/* 非 macOS 平台：应用清理的只读分析仍可跑，签名和系统进程能力降级。 */
#include "internal.h"
#include <stdio.h>
#include <string.h>

bool afe_appclean_platform_read_bundle(const char *bundle_path, afe_appclean_bundle_info *out) {
    (void)bundle_path;
    if (out) memset(out, 0, sizeof *out);
    return false;
}

bool afe_appclean_platform_read_signature(const char *bundle_path, afe_appclean_bundle_info *out) {
    (void)bundle_path;
    if (out) memset(out, 0, sizeof *out);
    return false;
}

bool afe_appclean_platform_read_launch_agent(const char *plist_path, char *label, size_t label_cap,
                                             char *program, size_t program_cap) {
    (void)plist_path;
    if (label && label_cap) label[0] = 0;
    if (program && program_cap) program[0] = 0;
    return false;
}

bool afe_appclean_platform_read_container_metadata(const char *plist_path, char *identifier, size_t id_cap,
                                                   afe_appclean_container_owner *owners, int max_owners,
                                                   int *owner_count) {
    (void)plist_path;
    (void)owners;
    (void)max_owners;
    if (identifier && id_cap) identifier[0] = 0;
    if (owner_count) *owner_count = 0;
    return false;
}

int afe_appclean_platform_running_pids(const char *app_path, int *pids, int cap, bool *includes_self) {
    (void)app_path;
    (void)pids;
    (void)cap;
    if (includes_self) *includes_self = false;
    return 0;
}

int afe_appclean_platform_running_apps(char (**paths)[AFE_PATH_MAX], bool *incomplete) {
    if (paths) *paths = NULL;
    if (incomplete) *incomplete = false;
    return 0;
}

int afe_appclean_platform_quit_running(const char *app_path, int wait_ms) {
    (void)app_path;
    (void)wait_ms;
    return 0;
}

bool afe_appclean_platform_bootout(const char *label, char *err, size_t cap) {
    (void)label;
    if (err && cap) snprintf(err, cap, "当前平台不支持 launchctl");
    return false;
}

void afe_appclean_platform_ops(afe_appclean_ops *ops) {
    if (!ops) return;
    memset(ops, 0, sizeof *ops);
    ops->running_pids = afe_appclean_platform_running_pids;
    ops->running_apps = afe_appclean_platform_running_apps;
    ops->quit_running = afe_appclean_platform_quit_running;
    ops->bootout = afe_appclean_platform_bootout;
}
