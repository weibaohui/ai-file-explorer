#ifndef AFE_APPCLEAN_H
#define AFE_APPCLEAN_H

#include "../base.h"

#define AFE_APPCLEAN_MAX_GROUPS   32
#define AFE_APPCLEAN_MAX_HELPERS  64
#define AFE_APPCLEAN_MAX_ITEMS   512
#define AFE_APPCLEAN_INDEX_APPS  512
#define AFE_APPCLEAN_INDEX_HELPERS 32
#define AFE_APPCLEAN_INDEX_GROUPS 16

/* 关联证据四级：确定、高可信、推测、共享风险（默认锁定）。 */
enum {
    AFE_APPCLEAN_CONF_DEFINITE = 0,
    AFE_APPCLEAN_CONF_HIGH,
    AFE_APPCLEAN_CONF_SPECULATIVE,
    AFE_APPCLEAN_CONF_SHARED,
    AFE_APPCLEAN_CONF_COUNT
};

/* 单项执行结果。 */
enum {
    AFE_APPCLEAN_STATUS_PENDING = 0,
    AFE_APPCLEAN_STATUS_OK,
    AFE_APPCLEAN_STATUS_SKIPPED,
    AFE_APPCLEAN_STATUS_FAILED
};

typedef struct {
    char bundle_id[256];
    char name[AFE_NAME_MAX];
    char path[AFE_PATH_MAX];
    uint64_t dev, ino;
} afe_appclean_helper;

typedef struct {
    char path[AFE_PATH_MAX];          /* 规范化后的 .app 路径 */
    char name[AFE_NAME_MAX];          /* 本地化后的显示名 */
    char bundle_name[AFE_NAME_MAX];   /* CFBundleName */
    char bundle_id[256];
    char version[128];
    char executable[256];
    char package_type[64];
    char signing_id[256];
    char team_id[128];
    char application_identifier[256];
    char source[64];                  /* /Applications、~/Applications、/Volumes/…、其它 */
    bool sandboxed;
    bool adhoc;
    uint64_t dev, ino;
    afe_appclean_helper helpers[AFE_APPCLEAN_MAX_HELPERS];
    int helper_count;
    bool helpers_incomplete;
    char app_groups[AFE_APPCLEAN_MAX_GROUPS][256];
    int app_group_count;
    char keychain_groups[AFE_APPCLEAN_MAX_GROUPS][256];
    int keychain_group_count;
} afe_appclean_identity;

typedef struct {
    char path[AFE_PATH_MAX];
    char realpath[AFE_PATH_MAX];
    char name[AFE_NAME_MAX];
    char category[64];
    char evidence[96];
    char matched_id[256];             /* 命中的 bundle ID（共享引用检查用） */
    char launch_label[256];
    char launch_program[AFE_PATH_MAX];
    int confidence;
    bool is_dir, is_app;
    bool shared, personal_data, needs_admin, locked, selected;
    bool needs_bootout;
    bool running;
    bool size_known;
    uint64_t dev, ino, size;
    int64_t mtime_sec;
    long mtime_nsec;
    int result_status;
    char result_error[256];
} afe_appclean_item;

typedef struct {
    afe_appclean_identity app;
    afe_appclean_item *items;
    int count, cap;
    bool incomplete;
    char incomplete_reason[256];
    bool app_rejected;
    char app_reject_reason[256];
    bool running_self;
    int running_count;
    int shared_count;
    int locked_count;
    int selected_count;
    uint64_t selected_bytes;
    double elapsed_ms;
    int dbg_installed_apps;
    int dbg_name_matches;
} afe_appclean_result;

typedef struct {
    bool (*trash)(const char *path, char *err, size_t cap);
    bool (*bootout)(const char *label, char *err, size_t cap);
    int (*running_pids)(const char *app_path, int *pids, int cap, bool *includes_self);
    int (*running_apps)(char (**paths)[AFE_PATH_MAX], bool *incomplete);
    int (*quit_running)(const char *app_path, int wait_ms);
} afe_appclean_ops;

typedef struct {
    char home[AFE_PATH_MAX];
    char log_path[AFE_PATH_MAX];
    char installed_roots[AFE_PATH_MAX];   /* 冒号分隔的覆盖值；空串用默认位置 */
    bool selftest;
    afe_appclean_ops ops;
    bool (*cancelled)(void *ctx);
    void (*progress)(void *ctx, int done, int total);
    void *progress_ctx;
} afe_appclean_env;

typedef struct {
    bool open;
    bool analyzing;
    bool executing;
    bool confirm_open;
    bool has_result;
    bool has_exec_result;
    bool exec_cancelled;
    bool sizes_running;
    bool icon_loaded;
    char path[AFE_PATH_MAX];
    afe_job *job;
    afe_job *exec_job;
    afe_job *size_job;
    afe_job *icon_job;
    uintptr_t icon_tex;
    afe_appclean_result result;
    afe_appclean_env env;
    int exec_ok, exec_failed, exec_skipped;
    char exec_error[256];
    char exec_summary[256];
    int dbg_items, dbg_selected, dbg_shared, dbg_locked;
    int dbg_definite, dbg_high, dbg_speculative;
    int dbg_size_done;
} afe_appclean_state;

void afe_appclean_default_env(afe_appclean_env *env);
void afe_appclean_platform_ops(afe_appclean_ops *ops);
const char *afe_appclean_confidence_label(int confidence);
const char *afe_appclean_result_status_label(int status);

bool afe_appclean_is_app_bundle_path(const char *path);
bool afe_appclean_path_protected(const char *path, const char *home, bool selftest);
bool afe_appclean_parse_identity(const char *app_path, afe_appclean_identity *out);

void afe_appclean_result_init(afe_appclean_result *r);
void afe_appclean_result_free(afe_appclean_result *r);
bool afe_appclean_result_copy(const afe_appclean_result *src, afe_appclean_result *dst);
void afe_appclean_relock_incomplete(afe_appclean_result *r);
bool afe_appclean_analyze(const afe_appclean_env *env, const char *app_path, afe_appclean_result *out);
bool afe_appclean_measure_sizes(const afe_appclean_env *env, afe_appclean_result *r);
bool afe_appclean_execute(const afe_appclean_env *env, afe_appclean_result *work,
                          const bool *selected, char *summary, size_t summary_cap,
                          char *err, size_t err_cap);

void afe_appclean_init(afe_app *a);
void afe_appclean_release(afe_app *a);
void afe_appclean_open(afe_app *a, const char *app_path);
void afe_appclean_close(afe_app *a);
void afe_appclean_reanalyze(afe_app *a);
void afe_appclean_toggle(afe_app *a, int index);
void afe_appclean_request_trash(afe_app *a);
void afe_appclean_confirm_trash(afe_app *a);
void afe_appclean_cancel_job(afe_app *a);

struct cui_ctx;
void afe_ui_appclean_dialog(struct cui_ctx *ui, afe_app *a);

#endif /* AFE_APPCLEAN_H */
