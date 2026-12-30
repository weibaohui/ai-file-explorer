#ifndef AFE_USAGE_H
#define AFE_USAGE_H

#include "base.h"
#include <cui/cui.h>

/* 闲时占用索引（usage.c）：只在夜间窗口、接电源、用户闲着时在后台慢慢统计。
 * 状态放在 afe_app.usage；索引本身（afe_usage_db）是私有的，只有 usage 队列的工作线程碰。 */

#define AFE_USAGE_MONITORS_MAX 32
#define AFE_USAGE_ROWS_MAX     16
#define AFE_USAGE_TREE_MAX     1024
#define AFE_USAGE_TREE_DEPTH   4
#define AFE_USAGE_TREE_FANOUT  64
#define AFE_USAGE_PICK_MAX     64
#define AFE_USAGE_COL_MAX      8

typedef enum {
    AFE_USAGE_CAT_ALL = 0,
    AFE_USAGE_CAT_MEDIA,
    AFE_USAGE_CAT_ARCHIVE,
    AFE_USAGE_CAT_SYSTEM,
    AFE_USAGE_CAT_DOCS,
    AFE_USAGE_CAT_CACHE,
    AFE_USAGE_CAT_OTHER,
    AFE_USAGE_CAT_COUNT
} afe_usage_cat;

enum { AFE_USAGE_VIEW_TREEMAP = 0, AFE_USAGE_VIEW_COLUMNS };

enum {
    AFE_USAGE_CHECK_TREE_DEPTH = 1 << 0,
    AFE_USAGE_CHECK_TREEMAP = 1 << 1,
    AFE_USAGE_CHECK_PROTECTED = 1 << 2,
    AFE_USAGE_CHECK_CATEGORIES = 1 << 3,
    AFE_USAGE_CHECK_SEARCH = 1 << 4,
    AFE_USAGE_CHECK_PICKS = 1 << 5,
    AFE_USAGE_CHECK_DRILL = 1 << 6,
    AFE_USAGE_CHECK_COLUMNS = 1 << 7,
    AFE_USAGE_CHECK_TRASH = 1 << 8,
    AFE_USAGE_CHECK_STALE = 1 << 9,
    AFE_USAGE_CHECK_VOLUME_ROOT = 1 << 10,
    AFE_USAGE_CHECK_INDEX_MISSING = 1 << 11,
    AFE_USAGE_CHECK_REFRESH_TREE = 1 << 12,
    AFE_USAGE_CHECK_REFRESH_FILE = 1 << 13,
    AFE_USAGE_CHECK_REFRESH_REMOVED = 1 << 14,
    AFE_USAGE_CHECK_FIRST_RUN_EMPTY = 1 << 15,
    AFE_USAGE_CHECK_FIRST_RUN_START = 1 << 16,
    AFE_USAGE_CHECK_FIRST_RUN_BUTTON = 1 << 17,
    AFE_USAGE_CHECK_INCREMENTAL = 1 << 18,
    AFE_USAGE_CHECK_DELTA = 1 << 19,
    AFE_USAGE_CHECK_CORRUPT = 1 << 20,
    AFE_USAGE_CHECK_IDLE_COMPACT = 1 << 21,
    AFE_USAGE_CHECK_NOTE_REMOVED = 1 << 22,
    AFE_USAGE_CHECK_NOTE_REMOVED_ACTIVE = 1 << 23,
    AFE_USAGE_CHECK_NOTE_REMOVED_UNLOADED = 1 << 24,
    AFE_USAGE_CHECK_RECOVERY = 1 << 25,
};

typedef struct {
    char path[AFE_PATH_MAX];
    char name[AFE_UTF8_NAME_CAP];
} afe_usage_monitor;

typedef struct {
    char name[AFE_UTF8_NAME_CAP];
    char path[AFE_PATH_MAX];
    uint64_t bytes, disk;
    bool is_dir, incomplete;
} afe_usage_row;

