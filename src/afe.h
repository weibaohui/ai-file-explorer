/*
 * FileExplorer —— 公共类型与模块接口
 *
 * 分层：
 *   fs.c      目录读取 / 排序 / 过滤 / 文本格式化（只碰 POSIX，不碰 UI）
 *   nav.c     路径工具与历史栈
 *   ops.c     文件操作（新建、重命名、废纸篓、拷贝、移动、删除、打开）
 *   jobs.c    后台任务：一个任务一个线程，完成后回到界面线程收尾
 *   bookmarks.c 收藏夹（拖到侧栏的文件夹、⌘B 收藏的文件夹，是同一份）的增删和存盘
 *   settings.c 设置的读写（键 = 值的纯文本），也放用户数据文件的公共读写
 *   theme.c   外观：浅色还是深色、用哪种主题色（存在设置里，改了马上生效）
 *   terminal.c "在终端中打开"用哪个终端：认得哪些、装了哪些、怎么启动
 *   openwith.c 打开方式：这类文件（按扩展名）用哪个应用打开；哪些应用能打开某个文件
 *   session.c 上次开着哪些标签页，下次启动时恢复
 *   drag.c    应用内拖动：把列表里的项目拖到侧栏上（收藏）或标签栏上（开新标签页），
 *             也接专访达拖进来的文件
 *   quicklook.c 快速预览：在后台解码图片、渲染 PDF、读文本和文件夹，结果交回界面线程
 *   props.c   文件夹的「属性」：基本信息和大小都在后台线程上读，面板一关统计立刻停
 *   state.c   应用与页签状态、动作、快捷键、根布局
 *   ui_*.c    各块界面（每帧调用，即时模式）
 *   main.c    入口、字体、主循环、性能统计、自测注入
 *
 * 性能约定（对应"QSpace Pro 占 CPU 太多"这个诉求）：
 *   - 目录只在进入/刷新时读一次，绝不每帧读盘；
 *   - 小目录在界面线程上同步读（有 8 ms 预算），大目录和网络盘转后台线程，
 *     界面线程永远只做常数时间的工作，不卡；
 *   - 拷贝、移动、删除一律在后台跑，带进度和取消；
 *   - 排序/过滤只在脏的时候重建视图索引；
 *   - 列表与图标视图都走虚拟列表，只构建可见行；
 *   - 不用常驻动画（加载环、闪烁）；后台任务全部结束后不再申请唤醒，
 *     空闲时 CUI 事件循环直接睡眠，零 CPU；
 *   - 标签页一有变化（换文件夹、开关、锁定、改颜色）就把它们存一次盘，好让被强制退出
 *     也不丢：只是一个几百字节的文件，先写临时文件再改名；没有变化就不写。
 *   - 快速预览的解码、渲染、读文件都在后台线程上，界面线程只上传一张贴图；大图先缩到
 *     长边 2560 像素。预览面板开着、内容不动时不申请唤醒，照样零 CPU。
 *   - 属性面板读信息、统计文件夹大小都在后台线程上，界面线程不读盘；统计进行中界面每秒
 *     只醒几次更新进度，算完、或者面板一关就不再醒（关的同时统计立刻叫停）。
 *   - 权限、可执行这些标记都取自读目录时那一次 stat（替身本来就还要看一眼它指向的东西，
 *     为了认出文件夹、取大小），不为它们多读盘，也不看文件内容。
 */
#ifndef AFE_H
#define AFE_H

#include <cui/cui.h>
#include <cui/cui_app.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <sys/types.h>

#define AFE_PATH_MAX     4096
#define AFE_NAME_MAX      512
#define AFE_MAX_TABS        8
#define AFE_TAB_COLORS      8      /* 标签页颜色可选几种（调色板在 ui_tabs.c）*/
#define AFE_HIST_MAX       64
#define AFE_MAX_ENTRIES 200000

/* 目录读取在界面线程上最多占用这么久（毫秒）；超过就丢掉已读的，转给后台线程 */
#define AFE_SYNC_BUDGET_MS 8.0

/* 布局常量：表头与行内容必须共用，保证列对齐 */
#define AFE_ROW_H        30.0f
#define AFE_COL_ICON_W   24.0f   /* 图标列（含间距） */
#define AFE_COL_SIZE_W  104.0f
#define AFE_COL_DATE_W  176.0f
#define AFE_COL_KIND_W  128.0f
#define AFE_COL_MODE_W   64.0f   /* 权限列：755、644（等宽字体），带 setuid 这些位的写成四位 4755 */
#define AFE_NAME_MIN    180.0f   /* 名称那一列至少这么宽：再窄就把别的列收起来（见 view_list.c）*/
#define AFE_SIDEBAR_W   216.0f
#define AFE_GRID_CELL_W 136.0f
#define AFE_GRID_CELL_H 108.0f
#define AFE_GRID_GAP     10.0f
#define AFE_GRID_ROW_H  (AFE_GRID_CELL_H + AFE_GRID_GAP)

#define AFE_MIN(a, b) ((a) < (b) ? (a) : (b))
#define AFE_MAX(a, b) ((a) > (b) ? (a) : (b))

/* 快捷键提示里的修饰键写法：macOS 用符号，其他平台用文字 */
#if defined(__APPLE__)
#define K_CMD "⌘"
#define K_S   "⇧"
#define K_OPT "⌥"
#define K_CTRL "⌃"
#else
#define K_CMD "Ctrl "
#define K_S   "Shift "
#define K_OPT "Alt "
#define K_CTRL "Ctrl "
#endif

/* ------------------------------------------------------------------ */
/* 文件条目                                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    AFE_KIND_FOLDER = 0, AFE_KIND_APP, AFE_KIND_IMAGE, AFE_KIND_AUDIO, AFE_KIND_VIDEO,
    AFE_KIND_ARCHIVE, AFE_KIND_CODE, AFE_KIND_DOC, AFE_KIND_PDF, AFE_KIND_SHEET,
    AFE_KIND_SLIDE, AFE_KIND_FONT, AFE_KIND_LINK, AFE_KIND_FILE, AFE_KIND_COUNT
} afe_kind;

typedef struct afe_entry {
    uint32_t name_off, name_len;   /* 名字在 dir->names 里的位置 */
    uint64_t size;
    int64_t  mtime;                /* 秒，UTC */
    uint8_t  kind;
    uint16_t mode;                 /* 权限位和类型（st_mode 的低 16 位）。替身记的是它指向的东西的；
                                      0 是读不到（指向的东西已经不在了）*/
    bool is_dir, is_link, is_hidden, is_exec;   /* is_exec：可执行文件，见 afe_dir_load 里的说明 */
} afe_entry;

typedef enum { AFE_SORT_NAME = 0, AFE_SORT_SIZE, AFE_SORT_MTIME, AFE_SORT_KIND, AFE_SORT_MODE, AFE_SORT_COUNT } afe_sort_key;
typedef enum { AFE_VIEW_LIST = 0, AFE_VIEW_GRID, AFE_VIEW_THUMB, AFE_VIEW_PHOTOS, AFE_VIEW_COUNT } afe_view_mode;

/* 筛选条件取交集，与文件名过滤一起作用于当前目录的视图索引。 */
typedef enum {
    AFE_TYPE_ANY, AFE_TYPE_FOLDER, AFE_TYPE_FILE, AFE_TYPE_DOCUMENT,
    AFE_TYPE_IMAGE, AFE_TYPE_AUDIO, AFE_TYPE_VIDEO, AFE_TYPE_ARCHIVE,
    AFE_TYPE_INSTALLER, AFE_TYPE_EXTENSION
} afe_filter_type;

typedef enum {
    AFE_SIZE_ANY, AFE_SIZE_UNDER_1MB, AFE_SIZE_1_TO_10MB, AFE_SIZE_10_TO_100MB,
    AFE_SIZE_100MB_TO_1GB, AFE_SIZE_1GB_UP, AFE_SIZE_CUSTOM
} afe_filter_size;

typedef enum {
    AFE_DATE_ANY, AFE_DATE_TODAY, AFE_DATE_YESTERDAY, AFE_DATE_WEEK,
    AFE_DATE_MONTH, AFE_DATE_YEAR, AFE_DATE_CUSTOM
} afe_filter_date;

typedef struct {
    afe_filter_type type;
    afe_filter_size size;
    afe_filter_date date;
    char extension[32];
    uint64_t min_bytes, max_bytes;    /* 自定义大小的闭区间 */
    cui_date start, end;              /* 自定义日期，首尾当天均包含 */
} afe_filter;

#define AFE_FILTER_POPOVER "folder-filter"

/* 照片视图（view_photos.c）：图片按原本的长宽比排成一行行贴满宽度的「瀑布」，行高可调。
 * 布局要知道每张图的像素宽高（后台扫出来，没扫到的先当正方形，到了再重排） */
#define AFE_PHOTO_MIN      96.0f    /* 目标行高最小多大（pt） */
#define AFE_PHOTO_MAX      400.0f
#define AFE_PHOTO_DEFAULT  180.0f
#define AFE_PHOTO_SLOT_PAD 4.0f     /* 行槽 = 目标行高 + 这条缝：纵缝和横缝一样宽，四周留空同值 */
#define AFE_PHOTO_GAP      4.0f     /* 照片之间留的缝（分行时算进行高里） */

/* 缩略图（thumbnails.c、view_thumb.c）：图片和 PDF 的第一页解码成贴图，格子大小可调 */
#define AFE_THUMB_MIN     64.0f     /* 格子最小多大（边长，pt） */
#define AFE_THUMB_MAX     256.0f    /* 最大多大 */
#define AFE_THUMB_DEFAULT 112.0f
#define AFE_THUMB_PIXELS  512       /* 解码时最长边缩到这么多（256pt 的格子 × 2 倍屏正好） */
#define AFE_THUMB_KEEP    400       /* 缓存里最多留多少张，放不下的把最久没用的放掉 */
typedef struct afe_thumb {
    char path[AFE_PATH_MAX];
    int64_t mtime;                /* 和目录条目对得上（文件改过就重解码） */
    uint64_t size;
    cui_texture tex;              /* 解码好的贴图；0 还没有 */
    int w, h;
    double used;                  /* 上次画到界面上的时间：LRU 放人 */
} afe_thumb;

typedef struct afe_dir {
    char path[AFE_PATH_MAX];
    afe_entry *items;  int count, cap;
    char *names;       size_t names_len, names_cap;
    int *view;         int view_count, view_cap;   /* 过滤+排序后的条目下标 */
    int *view_tmp;                                    /* 归并排序用的暂存区 */
    int n_dirs, n_files;
    int err;                                          /* 读取失败时的 errno */
    bool loaded;
    bool truncated;                                   /* 超过 AFE_MAX_ENTRIES 被截断 */
    double load_ms;                                   /* 读盘耗时 */
    uint64_t free_bytes, total_bytes; bool have_space;/* statvfs 缓存，读目录时取一次 */
} afe_dir;

typedef struct afe_sel {
    bool *flags;  int cap;      /* 按条目下标 */
    int cursor;                 /* 键盘光标所在条目，-1 无 */
    int anchor;                 /* Shift 范围选择的锚点 */
    int count;
    uint64_t bytes;
} afe_sel;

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
    uint64_t uid;                    /* 页签的稳定身份：后台任务靠它找回目标（下标会变）*/
    uint64_t load_gen;               /* 每发起一次读取加一，用来丢弃过期的读取结果 */
    bool loading;                    /* 后台线程正在读这个目录 */
    bool watch_dirty;                /* 文件监听报过变动（watch.c），下一帧该重扫一遍 */
    bool locked;                     /* 锁定：这个标签页不离开自己的文件夹，要去的别处另开标签页 */
    uint8_t color;                   /* 标签页颜色，0 是没有，1..AFE_TAB_COLORS 是调色板里的序号 */
} afe_pane;

typedef struct afe_place {
    char label[96];
    char path[AFE_PATH_MAX];
    const char *icon;
    bool is_volume;
} afe_place;

/* 侧栏「个人收藏」里内置的几项，表里的顺序就是侧栏里的顺序。
 * id 是固定的英文短名：设置里记「哪几项不在侧栏显示」用的就是它，改名字、换图标都不影响 */
typedef struct afe_favorite { const char *id, *label, *rel, *icon; } afe_favorite;
extern const afe_favorite afe_favorites[];
extern const int afe_favorite_count;

/* 一组名字：重新读盘前记下选中的项目，读完按名字找回来
 * （下标在刷新后会对上别的项目，不能靠）。拖动时也用它记拖着哪几项 */
typedef struct afe_name_list { char **names; int count, last_row; char *cursor; } afe_name_list;
void afe_names_add(afe_name_list *l, const char *name);
void afe_names_free(afe_name_list *l);

