#ifndef AFE_VIEWS_VIEWS_H
#define AFE_VIEWS_VIEWS_H

#include "../nav.h"
#include "../conflict.h"
#include <cui/cui.h>

/* 布局常量：表头与行内容必须共用，保证列对齐 */
#define AFE_ROW_H        30.0f
#define AFE_COL_ICON_W   24.0f   /* 图标列（含间距） */
#define AFE_COL_SIZE_W  104.0f
#define AFE_COL_DATE_W  176.0f
#define AFE_COL_KIND_W  128.0f
#define AFE_COL_MODE_W   64.0f   /* 权限列：755、644（等宽字体），带 setuid 这些位的写成四位 4755 */
#define AFE_COL_SUBDIR_W 220.0f  /* 所在子目录：快照阶段算好的相对路径，不在这里拼字符串 */
#define AFE_NAME_MIN    180.0f   /* 名称那一列至少这么宽：再窄就把别的列收起来（见 view_list.c）*/
#define AFE_SIDEBAR_W   216.0f
#define AFE_GRID_CELL_W 136.0f
#define AFE_GRID_CELL_H 108.0f
#define AFE_THUMB_SLOT_PAD 40.0f  /* 缩略图虚拟行在图片高度之外的留白和文件名 */
#define AFE_GRID_GAP     10.0f
#define AFE_GRID_ROW_H  (AFE_GRID_CELL_H + AFE_GRID_GAP)
#define AFE_COLUMN_W          240.0f   /* 多栏视图每栏默认宽度（窗口不够宽时只画得下最后几栏）*/
#define AFE_COLUMN_MIN_W      120.0f   /* 拖动时每栏至少保留的宽度 */
#define AFE_COLUMN_W_MAX    100000.0f  /* 设置里能接受的宽度上限：挡住 inf 和不能安全转成整数的值 */
#define AFE_COLUMN_HANDLE_W     7.0f   /* 栏间分隔条的布局宽度，也是拖动命中区宽度 */
#define AFE_COLUMN_W_KEY       "column_w" /* 多栏视图各栏宽度（按栏序号，逗号分隔；和 sidebar_w 一样存设置）*/
#define AFE_LIST_COLUMNS_KEY   "list.columns" /* 列表视图列序，逗号分隔；空值或非法值都用默认 */

/* 三个非列表视图共用的外边距：对齐访达图标 / 分栏 / 画廊视图约 16–18pt 的留白。
 * 格子之间的缝隙用 AFE_GRID_GAP（照片视图用 AFE_PHOTO_GAP），不再让两张卡片
 * 各自描边贴在一起。 */
#define AFE_VIEW_MARGIN  16.0f

#define AFE_FILTER_POPOVER "folder-filter"

enum { AFE_FILTER_CASCADE_NONE, AFE_FILTER_CASCADE_TYPE, AFE_FILTER_CASCADE_SIZE, AFE_FILTER_CASCADE_DATE };

typedef struct {
    afe_filter draft;
    char min[32], max[32];
    bool open;
    int cascade;                  /* 当前悬停展开的入口，无则 NONE */
    bool cascade_dismiss;
    int cascade_wait;
    uint64_t cascade_last_frame;
    cui_rect cascade_box;

    uint64_t uid;
    char path[AFE_PATH_MAX];
} afe_filter_state;

typedef struct {
    cui_rect rects[AFE_MAX_TABS]; /* 每个标签页上一帧的矩形（ui_tabs.c 写）：右键点的是哪个、拖放落在哪个上 */
    cui_rect strip;               /* 标签栏底边（高 0）上一帧的矩形，横贯整个窗口 */
    int menu;                     /* 标签栏右键菜单说的是第几个标签页，-1 没开 */
    uint64_t menu_frame;          /* 右键菜单是哪一帧打开的 */
    uint64_t color_uid;           /* 正在给哪个标签页挑颜色（页签的稳定身份），0 没有。认身份不认下标：挑到一半
                                     * 标签页挪了位还涂在它身上，关掉了就谁也不涂 */
    bool color_open;              /* 右键菜单里点了「颜色…」：选择框还没开出来（见 ui_tabs.c 的 afe_ui_tabs）*/
    bool jump;                    /* 标签页右键菜单里「跳转到收藏的文件夹」的级联菜单该不该开着（鼠标停在那一项上）*/
    int jump_wait;                /* 鼠标挪到右键菜单的别的项上连续了几帧：满两帧才收起级联菜单，斜着往里走时不会擦着就关 */
    bool fav_btn;                     /* 上一帧左键按着没有：用来认出「在「跳转到」那一项上松开了左键」*/
} afe_tabbar_state;

/* 列表视图列序是全局设置；拖动状态只属于当前窗口的表头。 */
typedef struct {
    int order[AFE_SORT_COUNT];       /* 显示顺序，order[0] 固定是名称 */
    bool pending;                    /* 表头上按下了左键，还没拖过阈值 */
    bool active;                     /* 已拖过阈值：松手按插入位置换序，不再当点击 */
    int drag_key;                    /* 按下的那一列 */
    int insert;                      /* 当前显示的插入缝隙（显示序号，0..AFE_SORT_COUNT）*/
    float x0, y0;                    /* 按下位置 */
} afe_list_columns;

