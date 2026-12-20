#ifndef AFE_MENU_H
#define AFE_MENU_H

#include "base.h"
#include <cui/cui.h>

typedef struct {
    uint64_t open_frame;        /* 最近一次确认右键菜单打开的帧号 */
    int action;                 /* 系统菜单里刚选中的动作（menu.c），下一帧开头执行 */
    bool native;                /* 系统菜单栏建出来了没有 */
} afe_menu_state;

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
    AFE_M_FILTER, AFE_M_VIEW_LIST, AFE_M_VIEW_GRID, AFE_M_VIEW_THUMB, AFE_M_VIEW_PHOTOS, AFE_M_VIEW_COLUMNS,
    AFE_M_TOGGLE_HIDDEN, AFE_M_TOGGLE_PERF,
    AFE_M_TASKS,
    AFE_M_BACK, AFE_M_FORWARD, AFE_M_UP, AFE_M_GOTO, AFE_M_HOME, AFE_M_DESKTOP, AFE_M_ROOT, AFE_M_RELOAD,
    AFE_M_BM_TOGGLE, AFE_M_BM_MANAGE, AFE_M_SHORTCUTS, AFE_M_USAGE,
    AFE_M_GLOBAL_SEARCH,
    AFE_M_BM_FIRST = 64
};

/* 每次打开菜单之前由 native_mac.m 调用；返回的数组放在静态存储里，下一次调用之前有效 */
const afe_menu_item *afe_menu_build(int menu, int *count);
void afe_menu_attach(afe_app *a);       /* 把 app 交给 menu.c：回调里没有别的途径拿到它 */
void afe_menu_perform(int action);      /* 选中了菜单项：记下来，下一帧开头执行 */
void afe_menu_run(afe_app *a);          /* 帧开头：执行记下的动作 */

const char *afe_menu_key_name(const char *key);    /* 自测打印用：按键的名字 */

#endif /* AFE_MENU_H */