/* 应用的文件剪贴板（拷贝/剪切）。只在本程序内有效，不写系统剪贴板 */
typedef struct afe_clip {
    bool valid;
    bool cut;                     /* true = 剪切：粘贴后把源文件移走 */
    char dir[AFE_PATH_MAX];       /* 来源文件夹 */
    char **names;  int count;     /* 来源文件夹里的条目名 */
} afe_clip;

typedef struct afe_job afe_job;       /* 后台任务，定义在后面 */

enum { AFE_PROPS_LOADING = 0, AFE_PROPS_READY, AFE_PROPS_FAILED };   /* 基本信息：在后台读着、读到了、读不了 */
enum { AFE_SIZE_NONE = 0, AFE_SIZE_RUNNING, AFE_SIZE_DONE };         /* 大小：没算、正在算、算出来了 */

typedef struct {
    mode_t mode;                    /* 权限位 */
    uid_t uid; gid_t gid;
    int64_t birth, mtime;           /* 创建、修改的时间（秒）*/
    bool is_link, hidden, locked;   /* 替身；隐藏项目；锁着的（uchg）*/
    char owner[64], group[64];      /* 所有者、群组的名字（查不到名字就是编号）*/
    char target[AFE_PATH_MAX];      /* 是替身时它指向哪里 */
    int direct;                     /* 文件夹：直接包含几项，数不出来是 -1。文件没有这一说，是 -1 */
    bool is_dir;                    /* 是文件夹还是文件（替身按它指向的东西算）*/
    uint64_t size, disk;            /* 文件：自己的字节数、磁盘占用（文件夹这两项是 0，大小要点「计算大小」）*/
    uint8_t kind;                   /* afe_kind：标题的图标和种类文案用它 */
    int err;                        /* 读不了时的 errno，0 是读到了 */
} afe_props_info;

typedef struct {
    uint64_t bytes, disk;           /* 里面的文件加起来多大；在磁盘上实际占多少 */
    int files, dirs, unreadable;    /* 几个文件、几个文件夹；没读到的项数（没权限、层级太深、中途变了）*/
} afe_props_size;

typedef struct {
    uint32_t gen;                   /* 第几次打开面板：后台回来的结果对不上就是过期的，扔掉 */
    char path[AFE_PATH_MAX];        /* 面板说的是哪个文件夹 */
    int state;                      /* AFE_PROPS_* */
    afe_props_info info;
    afe_job *info_job;              /* 正在后台读基本信息 */
    int size_state;                 /* AFE_SIZE_* */
    afe_props_size size;
    afe_job *size_job;              /* 正在后台统计大小，NULL 没在算 */
    /* 自测：最近一次统计被叫停时看到了多少项、从叫停到工作线程收手隔了多少毫秒（-1 没量）*/
    int dbg_stopped, dbg_seen;
    double dbg_stop_ms;
    cui_rect dbg_btn;               /* 「计算大小 / 停止 / 重新计算」那个按钮上一帧的矩形 */
} afe_props;

typedef struct afe_transfer afe_transfer;   /* 一次粘贴/副本，定义在后面 */

/* 收藏夹：把文件夹拖到侧栏上、或按 ⌘B，就多一项；在侧栏的「个人收藏」里列出来，
 * 存成文本文件，下次启动还在。名字可以自己起（ui_bookmarks.c 的管理窗口里）；没起的就是文件夹名，不另外存。
 * 文件里的顺序就是侧栏、菜单里的顺序，管理窗口里能挪 */
#define AFE_BOOKMARKS_MAX 64
typedef struct afe_bookmark { char path[AFE_PATH_MAX]; char name[AFE_NAME_MAX]; } afe_bookmark;

/* 「收藏夹」管理窗口（ui_bookmarks.c）。清单还是 afe_app.bookmarks 那一份，这里只有窗口自己的状态 */
typedef struct afe_bmgr {
    bool open;                      /* 窗口开着 */
    int sel;                        /* 选中的是第几个收藏，-1 没选中 */
    char search[128];               /* 只列名字或路径里有这些字的 */
    int shown[AFE_BOOKMARKS_MAX];   /* 这一帧列出来的是第几个收藏（按顺序）*/
    int shown_n;
    char edit_name[AFE_NAME_MAX];   /* 下面两栏正在编辑的：选中的那一项的名字、路径 */
    char edit_path[AFE_PATH_MAX];
    int editing;                    /* 上面两栏抄的是第几个收藏的，-1 还没抄（换了选中项要重抄）*/
    char path_err[96];              /* 路径那一栏回车时的问题，写在那一栏下面 */
    uint64_t exists, checked;       /* 位 i：第 i 个收藏的文件夹还在 / 这一项已经看过。没看过的不下结论 */
    afe_job *check;                 /* 后台正在看它们在不在，NULL 没有 */
    bool recheck;                   /* 路径、清单变了：这一趟看完还得再看一遍 */
    uint64_t check_gen;             /* 清单每变一回加一：比它旧的结果都不要 */
    char picked[AFE_PATH_MAX];      /* 系统的选择框刚挑回来的文件夹（空的就是还没挑回来）*/
    int picking_for;                /* 挑它是为了什么：-1 加一个新的，其余是改第几个收藏的路径 */
    bool reveal;                    /* 要把选中的那一行滚进可见范围 */
    bool del_held;                  /* delete 键按着没松：松开以前不再删下一项 */
    uint64_t clicked;               /* 上一次点中一行是第几帧（点两下进那个文件夹）*/
    int clicked_row;
    cui_id row_id;                  /* 上一帧选中的那一行的编号，和它是第几个收藏（滚进可见范围用）*/
    int row_id_for;
    float row_h;                    /* 上一帧量到的一行有多高 */
    /* 自测用：上一帧每一行的矩形（高为 0 就是这一帧没画出来），和几个按钮、输入框的矩形 */
    cui_rect dbg_rows[AFE_BOOKMARKS_MAX];
    cui_rect dbg_add, dbg_remove, dbg_up, dbg_down, dbg_pick, dbg_name, dbg_path, dbg_search, dbg_close;
    cui_rect dbg_side[8], dbg_side_menu; /* 侧栏里头 8 个收藏、它们的右键菜单里「管理收藏夹…」上一帧的矩形 */
    int checks;                     /* 一共看过几回（自测量「平时不看」用）*/
    int dbg_pick_todo;              /* 自测用：AFE_SELFTEST_PICK 里还剩几个没用的 */
} afe_bmgr;

/* 设置（settings.c）：一项是一个字符串，够不够用看以后——现在只存终端命令和一个开关 */
#define AFE_SETTINGS_MAX   64       /* 最多记这么多项（打开方式的规则一条占一项）*/
#define AFE_SET_VALUE_MAX 256       /* 一项的值最长这么多字符 */
#define AFE_THEME_PRESET_COUNT 4
typedef struct afe_setting { char key[32]; char value[AFE_SET_VALUE_MAX]; } afe_setting;

/* 应用内的拖动（drag.c）*/
typedef struct afe_drag {
    bool pending;                 /* 在项目上按下了左键，还没挪够远：可能只是点击 */
    bool active;                  /* 正拖着走 */
    bool has_folder;              /* 拖着的东西里有文件夹，才能加到侧栏 */
    int start_item;               /* 按下时所在的条目 */
    float x0, y0;                 /* 按下的位置 */
    char src_dir[AFE_PATH_MAX];   /* 项目来自哪个文件夹 */
    afe_name_list names;          /* 拖着的条目名 */
    bool over_sidebar;            /* 鼠标在侧栏上（可以放）*/
    bool over_tabs;               /* 鼠标在标签栏上（松手就在新标签页里打开）*/
} afe_drag;

/* 快速预览（quicklook.c、ui_quicklook.c）。面板里现在画的是什么 */
enum { AFE_QL_CLOSED = 0, AFE_QL_LOADING, AFE_QL_IMAGE, AFE_QL_PDF, AFE_QL_TEXT, AFE_QL_FOLDER, AFE_QL_INFO, AFE_QL_FAILED };
typedef struct afe_ql_line { int32_t off, len; } afe_ql_line;    /* 一行文本在 text 里的位置和长度 */
/* 渲染好的一页 PDF：翻回去的时候不用再渲染 */
typedef struct afe_ql_page { cui_texture tex; int w, h, page; } afe_ql_page;
#define AFE_QL_PAGES 3

typedef struct afe_ql {
    bool open;                      /* 面板开着 */
    bool native;                    /* macOS 上用系统的快速预览面板（native_mac.m），面板自己画、自己管大小 */
    int tab;                        /* 开面板时是哪一页标签：面板里列的就是这一页的目录（换页就收起来）*/
    int native_index;               /* 原生面板现在显示第几行：上次同步过去的值，对上了就不用动 */
    int mode;                       /* AFE_QL_* */
    char path[AFE_PATH_MAX], name[AFE_NAME_MAX];
    char base[150];                 /* 名字下面那行小字的基本部分：种类、大小、时间（发起时就写好）*/
    char extra[90];                 /* 那行小字里读完才知道的部分：尺寸、页数、行数……*/
    uint8_t kind;
    uint64_t size;
    int64_t mtime;
    uint64_t gen;                   /* 每换一个要预览的项目加一；比它旧的后台结果都扔掉 */
    afe_job *job;                   /* 正在为它干活的后台任务，NULL 没有。换了项目就叫它别干了 */
    bool loading;                   /* 内容还在后台读 */
    bool resync;                    /* 正在预览的这一项刚移到了废纸篓：列表重新读完以后换成光标落上的那一项 */
    bool del_held;                  /* delete 键按着没松：松开以前不再删下一项 */
    /* 图片：一张贴图。PDF：现在显示的贴图在 pages 里 */
    cui_texture tex;  int tex_w, tex_h;
    afe_ql_page pages[AFE_QL_PAGES];
    int page, want_page, pages_total;   /* PDF：开着第几页（1 起）、正在渲染第几页、一共几页 */
    bool page_loading;
    /* 文本 */
    char *text;  afe_ql_line *lines;  int line_count;  bool truncated;
    /* 文件夹 */
    afe_dir dir;  int shown;
    /* 画面（ui_quicklook.c）：缩放是"屏幕点 / 图片像素"，<= 0 是整幅放下；中心对着的图片坐标 */
    float zoom, cx, cy;
    float vzoom, vcx, vcy;          /* 现在画到的位置，平滑地靠近上面三个；vzoom <= 0 是还没定下来 */
    float fit;                      /* 整幅放下时的缩放（ui_quicklook.c 每帧按画面大小更新）*/
} afe_ql;

/* 框选（marquee.c）：在文件区域的空白处按下左键、拖出一个矩形，矩形碰到的项目都被选中 */
typedef struct {
    bool pending;       /* 在空白处按下了左键，还没挪出框来 */
    bool active;        /* 矩形正在画 */
    bool additive;      /* 按着 ⌘、⌃ 或 ⇧：原来选中的留着，矩形碰到的并进去 */
    float x0, y0;       /* 按下的位置（窗口坐标）*/
    float y_press;      /* 按下那一刻列表滚到了哪：矩形的一个角记在内容上，跟着行一起滚 */
    bool have_scroll;   /* y_press 量到了没有 */
    cui_rect rect;      /* 这一帧的矩形（窗口坐标，已经裁在可见范围里）*/
    uint8_t *base;      /* 按下那一刻的选择（按条目下标），Esc 取消时还原；NULL 没有 */
    int count;          /* base 有几个字节 */
    int cursor, anchor; /* 按下那一刻的光标和锚点 */
    uint64_t gen, pane; /* 按下那一刻这个页签的读取代号和身份：变了就对不上号，框选作废 */
    bool probed;        /* 已经让它滚过一次了 */
    bool instant;       /* 列表的滚动是一步到位的（系统设了"减少动效"）；不然是平滑过去的 */
    bool probe_set;     /* probe 记上了（没到头、下一帧看得出它到没到的时候才是 true）*/
    float probe;        /* 上一次让它滚到哪：下一帧看它到没到，就知道是哪一种 */
} afe_marquee;

/* 打开方式（openwith.c）：一个应用。名字是应用包的文件名去掉 .app（系统的应用跟着系统语言）*/
#define AFE_OW_NAME_MAX 96
typedef struct afe_ow_app { char name[AFE_OW_NAME_MAX]; char path[AFE_PATH_MAX]; } afe_ow_app;

/* 问过系统的「哪些应用能打开这种文件」。按文件类型各记一份，见 afe_openwith_list */
typedef struct afe_ow_list {
    char key[AFE_NAME_MAX + 8];       /* 扩展名（小写）；文件夹是 "\x01"；没有扩展名的文件是名字本身 */
    afe_ow_app def;                   /* 系统默认的应用，path[0] == 0 是没有 */
    afe_ow_app *apps;  int count;     /* 其余能打开的（按名字排好了），没有是 NULL */
    bool loading;                     /* 后台线程正在问 */
    double stamp;                     /* 上次问到结果的时刻 */
} afe_ow_list;

