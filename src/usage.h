#ifndef AFE_USAGE_H
#define AFE_USAGE_H

#include "base.h"
#include <cui/cui.h>

/* 闲时占用索引（usage.c）：只在夜间窗口、接电源、用户闲着时在后台慢慢统计。
 * 状态放在 afe_app.usage；索引本身（afe_usage_db）是私有的，只有 usage 队列的工作线程碰。 */

#define AFE_USAGE_MONITORS_MAX 32
#define AFE_USAGE_ROWS_MAX     16

typedef struct {
    char path[AFE_PATH_MAX];
    char name[AFE_NAME_MAX];
} afe_usage_monitor;

typedef struct {
    char name[AFE_NAME_MAX];
    char path[AFE_PATH_MAX];
    uint64_t bytes, disk;
    bool is_dir, incomplete;
} afe_usage_row;

typedef struct {
    bool present;                 /* 读到过 meta 文件 */
    bool incomplete;              /* 上一次完整遍历里有读不到的地方 */
    bool stale;                   /* 超过 usage.stale_days，或者和 statvfs 对不上 */
    int64_t last_complete;        /* 上一次完整遍历完成的时间（秒） */
    int64_t last_full;            /* 上一次从头全量重扫的时间（秒） */
    uint64_t bytes, disk;         /* 覆盖范围的逻辑大小、磁盘占用 */
    uint64_t files, dirs;
    uint64_t space_total, space_free;   /* 扫描完成那一刻卷的容量快照，用来对账 */
} afe_usage_meta;

typedef struct afe_usage_db afe_usage_db;

typedef struct {
    afe_usage_db *db;             /* 索引：只有 usage 工作线程读写，界面线程只在 done 里接手 */
    afe_job *job;                 /* 正在跑的扫描或视图任务 */
    int job_kind;                 /* 0 没有，1 扫描，2 读视图 */
    uint32_t gen;                 /* 视图请求的代号：回来的结果对不上就扔掉 */

    bool want_view;               /* 有任务在跑时点了下钻/重新打开：等它完了再看 */
    int want_level;
    char want_path[AFE_PATH_MAX];
    char old_path[AFE_PATH_MAX];  /* 下一个视图还没到：先冻住旧内容和旧选择 */
    int old_level;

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
bool afe_usage_set_window(afe_app *a, const char *text);
int  afe_usage_stale_days(const afe_app *a);
bool afe_usage_set_stale_days(afe_app *a, int days);

void afe_usage_open(afe_app *a);                          /* 文件 → 空间分析… */
void afe_usage_close(afe_app *a);
void afe_usage_reanalyze(afe_app *a);                     /* 面板上的「重新分析」：不等窗口和电源 */
void afe_usage_stop(afe_app *a);
void afe_usage_drill(afe_app *a, int row);
void afe_usage_up(afe_app *a);
void afe_usage_select(afe_app *a, int row);
void afe_usage_open_selected(afe_app *a);
void afe_usage_reveal_selected(afe_app *a);
void afe_usage_add_current(afe_app *a);                   /* 把当前页签的文件夹加成重点对象 */
void afe_usage_remove_monitor(afe_app *a, int index);
void afe_usage_refresh_view(afe_app *a);

void afe_ui_usage_dialog(cui_ctx *ui, afe_app *a);

#endif /* AFE_USAGE_H */