/* 当前目录的树（按体积优先展开，最多 AFE_USAGE_TREE_MAX 个节点、AFE_USAGE_TREE_DEPTH 层）。
 * 节点按先父后子存在数组里，父子/兄弟用下标串起来；路径不逐节点存，按 parent 链拼出来。 */
typedef struct {
    uint32_t parent, first_child, next_sibling;
    uint64_t bytes, disk;
    uint64_t match_bytes, match_disk;
    uint32_t files, dirs, match_files;
    int64_t mtime;
    uint8_t is_dir, category, cat_override, self_match, visible, incomplete, protected_path, removed, picked, depth;
    char name[AFE_UTF8_NAME_CAP];
} afe_usage_node;

typedef struct {
    char *path;
    char root[AFE_PATH_MAX];
    char name[AFE_UTF8_NAME_CAP];
    uint64_t bytes, disk;
    uint64_t dev, ino;
    bool is_dir, has_identity;
} afe_usage_pick;

typedef struct {
    bool present;                 /* 读到过 meta 文件 */
    bool incomplete;              /* 上一次完整遍历里有读不到的地方 */
    bool stale;                   /* 超过 usage.stale_days，或者和 statvfs 对不上 */
    bool dirty;                   /* 删除/移动后索引还没重新扫描 */
    int64_t last_complete;        /* 上一次完整遍历完成的时间（秒） */
    int64_t last_full;            /* 上一次从头全量重扫的时间（秒） */
    uint64_t bytes, disk;         /* 覆盖范围的逻辑大小、磁盘占用 */
    uint64_t files, dirs;
    uint64_t space_total, space_free;   /* 扫描完成那一刻卷的容量快照，用来对账 */
} afe_usage_meta;

typedef struct afe_usage_db afe_usage_db;

typedef enum {
    AFE_USAGE_JOB_NONE = 0,
    AFE_USAGE_JOB_SCAN = 1,
    AFE_USAGE_JOB_VIEW = 2,
    AFE_USAGE_JOB_COMPACT = 3
} afe_usage_job_kind;