typedef struct afe_openwith {
    afe_ow_list lists[16];
    int list_count;
    /* 规则一行一条，画设置框用的：应用的名字、还在不在。打开设置框和规则变了的时候重算一遍
     * （afe_openwith_refresh），画的时候不用再去问系统 */
    struct { char ext[40]; char label[AFE_OW_NAME_MAX]; bool missing; } rows[AFE_SETTINGS_MAX];
    int rows_n;
    afe_ow_app *installed;  int installed_count;   /* 常见位置里装了哪些应用：设置框里的下拉框列的是它 */
    bool installed_loading;
    double installed_stamp;           /* 上次扫完的时刻 */
    bool open;                        /* 右键菜单里「打开方式 ›」的级联菜单开着 */
    bool dismiss;                     /* 级联菜单开着的时候按了 Esc：鼠标还停在这一项上也不马上再展开 */
    int wait;                         /* 鼠标挪到右键菜单的别的项上连续了几帧：满两帧才收起 */
    bool btn;                         /* 上一帧左键按着没有：用来认出「在「打开方式」这一项上松开了左键」*/
    uint64_t last_frame;              /* 上一次画右键菜单里的「打开方式」是第几帧：隔了几帧再画，就是菜单刚打开 */
    cui_rect box;                     /* 级联菜单上一帧占的那一块：鼠标在里面就不收起 */
    char ext[40];                     /* 设置框里正在输入的扩展名 */
    char last_ext[40];                /* 上一次是按哪个扩展名对的下拉框 */
    int last_count;                   /* 上一次下拉框列了几个应用（列表刚问回来时要对一下选中项）*/
    int sel;                          /* 设置框里下拉框选中的是第几个，-1 还没选 */
    char err[96];                     /* 设置框里点「添加」时的问题，写在那一行的下面 */
} afe_openwith;

typedef struct afe_ai afe_ai;                 /* AI 文件管理的状态，定义在 src/ai/ai_internal.h */

typedef struct afe_folder_view afe_folder_view;

typedef struct afe_app {
    afe_folder_view *folder_views;
    afe_filter filter_draft;
    char filter_min[32], filter_max[32];
    bool filter_open, sidebar_hidden;

    uint64_t filter_uid;
    char filter_path[AFE_PATH_MAX];
    cui_ctx *ui;                      /* 当前帧的上下文，动作里需要用（剪贴板等） */
    afe_ai *ai;                       /* AI 文件管理（面板、任务、设置里正在编辑的内容）。不带 AI 的构建里是 NULL */
    cui_app *ca;                      /* CUI 的应用（窗口、事件循环）。「跟着系统换明暗」的开关在它上面，main.c 建好后记下来（theme.c 用）*/
    afe_pane tabs[AFE_MAX_TABS];
    int tab_count, tab_active;
    uint64_t next_uid;                /* 给新页签发稳定身份 */

    afe_place places[48];
    unsigned favorite_exists;         /* 位 i：afe_favorites[i] 这个文件夹在不在。每次重建 places 时看一眼，界面不为此读盘 */
    int place_count;
    afe_thumb thumbs[AFE_THUMB_KEEP]; /* 缩略图缓存：按路径+修改时间对上号就用，不重新解码 */
    int thumb_n;
    char thumb_queue[24][AFE_PATH_MAX];   /* 等着解码的路径：可见的格子每帧来要，没有就排队 */
    int thumb_qn;
    afe_job *thumb_job;               /* 正在解码的那一个，NULL 没有（一次只解一张，翻照片才不抢） */
    float thumb_size;                 /* 缩略图格子的边长（设置里的 thumb_size，64–256） */
    bool thumb_dirty;                 /* 滑块拖过了还没存盘：停下来那一帧存 */
    float photo_size;                 /* 照片视图的目标行高（设置里的 photo_size，96–400） */
    bool photo_dirty;                 /* 同上：滑块停下来才存盘 */
    afe_job *dim_job;                 /* 正在扫图片尺寸的后台任务，NULL 没有 */
    bool volume_ejecting;             /* 侧栏上有一个卷正在推出：按钮先不接第二次 */
    afe_job *volume_eject_job;        /* 推出用的后台任务，NULL 没有 */
    const char *dbg_eject_find;       /* 自测用：要找的卷名，侧栏里对上号的才记 */
    cui_rect dbg_eject;               /* 自测用：那个卷行上「推出」按钮上一帧的矩形（本地磁盘不给按钮） */
    int dbg_eject_n;                  /* 自测用：这一帧侧栏上有几个「推出」按钮 */

    afe_clip clip;                    /* 文件剪贴板 */
    afe_job *jobs;                    /* 运行中的后台任务，最新的在最前 */
    afe_bookmark bookmarks[AFE_BOOKMARKS_MAX];   /* 收藏夹：拖到侧栏的、⌘B 收藏的文件夹 */
    int bookmark_count;
    afe_bmgr bmgr;                   /* 「收藏夹」管理窗口（开着的时候它是模态的）*/
    afe_drag drag;                    /* 正在进行的应用内拖动 */
    afe_marquee mq;                   /* 正在进行的框选 */
    afe_openwith ow;                  /* 打开方式 */
    afe_ql ql;                        /* 快速预览 */
    afe_props props;                  /* 文件夹的「属性」面板 */
    afe_setting settings[AFE_SETTINGS_MAX];
    bool theme_pending;             /* 本帧绘制后应用明暗和基础主题色 */
    bool theme_colors_loaded;       /* 配色文件读取成功或尚未创建时，才允许写入 */
    char theme_colors[AFE_THEME_PRESET_COUNT][2][AFE_SET_VALUE_MAX];
    int setting_count;
    unsigned term_found;              /* terminal.c 的检测结果的位图，每一位对应 afe_terminals 的一项 */
    bool term_scanning;               /* 后台线程正在检测装了哪些终端 */
    cui_rect tab_rects[AFE_MAX_TABS]; /* 每个标签页上一帧的矩形（ui_tabs.c 写）：右键点的是哪个、拖放落在哪个上 */
    cui_rect tab_strip;               /* 标签栏下面那条色条上一帧的矩形，横贯整个窗口 */
    int tab_menu;                     /* 标签栏右键菜单说的是第几个标签页，-1 没开 */
    uint64_t tab_menu_frame;          /* 右键菜单是哪一帧打开的 */
    uint64_t tab_color_uid;           /* 正在给哪个标签页挑颜色（页签的稳定身份），0 没有。认身份不认下标：挑到一半
                                     * 标签页挪了位还涂在它身上，关掉了就谁也不涂 */
    bool tab_color_open;              /* 右键菜单里点了「颜色…」：选择框还没开出来（见 ui_tabs.c 的 afe_ui_tabs）*/
    bool tab_jump;                    /* 标签页右键菜单里「跳转到收藏的文件夹」的级联菜单该不该开着（鼠标停在那一项上）*/
    int tab_jump_wait;                /* 鼠标挪到右键菜单的别的项上连续了几帧：满两帧才收起级联菜单，斜着往里走时不会擦着就关 */
    bool fav_btn;                     /* 上一帧左键按着没有：用来认出「在「跳转到」那一项上松开了左键」*/
    bool session_dirty;               /* 开着的标签页变了，session 还没存盘 */

    /* 对话框 */
    bool dlg_new_folder, dlg_new_file, dlg_rename, dlg_trash, dlg_delete, dlg_ql_delete, dlg_conflict, dlg_shortcuts, dlg_about;
    bool dlg_settings;
    bool dlg_goto;                   /* 「前往文件夹」的对话框（ui_dialogs.c）*/
    bool dlg_props;                  /* 「属性」面板（ui_props.c）*/
    char goto_text[AFE_PATH_MAX];    /* 里面正在输入的路径 */
    char goto_err[AFE_PATH_MAX + 64]; /* 上一次回车时的问题：显示在输入框下面，对话框不关 */
    char dlg_text[AFE_NAME_MAX];
    char set_cmd[AFE_SET_VALUE_MAX];  /* 设置框里正在编辑的终端命令 */
    int set_scroll_tab;               /* 内容滚动区上次显示的页签，-1 表示刚打开设置 */
    int set_tab;                      /* 设置框左边竖向标签：AFE_SET_TAB_* */
    char dlg_target[AFE_PATH_MAX];
    afe_transfer *pend_transfer;      /* 等用户选同名处理方式的搬运 */
    int pend_conflicts;

    /* 提示条：afe_note 只置位，afe_ui_note 在下一帧排一次 toast */
    char note[256];
    bool note_pending;
    cui_tone note_tone;

    bool show_perf;                 /* 状态栏右下角显示内存占用量（⌘I 切换）。键名和字段名是早先"性能信息"时候留下的 */
    bool focus_search;
    uint64_t menu_open_frame;        /* 最近一次确认右键菜单打开的帧号 */
    int menu_action;                 /* 系统菜单里刚选中的动作（menu.c），下一帧开头执行 */
    bool native_menu;                /* 系统菜单栏建出来了没有 */

    /* 性能统计（main.c 写入） */
    double frame_ms_avg, frame_ms_max;
    double frame_ms_max_steady;      /* 启动头几帧之后的峰值：日常使用时最慢的一帧 */
    uint64_t frames;

    /* 运行状态（ui_status.c）：状态栏右下角的内存占用量，和点开以后的「运行状态」小窗 */
    bool status_open;                /* 小窗开着。CUI 那边按 Esc、点了别处把它收起来，下一帧跟着改回去 */
    int64_t mem_bytes;               /* 这个进程现在占的内存（字节）；0 是还没问过，-1 是问不到 */
    double mem_sampled_at;           /* 上一次问系统是什么时候（秒，cui_time） */
    bool status_pill_hot, status_pill_pressed;   /* 上一帧鼠标在不在那个胶囊上、按没按下（画胶囊的底色用）*/
    cui_rect dbg_status_pill;        /* 自测用：状态栏右下角那个内存占用量上一帧的矩形（没画出来就是高为 0）*/

    /* 本程序自己的 CPU 占用（res.c 写）：「运行状态」小窗开着的时候才量 */
    bool status_res_started;         /* 这次打开小窗以后，CPU 的取样窗口起过算了没有（ui_status.c 用）*/
    float self_cpu;                  /* 最近一个整秒的平均 CPU 占用（%）；-1 是还没量出来 */
    double res_t0;                   /* 这个取样窗口从哪一刻开始（秒，cui_time）；0 还没开始 */
    double res_fade_until;           /* 小窗刚打开、界面还在为它淡入出帧的这一段到哪一刻为止；0 没有 */
    uint64_t res_cpu_ns;             /* 那一刻累计用掉的处理器时间（纳秒）*/

    /* 自测：记录布局矩形，供合成输入注入用 */
    bool selftest;
    bool dumped;                     /* 自测的视图转储已经打过一次 */
    cui_rect dbg_row[6];
    cui_rect dbg_resident;           /* 设置框里的「常驻系统状态栏」勾选框 */
    cui_id dbg_resident_id;          /* 同上的控件编号（自测滚动到它）*/
    /* 自测用：上一帧的控件矩形，合成输入照着它去点。各格是谁写的、存的是什么：
     *   [0] [1] 列表的第一、二行      [2] 设置框里第一个第三方的终端
     *   [3] 标签栏：选色的画布，或右键菜单里的「关闭其他标签页」
     *   [4] 设置框里的「启动时恢复上次的标签页」
     *   [5] 设置框里个人收藏那一栏的第 AFE_DBG_FAVORITE 项的勾选框
     * 一格只能有一个地方写，不然会互相盖掉 */
    int dbg_row_count;
    int dbg_pick;                     /* 自测用：设置框里记下的那个单选项是表里的第几项（矩形在 dbg_row[2]），0 没有 */
    int dump_after;                   /* 自测用：视图转储最早等到第几帧（场景里有稍后发生的动作时用）*/
    int dbg_fg[3];                    /* 自测用：termfg 场景的三个观测值（见 main.c）*/
    bool dbg_menu_seen;               /* 自测用：modclick 场景里，这中间右键菜单开过没有 */
    cui_rect dbg_list;                /* 自测用：文件区域上一帧的矩形（空白处右键点在它的空白部分）*/
    cui_rect dbg_menu[3];             /* 自测用：空白处右键菜单里「新建文件夹」「新建文件」「粘贴」上一帧的矩形
                                       * （高为 0 就是这一帧没画出来。每帧开头清零，见 main.c 的 selftest_step）*/
    int dbg_q;                      /* 自测用：快速预览解码结果的抽查值（见 quicklook.c 的 probe）*/
    cui_rect dbg_ql;                /* 自测用：预览面板里那张画面上一帧的矩形（滚轮要打在上面）*/
    /* 自测用：收藏夹相关的上一帧矩形（ui_favorites.c 写；高为 0 就是这一帧没画出来）。
     *   [0] 标签页右键菜单里的「跳转到收藏的文件夹」
     *   [1] 级联菜单里的第一项（级联菜单开没开，看它的高）
     *   [2] 级联菜单里最后一个收藏的下一行（收藏多了要在里面滚动时是最后一个收藏，平时是「收藏这个文件夹」）
     *   [3] 级联菜单最底下的「管理收藏夹…」*/
    cui_rect dbg_fav[4];
    int dbg_key[2];                  /* 自测用：⌘ 键被谁接走了（afe_native_test_key 的返回值：1 窗口里的视图，2 系统菜单）*/
    cui_rect dbg_filter_type, dbg_filter_apply, dbg_sidebar_toggle;
    cui_rect dbg_view_mode[AFE_VIEW_COUNT], dbg_view_size, dbg_view_slider;
    int dbg_title;                   /* 自测用：标题栏那一行上几个地方按鼠标，哪些算空白处（titlehit 场景）*/
    bool blank_hover;                /* 这一帧鼠标底下是文件区域的空白处（ui_dialogs.c 的 afe_ui_file_area_begin 写）*/
    cui_rect dbg_ctx[5];              /* 自测用：右键菜单里「打开」「在访达中显示」「重命名」「彻底删除…」「属性」上一帧的矩形 */
    int dbg_argv;                    /* 自测用：最近一次 afe_launch_argv 带了几个参数 */
    int dbg_launches;                /* 自测用：自测里一共让 afe_launch_argv 启动过几次（它不真的启动）*/
    char dbg_args[2][1024];          /* 自测用：头一次、最近一次 afe_launch_argv 的参数表，参数之间用 | 隔开 */
    cui_rect dbg_del_btn;            /* 自测用：「彻底删除」确认框里那个「删除」按钮上一帧的矩形 */
    cui_rect dbg_thumb;              /* 自测用：缩略图视图里头一个画出来的格子上一帧的矩形 */
    cui_rect dbg_photo;              /* 自测用：照片视图里头一张照片上一帧的矩形 */
    cui_rect dbg_tabcolor_item;      /* 自测用：标签页右键菜单里「颜色…」上一帧的矩形 */
    int dbg_tabcolor;                /* 自测用：挑颜色这一档的状态：1 正在挑，2 选择框开着，4 这次运行里它开出来过 */
    int dbg_props_delay_us;          /* 自测用：属性面板统计大小时每看 128 项睡这么久（把统计拖慢，好在中途叫停）*/
    double dbg_props_cancel_ms;      /* 自测用：叫停那一刻（毫秒，props.c 的时钟）*/
    double dbg_props_scan_start_ms;  /* 自测用：这一趟统计是哪一刻开始的（0 没在算）*/
    double dbg_props_scan_ms;        /* 自测用：这一趟统计从头到尾用了多久 */
    int dbg_props_scan_frames;       /* 自测用：开始时记下已经出了多少帧，收尾时换成那段时间里出的帧数 */
    double dbg_props_scan_peak_ms;   /* 自测用：那段时间里最慢的一帧 */
    /* 自测用：「打开方式 ›」里各个应用上一帧的矩形和它们是哪个应用（ui_openwith.c 每帧重写）*/
    int dbg_ow_count;
    struct { cui_rect rect; char path[AFE_PATH_MAX]; } dbg_ow[12];
    cui_rect dbg_ow_row;             /* 自测用：右键菜单里「打开方式」那一项上一帧的矩形 */
    cui_rect dbg_ow_other;           /* 自测用：级联菜单里「其他应用…」上一帧的矩形 */
    cui_rect dbg_ow_reset;           /* 自测用：级联菜单里「恢复系统默认」上一帧的矩形 */
    cui_rect dbg_ow_add[3];          /* 自测用：设置框里扩展名输入框、应用下拉框、「添加」上一帧的矩形 */
    cui_rect dbg_ow_rm[2];            /* 自测用：设置框里头两条规则各自的「移除」上一帧的矩形 */
    char dbg_ow_sel_path[AFE_PATH_MAX];   /* 自测用：设置框里下拉框此刻选中的应用是哪个 */
    char dbg_ow_first_path[AFE_PATH_MAX]; /* 自测用：设置框里下拉框的选项里头一个应用是哪个 */
    bool dbg_ow_textedit;            /* 自测用：「打开方式 ›」的列表里有没有系统自带的「文本编辑」（哪台 Mac 上都有）*/
    cui_rect dbg_exec;               /* 自测用：看得见的头一个可执行文件，它那个「可执行」徽标上一帧的矩形
                                        * （列表视图里徽标在名称列末尾，图标视图里在名字底下。高为 0 就是这一帧没画出来）*/
    unsigned list_cols;              /* 自测用：列表视图这一帧画了哪几列（位号同 afe_sort_key，view_list.c 每帧写）*/
    cui_rect dbg_theme_seg;          /* 自测用：设置框「外观」里那一段选择器上一帧的矩形（ui_settings.c 每帧重写）*/
    cui_rect dbg_accent[CUI_ACCENT_COUNT];   /* 自测用：主题色的色块上一帧的矩形，下标同 cui_accent */
    cui_rect dbg_palette_preset;
    cui_rect dbg_palette_picker;
    cui_rect dbg_palette_save;
    cui_rect dbg_palette_reset;
    cui_rect dbg_set_tab[7];         /* 自测用：设置框左边竖向标签上一帧的矩形（下标同 AFE_SET_TAB_*）*/

    /* 标题栏那一行（就是工具栏那一行）上一帧的矩形：整行，和里面三个控件的。
     * 鼠标在空白处按下时窗口被拖走，不交给界面（afe_title_blank，由 native_mac.m 来问）*/
    struct { cui_rect row, tools, search, filter, gear; } title;
    cui_rect filearea;                /* 文件区域上一帧的矩形。native_mac.m 只把这一片里的 ⌃ 点接成加选（afe_in_file_area）*/

    /* 延迟动作：行/格子/表头里触发的动作不能当场改目录
     * （会释放正在遍历的条目表和视图索引），统一留到下一帧开头执行 */
    int pend_kind;
    int pend_item;
    afe_sort_key pend_key;
    char pend_path[AFE_PATH_MAX];
    char pend_name[AFE_NAME_MAX];    /* 跟路径配套的一个名字（AFE_PEND_TAB_OPEN：到了以后要选中的那一项）*/
} afe_app;

