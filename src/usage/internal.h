#ifndef AFE_USAGE_INTERNAL_H
#define AFE_USAGE_INTERNAL_H
#include "../app.h"

typedef struct {
    afe_app *a;
    afe_usage_job_kind kind;
    uint32_t gen;
    bool manual, force_full, fast, partial;
    int stale_days;
    int start_min, end_min;
    int idle_sec;
    char root[AFE_PATH_MAX];
    char path[AFE_PATH_MAX];
    int level;
    int monitor_count;
    afe_usage_monitor monitors[AFE_USAGE_MONITORS_MAX];
    afe_usage_db *db;
    bool db_owned;
    afe_usage_meta meta;

    bool finished, stopped, failed, too_big;
    bool too_big_done;
    bool worker_done;
    bool orphaned;
    int err;
    uint64_t bytes, disk;
    uint32_t files, dirs, unreadable;
    int open_calls, skip_calls, records;
    double scan_ms;
    char why[64];
    uint64_t old_bytes, old_disk;
    uint32_t old_files, old_dirs;
    bool index_updated;
    bool compact_failed;
    uint64_t delta_bytes;
    int delta_ops;
    bool delta_compacted;
    double partial_scan_ms, partial_merge_ms, partial_compact_ms, partial_load_ms, partial_total_ms;
    double partial_write_ms, partial_read_ms;
    int partial_scanned, partial_records;
    uint64_t partial_write_bytes, partial_read_bytes;
    int partial_updated;
    double full_scan_ms, full_load_ms, full_write_ms, full_compact_ms, full_total_ms;
    int full_records;
    uint64_t full_load_bytes, full_write_bytes, full_compact_bytes;
    bool full_updated;
    char keep_sel[AFE_PATH_MAX];
    char keep_expand[AFE_PATH_MAX];
    bool keep_expand_on;

    int view_state;
    int row_count;
    afe_usage_row rows[AFE_USAGE_ROWS_MAX];
    uint64_t total_bytes, total_disk;
    bool recon_stale;
    afe_usage_node *tree;
    int tree_count, tree_depth;
    bool tree_incomplete, tree_truncated, tree_index_missing;
    uint64_t space_total, space_free;
    char space_root[AFE_PATH_MAX];
} usage_req;

bool usage_submit(afe_app *a, usage_req *r, const char *title);
void usage_request_free(usage_req *r);
void usage_db_free(afe_usage_db *db);
void usage_scan_run(usage_req *r, afe_job *j);
void usage_compact_run(usage_req *r, afe_job *j);
void usage_view_run(usage_req *r, afe_job *j);
void usage_apply_result(usage_req *r, afe_job *j);
#endif
