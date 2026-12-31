/*
 * test_hooks.h —— 自测用的故障注入点
 *
 * 生产代码里所有 AFE_SELFTEST / AFE_TEST_* / AFE_USAGE_TEST_* / AFE_INDEX_TEST_* /
 * AFE_THUMB_TEST_* 的读取和判断都集中在这里；业务代码只引用本头的枚举常量，不直接读环境变量。
 * 环境变量名和取值语义保持不变；原来由 AFE_SELFTEST 门控的注入点（ops、usage 故障点、
 * AI 收尾/撤销故障、appclean 路径保护、场景门控）仍由它门控。extensions、appclean bootout、
 * index、thumbnails、窗口尺寸和 AI 延迟注入不做场景门控，只由各自的环境变量控制。
 * 仅自测使用；release 构建也照常编译进来。
 */
#ifndef AFE_TEST_HOOKS_H
#define AFE_TEST_HOOKS_H

#include "base.h"

/* ---- 自测场景门控 ---- */
const char *afe_test_scenario(void);          /* AFE_SELFTEST；没设返回 NULL */
bool afe_test_scenario_active(void);          /* AFE_SELFTEST 设了（空串也算） */
bool afe_test_scenario_nonempty(void);        /* AFE_SELFTEST 非空 */
bool afe_test_migration_selftest(void);       /* AFE_SELFTEST 设了且 AFE_MIGRATION_SELFTEST 设了 */
bool afe_test_window_size(int min_width, int *width, int *height);  /* AFE_TEST_SIZE=WxH */
const char *afe_test_pick(void);              /* AFE_SELFTEST_PICK */
bool afe_test_folder_views_blocked(void);     /* AFE_SELFTEST 设了且没给 AFE_FOLDER_VIEWS_FILE */

/* ---- ops.c（原来由 AFE_SELFTEST 门控） ---- */
typedef enum {
    AFE_OPS_HOOK_RACE_TARGET = 0,
    AFE_OPS_HOOK_NO_RENAME_EXCL,
    AFE_OPS_HOOK_SWAP_SOURCE,
    AFE_OPS_HOOK_SWAP_TARGET,
    AFE_OPS_HOOK_SWAP_DIR,
    AFE_OPS_HOOK_RMDIR_FAIL_RESTORE,
    AFE_OPS_HOOK_RMDIR_SWAP_TEMP,
    AFE_OPS_HOOK_RACE_TARGET_PATH,
    AFE_OPS_HOOK_COUNT
} afe_ops_hook;
const char *afe_test_ops_wanted(afe_ops_hook hook);   /* 未开 AFE_SELFTEST 时返回 NULL */
bool afe_test_ops_matches(afe_ops_hook hook, const char *name);
bool afe_test_ops_no_excl(void);

/* ---- extensions.c（不按场景门控，按环境变量取值） ---- */
typedef enum {
    AFE_EXT_HOOK_RELEASE_API = 0,
    AFE_EXT_HOOK_STRICT_DIR_RENAME,
    AFE_EXT_HOOK_FAIL_RENAME,
    AFE_EXT_HOOK_READDIR_FAIL,
    AFE_EXT_HOOK_FAIL_RESTORE_PERM,
    AFE_EXT_HOOK_RESTORE_RACE,
    AFE_EXT_HOOK_BACKUP_MODE,
    AFE_EXT_HOOK_BACKUP,
    AFE_EXT_HOOK_NO_SWAP,
    AFE_EXT_HOOK_FAIL_ROLLBACK,
    AFE_EXT_HOOK_COUNT
} afe_ext_hook;
const char *afe_test_ext_env(afe_ext_hook hook);      /* 原样 getenv，不按场景门控 */
bool afe_test_ext_set(afe_ext_hook hook);

/* ---- usage（原来由 AFE_SELFTEST 门控） ---- */
typedef enum {
    AFE_USAGE_HOOK_DELTA_SAVED = 0,
    AFE_USAGE_HOOK_DELTA_BEFORE_COMPACT,
    AFE_USAGE_HOOK_DELTA_AFTER_COMPACT,
    AFE_USAGE_HOOK_SCAN_AFTER_FOLD,
    AFE_USAGE_HOOK_FULL_BEFORE_COMMIT,
    AFE_USAGE_HOOK_FULL_AFTER_COMMIT,
    AFE_USAGE_HOOK_TRUNCATE_FSYNC,
    AFE_USAGE_HOOK_COMPACT_WRITE,
    AFE_USAGE_HOOK_COMPACT_BEFORE_DELTA_REMOVE,
    AFE_USAGE_HOOK_DELTA_SYNC_PARENT,
    AFE_USAGE_HOOK_COUNT
} afe_usage_hook;
void afe_test_usage_crash(afe_usage_hook hook);
bool afe_test_usage_fail(afe_usage_hook hook);
void afe_test_usage_delta_limits(uint64_t *max_bytes, int *max_ops);

/* ---- ai（原来由 AFE_SELFTEST 门控） ---- */
typedef enum {
    AFE_UNDO_HOOK_START = 0,
    AFE_UNDO_HOOK_STEP,
    AFE_UNDO_HOOK_FINISH,
    AFE_UNDO_HOOK_COUNT
} afe_undo_hook;
bool afe_test_ai_final_save_fault(void);
bool afe_test_ai_undo_fault(afe_undo_hook hook);
int afe_test_ai_exec_delay_ms(void);

/* ---- appclean ---- */
bool afe_test_appclean_bootout(void);

/* ---- global_search / index ---- */
typedef enum {
    AFE_INDEX_HOOK_WATCH_FAIL = 0,
    AFE_INDEX_HOOK_HOLD_MS,
    AFE_INDEX_HOOK_SAVE_HOLD_MS,
    AFE_INDEX_HOOK_POSTSAVE_HOLD_MS,
    AFE_INDEX_HOOK_FAIL_RESTORE_REL,
    AFE_INDEX_HOOK_COUNT
} afe_index_hook;
const char *afe_test_index_env(afe_index_hook hook);

/* ---- thumbnails.c ---- */
const char *afe_test_thumb_hold_ms(void);

/* ---- watch.c 测试辅助（放在这里而不是公开的 browser.h） ---- */
void afe_watch_test_lost(afe_app *a);
void afe_watch_test_flood(afe_app *a, int count, bool unique);

#endif /* AFE_TEST_HOOKS_H */