/* 粘贴时遇到同名项目的处理方式 */
typedef enum { AFE_CONFLICT_ASK = 0, AFE_CONFLICT_SKIP, AFE_CONFLICT_KEEP_BOTH, AFE_CONFLICT_REPLACE } afe_conflict_policy;

/* 一次粘贴或制作副本：把 src_dir 里的 names 搬到 dst_dir。在后台任务里跑 */
struct afe_transfer {
    afe_app *a;
    bool move;
    afe_conflict_policy policy;
    char src_dir[AFE_PATH_MAX], dst_dir[AFE_PATH_MAX];
    char **names;  int count;
    char **final_names;           /* 搬完后的实际名字（"保留两者"会改名），用来在目标里选中 */
    uint64_t dst_uid, src_uid;    /* 完成后要刷新的页签，0 表示不用 */
    int ok, skipped, failed;      /* 工作线程写 */
    volatile int moved_items;     /* 已经搬完几项：界面线程据此隔一阵刷新一次目标文件夹 */
    int shown;                    /* 以下两个只有界面线程碰 */
    double last_refresh;
    char error[512];
};

/* 一次彻底删除：paths 是完整路径。在后台任务里跑 */
typedef struct afe_delete_req {
    afe_app *a;
    char **paths;  int count;
    uint64_t pane_uid;            /* 完成后要刷新的页签 */
    afe_name_list select;         /* 删完按它恢复选中项（都找不到了就选中同一位置上的那一项）*/
    bool ql;                      /* 快速预览里发起的：删完让面板接着预览挨着的那一项，提示条里写上名字 */
    int ok, failed;
    char error[512];
} afe_delete_req;

/* ------------------------------------------------------------------ */
/* 属性面板（props.c 读信息和统计大小，ui_props.c 画面板）              */
/* ------------------------------------------------------------------ */
void afe_properties(afe_app *a);                           /* 右键菜单里的「属性」：说的是选中的那个文件夹 */
void afe_props_show(afe_app *a, const char *path);         /* 打开面板，说的是这个文件夹 */
void afe_props_close(afe_app *a);                          /* 关掉面板；正在统计的话立刻叫停 */
void afe_props_size_start(afe_app *a);                     /* 「计算大小」 */
void afe_props_size_stop(afe_app *a);                      /* 「停止」：面板不关，统计不算了 */
void afe_props_frame(cui_ctx *ui, afe_app *a);             /* 每帧一次：面板已经关了就把后台任务收掉 */
void afe_props_release(afe_app *a);                        /* 退出 */
void afe_ui_props_dialog(cui_ctx *ui, afe_app *a);         /* ui_props.c */

/* ------------------------------------------------------------------ */
/* 后台任务（jobs.c）                                                  */
/* ------------------------------------------------------------------ */
typedef void (*afe_job_work)(afe_job *j);   /* 在工作线程里跑：只碰磁盘和 j 上的计数，不碰界面状态 */
typedef void (*afe_job_done)(afe_job *j);   /* 回到界面线程：收尾，并释放 user 与 j */

enum { AFE_JOB_LOAD = 0, AFE_JOB_TRANSFER, AFE_JOB_DELETE, AFE_JOB_LAUNCH, AFE_JOB_QUICKLOOK, AFE_JOB_PROPS, AFE_JOB_AI };
/* LAUNCH、QUICKLOOK、PROPS、AI：状态栏不画（一闪而过，或者进度画在别处）*/

struct afe_job {
    int kind;                     /* AFE_JOB_*：状态栏据此决定画读取提示还是进度条 */
    afe_job_work work;
    afe_job_done done;
    void *user;                   /* 任务的参数与结果，由 done 释放 */
    volatile int cancel;          /* 界面线程置 1，工作函数看到后尽快收手 */
    volatile int measured;        /* 总量统计出来了（之前进度条是不定的）*/
    volatile int foreground;      /* 启动类任务：子进程过了等待时间还没退出，界面不用再等它 */
    volatile uint64_t done_bytes, total_bytes;
    volatile int done_items, total_items;
    int wake_ms;                  /* 界面隔多久看它一次进度（毫秒），只有界面线程碰；0 是默认的 16 */
    char title[96];               /* 进度条上的名字 */
    afe_job *next;                /* 完成队列，jobs.c 内部用 */
    afe_job *app_next;            /* a->jobs 链表，只有界面线程碰 */
};

/* 起一个线程跑 work；跑完后由最近一次 afe_jobs_poll 在界面线程上调用 done。
 * 起不了线程时改为当场跑完（宁可不流畅也不能不做）*/
afe_job *afe_job_run(afe_app *a, afe_job_work work, afe_job_done done, void *user, const char *title);
/* 同上，但起不了线程时返回 NULL、什么都不做（user 还是调用方的）：给「可以不做的事」用，
 * 比如统计文件夹大小——把它放到界面线程上跑会把界面卡住 */
afe_job *afe_job_run_async(afe_app *a, afe_job_work work, afe_job_done done, void *user, const char *title);
bool afe_job_cancelled(const afe_job *j);
void afe_job_cancel(afe_job *j);
/* 界面不再等它了：它跑完之前也不为它申请唤醒（结果回来时照常收尾）*/
void afe_job_unwatch(afe_job *j);
/* 工作线程里汇报进度：bytes / items 为 0 的那一项不计 */
void afe_job_add(afe_job *j, uint64_t bytes, int items);
void afe_job_set_total(afe_job *j, uint64_t bytes, int items);
/* 界面线程读进度：不想要的指针传 NULL */
void afe_job_read(const afe_job *j, uint64_t *done_bytes, uint64_t *total_bytes, int *done_items, int *total_items, bool *measured);

