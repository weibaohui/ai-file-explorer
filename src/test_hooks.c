/*
 * test_hooks.c —— 自测环境变量和故障注入点的集中实现
 */
#include "test_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* 场景门控                                                            */
/* ------------------------------------------------------------------ */

const char *afe_test_scenario(void) {
    return getenv("AFE_SELFTEST");
}

bool afe_test_scenario_active(void) {
    return getenv("AFE_SELFTEST") != NULL;
}

bool afe_test_scenario_nonempty(void) {
    const char *scenario = getenv("AFE_SELFTEST");
    return scenario && *scenario;
}

bool afe_test_migration_selftest(void) {
    return getenv("AFE_SELFTEST") != NULL && getenv("AFE_MIGRATION_SELFTEST") != NULL;
}

bool afe_test_window_size(int min_width, int *width, int *height) {
    const char *size = getenv("AFE_TEST_SIZE");
    int w, h;
    if (size && sscanf(size, "%dx%d", &w, &h) == 2 && w >= min_width && h >= 480) {
        if (width) *width = w;
        if (height) *height = h;
        return true;
    }
    return false;
}

const char *afe_test_pick(void) {
    return getenv("AFE_SELFTEST_PICK");
}

bool afe_test_folder_views_blocked(void) {
    return getenv("AFE_SELFTEST") != NULL && getenv("AFE_FOLDER_VIEWS_FILE") == NULL;
}

/* ------------------------------------------------------------------ */
/* ops.c                                                               */
/* ------------------------------------------------------------------ */

static const char *const ops_hook_env[AFE_OPS_HOOK_COUNT] = {
    [AFE_OPS_HOOK_RACE_TARGET] = "AFE_TEST_OPS_RACE_TARGET",
    [AFE_OPS_HOOK_NO_RENAME_EXCL] = "AFE_TEST_OPS_NO_RENAME_EXCL",
    [AFE_OPS_HOOK_SWAP_SOURCE] = "AFE_TEST_OPS_SWAP_SOURCE",
    [AFE_OPS_HOOK_SWAP_TARGET] = "AFE_TEST_OPS_SWAP_TARGET",
    [AFE_OPS_HOOK_SWAP_DIR] = "AFE_TEST_OPS_SWAP_DIR",
    [AFE_OPS_HOOK_RMDIR_FAIL_RESTORE] = "AFE_TEST_OPS_RMDIR_FAIL_RESTORE",
    [AFE_OPS_HOOK_RMDIR_SWAP_TEMP] = "AFE_TEST_OPS_RMDIR_SWAP_TEMP",
    [AFE_OPS_HOOK_RACE_TARGET_PATH] = "AFE_TEST_OPS_RACE_TARGET_PATH",
};

const char *afe_test_ops_wanted(afe_ops_hook hook) {
    if (hook < 0 || hook >= AFE_OPS_HOOK_COUNT || !getenv("AFE_SELFTEST")) return NULL;
    return getenv(ops_hook_env[hook]);
}

bool afe_test_ops_matches(afe_ops_hook hook, const char *name) {
    const char *want = afe_test_ops_wanted(hook);
    return want && name && !strcmp(want, name);
}

bool afe_test_ops_no_excl(void) {
    if (!getenv("AFE_SELFTEST")) return false;
    return getenv(ops_hook_env[AFE_OPS_HOOK_NO_RENAME_EXCL]) != NULL;
}

/* ------------------------------------------------------------------ */
/* extensions.c                                                        */
/* ------------------------------------------------------------------ */

static const char *const ext_hook_env[AFE_EXT_HOOK_COUNT] = {
    [AFE_EXT_HOOK_RELEASE_API] = "AFE_TEST_RELEASE_API",
    [AFE_EXT_HOOK_STRICT_DIR_RENAME] = "AFE_TEST_EXT_STRICT_DIR_RENAME",
    [AFE_EXT_HOOK_FAIL_RENAME] = "AFE_TEST_EXT_FAIL_RENAME",
    [AFE_EXT_HOOK_READDIR_FAIL] = "AFE_TEST_EXT_READDIR_FAIL",
    [AFE_EXT_HOOK_FAIL_RESTORE_PERM] = "AFE_TEST_EXT_FAIL_RESTORE_PERM",
    [AFE_EXT_HOOK_RESTORE_RACE] = "AFE_TEST_EXT_RESTORE_RACE",
    [AFE_EXT_HOOK_BACKUP_MODE] = "AFE_TEST_EXT_BACKUP_MODE",
    [AFE_EXT_HOOK_BACKUP] = "AFE_TEST_EXT_BACKUP",
    [AFE_EXT_HOOK_NO_SWAP] = "AFE_TEST_EXT_NO_SWAP",
    [AFE_EXT_HOOK_FAIL_ROLLBACK] = "AFE_TEST_EXT_FAIL_ROLLBACK",
};

const char *afe_test_ext_env(afe_ext_hook hook) {
    if (hook < 0 || hook >= AFE_EXT_HOOK_COUNT) return NULL;
    return getenv(ext_hook_env[hook]);
}

bool afe_test_ext_set(afe_ext_hook hook) {
    return afe_test_ext_env(hook) != NULL;
}

