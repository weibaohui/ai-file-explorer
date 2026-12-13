#ifndef AFE_BOOKMARKS_H
#define AFE_BOOKMARKS_H

#include "base.h"
#include <cui/cui.h>

/* 收藏夹：把文件夹拖到侧栏上、或按 ⌘B，就多一项；在侧栏的「个人收藏」里列出来，
 * 存成文本文件，下次启动还在。名字可以自己起（ui_bookmarks.c 的管理窗口里）；没起的就是文件夹名，不另外存。
 * 文件里的顺序就是侧栏、菜单里的顺序，管理窗口里能挪 */
#define AFE_BOOKMARKS_MAX 64
typedef struct afe_bookmark { char path[AFE_PATH_MAX]; char name[AFE_NAME_MAX]; } afe_bookmark;

/* 「收藏夹」管理窗口（ui_bookmarks.c）。清单还是 afe_app.bookmarks.items 那一份，这里只有窗口自己的状态 */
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

typedef struct {
    afe_bookmark items[AFE_BOOKMARKS_MAX];   /* 收藏夹：拖到侧栏的、⌘B 收藏的文件夹 */
    int count;
    afe_bmgr manager;                   /* 「收藏夹」管理窗口（开着的时候它是模态的）*/
} afe_bookmarks_state;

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

#endif /* AFE_BOOKMARKS_H */