enum {
    AFE_PEND_NONE = 0,
    AFE_PEND_OPEN_ITEM,
    AFE_PEND_OPEN_SELECTED,        /* 把选中的都打开（选了几项时右键菜单里的「打开」）*/
    AFE_PEND_GO,
    AFE_PEND_SORT,
    AFE_PEND_RELOAD,
    AFE_PEND_REMOVE_BOOKMARK,     /* pend_item：书签的下标 */
    AFE_PEND_BOOKMARK_TOGGLE,     /* pend_path：要收藏（或取消收藏）的文件夹，见 afe_bookmark_toggle */
    AFE_PEND_TAB_GO,               /* pend_item：标签页的下标，pend_path：要去的文件夹 */
    AFE_PEND_TAB_OPEN,             /* 新开一个标签页：pend_path 是文件夹，pend_name 是到了以后要选中的那一项（空的不选）*/
    AFE_PEND_OPENWITH_SETTINGS,    /* 打开设置框，让「打开方式」那一栏的扩展名先填好：pend_name 是扩展名（空的不填）*/
    AFE_PEND_AI_SETTINGS,          /* 打开设置框，滚到「AI」那一栏（右键菜单里的「AI 设置…」）*/
    AFE_PEND_BMGR,                 /* 打开「收藏夹」管理窗口：pend_item 是先选中的那一个，-1 不选 */
};

/* ------------------------------------------------------------------ */
/* fs.c                                                                */
/* ------------------------------------------------------------------ */
void afe_dir_free(afe_dir *d);
typedef enum { AFE_LOAD_OK = 0, AFE_LOAD_ERROR = -1, AFE_LOAD_SLOW = 1 } afe_load_status;
/* 读入目录全部条目（含隐藏项）；隐藏项的过滤在 rebuild_view 里做。
 * budget_ms >= 0 时在调用线程上最多花这么久：超时就丢掉已读的，把 *d 清空到只剩 path，
 * 返回 AFE_LOAD_SLOW，由调用方转给后台线程；budget_ms < 0 表示不限时。
 * 可以在任意线程上调用：排序不用全局状态，两个线程各排各的目录互不影响 */
afe_load_status afe_dir_load(afe_dir *d, const char *path, double budget_ms);
void afe_dir_rebuild_view(afe_dir *d, afe_sort_key key, bool desc, const char *query, bool show_hidden, const afe_filter *filter);
const char *afe_entry_name(const afe_dir *d, int i);
afe_kind afe_kind_of(const char *name, bool is_dir);   /* 按扩展名认种类（fs.c 列表行用的同一个）*/
const char *afe_kind_label(afe_kind k);
const char *afe_kind_icon(afe_kind k);
cui_color   afe_kind_color(cui_ctx *ui, afe_kind k);
/* 图标和颜色按种类来，只有可执行文件例外：换成终端的图标、用醒目的颜色（两个视图共用）*/
const char *afe_entry_icon(const afe_entry *e);
cui_color   afe_entry_color(cui_ctx *ui, const afe_entry *e);
/* 权限写成 chmod 的写法：755、644；带 setuid / setgid / sticky 的是四位，4755。
 * mode 是 0（读不到）写 "—" */
void afe_fmt_mode(uint16_t mode, char *out, size_t cap);
/* 权限写成 ls -l 那一串：drwxr-xr-x。setuid、setgid、sticky 写成 s / S / t / T。out 至少 12 个字节 */
void afe_mode_string(mode_t mode, char out[12]);
void afe_fmt_size(uint64_t bytes, char *out, size_t cap);
void afe_fmt_time(int64_t t, char *out, size_t cap);
int  afe_view_row_of_item(const afe_dir *d, int item);

/* ------------------------------------------------------------------ */
/* nav.c                                                               */
/* ------------------------------------------------------------------ */
void afe_path_join(char *out, size_t cap, const char *dir, const char *name);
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

/* ------------------------------------------------------------------ */
/* ops.c                                                               */
/* ------------------------------------------------------------------ */
/* 下面这些是一瞬间就完的事，直接在界面线程上调用 */
bool afe_op_mkdir(const char *dir, const char *name, char *err, size_t errcap);
bool afe_op_touch(const char *dir, const char *name, char *err, size_t errcap);   /* 新建空文件 */
bool afe_op_rename(const char *path, const char *new_name, char *err, size_t errcap);
bool afe_op_trash(const char *path, char *err, size_t errcap);
/* 在 dirfd（打开着的文件夹）里改名：目标已经有了就失败，绝不覆盖（给 AI 改名用，见 ops.c）*/
bool afe_op_rename_at(int dirfd, const char *from, const char *to, char *err, size_t errcap);
/* 打开文件不在这里：见 openwith.c 的 afe_open_with（按设置里的打开方式挑应用）*/
bool afe_op_exists(const char *path);
bool afe_op_is_dir(const char *path);
bool afe_op_same_volume(const char *a, const char *b);   /* 之间 rename 能不能直接成功 */
/* 在 dir 里给 base 找一个不重名的名字：base 2、base 3 …（文件名把序号插在扩展名前）*/
void afe_op_unique_name(const char *dir, const char *base, char *out, size_t cap);

/* 下面这些可能很慢，只能放在后台任务（jobs.c）里跑；分块检查取消并汇报进度。
 * 目标已存在时一律失败，绝不悄悄覆盖——要不要替换由调用方决定 */
void afe_op_measure(const char *path, afe_job *j, uint64_t *bytes, int *items);  /* 递归统计，给进度条用 */
bool afe_op_copy(const char *src, const char *dst, afe_job *j, char *err, size_t errcap);
bool afe_op_move(const char *src, const char *dst, afe_job *j, char *err, size_t errcap);  /* 同卷 rename，跨卷 拷贝+删除 */
bool afe_op_delete(const char *path, afe_job *j, char *err, size_t errcap);      /* 整棵树删掉，不进废纸篓 */

/* ------------------------------------------------------------------ */
/* bookmarks.c —— 收藏夹                                               */
/* ------------------------------------------------------------------ */
void afe_bookmarks_load(afe_app *a);          /* 启动时从文件读进来 */
void afe_bookmarks_save(const afe_app *a);    /* 一有增删就存盘 */
bool afe_bookmarks_add(afe_app *a, const char *path);   /* 只加进内存，满了返回 false；调用方负责存盘 */
void afe_bookmarks_remove(afe_app *a, int index);       /* 从内存摘掉并存盘 */
bool afe_sidebar_has(const afe_app *a, const char *path);   /* 内置位置或收藏里已经有了 */
int afe_bookmark_index(const afe_app *a, const char *path);   /* 这个路径是第几个收藏，-1 是没收藏 */
/* 在菜单里显示的名字：自己起过的就是它；没起的就是文件夹名，几个收藏同名、分不清时，
 * 前面带上上一级的文件夹（"c › sub"）*/
void afe_bookmark_label(const afe_app *a, int index, char *buf, size_t cap);
const char *afe_bookmark_icon(const char *path);     /* 收藏的项目用哪个图标（.app 用盒子，别的用文件夹）*/
void afe_bookmark_toggle(afe_app *a, const char *path);   /* ⌘B：没收藏就收藏，收藏了就取消；结果用提示条说一声 */
/* 管理窗口里的增、改、排序（ui_bookmarks.c）。改了都存盘 */
bool afe_bookmarks_set_name(afe_app *a, int index, const char *name);   /* 自己起的名字，空的就是用文件夹名 */
bool afe_bookmarks_set_path(afe_app *a, int index, const char *path);   /* 换一个文件夹。已经收藏过的、侧栏里本来就有的不换 */
bool afe_bookmarks_move(afe_app *a, int index, int delta);              /* 挪一格（-1 / 1）。已经在头上或尾上返回 false */
int  afe_bookmarks_add_path(afe_app *a, const char *path);              /* 加一个，返回它的序号；已经有了、侧栏里本来就有的返回 -1，满了返回 -2 */

/* ------------------------------------------------------------------ */
/* ui_bookmarks.c —— 「收藏夹」的管理窗口：增删改查、挪顺序               */
/* ------------------------------------------------------------------ */
void afe_bmgr_open(afe_app *a, int index);    /* 打开窗口，先选中第 index 个（-1 就留着上回选中的）*/
void afe_ui_bookmarks(cui_ctx *ui, afe_app *a);   /* 每帧一次：窗口没开就什么都不画 */
void afe_bmgr_release(afe_app *a);            /* 退出 */

/* ------------------------------------------------------------------ */
/* ui_favorites.c —— 收藏夹的列表：标签页右键菜单里的级联菜单（系统菜单栏的「收藏夹」菜单在 menu.c，列的也是这一份）*/
/* ------------------------------------------------------------------ */
/* 列出收藏了的文件夹，点中一个返回它是第几个，没点返回 -1。
 * current 不是 NULL 时，和它相同的那个收藏打上勾；first / last（可以是 NULL）拿回这一帧
 * 第一行、最后一行的矩形（自测用）。在菜单里面调用：弹出层的编号跟着所在的作用域走 */
int afe_ui_favorite_rows(cui_ctx *ui, afe_app *a, const char *current, cui_rect *first, cui_rect *last);
void afe_ui_tab_jump(cui_ctx *ui, afe_app *a, int tab);     /* 标签页右键菜单里的「跳转到收藏的文件夹 ›」和它的级联菜单 */

/* ------------------------------------------------------------------ */
/* settings.c —— 设置的读写，以及用户数据文件的公共读写                */
/* ------------------------------------------------------------------ */
/* 用户数据目录下的一个文件：个人文件夹下的 .FileExplorer/ 里。自测用环境变量 env 把它指到沙盒里，免得动到真的 */
void afe_user_data_file(const char *env, const char *name, char *out, size_t cap);
/* 用户数据目录本身：个人文件夹下的 .FileExplorer/（AI 的操作记录、技能文件夹放在它下面） */
void afe_user_data_dir(char *out, size_t cap);
/* 存放的位置换过两次（最早在 ~/Library/Application Support/ai-file-explorer/，后来在
 * ~/.ai-file-explorer/，现在在 ~/.FileExplorer/）。启动的时候、读这几个文件之前调一次：
 * 旧位置上的挪到新的位置，新的位置上已经有了的不动 */
void afe_user_data_upgrade(void);
/* 写文件的两个半截：begin 建好目录、打开旁边的临时文件；end 关掉它并改名顶替正式文件
 * （写到一半出错不会留下半份） */
FILE *afe_user_data_begin(const char *file, char *tmp, size_t tmpcap);
/* 同上，但文件一建出来就只有本人能读写（权限 600）：给里面会放密钥的文件用（设置文件）*/
FILE *afe_user_data_begin_private(const char *file, char *tmp, size_t tmpcap);
bool  afe_user_data_end(FILE *fp, const char *file, const char *tmp);

void afe_settings_load(afe_app *a);                        /* 启动时从文件读进来 */
const char *afe_settings_get(const afe_app *a, const char *key);   /* 没有这一项返回 "" */
/* 改一项并立刻存盘：已有的覆盖，没有的加在末尾；值为空就把这一项删掉。
 * 表满了存不进去时返回 false（内存里不变） */
bool afe_settings_set(afe_app *a, const char *key, const char *value);
bool afe_settings_set_persistent(afe_app *a, const char *key, const char *value); /* 存盘失败时保留原值 */

/* ------------------------------------------------------------------ */
/* theme.c —— 外观：浅色还是深色、用哪种主题色                           */
/* ------------------------------------------------------------------ */
/* 明暗有三种选法。AFE_THEME_SYSTEM 跟着系统走，没设置过的也是它 */
enum { AFE_THEME_SYSTEM = 0, AFE_THEME_LIGHT, AFE_THEME_DARK, AFE_THEME_COUNT };
#define AFE_ACCENT_DEFAULT CUI_ACCENT_BLUE    /* 没设置过的主题色 */
int  afe_theme_mode(const afe_app *a);            /* 设置里选的是哪一种（AFE_THEME_*）*/
const char *afe_theme_mode_name(int mode);        /* 设置文件里的写法：system / light / dark */
cui_accent afe_theme_accent(const afe_app *a);    /* 设置里的主题色，没设置过就是 AFE_ACCENT_DEFAULT */
/* 启动时建窗口用的：明暗，和要不要跟着系统走（main.c 把它们交给 cui_app_create）。
 * 自测、截图用的 AFE_THEME=light|dark 比设置优先：固定成那一种，也不跟着系统走 */
cui_theme_mode afe_theme_startup(const afe_app *a, bool *follow_system);
/* 按设置把外观用上（改了设置以后调）。要在界面画着的时候调：用到的 cui_ctx、cui_app 是 main.c 记在 a->ui、a->ca 上的 */
void afe_theme_apply(afe_app *a);
bool afe_theme_begin_palette(afe_app *a, cui_color base[CUI_TOKEN_COUNT]);
void afe_theme_palette_load(afe_app *a);
void afe_theme_end_palette(afe_app *a, const cui_color base[CUI_TOKEN_COUNT]);
int afe_theme_preset(const afe_app *a);
int afe_theme_preset_count(void);
const char *afe_theme_preset_label(int preset);
void afe_theme_set_preset(afe_app *a, int preset);
int afe_theme_color_count(void);
const char *afe_theme_color_label(int slot);
cui_color afe_theme_color(cui_ctx *ui, int slot);
bool afe_theme_color_is_custom(const afe_app *a, int slot);
bool afe_theme_set_color(afe_app *a, int slot, const cui_color *color); /* NULL 恢复此项 */
void afe_theme_set(afe_app *a, int mode);         /* 换明暗：马上生效，并且存盘 */
void afe_theme_set_accent(afe_app *a, cui_accent accent);   /* 换主题色：同上 */
/* 设置里代表某种主题色的那个色块该画成什么颜色（当前明暗下的）*/
cui_color afe_theme_swatch(cui_ctx *ui, cui_accent accent);