typedef struct {
    afe_usage_db *db;             /* 索引：只有 usage 工作线程读写，界面线程只在 done 里接手 */
    afe_job *job;                 /* 正在跑的扫描或视图任务 */
    afe_usage_job_kind job_kind;
    uint32_t gen;                 /* 视图请求的代号：回来的结果对不上就扔掉 */

    bool want_view;               /* 有任务在跑时点了下钻/重新打开：等它完了再看 */
    int want_level;
    char want_path[AFE_PATH_MAX];
    int level;                    /* 0 监控对象这一层，1 在某个根里面下钻 */
    char root[AFE_PATH_MAX];      /* 当前看的是哪个对象（根） */
    char path[AFE_PATH_MAX];      /* 当前看的目录 */
    int view_state;               /* 0 没请求，1 正在读，2 好了，3 读不了 */
    int row_count;
    int sel;                      /* 当前选中的行，-1 没有 */
    bool by_bytes;                /* 面板按逻辑大小（st_size）而不是磁盘占用排/算占比 */
    afe_usage_row rows[AFE_USAGE_ROWS_MAX];
    uint64_t total_bytes, total_disk;
    afe_usage_meta view_meta;
    bool recon_stale;             /* statvfs 和索引对不上 */

    afe_usage_meta meta;          /* 默认根（整盘）的 meta，启动时读一次，扫描完更新 */

    afe_usage_monitor monitors[AFE_USAGE_MONITORS_MAX];
    int monitor_count;
    bool monitors_loaded;

    int roster_index;             /* 自动扫描轮到第几个对象（监控对象在前，整盘在最后） */
    bool was_inside;              /* 上一帧在不在窗口里：用来认出「进入窗口」 */
    int64_t last_input_ms;        /* 最后一次用户操作（afe_now_ms 的时钟） */
    float last_mouse_x, last_mouse_y;
    bool have_mouse;
    char note_date[16];           /* 「数据过期」提示上次发的是哪一天 */

    /* 自测观测值 */
    int dbg_scans;                /* 完整跑完的扫描次数 */
    int dbg_open_calls;           /* 最近一次扫描 opendir 了几次 */
    int dbg_skip_calls;           /* 最近一次扫描靠索引整棵跳过几次 */
    int dbg_records;              /* 索引里有多少条目录记录 */
    int dbg_finished;             /* 最近一次扫描是不是走完了 */
    int dbg_manual_cancel;        /* 自测：手动扫描刚启动时有没有被 tick 取消 */
    volatile int dbg_hold_progress; /* 自测：首次发布进度后停住，等驱动发出取消 */
    volatile int dbg_held;          /* 自测：扫描确实停在检查点上 */
    int dbg_refresh_open_calls;   /* 自测：局部刷新实际 opendir 的次数 */
    /* 最近一次局部刷新的真实成本（含 partial_save_index 的整份 compact + reload）*/
    int dbg_partial_updated, dbg_partial_scanned, dbg_partial_records;
    double dbg_partial_scan_ms, dbg_partial_merge_ms, dbg_partial_compact_ms, dbg_partial_load_ms;
    double dbg_partial_write_ms, dbg_partial_read_ms, dbg_partial_total_ms;
    uint64_t dbg_partial_bytes, dbg_partial_load_bytes;
    int dbg_delta_pending;
    uint64_t dbg_delta_bytes;
    int dbg_delta_ops, dbg_delta_compacted;
    int dbg_full_records;
    double dbg_full_scan_ms, dbg_full_load_ms, dbg_full_write_ms, dbg_full_compact_ms;
    uint64_t dbg_full_load_bytes, dbg_full_write_bytes, dbg_full_compact_bytes;
    int dbg_compacts;
    double compact_retry_at;

    /* 空间分析工作区：当前目录的树、选择、过滤、视图和待删列表 */
    afe_usage_node *tree;
    int tree_count;
    int tree_depth;
    bool tree_incomplete;
    bool tree_truncated;
    bool tree_index_missing;
    char tree_root[AFE_PATH_MAX];  /* 这棵树的根路径（节点 0）：通常就是 root，旧面板下钻时可能是子目录 */
    char tree_index_root[AFE_PATH_MAX];  /* 这棵树对应的索引根（待删项记下来，删除后按根标脏） */
    char db_root[AFE_PATH_MAX];    /* 主线程维护的已加载索引根快照，不读取工作线程的 db */
    char active_job_root[AFE_PATH_MAX];  /* 主线程记住当前 usage 任务的目标根 */
    uint64_t tree_seq;            /* 每换一棵树加一，界面据此重置展开状态 */
    int sel_node;                 /* 选中的树节点，-1 没有 */
    int tree_cursor;              /* 树表的键盘游标（afe 节点下标），-1 没有 */
    int hover_node;               /* 树图上鼠标底下的节点，-1 没有 */
    int reveal_node;              /* 下一帧把树表滚到这一行（从树图点过来时用） */
    int ctx_node;                 /* 右键菜单正在说的节点，-1 没有 */
    bool refreshing;              /* 当前后台任务是选中节点局部刷新 */
    int refresh_node;             /* 刷新发起时的树节点下标 */
    bool expanded[AFE_USAGE_TREE_MAX];
    int view_mode;                /* AFE_USAGE_VIEW_TREEMAP / AFE_USAGE_VIEW_COLUMNS */
    int filter;                   /* afe_usage_cat */
    char search[128];             /* 按名字过滤当前树 */
    bool search_open;             /* 窄窗口里搜索框收成图标后的展开状态 */
    float split_ratio;            /* 树表占左边的比例 */
    int col_stack[AFE_USAGE_COL_MAX];   /* 分栏视图每一列的目录节点 */
    int col_count;
    afe_usage_pick picks[AFE_USAGE_PICK_MAX];
    int pick_count;
    uint64_t pick_bytes, pick_disk;
    bool pick_list_open;          /* 「查看待删列表」对话框 */
    bool pick_confirm_open;       /* 「移到废纸篓」确认框 */
    bool trashing;                /* 正在后台移到废纸篓 */
    afe_job *trash_job;           /* 正在跑的移到废纸篓任务 */
    char (*dirty_roots)[AFE_PATH_MAX];   /* 需要写 dirty 的索引根，等 usage 任务收尾后再写 */
    int dirty_root_count;
    double last_click_time;
    int last_click_node;
    int dbg_tree_nodes;
    int dbg_tree_depth;
    int dbg_tree_match;
    int dbg_filter_match;
    int dbg_search_match;
    int dbg_protected_blocked;
    int dbg_treemap_tiles;
    int dbg_trash_ok, dbg_trash_failed;
    int dbg_start_disabled;       /* 自测：底部「现在开始 / 重新分析」按钮最近一帧的禁用状态（-1 没画出来） */
    int dbg_workspace_checks;
    uint64_t space_total, space_free;
    char space_root[AFE_PATH_MAX];   /* 这份容量快照对应的卷根，防止切卷时旧读数盖在新卷上 */
} afe_usage;