/* ------------------------------------------------------------------ */
/* usage                                                               */
/* ------------------------------------------------------------------ */

static const char *const usage_hook_points[AFE_USAGE_HOOK_COUNT] = {
    [AFE_USAGE_HOOK_DELTA_SAVED] = "delta-saved",
    [AFE_USAGE_HOOK_DELTA_BEFORE_COMPACT] = "delta-before-compact",
    [AFE_USAGE_HOOK_DELTA_AFTER_COMPACT] = "delta-after-compact",
    [AFE_USAGE_HOOK_SCAN_AFTER_FOLD] = "scan-after-fold",
    [AFE_USAGE_HOOK_FULL_BEFORE_COMMIT] = "full-before-commit",
    [AFE_USAGE_HOOK_FULL_AFTER_COMMIT] = "full-after-commit",
    [AFE_USAGE_HOOK_TRUNCATE_FSYNC] = "truncate-fsync",
    [AFE_USAGE_HOOK_COMPACT_WRITE] = "compact-write",
    [AFE_USAGE_HOOK_COMPACT_BEFORE_DELTA_REMOVE] = "compact-before-delta-remove",
    [AFE_USAGE_HOOK_DELTA_SYNC_PARENT] = "delta-sync-parent",
};

void afe_test_usage_crash(afe_usage_hook hook) {
    if (hook < 0 || hook >= AFE_USAGE_HOOK_COUNT) return;
    const char *scenario = getenv("AFE_SELFTEST");
    const char *want = getenv("AFE_USAGE_TEST_CRASH");
    if (scenario && *scenario && want && !strcmp(want, usage_hook_points[hook])) _exit(86);
}

bool afe_test_usage_fail(afe_usage_hook hook) {
    if (hook < 0 || hook >= AFE_USAGE_HOOK_COUNT) return false;
    const char *scenario = getenv("AFE_SELFTEST");
    const char *want = getenv("AFE_USAGE_TEST_FAIL");
    return scenario && *scenario && want && !strcmp(want, usage_hook_points[hook]);
}

void afe_test_usage_delta_limits(uint64_t *max_bytes, int *max_ops) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *bytes = getenv("AFE_USAGE_TEST_DELTA_MAX_BYTES");
    if (bytes && *bytes && max_bytes) {
        char *end = NULL;
        unsigned long long v = strtoull(bytes, &end, 10);
        if (end && *end == 0 && v > 0) *max_bytes = (uint64_t)v;
    }
    const char *ops = getenv("AFE_USAGE_TEST_DELTA_MAX_OPS");
    if (ops && atoi(ops) > 0 && max_ops) *max_ops = atoi(ops);
}

/* ------------------------------------------------------------------ */
/* ai                                                                  */
/* ------------------------------------------------------------------ */

bool afe_test_ai_final_save_fault(void) {
    return getenv("AFE_SELFTEST") != NULL && getenv("AFE_TEST_AI_FAIL_FINAL_SAVE") != NULL;
}

static const char *const undo_hook_stages[AFE_UNDO_HOOK_COUNT] = {
    [AFE_UNDO_HOOK_START] = "start",
    [AFE_UNDO_HOOK_STEP] = "step",
    [AFE_UNDO_HOOK_FINISH] = "finish",
};

bool afe_test_ai_undo_fault(afe_undo_hook hook) {
    if (hook < 0 || hook >= AFE_UNDO_HOOK_COUNT) return false;
    const char *fault = getenv("AFE_SELFTEST") ? getenv("AFE_TEST_UNDO_FAIL") : NULL;
    return fault && !strcmp(fault, undo_hook_stages[hook]);
}

int afe_test_ai_exec_delay_ms(void) {
    const char *delay = getenv("AFE_TEST_AI_EXEC_DELAY");
    return delay ? atoi(delay) : 0;
}

/* ------------------------------------------------------------------ */
/* appclean / index / thumb                                            */
/* ------------------------------------------------------------------ */

bool afe_test_appclean_bootout(void) {
    return getenv("AFE_TEST_APPCLEAN_BOOTOUT") != NULL;
}

static const char *const index_hook_env[AFE_INDEX_HOOK_COUNT] = {
    [AFE_INDEX_HOOK_WATCH_FAIL] = "AFE_INDEX_TEST_WATCH_FAIL",
    [AFE_INDEX_HOOK_HOLD_MS] = "AFE_INDEX_TEST_HOLD_MS",
    [AFE_INDEX_HOOK_SAVE_HOLD_MS] = "AFE_INDEX_TEST_SAVE_HOLD_MS",
    [AFE_INDEX_HOOK_POSTSAVE_HOLD_MS] = "AFE_INDEX_TEST_POSTSAVE_HOLD_MS",
    [AFE_INDEX_HOOK_FAIL_RESTORE_REL] = "AFE_INDEX_TEST_FAIL_RESTORE_REL",
};

const char *afe_test_index_env(afe_index_hook hook) {
    if (hook < 0 || hook >= AFE_INDEX_HOOK_COUNT) return NULL;
    return getenv(index_hook_env[hook]);
}

const char *afe_test_thumb_hold_ms(void) {
    return getenv("AFE_THUMB_TEST_HOLD_MS");
}
