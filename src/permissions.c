/*
 * permissions.c —— 设置 →「权限」页的检测
 *
 * 六项权限只在这里探测，而且只在用户打开权限页、点「重新检测」时触发；不在启动时静默探测。
 * 探测可能在 macOS 上触发 TCC 授权弹窗，所以放到 afe_job_run 的后台任务里，结果回到界面线程。
 *
 * 状态判定：
 *   0                    已授权
 *   EACCES / EPERM       未授权
 *   ENOENT（无对象）      未检测到：没有可移除卷/网络卷，或文件夹不存在
 *   其他 errno           检测失败：单独一类，不误报成未授权
 *
 * 文件夹必须真正读一次目录项（afe_native_path_access_error 对目录用 opendir/readdir），
 * 因为 macOS 下 stat/open 成功不等同于能列目录。完全磁盘访问按存在性选一个受 FDA 保护的
 * 路径再探测；可移除卷/网络卷先枚举当前挂载卷，没有挂载的卷就显示「未检测到」。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *const k_perm_labels[AFE_PERM_COUNT] = {
    "完全磁盘访问", "桌面", "文稿", "下载", "可移除卷", "网络卷",
};

static const char *const k_status_labels[] = {
    "检测中", "已授权", "未授权", "未检测到", "检测失败",
};

static const char *const k_status_keys[] = {
    "unknown", "granted", "denied", "not_detected", "error",
};

const char *afe_perm_label(int kind) {
    return kind >= 0 && kind < AFE_PERM_COUNT ? k_perm_labels[kind] : "";
}

const char *afe_perm_status_label(afe_perm_status status) {
    return status >= AFE_PERM_UNKNOWN && status <= AFE_PERM_ERROR ? k_status_labels[status] : "";
}

const char *afe_perm_status_key(afe_perm_status status) {
    return status >= AFE_PERM_UNKNOWN && status <= AFE_PERM_ERROR ? k_status_keys[status] : "";
}

typedef struct {
    afe_app *a;
    bool injected;
    int errors[AFE_PERM_COUNT];      /* 自测注入的原始错误码 */
    int results[AFE_PERM_COUNT];
    int delay_ms;                    /* 自测：让旧任务晚点完成，便于验证取消和过期的结果 */
} perm_request;

/* 受完全磁盘访问保护的常见目录；按存在性挑第一个。没有存在的目录时返回 ENOENT（未检测到），
 * 不能拿一个不存在的路径做探测然后把它误报成未授权。 */
static const char *const k_fda_paths[] = {
    "Library/Safari",
    "Library/Mail",
    "Library/Messages",
    "Library/Contacts",
    "Library/Cookies",
    "Library/Calendars",
    "Library/Photos",
    "Library/Application Support/com.apple.TCC",
};

static int folder_probe(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return errno;
    if (!S_ISDIR(st.st_mode)) return ENOTDIR;
    return afe_disk_access_probe(path);
}