void afe_usage_init(afe_app *a);                  /* 启动时：读监控对象和默认根的 meta */
void afe_usage_tick(cui_ctx *ui, afe_app *a);     /* 每帧一次：窗口、电源、活动门限和续跑 */
void afe_usage_release(afe_app *a);               /* 退出：叫停任务 */
void afe_usage_input(cui_ctx *ui, afe_app *a);    /* 记下最后一次用户操作 */

bool afe_usage_enabled(const afe_app *a);
void afe_usage_root_path(const afe_app *a, char *out, size_t cap);
bool afe_usage_set_enabled(afe_app *a, bool on);
const char *afe_usage_window_text(const afe_app *a);
bool afe_usage_window_valid(const char *text);
bool afe_usage_window_times(const afe_app *a, int *start_min, int *end_min);
bool afe_usage_set_window(afe_app *a, const char *text);
int  afe_usage_stale_days(const afe_app *a);
bool afe_usage_set_stale_days(afe_app *a, int days);

void afe_usage_open(afe_app *a);                          /* 文件 → 空间分析… */
void afe_usage_close(afe_app *a);
void afe_usage_reanalyze(afe_app *a);                     /* 面板「现在开始 / 重新分析」：未启用时先启用，不等窗口和电源 */
void afe_usage_stop(afe_app *a);
void afe_usage_refresh_node(afe_app *a, int node);
void afe_usage_drill(afe_app *a, int row);
void afe_usage_up(afe_app *a);
void afe_usage_open_selected(afe_app *a);
void afe_usage_reveal_selected(afe_app *a);
void afe_usage_add_current(afe_app *a);                   /* 把当前页签的文件夹加成重点对象 */
void afe_usage_remove_monitor(afe_app *a, int index);
void afe_usage_refresh_view(afe_app *a);
void afe_usage_note_removed(afe_app *a, const char *path);

/* 空间分析工作区 */
bool afe_usage_node_path(const afe_app *a, int node, char *out, size_t cap);
bool afe_usage_path_protected(const char *path);
void afe_usage_select_node(afe_app *a, int node);
void afe_usage_drill_node(afe_app *a, int node);
void afe_usage_set_root(afe_app *a, const char *path);
void afe_usage_set_volume_root(afe_app *a, const char *path);
void afe_usage_set_filter(afe_app *a, int filter);
void afe_usage_set_view_mode(afe_app *a, int mode);
void afe_usage_col_choose(afe_app *a, int col, int node);
void afe_usage_recompute_filter(afe_app *a);
bool afe_usage_node_picked(const afe_app *a, int node);
void afe_usage_pick_toggle(afe_app *a, int node);
void afe_usage_pick_remove(afe_app *a, int index);
void afe_usage_trash_picks(afe_app *a);
void afe_usage_reveal_node(afe_app *a, int node);
void afe_usage_open_node(afe_app *a, int node);

void afe_ui_usage_dialog(cui_ctx *ui, afe_app *a);

#endif /* AFE_USAGE_H */
