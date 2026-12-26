#ifndef AFE_GLOBAL_SEARCH_H
#define AFE_GLOBAL_SEARCH_H

#include "base.h"
#include "global_index.h"
#include <cui/cui.h>
#include <pthread.h>

/* 全局文件名索引的界面/调度状态（global_search.c / ui_global_search.c）。
 * 索引核心在 index/；这里只做授权根目录、电源/空闲门限、watcher、后台任务和搜索。 */

#define AFE_INDEX_ROOTS_MAX     16
#define AFE_INDEX_EXCLUDES_MAX  32
#define AFE_INDEX_DIRTY_MAX     2048

enum { AFE_SEARCH_SCOPE_CURRENT = 0, AFE_SEARCH_SCOPE_INDEX = 1 };
enum {
    AFE_INDEX_JOB_NONE = 0,
    AFE_INDEX_JOB_BUILD,
    AFE_INDEX_JOB_LOAD,
    AFE_INDEX_JOB_INCREMENTAL
};

typedef struct {
    char path[AFE_PATH_MAX];
    char file[AFE_PATH_MAX];
    bool available;
    bool identity_changed;
    bool incomplete;
    bool loaded;
    double read_retry_ms;     /* 旧快照暂不可读，仅延后此根的自动维护 */
    uint64_t bytes;
    afe_index_meta meta;
} afe_index_root;

typedef struct {
    char path[AFE_PATH_MAX];
    int root;
    bool subtree;
    uint64_t seq;
} afe_index_dirty;

typedef struct {
    bool open;
    int scope;
    char query[AFE_NAME_MAX];
    bool query_pending;
    double query_due;
    int result_count;
    int selected;
    afe_index_result results[AFE_INDEX_RESULTS_MAX];

    bool enabled;
    bool auto_rebuild;
    int idle_sec;
    int stale_days;

    afe_index_root roots[AFE_INDEX_ROOTS_MAX];
    int root_count;
    char excludes[AFE_INDEX_EXCLUDES_MAX][AFE_PATH_MAX];
    int exclude_count;
    afe_index_db *db[AFE_INDEX_ROOTS_MAX];

    afe_job *job;
    int job_kind;
    int job_root;
    int job_next_root;
    uint32_t gen;
    bool manual;
    bool job_manual;
    bool cancelled;

    pthread_mutex_t save_lock;        /* 保存和 clear/remove_root/gen 失效串行化 */
    afe_index_dirty dirty[AFE_INDEX_DIRTY_MAX];
    int dirty_count;
    uint64_t dirty_gen;
    bool dirty_lost;
    uint64_t lost_gen;
    uint64_t build_lost_gen;
    uint64_t load_lost_gen;
    bool build_failed;
    bool rebuild_requested;
    bool watcher_failed;
    double watch_retry_at;
    bool need_rebuild;
    bool incomplete_pending;
    volatile int test_save_ready;     /* 自测：工作线程到保存点 */
    volatile int test_save_done;      /* 自测：工作线程完成保存 */

    int64_t last_input_ms;
    double next_auto_ms;
    double auto_hold_ms;
    int64_t last_progress_ms;

    uint64_t stat_events, stat_dropped, stat_updates, stat_rebuilds;
    uint64_t stat_build_ms, stat_incremental_ms, stat_query_ms, stat_load_ms;

    /* 自测观测 */
    int dbg_jobs, dbg_cancelled, dbg_queries, dbg_results;
    int dbg_done;                                      /* 自测：完成任务回调次数 */
    int dbg_watch_attempts;                            /* 自测：FSEvents 启动尝试次数 */
    int dbg_power_blocked, dbg_idle_blocked, dbg_corrupt;
    int dbg_root_slash, dbg_root_users, dbg_root_usersafe;
    cui_rect dbg_root_remove[AFE_INDEX_ROOTS_MAX];       /* 自测：根/排除行「移除」按钮上一帧的矩形 */
    cui_rect dbg_exclude_remove[AFE_INDEX_EXCLUDES_MAX];
    int dbg_uiquit_kept;                                 /* 自测：点第二行「移除」后留下的是第一个根 */
    int dbg_file_set;                                    /* 自测：关闭态启动时已算出索引文件路径 */
    int dbg_trunc_disk_ok;                               /* 自测：截断重启重建后磁盘头完整且有条目 */
    uint64_t dbg_trunc_disk_entries;
    int dbg_trunc_prep;                                  /* 自测：截断夹具已成功截到固定头 */
    int dbg_exclude_rebuild;                             /* 自测：关闭态移除排除项仍置重建请求 */
    int dbg_settings_fail;                               /* 自测：设置不可写时拒绝提交内存的位图 */
    int dbg_save_acted;                                  /* 自测：保存点操作已执行（1 成功，-1 失败） */
    int dbg_identity_ok;                                 /* 自测：身份变化根未阻塞健康根自动重建 */
    int dbg_restore_safe;                                /* 自测：恢复失败未覆盖旧内存/磁盘索引 */
    int dbg_disable_kept;                                /* 自测：关闭时保留下来的重建/丢事件标记位 */
    int dbg_release_disk;                                /* 自测：退出前两个根的磁盘不完整位图 */
    int dbg_release_pending;                             /* 自测：release 后 pending 已清 */
    int dbg_release_start;                               /* 自测：重启时两个根都从磁盘看到不完整 */
    int dbg_release_recovered;                           /* 自测：重启后两个根重建完成且可搜 */
    int dbg_init_incomplete;                             /* 自测：启动时从磁盘头读到的不完整根数 */
    int dbg_watchsave;                                   /* 自测：watcher 失败 + BUILD 保存后的状态位图 */
    int dbg_watchsave_restart;                           /* 自测：重启看到不完整并重建可搜 */
} afe_global_search;

void afe_global_search_init(afe_app *a);
void afe_global_search_release(afe_app *a);
void afe_global_search_tick(cui_ctx *ui, afe_app *a);
void afe_global_search_input(cui_ctx *ui, afe_app *a);

bool afe_global_search_enabled(const afe_app *a);
bool afe_global_search_set_enabled(afe_app *a, bool on);
bool afe_global_search_auto(const afe_app *a);
bool afe_global_search_set_auto(afe_app *a, bool on);
int  afe_global_search_idle_sec(const afe_app *a);
bool afe_global_search_set_idle_sec(afe_app *a, int sec);
int  afe_global_search_stale_days(const afe_app *a);
bool afe_global_search_set_stale_days(afe_app *a, int days);

bool afe_global_search_add_root(afe_app *a, const char *path);
bool afe_global_search_remove_root(afe_app *a, int index);
bool afe_global_search_add_exclude(afe_app *a, const char *path);
bool afe_global_search_remove_exclude(afe_app *a, int index);
bool afe_global_search_root_indexed(const afe_app *a, const char *path);

void afe_global_search_open(afe_app *a);
void afe_global_search_close(afe_app *a);
void afe_global_search_set_scope(afe_app *a, int scope);
void afe_global_search_set_query(afe_app *a, const char *q);
void afe_global_search_run(afe_app *a);
void afe_global_search_rebuild(afe_app *a);
void afe_global_search_cancel(afe_app *a);
bool afe_global_search_clear(afe_app *a);
void afe_global_search_open_result(afe_app *a, int index);

void afe_global_search_mark_lost(afe_app *a);
void afe_global_search_note_event(afe_app *a, const char *path, bool is_dir_event);

void afe_ui_global_search_dialog(cui_ctx *ui, afe_app *a);

#endif /* AFE_GLOBAL_SEARCH_H */