/* ------------------------------------------------------------------ */
/* terminal.c —— "在终端中打开"用哪个终端                               */
/* ------------------------------------------------------------------ */
typedef struct afe_terminal_app { const char *label, *bundle, *command; } afe_terminal_app;
/* 认得的终端。命令里的 -b 是 bundle id：应用改名、挪了地方都不受影响。
 * 多数终端把文件夹直接交给它就行；kitty 这些不认"打开这个文件夹"，要用自己的选项
 * 指定工作目录，而 --args 后面的参数只在启动新实例时才传得进去，所以要带 -n。
 * 最多 32 项（检测结果按位存） */
extern const afe_terminal_app afe_terminals[];
extern const int afe_terminal_count;
int  afe_terminal_preset_of(const char *command);   /* 是哪个终端的默认命令；自定义返回 -1 */
/* "在终端中打开"实际用的命令：设置里的那一行，没设过就是系统自带的终端 */
const char *afe_terminal_command(const afe_app *a);
/* 在后台线程上查一遍表里的终端装了哪些，结果写进 a->term_found（不改设置）*/
void afe_terminal_scan(afe_app *a);
/* 命令有没有问题（是空的、引号没成对、拆出来放不下）：有问题时 err 里写原因，返回 false */
bool afe_command_check(const char *command, char *err, size_t errcap);
/* 执行一条外部命令：{path} 换成 path，拆成参数表后直接启动，不经 shell，所以路径里有
 * 空格、引号、$ 都只是路径的一部分。在后台任务里跑，等它退出并收掉它的进程（不留僵尸
 * 进程），退出码不是 0 就把它的输出拿到提示条里说。what 说明这是在做什么（"打开终端"），
 * hint 是那种失败时附在后面的一句（"可以在设置里换一个"）。
 * success_msg 为 true 时成功也说一声（设置里的"试一下"），平时成功不出声。
 * 过了几秒还没退出的命令（直接跑在前台的程序）当作成功，不再等它 */
void afe_launch_command(afe_app *a, const char *command, const char *path,
                        const char *what, const char *hint, bool success_msg);
/* 同上，用的是设置里选定的终端。path 是文件夹时就在它里面开，是文件时在它所在的文件夹里开 */
void afe_terminal_open(afe_app *a, const char *path);
/* 同 afe_launch_command，只是直接给参数表（不经 shell，也没有 {path}）：一条命令要带好几个路径时用它 */
void afe_launch_argv(afe_app *a, const char *const *argv, int argc, const char *what,
                     const char *hint, bool success_msg);

/* ------------------------------------------------------------------ */
/* openwith.c —— 打开方式：这类文件用哪个应用打开                       */
/* ------------------------------------------------------------------ */
/* 文件的扩展名（换成小写、不带点）。没有扩展名返回 false（".bashrc" 这种开头的点不算）*/
bool afe_open_ext(const char *name, char *out, size_t cap);
/* 规则：设置里一行一条，open.<扩展名> = 应用的路径。没有规则返回 NULL。
 * 只管本程序里双击、回车、「打开」，不改系统的默认关联 */
const char *afe_open_rule(const afe_app *a, const char *ext);
/* 设规则并存盘（扩展名先规范化）；app 是空的就删掉规则。表满了存不进去返回 false */
bool afe_open_rule_set(afe_app *a, const char *ext, const char *app);
/* 规则一共几条；第 i 条的扩展名和应用（顺序同设置文件）*/
int  afe_open_rule_count(const afe_app *a);
bool afe_open_rule_at(const afe_app *a, int i, char *ext, size_t extcap, char *app, size_t appcap);
/* 应用的名字：应用包的文件名去掉 .app（系统的应用跟着系统语言）*/
void afe_open_app_label(const char *app, char *out, size_t cap);
/* 用 app 打开这些路径，在后台任务里跑 open -a；app 是 NULL 就交给系统默认的应用。
 * 路径不在了的应用按名字去找（挪了地方也找得到）。失败（或超出个数）由提示条说 */
#define AFE_OPEN_MAX 20                /* 一次最多打开这么多文件：选了几百个的时候不能一下子冒出几百个窗口来 */
void afe_open_with(afe_app *a, const char *app, char const *const *paths, int count);
/* 这个文件「能打开的应用」。第一次问到之前 stamp 是 0（后台正在问）；问过之后一直给那份结果，
 * 隔了太久会在后台重新问（loading 为 true），这时给的还是旧的。系统不认识这种文件时
 * count 是 0、def.path 是空的 */
const afe_ow_list *afe_openwith_list(afe_app *a, const char *dir, const char *name, bool is_dir);
/* 常见位置里装了哪些应用（系统里没有应用登记能打开的类型，列它）。没问回来之前 count 是 0 */
const afe_ow_app *afe_openwith_installed(afe_app *a, int *count);
/* 把规则重新整理成设置框里画的那些行（应用的名字、还在不在）。打开设置框和规则变了的时候调 */
void afe_openwith_refresh(afe_app *a);
/* 打开设置框，「打开方式」那一栏的扩展名先填好（ext 可以是 NULL）。留到下一帧开头 */
void afe_defer_openwith_settings(afe_app *a, const char *ext);
void afe_openwith_release(afe_app *a);                    /* 退出之前：把记着的列表放掉 */
void afe_ui_openwith_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item);   /* 右键菜单里的「打开方式 ›」和它的级联菜单 */
void afe_ui_openwith_settings(cui_ctx *ui, afe_app *a);                      /* 设置框里「打开方式」那一栏 */

/* 拖到标签栏上：返回值 >= 0 是鼠标压着的标签页序号，AFE_TAB_STRIP_EMPTY 是在标签栏的空白处，
 * AFE_TAB_STRIP_NONE 是不在标签栏上 */
#define AFE_TAB_STRIP_NONE  -1
#define AFE_TAB_STRIP_EMPTY -2
#define AFE_TAB_ZONE_H  40.0f    /* 标签栏下面那条色条往上这么高算标签栏（标签高 32，加上下留白）*/
int  afe_tab_strip_at(const afe_app *a, cui_vec2 m);
/* 标签栏的右键菜单：每帧最后在窗口最上层调用（它要自己放菜单的锚点）*/
void afe_ui_tab_menu(cui_ctx *ui, afe_app *a);

/* ------------------------------------------------------------------ */
/* session.c —— 上次开着哪些标签页                                     */
/* ------------------------------------------------------------------ */
bool afe_session_restore_on(const afe_app *a);   /* 设置里有没有开"启动时恢复上次的标签页"（默认开）*/
/* 按存盘文件把标签页恢复出来（都在后台线程上读，界面线程不等任何磁盘）。
 * 一个都没有返回 false，调用方照常开一个默认的 */
bool afe_session_restore(afe_app *a);
/* 标签页有变化时存盘。设置关着就不存 */
void afe_session_flush(afe_app *a);

/* ------------------------------------------------------------------ */
/* drag.c —— 把列表里的项目拖到侧栏上建书签，也接专访达拖进来的文件     */
/* ------------------------------------------------------------------ */
/* 视图里的项目收到左键按下时调用（item：按在哪个条目上）*/
void afe_drag_press(cui_ctx *ui, afe_app *a, int item);
/* 每帧开头调用：判断拖起来了没有、松手时落放、接收访达拖进来的文件 */
void afe_drag_frame(cui_ctx *ui, afe_app *a);
/* 每帧最后调用：拖动期间在窗口最上层画跟着鼠标的小标签和侧栏的落点高亮 */
void afe_drag_overlay(cui_ctx *ui, afe_app *a);
bool afe_dragging(const afe_app *a);
void afe_drag_cancel(afe_app *a);
/* 把一组路径里是文件夹的加进侧栏，并提示哪些没加上（拖放的两个来源共用）*/
void afe_sidebar_drop_paths(afe_app *a, const char *const *paths, int count);

/* ------------------------------------------------------------------ */
/* quicklook.c —— 快速预览：选中一项按空格，弹出一个面板看它的内容      */
/* ------------------------------------------------------------------ */
/* 空格：开着就关；没开就预览光标所在的那一项（什么都没选中时提示一声）*/
void afe_quicklook_toggle(afe_app *a);
void afe_quicklook_close(afe_app *a);
/* 面板开着的时候按 delete 键：正在预览的这一项移到废纸篓，不弹确认框；接着预览挨着的那一项
 * （下一项，删的是最后一项就是上一项），文件夹空了就收起来。挪走的只有正在看的这一项 */
void afe_quicklook_trash(afe_app *a);
/* 面板开着时的按键（空格/esc 关闭，方向键换项目或翻页，+ - 0 1 缩放，delete 移到废纸篓），别的按键都拦下。
 * 要在其它快捷键之前调用 */
void afe_quicklook_keys(cui_ctx *ui, afe_app *a);
/* PDF 翻到第 page 页（1 起）；不在范围内就不动 */
void afe_quicklook_page(afe_app *a, int page);
/* 图片缩放：factor 乘在现在的缩放上（1.5 放大，1/1.5 缩小）；传 0 是整幅放下 */
void afe_quicklook_zoom(afe_app *a, float factor);
/* 退出之前、图形环境还在的时候调用：把贴图放掉（ui_quicklook.c 画面板）*/
void afe_quicklook_release(afe_app *a);
/* 自测的转储用：AFE_QL_* 各是什么 */
const char *afe_ql_mode_name(int mode);

/* macOS 的原生快速预览面板（QLPreviewPanel，native_mac.m 接的）：窗口多大、边框多窄、
 * 放什么按钮都归系统，应用只递上「有哪些项目、现在看第几个」。别的平台没有，一调就返回失败 */
bool afe_native_ql_supported(void);
void afe_native_ql_open(void);                  /* 面板亮出来（数据源已经设好，项目从 quicklook.c 拿）*/
void afe_native_ql_close(void);                 /* 收起来（面板是全应用一份的，只藏不销毁）*/
bool afe_native_ql_visible(void);
int  afe_native_ql_index(void);                 /* 面板此刻显示第几项（0 起，数据源的次序），没有是 -1 */
void afe_native_ql_set_index(int row);
void afe_native_ql_reload(void);                /* 目录重新读过（删了东西、后台搬完文件）之后叫面板重问一遍 */
/* 面板那边递过来的按键（native_mac.m 的 handleEvent，界面线程上调用）：
 * key 是 AFE_QLKEY_*，mods 是 CUI_MOD_* 的位组合 */
enum { AFE_QLKEY_SPACE, AFE_QLKEY_ESCAPE, AFE_QLKEY_RETURN, AFE_QLKEY_BACKSPACE, AFE_QLKEY_DELETE };
void afe_quicklook_native_key(afe_app *a, int key, bool down, int mods);
/* 数据源：面板要枚举的项目就是预览时那一页标签的目录列表（quicklook.c 里实现）*/
int  afe_ql_native_count(afe_app *a);
bool afe_ql_native_path(afe_app *a, int row, char *out, size_t cap);
/* 面板亮出来、收起来时的缩放动画从哪儿起：正在看的这一项在文件区域里的矩形（窗口坐标，界面
 * 的左上角是原点）。量不到（那项滚出了屏幕）返回 false，面板改用淡入淡出 */
bool afe_ql_native_item_rect(afe_app *a, const char *name, cui_rect *out);

/* ------------------------------------------------------------------ */
/* state.c                                                             */
/* ------------------------------------------------------------------ */
void afe_app_init(afe_app *a, const char *start_path);
void afe_app_free(afe_app *a);
afe_pane *afe_active(afe_app *a);
void afe_pane_init(afe_pane *p, const char *path, int index);
/* 给一个空槽位建标签页，目录只在后台线程上读（恢复上次的标签页用：网络盘、已经不在的卷
 * 都不会卡住启动）。调用前 tab_count 要已经把它算进去 */
void afe_pane_create_async(afe_app *a, afe_pane *p, const char *path);
void afe_pane_free(afe_pane *p);

void afe_go(afe_app *a, const char *path, bool push_history);
void afe_back(afe_app *a);
void afe_forward(afe_app *a);
void afe_up(afe_app *a);
void afe_reload(afe_app *a);
void afe_open_item(afe_app *a, int item);
void afe_open_path(afe_app *a, const char *path);
void afe_open_selected(afe_app *a);      /* 「打开」：只选了一项就打开它，选了几项就都打开 */
void afe_defer_open_selected(afe_app *a); /* 同上，留到下一帧开头（在菜单里选的）*/

