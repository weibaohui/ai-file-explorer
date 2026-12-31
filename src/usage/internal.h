#ifndef AFE_USAGE_INTERNAL_H
#define AFE_USAGE_INTERNAL_H
#include "../app.h"

/* 占用索引按职责拆在 usage*.c 几个文件里：usage.c 是小工具、任务提交/收尾和对外接口，
 * usage_store.c 是 db/meta/.idx/.delta/压缩，usage_scan.c 是扫描，usage_view.c 是
 * 分类与视图读取，usage_workspace.c 是工作区（过滤、分栏、待删列表、废纸篓）。
 * 下面的声明是它们之间的接力；对外只有 usage.h 里的 afe_usage_*。 */

#define REC_COMPLETE  'c'
#define REC_PARTIAL   'p'

#define USAGE_MAX_DIRS  2000000
#define USAGE_MAX_BYTES (256ull << 20)

typedef struct {
    uint32_t path_off;
    int64_t mtime;
    uint64_t bytes, disk;
    uint32_t files, dirs;
    uint8_t flags;
    bool dead;
    int tree_left, tree_right;    /* 按路径排序的 treap 子节点下标，-1 没有 */
    uint32_t tree_prio;
} usage_rec;

struct afe_usage_db {
    char *arena;
    size_t arena_len, arena_cap;
    usage_rec *rec;
    int count, cap;
    int *slots;                   /* 存记录下标 + 1，0 是空槽 */
    int slot_cap;
    int tree_root;                /* treap 根（记录下标），-1 空 */
    int live_count;               /* 活记录数，局部刷新/汇总不再线性数 */
    bool loaded;
    bool delta_pending;           /* .delta 里还有没并回 .idx 的增量 */
    uint64_t generation;          /* 全量快照代号；只重放基于同一代快照的 delta */
    uint64_t delta_bytes;
    int delta_ops;
    char root[AFE_PATH_MAX];      /* 这份索引是哪个根的：换根时先清空再读 */
};

typedef struct {
    int *v;
    int n, cap;
    bool oom;
} db_idx_vec;

typedef struct {
    char *data;
    size_t len, cap;
    int ops;
    bool oom;
} usage_delta;

typedef struct {
    uint64_t write_bytes, read_bytes;
    double write_ms, read_ms;
    uint64_t bytes;
    int ops;
} delta_io;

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

/* usage.c 提供给其余文件的小工具 */
int64_t usage_now_sec(void);
double usage_now_ms(void);
int64_t usage_mtime_ns(const struct stat *st);
uint64_t usage_hash_path(const char *s);
void usage_root(const afe_app *a, char *out, size_t cap);
bool usage_power_ok(void);
int usage_idle_sec(void);
int64_t usage_idle_ms(const afe_app *a);
double usage_compact_idle_ms(void);
bool usage_parse_window(const char *text, int *start, int *end);
int usage_parse_stale_days(const afe_app *a);
void usage_local_now(int *minute, int64_t *day_key);
bool usage_inside_window(int start, int end, int now_min);
int usage_secs_to_window(int start, int now_min);
void usage_dir_path(char *out, size_t cap);
void usage_list_path(char *out, size_t cap);
void usage_meta_path(const char *root, char *out, size_t cap);
void usage_idx_path(const char *root, char *out, size_t cap);
void usage_delta_path(const char *root, char *out, size_t cap);
void usage_test_crash(const char *point);
bool usage_test_fail(const char *point);
uint64_t usage_generation(void);
void usage_nag_path(char *out, size_t cap);
bool usage_path_under(const char *path, const char *root);

/* usage_store.c：索引存储与增量日志 */
void usage_meta_load(const char *root, afe_usage_meta *m);
bool usage_meta_read_root(const char *path, char *root, size_t cap);
bool usage_meta_save(const char *root, afe_usage_meta *m);
bool usage_meta_mark_dirty(const char *root, bool *retry);
afe_usage_db *usage_db_new(void);
void usage_db_reset(afe_usage_db *db);
const char *usage_rec_path(const afe_usage_db *db, const usage_rec *r);
usage_rec *usage_db_find(afe_usage_db *db, const char *path);
void usage_db_vec_push(db_idx_vec *v, int idx);
void usage_db_tree_collect_prefix(afe_usage_db *db, int node, const char *prefix, size_t plen, db_idx_vec *out);
usage_rec *usage_db_set(afe_usage_db *db, const char *path, int64_t mtime, uint64_t bytes, uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags);
void usage_db_kill_idx(afe_usage_db *db, int idx);
void usage_db_kill(afe_usage_db *db, const char *path);
size_t usage_db_bytes(const afe_usage_db *db);
int usage_db_live_count(const afe_usage_db *db);
void usage_db_use_root(afe_usage_db *db, const char *root, uint64_t *out_bytes);
void usage_db_reload_root(afe_usage_db *db, const char *root);
bool usage_db_truncate_partial_tail(const char *file);
bool usage_db_compact(afe_usage_db *db, const char *file, uint64_t *out_bytes);
void usage_diag_full(usage_req *r, const char *reason, bool updated);
bool usage_compact_request(usage_req *r, const char *reason);
void usage_delta_add_invalid(usage_delta *d, const char *path);
void usage_delta_add_record(usage_delta *d, const char *path, int64_t mtime, uint64_t bytes, uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags);
void usage_delta_free(usage_delta *d);
bool usage_db_delta_write(const char *root, afe_usage_db *db, const usage_delta *d, delta_io *out);
bool usage_db_delta_remove(const char *root);
bool usage_db_delta_limit_hit(const afe_usage_db *db);
bool usage_db_delta_fold(const char *root, afe_usage_db *db, delta_io *out);

/* usage_view.c：分类、保护路径与树的路径拼装 */
bool usage_ci_contains(const char *hay, const char *needle);
bool usage_node_path_in(const char *root, const afe_usage_node *nodes, int node, char *out, size_t cap);
bool usage_path_within(const char *path, const char *root);

/* usage.c：视图请求与标脏 */
void usage_request_view(afe_app *a, int level, const char *path);
void usage_stage_view(afe_app *a);
void usage_start_view(afe_app *a, int level, const char *path);
void usage_dirty_add(afe_app *a, const char *root);
void usage_flush_dirty(afe_app *a);

/* usage_workspace.c：工作区状态同步与废纸篓收尾 */
void usage_sync_picked(afe_app *a);
void usage_sync_cols(afe_app *a);
void usage_tree_subtract_path(afe_app *a, const char *path);
void usage_trash_orphan_release(afe_app *a);

#endif /* AFE_USAGE_INTERNAL_H */
