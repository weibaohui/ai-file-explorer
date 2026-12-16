#ifndef AFE_INPUT_H
#define AFE_INPUT_H

#include "nav.h"
#include <cui/cui.h>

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

/* 应用内的拖动（drag.c）*/
typedef struct afe_drag {
    bool pending;                 /* 在项目上按下了左键，还没挪够远：可能只是点击 */
    bool active;                  /* 正拖着走 */
    bool has_folder;              /* 拖着的东西里有文件夹，才能加到侧栏 */
    int start_item;               /* 按下时所在的条目 */
    float x0, y0;                 /* 按下的位置 */
    float grab_x, grab_y;         /* 按在项目里的相对位置（0..1），拖动浮标保持同一个抓取点 */
    float last_x, last_y;         /* 上一帧指针：松手时用它算速度，预测落点 */
    double last_t;
    float vx, vy;                 /* 指针速度（点/秒） */
    char src_dir[AFE_PATH_MAX];   /* 项目来自哪个文件夹 */
    afe_name_list names;          /* 拖着的条目名 */
    bool over_sidebar;            /* 鼠标在侧栏上（可以放）*/
    bool over_tabs;               /* 鼠标在标签栏上（松手就在新标签页里打开）*/
    int drop_tab;                 /* 预测落点压着的标签页；-1 表示不在标签栏上 */
} afe_drag;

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
    bool sel_applied;   /* 框选已经开始改选择：上一帧碰到的可见范围记在下面 */
    int sel_first, sel_last;
    unsigned sel_view_rev;   /* 上一帧的视图版本：排序/筛选/搜索换了视图就从 base 全量重建 */
} afe_marquee;

enum {
    AFE_PEND_NONE = 0,
    AFE_PEND_OPEN_ITEM,
    AFE_PEND_OPEN_SELECTED,        /* 把选中的都打开（选了几项时右键菜单里的「打开」）*/
    AFE_PEND_GO,
    AFE_PEND_SORT,
    AFE_PEND_RELOAD,
    AFE_PEND_REMOVE_BOOKMARK,     /* pending.item：书签的下标 */
    AFE_PEND_BOOKMARK_TOGGLE,     /* pending.path：要收藏（或取消收藏）的文件夹，见 afe_bookmark_toggle */
    AFE_PEND_TAB_GO,               /* pending.item：标签页的下标，pending.path：要去的文件夹 */
    AFE_PEND_TAB_OPEN,             /* 新开一个标签页：pending.path 是文件夹，pending.name 是到了以后要选中的那一项（空的不选）*/
    AFE_PEND_OPENWITH_SETTINGS,    /* 打开设置框，让「打开方式」那一栏的扩展名先填好：pending.name 是扩展名（空的不填）*/
    AFE_PEND_AI_SETTINGS,          /* 打开设置框，切到「AI」那一栏（右键菜单里的「AI 设置…」）*/
    AFE_PEND_BMGR,                 /* 打开「收藏夹」管理窗口：pending.item 是先选中的那一个，-1 不选 */
    AFE_PEND_COLUMN_ACTIVATE,      /* 多栏视图里点左边某一栏的条目：pending.column 第几栏，pending.item 哪一项 */
    AFE_PEND_RENAME,               /* 留到下一帧再开重命名框：Return 不能当帧就落进新输入框 */
};

typedef struct {
    /* 延迟动作：行/格子/表头里触发的动作不能当场改目录
     * （会释放正在遍历的条目表和视图索引），统一留到下一帧开头执行 */
    int kind;
    int item;
    int column;
    afe_sort_key key;
    char path[AFE_PATH_MAX];
    char name[AFE_NAME_MAX];    /* 跟路径配套的一个名字（AFE_PEND_TAB_OPEN：到了以后要选中的那一项）*/
} afe_pending_state;