typedef struct {
    afe_check_kind kind;
    bool replaceable;
    afe_fp source, target;
} afe_rename_preflight;

typedef enum {
    AFE_DISK_AUTH_REQUIRED = 0, AFE_DISK_AUTH_TRYING, AFE_DISK_AUTH_GRANTED, AFE_DISK_AUTH_DENIED
} afe_disk_auth_state;

typedef enum {
    AFE_DISK_AUTH_UNKNOWN = 0, AFE_DISK_AUTH_DIR, AFE_DISK_AUTH_FILE
} afe_disk_auth_kind;

typedef struct {
    /* 对话框 */
    bool new_folder, new_file, rename, delete, ql_delete, conflict, rename_conflict, shortcuts, about;
    bool settings;
    afe_job *entry_job;
    afe_job *goto_job;
    bool goto_open;                   /* 「前往文件夹」的对话框（ui_dialogs.c）*/
    bool disk_auth_open;              /* 「磁盘文件访问授权」（ui_dialogs.c）*/
    bool props;                  /* 「属性」面板（ui_props.c）*/
    bool usage;                  /* 「空间分析」面板（ui_usage.c）*/
    char goto_text[AFE_PATH_MAX];    /* 里面正在输入的路径 */
    char goto_err[AFE_PATH_MAX + 64]; /* 上一次回车时的问题：显示在输入框下面，对话框不关 */
    char text[AFE_NAME_MAX];
    char target[AFE_PATH_MAX];
    char disk_auth_path[AFE_PATH_MAX];
    char disk_auth_app[AFE_PATH_MAX];   /* 「打开方式」里选的应用；重试时沿用 */
    char disk_auth_after_load[AFE_PATH_MAX];   /* 文件授权要等这个父目录真正读出来 */
    int disk_auth_error;
    afe_disk_auth_state disk_auth;
    afe_disk_auth_kind disk_auth_kind;
    int disk_auth_attempts;
    afe_rename_preflight rename_check;
} afe_dialogs_state;

typedef struct {
    /* 提示条：afe_note 只置位，afe_ui_note 在下一帧排一次 toast */
    char text[256];
    bool pending;
    cui_tone tone;
} afe_notice_state;

/* ------------------------------------------------------------------ */
/* ui_entry.c */
/* 文件身份图标：套餐里给当前明暗准备的纹理（0 是没有，继续用下面的 CUI 图标）。 */
cui_texture afe_kind_pack_texture(afe_app *a, afe_kind k);
cui_texture afe_entry_pack_texture(afe_app *a, const afe_entry *e);
const char *afe_kind_icon(afe_kind k);
cui_color   afe_kind_color(cui_ctx *ui, afe_kind k);
/* 图标和颜色按种类来，只有可执行文件例外：换成终端的图标、用醒目的颜色（两个视图共用）*/
const char *afe_entry_icon(const afe_entry *e);
cui_color   afe_entry_color(cui_ctx *ui, const afe_entry *e);

/* 拖到标签栏上：返回值 >= 0 是鼠标压着的标签页序号，AFE_TAB_STRIP_EMPTY 是在标签栏的空白处，
 * AFE_TAB_STRIP_NONE 是不在标签栏上 */
#define AFE_TAB_STRIP_NONE  -1
#define AFE_TAB_STRIP_EMPTY -2
#define AFE_TAB_ZONE_H  40.0f    /* 标签栏底边往上这么高算标签栏（标签高 32，加上下留白）*/
int  afe_tab_strip_at(const afe_app *a, cui_vec2 m);
/* 标签栏的右键菜单：每帧最后在窗口最上层调用（它要自己放菜单的锚点）*/
void afe_ui_tab_menu(cui_ctx *ui, afe_app *a);

void afe_ui_filter(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_frame(cui_ctx *ui, afe_app *a);
void afe_ui_toolbar(cui_ctx *ui, afe_app *a);
void afe_ui_tabs(cui_ctx *ui, afe_app *a);         /* ui_tabs.c */
void afe_ui_path_bar(cui_ctx *ui, afe_app *a);
void afe_ui_sidebar(cui_ctx *ui, afe_app *a);
void afe_ui_sidebar_splitter(cui_ctx *ui, afe_app *a);
float afe_ui_sidebar_width(cui_ctx *ui, const afe_app *a);
void afe_ui_file_area(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_dialogs(cui_ctx *ui, afe_app *a);
void afe_disk_access_request(afe_app *a, const char *path, int error, afe_disk_auth_kind kind);
void afe_disk_access_request_app(afe_app *a, const char *path, int error, afe_disk_auth_kind kind, const char *app);
void afe_disk_access_retry(afe_app *a);
void afe_disk_access_granted(afe_app *a, const char *path);
void afe_disk_access_failed(afe_app *a, const char *path, int error);
int  afe_disk_access_probe(const char *path);
bool afe_disk_access_check_file(afe_app *a, const char *path, const char *app);
void afe_ui_settings_dialog(cui_ctx *ui, afe_app *a);   /* ui_settings.c，由 afe_ui_dialogs 调用 */
void afe_ui_note(cui_ctx *ui, afe_app *a);

/* list.columns 的加载、保存和恢复默认；实现在 settings.c。 */
void afe_list_columns_load(afe_app *a);
void afe_list_columns_save(afe_app *a);

#endif /* AFE_VIEWS_VIEWS_H */