static int home_folder_probe(const char *name) {
    const char *home = getenv("HOME");
    if (!home || !*home) return ENOENT;
    char path[AFE_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/%s", home, name);
    if (n < 0 || (size_t)n >= sizeof path) return ENAMETOOLONG;
    return folder_probe(path);
}

int afe_permissions_fda_probe(void) {
    const char *home = getenv("HOME");
    if (!home || !*home) return ENOENT;
    int first_error = ENOENT;
    for (size_t i = 0; i < sizeof k_fda_paths / sizeof k_fda_paths[0]; i++) {
        char path[AFE_PATH_MAX];
        int n = snprintf(path, sizeof path, "%s/%s", home, k_fda_paths[i]);
        if (n < 0) return errno ? errno : EIO;
        if ((size_t)n >= sizeof path) return ENAMETOOLONG;
        struct stat st;
        int error = stat(path, &st) == 0 ? afe_disk_access_probe(path) : errno;
        if (error == 0) return 0;
        if (error == ENOENT) continue;                         /* 候选确实没有：继续看下一个 */
        if (first_error == ENOENT) first_error = error;
    }
    return first_error;
}

static int mounted_volume_probe(afe_native_volume_kind kind) {
    char paths[16][AFE_PATH_MAX];
    int count = afe_native_mounted_volumes(kind, paths, (int)(sizeof paths / sizeof paths[0]));
    if (count <= 0) return ENOENT;
    int denied = 0, missing = 0, other = 0;
    for (int i = 0; i < count; i++) {
        int error = afe_disk_access_probe(paths[i]);
        if (error == 0) return 0;
        if (error == EACCES || error == EPERM) {
            if (!denied) denied = error;
        } else if (error == ENOENT || error == ENOTDIR) {
            missing = 1;
        } else if (!other) {
            other = error;
        }
    }
    if (other) return other;
    if (denied) return denied;
    return missing ? ENOENT : EIO;
}

static void perm_work(afe_job *j) {
    perm_request *r = j->user;
    if (r->delay_ms > 0) usleep((useconds_t)r->delay_ms * 1000);
    if (afe_job_cancelled(j)) return;
    if (r->injected) {
        memcpy(r->results, r->errors, sizeof r->results);
        return;
    }
    r->results[AFE_PERM_FULL_DISK_ACCESS] = afe_permissions_fda_probe();
    if (afe_job_cancelled(j)) return;
    r->results[AFE_PERM_DESKTOP] = home_folder_probe("Desktop");
    r->results[AFE_PERM_DOCUMENTS] = home_folder_probe("Documents");
    r->results[AFE_PERM_DOWNLOADS] = home_folder_probe("Downloads");
    if (afe_job_cancelled(j)) return;
    r->results[AFE_PERM_REMOVABLE] = mounted_volume_probe(AFE_NATIVE_VOLUME_REMOVABLE);
    r->results[AFE_PERM_NETWORK] = mounted_volume_probe(AFE_NATIVE_VOLUME_NETWORK);
}

afe_perm_status afe_permissions_classify(int error) {
    if (error == 0) return AFE_PERM_GRANTED;
    if (error == EACCES || error == EPERM) return AFE_PERM_DENIED;
    if (error == ENOENT) return AFE_PERM_NOT_DETECTED;
    return AFE_PERM_ERROR;
}

static void probe_start_failed(afe_app *a) {
    for (int i = 0; i < AFE_PERM_COUNT; i++) {
        a->permissions.status[i] = AFE_PERM_ERROR;
        a->permissions.error[i] = EAGAIN;
    }
    a->permissions.job = NULL;
    afe_note(a, "无法启动权限检测任务", CUI_TONE_DANGER);
}

static void perm_done(afe_job *j) {
    perm_request *r = j->user;
    afe_app *a = r->a;
    if (a->test.enabled) a->test.perm_done_calls++;
    if (a->permissions.job == j) {
        a->permissions.job = NULL;
        if (afe_job_cancelled(j)) {
            for (int i = 0; i < AFE_PERM_COUNT; i++) {
                a->permissions.status[i] = AFE_PERM_ERROR;
                a->permissions.error[i] = ECANCELED;
            }
        } else {
            for (int i = 0; i < AFE_PERM_COUNT; i++) {
                a->permissions.error[i] = r->results[i];
                a->permissions.status[i] = afe_permissions_classify(r->results[i]);
            }
            a->permissions.runs++;
            if (a->test.enabled) a->test.perm_probe_runs++;
        }
    }
    free(r);
}

void afe_permissions_probe(afe_app *a) {
    if (!a || a->permissions.job) return;       /* 已经在检测：重复点击、重复触发都不再起一个任务 */
    for (int i = 0; i < AFE_PERM_COUNT; i++) {
        a->permissions.status[i] = AFE_PERM_UNKNOWN;
        a->permissions.error[i] = 0;
    }
    perm_request *r = calloc(1, sizeof *r);
    if (!r) { probe_start_failed(a); return; }
    r->a = a;
    if (a->test.enabled && a->test.perm_inject) {
        r->injected = true;
        memcpy(r->errors, a->test.perm_errors, sizeof r->errors);
    }
    if (a->test.enabled) r->delay_ms = a->test.perm_delay_ms;
    if (a->test.enabled && a->test.perm_fail_jobs > 0) {
        a->test.perm_fail_jobs--;
        free(r);
        probe_start_failed(a);
        return;
    }
    afe_job *job = afe_job_run(a, AFE_JOB_SCAN, perm_work, perm_done, r, "检测磁盘访问权限");
    if (!job) { free(r); probe_start_failed(a); return; }
    a->permissions.job = job;
    if (a->test.enabled) a->test.perm_probe_starts++;
}

bool afe_permissions_open_settings(afe_app *a, afe_perm_kind kind) {
    afe_native_privacy_pane pane = kind == AFE_PERM_FULL_DISK_ACCESS
        ? AFE_NATIVE_PRIVACY_ALL_FILES : AFE_NATIVE_PRIVACY_FILES_AND_FOLDERS;
    if (afe_native_open_privacy_pane(pane)) return true;
    afe_note(a, "无法打开系统设置", CUI_TONE_WARNING);
    return false;
}

void afe_permissions_release(afe_app *a) {
    if (a) afe_job_detach(&a->permissions.job);
}
