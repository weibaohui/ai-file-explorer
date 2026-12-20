#ifndef AFE_NAV_H
#define AFE_NAV_H

#include "base.h"

#define AFE_MAX_TABS        8
#define AFE_TAB_COLORS      8      /* 标签页颜色可选几种（调色板在 ui_tabs.c）*/
#define AFE_HIST_MAX       64
#define AFE_COLUMN_MAX      8      /* 多栏视图最多保留几栏历史（只显示放得下的最后几栏）*/

typedef enum { AFE_VIEW_LIST = 0, AFE_VIEW_GRID, AFE_VIEW_THUMB, AFE_VIEW_PHOTOS, AFE_VIEW_COLUMNS, AFE_VIEW_COUNT } afe_view_mode;

typedef struct afe_sel {
    bool *flags;  int cap;      /* 按条目下标 */
    int cursor;                 /* 键盘光标所在条目，-1 无 */
    int anchor;                 /* Shift 范围选择的锚点 */
    int count;
    uint64_t bytes;
} afe_sel;

typedef struct afe_column {
    afe_dir dir;                /* 上层目录的快照（条目表和视图索引都留着）*/
    int lead_item;              /* 下一栏对应的是这个目录里的哪一项 */
    bool reveal;                /* 下一帧把这个 lead_item 滚进可见范围 */
    float width;                /* 用户拖出来的栏宽；0 表示还没拖过，用默认宽度 */
} afe_column;

typedef struct afe_pane {
    afe_dir dir;
    afe_sel sel;
    char hist[AFE_HIST_MAX][AFE_PATH_MAX];
    int hist_n, hist_pos;
    afe_sort_key sort;
    bool sort_desc;
    afe_view_mode view;
    bool show_hidden;
    char query[128];
    afe_filter filter;
    unsigned filter_revision;
    char title[AFE_NAME_MAX];        /* 页签标题（含 "##序号" 身份后缀） */
    int ctx_row;                     /* 右键菜单所在的视图行，-1 表示没有 */
    double last_click_t;
    int last_click_item;
    bool scroll_to_cursor;
    bool row_clicked;                /* 本帧是否有行消费了左键点击 */
    int page_rows;                   /* 列表一屏能放几行（视图每帧更新） */
    int vis_first, vis_last;         /* 上一帧可见的视图行范围（照片视图：可见条目的平铺序号） */
    float vis_y;                     /* 照片视图：上一帧第一行画在了内容 y 的哪儿 */
    int grid_cols;                   /* 图标视图每行列数（上一帧算出的）；照片视图里是 1 */
    uint32_t *photo_w, *photo_h;     /* 照片视图用：每个文件的像素宽高（后台扫出来的，0 还不知道），按条目下标 */
    int photo_dims_n;                /* 上面两个数组的长度（读目录时按条目数分配） */
    float photo_content_h;           /* 照片视图整个瀑布的内容高度（每帧分区算出，框选自动滚动用） */
    afe_column cols[AFE_COLUMN_MAX]; /* 多栏视图左边各栏；最右栏就是上面的 dir */
    int col_count;
    int column_resize;               /* 正在拖哪一栏右边界的分隔条，-1 表示没有 */
    int column_resize_first;         /* 拖动开始时可见的第一栏（拖动期间不改变可见栏数） */
    float column_resize_x0;          /* 按下时鼠标的横坐标 */
    float column_resize_w0;          /* 按下时那一栏的宽度 */
    bool columns_pending;            /* 正在为多栏视图读取新的一栏，读取成功前 dir/cols 保持不变 */
    int column_from;                 /* 多栏读取的来源：-1 当前目录，>= 0 左边第几栏 */
    int column_item;                 /* 来源目录里的哪个条目打开了这一栏 */
    char column_target[AFE_PATH_MAX];/* 多栏读取的目标路径 */
    uint64_t uid;                    /* 页签的稳定身份：后台任务靠它找回目标（下标会变）*/
    uint64_t load_gen;               /* 每发起一次读取加一，用来丢弃过期的读取结果 */
    int dbg_no_reload;               /* 自测基准用：后台任务收尾时不再触发这一页的自动刷新 */
    afe_job *index_job;
    afe_job *patch_job;              /* 监听批次在后台核对直接子项属性，界面线程只收结果 */
    double index_due;
    int photo_scan;
    bool photo_stopped;              /* 用户停止过这一份照片尺寸扫描；重新读目录后恢复 */
    afe_job *load_job;               /* 仅由界面线程持有，换目录或关页签时取消 */
    bool loading;                    /* 后台线程正在读这个目录 */
    bool trash_busy;                 /* 已提交的「移到废纸篓」还没跑完：挡住重复提交 */
    char watch_path[AFE_PATH_MAX];    /* 读目录时解析，避免每帧 realpath */
    double watch_first, watch_last;
    bool watch_dirty;                /* 文件监听报过变动（watch.c），下一帧该重扫一遍 */
    bool locked;                     /* 锁定：这个标签页不离开自己的文件夹，要去的别处另开标签页 */
    uint8_t color;                   /* 标签页颜色，0 是没有，1..AFE_TAB_COLORS 是调色板里的序号 */
    char **watch_names;
    uint32_t *watch_flags;
    int watch_n, watch_cap;
    bool watch_fallback;
    int watch_fallback_reason;
} afe_pane;

/* 一组名字：重新读盘前记下选中的项目，读完按名字找回来
 * （下标在刷新后会对上别的项目，不能靠）。拖动时也用它记拖着哪几项 */
typedef struct afe_name_list { char **names; int count, last_row; char *cursor; } afe_name_list;
void afe_names_add(afe_name_list *l, const char *name);
void afe_names_free(afe_name_list *l);

/* ------------------------------------------------------------------ */
/* nav.c                                                               */
/* ------------------------------------------------------------------ */
void afe_path_join(char *out, size_t cap, const char *dir, const char *name);
/* 同 afe_path_join，但放不下时返回 false（不悄悄截断）；out 内容未定义 */
bool afe_path_join_checked(char *out, size_t cap, const char *dir, const char *name);
/* 路径所在卷的显示名（系统卷名，比如 "Macintosh HD"）；读不到时用默认的 "Macintosh HD" */
void afe_path_volume_name(const char *path, char *out, size_t cap);
bool afe_path_parent(const char *path, char *out, size_t cap);
const char *afe_path_last(const char *path);
void afe_path_normalize(const char *in, char *out, size_t cap);

/* 把用户输入的路径换算成绝对路径，不访问磁盘（「前往文件夹」用）：去掉两头的空白和包在外面的
 * 一对引号；~ 开头换成个人文件夹；不以 / 开头的按 base 算（./、../、sub 都行）。什么都没输返回 false */
bool afe_path_resolve(const char *base, const char *in, char *out, size_t cap);

int  afe_path_segments(const char *path, char segs[][96], int max);
void afe_path_prefix(const char *path, int seg_count, char *out, size_t cap);
/* 文件名的扩展名从哪里开始（"报告.pdf" 指向 '.'）；没有扩展名返回 NULL */
const char *afe_name_ext(const char *name);
void afe_hist_push(afe_pane *p, const char *path);
bool afe_hist_back(afe_pane *p, char *out, size_t cap);
bool afe_hist_forward(afe_pane *p, char *out, size_t cap);
bool afe_hist_can_back(const afe_pane *p);
bool afe_hist_can_forward(const afe_pane *p);

#endif /* AFE_NAV_H */