/* ------------------------------------------------------------------ */
/* drag.c —— 把列表里的项目拖到侧栏上建书签，也接专访达拖进来的文件     */
/* ------------------------------------------------------------------ */
/* 视图里的项目收到左键按下时调用（item：按在哪个条目上）*/
void afe_drag_press(cui_ctx *ui, afe_app *a, int item, cui_rect item_rect);
/* 每帧开头调用：判断拖起来了没有、松手时落放、接收访达拖进来的文件 */
void afe_drag_frame(cui_ctx *ui, afe_app *a);
/* 每帧最后调用：拖动期间在窗口最上层画跟着鼠标的小标签和侧栏的落点高亮 */
void afe_drag_overlay(cui_ctx *ui, afe_app *a);
bool afe_dragging(const afe_app *a);
void afe_drag_cancel(afe_app *a);
/* 输入是否空闲：没有对话框、没有右键菜单——手动命中测试只在这时有效 */
bool afe_input_free(cui_ctx *ui, afe_app *a);
bool afe_any_dialog(const afe_app *a);   /* 有没有对话框开着 */
bool afe_menu_open(cui_ctx *ui, const afe_app *a);   /* 有右键菜单正显示着（含收起时的淡出）：按键归菜单 */

/* 延迟动作（见 afe_pending_state 的说明）：视图与菜单里一律用这些，不要直接调 afe_go / afe_open_item */
void afe_defer_open_item(afe_app *a, int item);
void afe_defer_go(afe_app *a, const char *path);
void afe_defer_sort(afe_app *a, afe_sort_key key);
void afe_defer_ai_settings(afe_app *a);
void afe_defer_reload(afe_app *a);
/* 重命名框要等这一帧的按键处理完再开：不然同一个 Return 会立刻提交新输入框 */
void afe_defer_rename(afe_app *a);
/* 侧栏正在挨个画收藏：移除要留到下一帧开头，别在遍历中途改数组 */
void afe_defer_remove_bookmark(afe_app *a, int index);
void afe_defer_bmgr(afe_app *a, int index);              /* 打开「收藏夹」管理窗口，先选中第 index 个（-1 不选）*/
/* 菜单正在挨个画收藏：收藏 / 取消收藏同样留到下一帧开头 */
void afe_defer_bookmark_toggle(afe_app *a, const char *path);
/* 让第 tab 个标签页去某个文件夹（先切到它）。右键菜单里用：菜单收起的这几帧里标签页数组还会被画 */
void afe_defer_tab_go(afe_app *a, int tab, const char *path);
void afe_defer_tab_open(afe_app *a, const char *path, const char *select_name);   /* 新开标签页，同上 */
/* 多栏视图左栏点了一项：等这一帧画完再换目录/展开下一栏 */
void afe_defer_column_activate(afe_app *a, int column, int item);

/* 框选（marquee.c）。视图每帧的开头调 afe_marquee_frame，结尾调 afe_file_area_mouse */
void afe_marquee_frame(cui_ctx *ui, afe_app *a, afe_pane *p);   /* 矩形跟着鼠标走、算选中项；拖出可见范围就自动滚动 */
void afe_file_area_mouse(cui_ctx *ui, afe_app *a, afe_pane *p); /* 文件区域里按下了左键：点空白处取消选择，从空白处开始框选 */
void afe_marquee_draw(cui_ctx *ui, afe_app *a);                 /* 画那个矩形（放在文件区域的叠层里）*/
void afe_marquee_cancel(afe_app *a);                             /* Esc：还原成按下那一刻的选择 */
void afe_marquee_abort(afe_app *a);                              /* 结束框选，选择就这样留着（退出时也调它）*/

/* 用上一帧矩形做命中测试（表头、空白区这类没有交互控件的地方用） */
typedef struct { bool hovered, clicked, right_clicked; } afe_hit;
afe_hit afe_hit_rect(cui_ctx *ui, const char *id);

void afe_input_frame(cui_ctx *ui, afe_app *a);

#endif /* AFE_INPUT_H */