/* 刷新一个页签。select 为 NULL 时尽量保住原来的选中项；不为 NULL 时读完后改选这些名字
 * （函数接管数组，调用后别再用）*/
void afe_pane_reload(afe_app *a, afe_pane *p, int index, afe_name_list *select);
void afe_reload_select(afe_app *a, const char *name);       /* 刷新当前页签并选中这个名字 */
void afe_pane_reload_uid(afe_app *a, uint64_t uid);         /* 后台任务做完后同步现场 */
afe_pane *afe_pane_by_uid(afe_app *a, uint64_t uid);
int  afe_pane_index(const afe_app *a, const afe_pane *p);

void afe_select_only(afe_app *a, int item);
void afe_select_toggle(afe_app *a, int item);
void afe_select_range(afe_app *a, int item);
void afe_select_all(afe_app *a);
void afe_clear_selection(afe_app *a);
void afe_select_by_name(afe_app *a, const char *name);
/* 左键点了一下项目：⌘ / ⌃ 点是加选，⇧ 点是连选，连点两下是打开（见 state.c 的说明）*/
void afe_click_item(cui_ctx *ui, afe_app *a, afe_pane *p, int item);
/* 框选时每一帧调用：选中的 = base（按下那一刻的选择；加选时才带着，否则 NULL）并上 hit 说圈住的那些
 * （视图里的第 first 到 last 个项目）。光标落在圈住的第一项上，锚点在最后一项；一项都没圈住就是 -1 */
typedef bool (*afe_view_hit_fn)(int view_index, void *user);
void afe_select_marquee(afe_app *a, const uint8_t *base, int first, int last, afe_view_hit_fn hit, void *user);
void afe_restore_selection(afe_app *a, afe_pane *p, const uint8_t *flags, int cursor, int anchor);
void afe_move_cursor(afe_app *a, int delta_rows, bool extend);
void afe_cursor_to(afe_app *a, int item, bool extend);

void afe_set_view(afe_app *a, afe_view_mode v);
void afe_toggle_hidden(afe_app *a);
void afe_set_sort(afe_app *a, afe_sort_key key);
void afe_sort_click(afe_app *a, afe_sort_key key);
void afe_set_query(afe_app *a, const char *q);
void afe_set_filter(afe_app *a, const afe_filter *filter);
bool afe_filter_active(const afe_filter *filter);
void afe_ui_filter(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_folder_views_load(afe_app *a);
void afe_folder_views_free(afe_app *a);
afe_view_mode afe_folder_view_get(const afe_app *a, const char *path);
void afe_folder_view_save(afe_app *a, const char *path, afe_view_mode view);

void afe_new_tab(afe_app *a);
void afe_close_tab(afe_app *a, int index);
void afe_switch_tab(afe_app *a, int index);
void afe_move_tab(afe_app *a, int from, int to);
void afe_tabs_retitle(afe_app *a);
/* 在 at 这个位置插入一个新标签页并切过去（at = 标签页个数就是加在最后）。
 * 路径不先检查：读不出来的话标签页里会写明原因。满了返回 -1 */
int  afe_tab_insert(afe_app *a, const char *path, int at);
/* 关掉 index 这一页之外的一批：其他的、左边的或右边的。锁定的标签页不动，至少留一个。
 * 返回关掉了几个 */
typedef enum { AFE_CLOSE_OTHERS = 0, AFE_CLOSE_LEFT, AFE_CLOSE_RIGHT } afe_close_which;
int  afe_closable_count(const afe_app *a, int index, afe_close_which which);   /* 这一批里有几个关得掉 */
int  afe_close_tabs(afe_app *a, int index, afe_close_which which);
/* 按这一页再开一页：同一个文件夹，排序、视图这些设置也带过去（锁定和颜色不带）*/
void afe_duplicate_tab(afe_app *a, int index);
void afe_set_tab_locked(afe_app *a, int index, bool locked);
void afe_set_tab_color(afe_app *a, int index, int color);   /* 0..AFE_TAB_COLORS */
/* 把一组文件夹各开成一个新标签页（拖到标签栏上的落下处）。after_tab >= 0：开在它右边，
 * -1：开在最后。不是文件夹的跳过，开满了就停，最后提示一声 */
void afe_tabs_drop(afe_app *a, const char *const *paths, int count, int after_tab);
/* 只重建视图索引（排序/过滤/隐藏项变了但目录没变时用） */
void afe_refresh_view(afe_app *a);

void afe_new_folder(afe_app *a);
void afe_new_file(afe_app *a);
/* 前往文件夹：⌘⇧G 弹出对话框，输入一个路径，在新标签页里打开（见 afe_path_resolve）。
 * 输入的是文件时，打开它所在的文件夹并选中它；找不到的、不是文件夹也不是文件的，把原因写在对话框里 */
void afe_goto_open(afe_app *a);
void afe_goto_submit(afe_app *a);
void afe_tab_open(afe_app *a, const char *path, const char *select_name);   /* select_name：到了以后选中的那一项，NULL 不选 */
void afe_rename(afe_app *a);
void afe_trash(afe_app *a);           /* 移到废纸篓：先弹确认框 */
void afe_trash_confirm(afe_app *a);   /* 确认框里点了"移到废纸篓" */
void afe_delete(afe_app *a);          /* 彻底删除选中项：先弹确认框 */
void afe_delete_confirm(afe_app *a);  /* 确认框里点了"删除"：放到后台去删 */
void afe_quicklook_delete(afe_app *a);          /* 快速预览里 ⌥⌘⌫：彻底删除正在预览的这一项，先弹确认框 */
void afe_quicklook_delete_confirm(afe_app *a);  /* 确认框里点了"删除"：放到后台去删 */
void afe_copy_path(afe_app *a);       /* 把路径当文本拷进系统剪贴板（⌥⌘C）*/
void afe_reveal(afe_app *a);
void afe_reveal_path(afe_app *a, const char *path);   /* 在访达中显示指定的路径 */
void afe_terminal(afe_app *a);        /* 在设置里选定的终端里打开当前文件夹 */
void afe_set_show_perf(afe_app *a, bool on);     /* 状态栏右下角的内存占用量：改了就存盘 */
void afe_res_restart(afe_app *a, double now, bool after_fade);   /* CPU 占用重新量一个整秒，读数先清掉。after_fade：小窗刚打开，
                                                                 * 等它淡入完了再起算（res.c）*/
void afe_res_sample(afe_app *a, double now);     /* now 是此刻（秒，cui_time）。窗口还没开始就记下起点，满了一个整秒才真问系统 */
float afe_res_wait(const afe_app *a, double now);   /* 离 CPU 的读数出来还要等几秒；已经有了（或者没在量）是 0 */
bool afe_resident_on(const afe_app *a);          /* 常驻系统状态栏开着没有（默认开）*/
void afe_set_resident(afe_app *a, bool on);      /* 改了就存盘，并当场切换（native_mac.m 加减状态栏图标）*/
bool afe_anim_on(const afe_app *a);              /* 动画开着没有（默认关：一步到位）*/
void afe_set_anim(afe_app *a, bool on);          /* 改了就存盘，并当场切换（CUI 的 reduced motion）*/
void afe_settings_open(afe_app *a);   /* 打开设置对话框 */
/* 设置框左边的竖向标签。打开设置框时回到「通用」；从「打开方式 › 其他应用…」
 * 「AI 设置…」进来时会切到对应那一栏 */
enum {
    AFE_SET_TAB_GENERAL = 0,          /* 通用：常驻、动画、状态栏、标签页 */
    AFE_SET_TAB_APPEARANCE,           /* 外观 */
    AFE_SET_TAB_TERMINAL,             /* 在终端中打开 */
    AFE_SET_TAB_OPENWITH,             /* 打开方式 */
    AFE_SET_TAB_SIDEBAR,              /* 侧栏的个人收藏 */
    AFE_SET_TAB_AI,                   /* AI 接口（不带 AI 的构建没有这一栏）*/
    AFE_SET_TAB_AI_MENUS              /* AI 菜单：技能包（不带 AI 的构建没有这一栏）*/
};
void afe_note(afe_app *a, const char *msg, cui_tone tone);
void afe_places_rebuild(afe_app *a);
/* 个人收藏的第 index 项现在进不进侧栏：这个机器上有这个文件夹，并且设置里没把它关掉 */
bool afe_favorite_shown(const afe_app *a, int index);
/* 设置里把个人收藏的一项从侧栏去掉 / 加回来：马上生效，并且存盘 */
void afe_set_place_hidden(afe_app *a, int index, bool hidden);
#define AFE_DBG_FAVORITE 3          /* 自测去点的是「下载」（afe_favorites 里的序号）*/
/* 列出 /Volumes 下的挂载卷，写进 out，返回写入的数量 */
int  afe_list_volumes(afe_place *out, int max);
/* 侧栏卷行上的「推出」（本地磁盘没有这个按钮）：放到后台去卸载并弹出，完事把开在这个卷上的
 * 页签挪回本地磁盘、位置列表重读一遍；推不出来（卷还在被用）提示条说原因 */
void afe_volume_eject(afe_app *a, const char *path);

/* 缩略图：缓存里找这一项的贴图，找到把宽高也带回去；没有就排进解码队列，先拿 0 用（界面上
 * 先画种类图标，解码好下一帧自己换上来）。mtime/size 对不上（文件改过）就当没有，重新排 */
cui_texture afe_thumb_find(afe_app *a, const afe_entry *e, const char *path, int *w, int *h);
/* 把解码好的贴图按宽高比画进矩形（缩略图视图和照片视图共用）；dim 是剪走/隐藏时的变淡 */
typedef struct { cui_texture tex; int tw, th; bool dim; float radius; } afe_thumb_pic;
void afe_draw_thumb_pic(cui_ctx *ui, cui_rect r, void *user);
/* 每帧调一次：把排着的交给后台解码（一次一张）、缓存超了放掉最久没用的 */
void afe_thumb_tick(afe_app *a);
/* 换了文件夹：排着还没解的不要了（要的格子自己会再来要） */
void afe_thumb_queue_clear(afe_app *a);
/* 退出前、图形环境还在的时候调：把缓存里的贴图放掉 */
void afe_thumbs_release(afe_app *a);
/* 缩略图视图（view_thumb.c） */
void afe_ui_thumb(cui_ctx *ui, afe_app *a, afe_pane *p);
/* 照片视图每帧调一次：把还不知道尺寸的图片交给后台扫头（读 EXIF/文件头，不解码整张图） */
void afe_dim_tick(afe_app *a);
/* 照片视图（view_photos.c） */
void afe_ui_photos(cui_ctx *ui, afe_app *a, afe_pane *p);
/* 照片视图的目标行高（设置里的 photo_size，96–400，默认 180）；滑块停下来以后存盘 */
float afe_settings_photo_size(const afe_app *a);
void afe_settings_save_photo_size(afe_app *a, float size);
/* 缩略图格子的边长（设置里的 thumb_size，64–256，默认 112）；滑块停下来以后存盘 */
float afe_settings_thumb_size(const afe_app *a);
void afe_settings_save_thumb_size(afe_app *a, float size);

/* 文件剪贴板：⌘C 拷贝、⌘X 剪切，⌘V 粘贴到当前文件夹；⌘D 原地制作副本 */
void afe_clip_copy(afe_app *a, bool cut);
void afe_clip_clear(afe_app *a);
bool afe_clip_cut_item(const afe_app *a, const afe_pane *p, const char *name);  /* 这一项在等着被剪切走 */
void afe_paste(afe_app *a);
void afe_duplicate(afe_app *a);
/* 同名冲突对话框的四个按钮 */
void afe_paste_resolve(afe_app *a, afe_conflict_policy policy);

/* 输入是否空闲：没有对话框、没有右键菜单——手动命中测试只在这时有效 */
bool afe_input_free(cui_ctx *ui, afe_app *a);
bool afe_any_dialog(const afe_app *a);   /* 有没有对话框开着 */
bool afe_menu_open(cui_ctx *ui, const afe_app *a);   /* 有右键菜单正显示着（含收起时的淡出）：按键归菜单 */

/* 延迟动作（见 afe_app.pend_kind 的说明）：视图与菜单里一律用这些，不要直接调 afe_go / afe_open_item */
void afe_defer_open_item(afe_app *a, int item);
void afe_defer_go(afe_app *a, const char *path);
void afe_defer_sort(afe_app *a, afe_sort_key key);
void afe_defer_reload(afe_app *a);
/* 侧栏正在挨个画收藏：移除要留到下一帧开头，别在遍历中途改数组 */
void afe_defer_remove_bookmark(afe_app *a, int index);
void afe_defer_bmgr(afe_app *a, int index);              /* 打开「收藏夹」管理窗口，先选中第 index 个（-1 不选）*/
/* 菜单正在挨个画收藏：收藏 / 取消收藏同样留到下一帧开头 */
void afe_defer_bookmark_toggle(afe_app *a, const char *path);
/* 让第 tab 个标签页去某个文件夹（先切到它）。右键菜单里用：菜单收起的这几帧里标签页数组还会被画 */
void afe_defer_tab_go(afe_app *a, int tab, const char *path);
void afe_defer_tab_open(afe_app *a, const char *path, const char *select_name);   /* 新开标签页，同上 */

/* 框选（marquee.c）。视图每帧的开头调 afe_marquee_frame，结尾调 afe_file_area_mouse */
void afe_marquee_frame(cui_ctx *ui, afe_app *a, afe_pane *p);   /* 矩形跟着鼠标走、算选中项；拖出可见范围就自动滚动 */
void afe_file_area_mouse(cui_ctx *ui, afe_app *a, afe_pane *p); /* 文件区域里按下了左键：点空白处取消选择，从空白处开始框选 */
void afe_marquee_draw(cui_ctx *ui, afe_app *a);                 /* 画那个矩形（放在文件区域的叠层里）*/
void afe_marquee_cancel(afe_app *a);                             /* Esc：还原成按下那一刻的选择 */
void afe_marquee_abort(afe_app *a);                              /* 结束框选，选择就这样留着（退出时也调它）*/

/* 用上一帧矩形做命中测试（表头、空白区这类没有交互控件的地方用） */
typedef struct { bool hovered, clicked, right_clicked; } afe_hit;
afe_hit afe_hit_rect(cui_ctx *ui, const char *id);

/* 后台任务跑完后的收尾：在一帧的最开头调用（此时没有任何控件在遍历目录数据）。
 * 有任务在跑时顺带申请下一次唤醒，全部结束后不再申请，事件循环照常睡眠 */
void afe_jobs_poll(cui_ctx *ui, afe_app *a);
/* 还有没有界面要盯着的任务（启动类任务里等过头的那些不算，见 afe_job.foreground）*/
bool afe_jobs_waiting(const afe_app *a);

/* 文件夹的自动刷新（watch.c）：盯住每个页签的目录，别的程序增删改了里面的东西就重扫。
 * update 每帧调：页签集合变了重建监听流；tick 每帧调：监听报过变动的页签重扫一遍 */
void afe_watch_update(afe_app *a);
void afe_watch_tick(afe_app *a);
void afe_watch_release(afe_app *a);                      /* 退出时停掉监听（afe_app_free）*/
long afe_watch_reload_count(void);                       /* 监听触发过几次重扫（自测的转储用）*/

void afe_ui_frame(cui_ctx *ui, afe_app *a);
void afe_handle_shortcuts(cui_ctx *ui, afe_app *a);

/* ------------------------------------------------------------------ */
/* UI 模块                                                             */
/* ------------------------------------------------------------------ */
/* 系统菜单栏（屏幕最上面那条）。菜单里有什么在 menu.c 里用 C 描述，native_mac.m 照着建出 NSMenu。
 * 窗口没有标题栏这件事也归它：那是 macOS 上唯一一处 Objective-C，只做搬运，不含业务逻辑 */
enum { AFE_MENU_APP, AFE_MENU_FILE, AFE_MENU_EDIT, AFE_MENU_VIEW, AFE_MENU_GO, AFE_MENU_FAVORITES, AFE_MENU_HELP, AFE_MENU_COUNT };

/* 菜单项的描述。action：> 0 是下面的动作编号，AFE_M_SEPARATOR 是分隔线，AFE_M_NONE 是点了没事做的说明 */
typedef struct { const char *title; int action; const char *key; unsigned mods; bool disabled, checked; } afe_menu_item;

/* 菜单动作（afe_menu_item.action）。收藏夹里的第 i 项是 AFE_M_BM_FIRST + i */
enum {
    AFE_M_SEPARATOR = -1,
    AFE_M_NONE = 0,
    AFE_M_ABOUT, AFE_M_SETTINGS,
    AFE_M_NEW_TAB, AFE_M_NEW_FOLDER, AFE_M_NEW_FILE, AFE_M_OPEN, AFE_M_QUICKLOOK, AFE_M_REVEAL, AFE_M_TERMINAL,
    AFE_M_RENAME, AFE_M_TRASH, AFE_M_DELETE, AFE_M_CLOSE_TAB,
    AFE_M_COPY, AFE_M_CUT, AFE_M_PASTE, AFE_M_DUPLICATE, AFE_M_COPY_PATH, AFE_M_SELECT_ALL, AFE_M_CLEAR_SEL,
    AFE_M_FILTER, AFE_M_VIEW_LIST, AFE_M_VIEW_GRID, AFE_M_VIEW_THUMB, AFE_M_VIEW_PHOTOS, AFE_M_TOGGLE_HIDDEN, AFE_M_TOGGLE_PERF,
    AFE_M_BACK, AFE_M_FORWARD, AFE_M_UP, AFE_M_GOTO, AFE_M_HOME, AFE_M_DESKTOP, AFE_M_ROOT, AFE_M_RELOAD,
    AFE_M_BM_TOGGLE, AFE_M_BM_MANAGE, AFE_M_SHORTCUTS,
    AFE_M_BM_FIRST = 64
};

/* 每次打开菜单之前由 native_mac.m 调用；返回的数组放在静态存储里，下一次调用之前有效 */
const afe_menu_item *afe_menu_build(int menu, int *count);
void afe_menu_attach(afe_app *a);       /* 把 app 交给 menu.c：回调里没有别的途径拿到它 */
void afe_menu_perform(int action);      /* 选中了菜单项：记下来，下一帧开头执行 */
void afe_menu_run(afe_app *a);          /* 帧开头：执行记下的动作 */

const char *afe_menu_key_name(const char *key);    /* 自测打印用：按键的名字 */

/* native_mac.m：建系统菜单栏，去掉标题栏。标了「自测」的只有自测用 */
bool afe_native_init(cui_app *ca, afe_app *a);
void afe_native_wake(void);   /* 投一个合成事件把「取下一个事件」的等待打断：文件监听（watch.c）报了变动，叫醒主循环 */
void afe_native_menu_dump(void);                               /* 自测 */
bool afe_native_menu_click(const char *menu, const char *item); /* 自测 */
int afe_native_test_key(const char *key, unsigned mods);       /* 自测。返回 1：窗口里的视图接走了；2：系统菜单接走了 */
bool afe_native_lights(cui_rect *r);        /* 红黄绿按钮在窗口里占的那块地方（全屏时没有，返回 false）*/
bool afe_native_test_blank(float x, float y);                   /* 自测。这一处按下鼠标算不算标题栏的空白处 */
void afe_native_test_ctrl_click(float x, float y, bool down, bool right);  /* 自测。带着 ⌃ 按下（松开）鼠标，排进事件队列走真的派发 */
void afe_native_test_show_transparent(void);                      /* 自测。隐藏模式下窗口没显示，系统不派鼠标事件：把它全透明、不接真鼠标地显示出来 */
int  afe_native_test_ctrl_taken(void);                          /* 自测：⌃ 点被截下来几次 */
bool afe_title_blank(const afe_app *a, float x, float y);       /* (x, y) 是不是标题栏那一行的空白处 */
bool afe_in_file_area(const afe_app *a, float x, float y);      /* (x, y) 是不是落在文件区域里，并且没有对话框、菜单开着 */
void afe_native_appearance(bool follow_system, bool dark);    /* 应用和窗口自己的外观：交还给系统，或者固定成深色、浅色（theme.c 用）*/

/* 常驻系统状态栏：右上角一个文件夹图标，关掉窗口（红按钮、⌘W 关到最后一页）只是收起来，
 * 图标左键调出或收起主窗口，右键弹小菜单（开/收窗口、设置…、退出）；⌘Q 和菜单里的退出照旧
 * 是真退出。应用的身份跟着主窗口走：开着是普通应用（菜单栏在），收起来才算 accessory */
void afe_native_set_resident(bool on);                        /* 开或关（加减状态栏图标；应用的身份跟着主窗口走：开着 Regular、收起 Accessory），settings.c 的开关实时调它 */
bool afe_native_resident_close_last(void);                    /* ⌘W 关到最后一页：常驻时把窗口收起来返回 true（别退出），不常驻返回 false */
bool afe_native_window_visible(void);                         /* 窗口这会儿显示着没有（自测的转储用）*/
bool afe_native_test_resident_active(void);                   /* 自测：常驻的原生这头换过去了没有 */
bool afe_native_open_disk_access(void);                       /* 打开系统隐私设置和授权引导 */

/* 用系统的选择框挑一个文件夹（贴在窗口上的一张表单，程序照常走帧）。挑好了在界面线程上调 done；取消就不调 */
void afe_native_pick_folder(afe_app *a, void (*done)(afe_app *a, const char *path));

/* 把一段文本放进系统剪贴板（技能的回答 output=clipboard 时用；ai_skill.c 在界面线程上调）。
 * 放进去了返回 true */
bool afe_native_clipboard_set(const char *text);
/* 推出一个挂载卷（NSWorkspace 的卸载+弹出，慢操作，放到后台线程上调）：成功返回 true，
 * 失败把系统给的原因写进 err（卷还在被使用之类的） */
bool afe_native_eject_volume(const char *path, char *err, size_t errcap);

/* native_mac.m 里问系统的几件事（openwith.c 用），都可以在后台线程上调用 */
/* 这个路径（文件或文件夹）系统能交给哪些应用：默认的那个写进 def（可以是 NULL，没有就是 path[0] = 0），
 * 其余的按名字排好写进 apps（最多 max 个），返回写入了几个；出不了结果返回 -1 */
int  afe_native_apps_for(const char *path, afe_ow_app *apps, int max, afe_ow_app *def);
/* 常见位置（/Applications、~/Applications、/System/Applications 和它们里面一层）装了哪些应用，按名字排好 */
int  afe_native_apps_installed(afe_ow_app *apps, int max);
/* 应用的名字：访达里显示的那种。out 至少 AFE_OW_NAME_MAX 大 */
void afe_native_app_label(const char *path, char *out, size_t cap);
void afe_ui_toolbar(cui_ctx *ui, afe_app *a);
void afe_ui_tabs(cui_ctx *ui, afe_app *a);         /* ui_tabs.c */
void afe_ui_path_bar(cui_ctx *ui, afe_app *a);
void afe_ui_status_bar(cui_ctx *ui, afe_app *a);
void afe_ui_status(cui_ctx *ui, afe_app *a);          /* ui_status.c：状态栏右下角的内存占用量，和点开以后的「运行状态」小窗。
                                                       * 由 afe_ui_status_bar 在状态栏里、靠右的那一头调用 */
void afe_ui_sidebar(cui_ctx *ui, afe_app *a);
void afe_ui_list(cui_ctx *ui, afe_app *a, afe_pane *p);
bool afe_ui_directory_error(cui_ctx *ui, afe_app *a, int error); /* 返回用户是否点了重试 */
void afe_ui_grid(cui_ctx *ui, afe_app *a, afe_pane *p);
void afe_ui_dialogs(cui_ctx *ui, afe_app *a);
void afe_ui_settings_dialog(cui_ctx *ui, afe_app *a);   /* ui_settings.c，由 afe_ui_dialogs 调用 */
void afe_quicklook_frame(cui_ctx *ui, afe_app *a);      /* ui_quicklook.c：快速预览的面板，对话框那一层 */
void afe_ui_note(cui_ctx *ui, afe_app *a);

/* 行内右键菜单（列表与图标视图共用）。
 * 右键菜单挂在"上一个交互控件"上，菜单的最小宽度取自那个控件上一帧的宽度：
 * 传 narrow_anchor = true 时先放一个同 id 的 1×1 占位，把记录下来的宽度改写成 1，
 * 整行宽的点击面才不会把菜单撑满一行 */
void afe_ui_item_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item, bool narrow_anchor);

/* 文件区域的外壳（列表、图标视图共用）。CUI 的右键菜单只会从"鼠标正压着的那个控件"上弹出来，
 * 而文件区域里空白的地方原本什么控件都没有，所以最底下垫一块不画任何东西的画布当落点。
 * 成对调用：afe_ui_file_area_begin(ui, a) → 内容 → afe_ui_file_area_end(ui, a, p)，
 * 收尾时画空白处的右键菜单（新建文件夹、粘贴、刷新……） */
void afe_ui_file_area_begin(cui_ctx *ui, afe_app *a);
void afe_ui_file_area_end(cui_ctx *ui, afe_app *a, afe_pane *p);

#endif /* AFE_H */
