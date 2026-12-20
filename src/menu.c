/*
 * menu.c —— macOS 屏幕顶部的系统菜单栏
 *
 * 菜单里有什么在这里用 C 描述。每个菜单在打开之前会被问一遍（afe_menu_build，由 native_mac.m
 * 调用），返回这一刻的标题、快捷键、能不能点、有没有打勾；真正的 NSMenu 由 native_mac.m 照着
 * 这份描述建出来。
 *
 * 选中一项时回调 afe_menu_perform：动作记在 afe_app.menu.action 里，下一帧开头才执行
 * （afe_menu_run）。菜单项是在系统派发事件的时候被点的，那会儿界面没在画，直接改状态会改到
 * 一半，所以和别的动作一样留到帧开头。
 *
 * 键盘：带 ⌘ 的按键都先被 CUI 的窗口视图接走，交给应用自己的快捷键处理（afe_handle_shortcuts），
 * 只有 ⌘Q、⌘W、⌘H、⌘M 例外，会交给系统菜单。所以菜单里的快捷键字样大多只是提示，按下去
 * 走的还是原来那条路；这四个走菜单。两条路最后调的是同样的函数。
 *
 * 有对话框（或快速预览的面板）开着的时候，应用自己的菜单项都是灰的，和键盘快捷键一样先不响应。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"

#include <stdlib.h>
#include <string.h>

/* 修饰键（afe_menu_item.mods），native_mac.m 把它翻成 NSEvent 的标志 */
#define MK_CMD   1u
#define MK_SHIFT 2u
#define MK_ALT   4u

/* 特殊键写成菜单项认的字符（同 AppKit 的约定） */
#define KEY_UP   "\xE2\x86\x91"     /* ↑ */
#define KEY_DOWN "\xE2\x86\x93"     /* ↓ */
#define KEY_BS   "\x08"             /* ⌫ */

/* 自测打印用：把按键写成看得懂的名字（特殊键在菜单项里是一两个字节）*/
const char *afe_menu_key_name(const char *key) {
    if (!key || !key[0]) return "-";
    if (!strcmp(key, KEY_UP)) return "up";
    if (!strcmp(key, KEY_DOWN)) return "down";
    if (!strcmp(key, KEY_BS)) return "backspace";
    return key;
}

static afe_app *g_app;

void afe_menu_attach(afe_app *a) { g_app = a; }

const afe_menu_item *afe_menu_build(int menu, int *count) {
    static afe_menu_item items[AFE_BOOKMARKS_MAX + 4];
    static char labels[AFE_BOOKMARKS_MAX][AFE_NAME_MAX + 96];
    int n = 0;
    afe_app *a = g_app;
    if (a) {
        afe_pane *p = afe_active(a);
        bool none = p->sel.count == 0;
        bool clip = a->transfers.clip.valid && a->transfers.clip.count > 0;
        bool busy = afe_any_dialog(a);       /* 有对话框开着：都先灰掉，见文件开头的说明 */

#define IT(title, act, key, mods, off, chk) items[n++] = (afe_menu_item){ title, act, key, mods, (off) || busy, chk }
#define SEP() IT(NULL, AFE_M_SEPARATOR, NULL, 0, true, false)
        switch (menu) {
        case AFE_MENU_APP:
            IT("关于", AFE_M_ABOUT, NULL, 0, false, false);
            SEP();
            IT("设置…", AFE_M_SETTINGS, ",", MK_CMD, false, false);
            SEP();       /* 后面接系统的服务、隐藏、退出，由 native_mac.m 加上 */
            break;
        case AFE_MENU_FILE:
            IT("新建标签页", AFE_M_NEW_TAB, "t", MK_CMD, false, false);
            IT("新建文件夹", AFE_M_NEW_FOLDER, "n", MK_CMD | MK_SHIFT, false, false);
            IT("新建文件", AFE_M_NEW_FILE, "n", MK_CMD | MK_ALT, false, false);
            SEP();
            IT("打开", AFE_M_OPEN, KEY_DOWN, MK_CMD, none, false);
            IT("快速预览", AFE_M_QUICKLOOK, "y", MK_CMD, none, false);
            IT("在访达中显示", AFE_M_REVEAL, NULL, 0, false, false);
            IT("在终端中打开", AFE_M_TERMINAL, NULL, 0, false, false);
            IT("空间分析…", AFE_M_USAGE, NULL, 0, false, false);
            IT("全局搜索…", AFE_M_GLOBAL_SEARCH, "f", MK_CMD | MK_ALT, false, false);
            SEP();
            /* Return、F2、Esc 不写成菜单项的快捷键：不带 ⌘ 的功能键，系统会先拿去和菜单对，
             * 对上了就不送给窗口了，正在打字的时候按 Return 就不对了。键名写在标题里 */
            IT("重命名（Return）", AFE_M_RENAME, NULL, 0, p->sel.count != 1, false);
            IT("移到废纸篓", AFE_M_TRASH, KEY_BS, MK_CMD, none, false);
            IT("彻底删除…", AFE_M_DELETE, KEY_BS, MK_CMD | MK_ALT, none, false);
            SEP();
            IT("关闭标签页", AFE_M_CLOSE_TAB, "w", MK_CMD, false, false);
            break;
        case AFE_MENU_EDIT:
            IT("拷贝", AFE_M_COPY, "c", MK_CMD, none, false);
            IT("剪切", AFE_M_CUT, "x", MK_CMD, none, false);
            IT("粘贴", AFE_M_PASTE, "v", MK_CMD, !clip, false);
            IT("制作副本", AFE_M_DUPLICATE, "d", MK_CMD, none, false);
            IT("拷贝路径", AFE_M_COPY_PATH, "c", MK_CMD | MK_ALT, false, false);
            SEP();
            IT("全选", AFE_M_SELECT_ALL, "a", MK_CMD, false, false);
            IT("取消选择（Esc）", AFE_M_CLEAR_SEL, NULL, 0, false, false);
            SEP();
            IT("搜索文件名", AFE_M_FILTER, "f", MK_CMD, false, false);
            break;
        case AFE_MENU_VIEW:
            IT("列表视图", AFE_M_VIEW_LIST, "1", MK_CMD, false, p->view == AFE_VIEW_LIST);
            IT("图标视图", AFE_M_VIEW_GRID, "2", MK_CMD, false, p->view == AFE_VIEW_GRID);
            IT("缩略图", AFE_M_VIEW_THUMB, "3", MK_CMD, false, p->view == AFE_VIEW_THUMB);
            IT("照片视图", AFE_M_VIEW_PHOTOS, "4", MK_CMD, false, p->view == AFE_VIEW_PHOTOS);
            IT("多栏视图", AFE_M_VIEW_COLUMNS, "5", MK_CMD, false, p->view == AFE_VIEW_COLUMNS);
            SEP();
            IT("显示隐藏文件", AFE_M_TOGGLE_HIDDEN, ".", MK_CMD | MK_SHIFT, false, p->show_hidden);
            IT("显示内存占用", AFE_M_TOGGLE_PERF, "i", MK_CMD, false, a->status.show_perf);
            SEP();
            IT("任务管理器…", AFE_M_TASKS, "t", MK_CMD | MK_ALT, false, false);
            break;
        case AFE_MENU_GO:
            IT("后退", AFE_M_BACK, "[", MK_CMD, !afe_hist_can_back(p), false);
            IT("前进", AFE_M_FORWARD, "]", MK_CMD, !afe_hist_can_forward(p), false);
            IT("上一级", AFE_M_UP, KEY_UP, MK_CMD, false, false);
            SEP();
            IT("前往文件夹…", AFE_M_GOTO, "g", MK_CMD | MK_SHIFT, false, false);
            SEP();
            IT("个人", AFE_M_HOME, NULL, 0, false, false);
            IT("桌面", AFE_M_DESKTOP, NULL, 0, false, false);
            IT("根目录", AFE_M_ROOT, NULL, 0, false, false);
            SEP();
            IT("刷新", AFE_M_RELOAD, "r", MK_CMD, false, false);
            break;
        case AFE_MENU_FAVORITES: {
            /* 和原来窗口里那个菜单一样：收藏 / 取消收藏当前文件夹，下面是收藏了的文件夹。
             * 侧栏里本来就有的那几项（桌面、下载……）收藏不了，灰掉 */
            int cur = afe_bookmark_index(a, p->dir.path);
            bool builtin = cur < 0 && afe_sidebar_has(a, p->dir.path);
            IT(cur >= 0 ? "取消收藏当前文件夹" : "收藏当前文件夹", AFE_M_BM_TOGGLE, "b", MK_CMD, builtin, false);
            SEP();
            if (a->bookmarks.count == 0) {
                IT("还没有收藏的文件夹", AFE_M_NONE, NULL, 0, true, false);
            }
            for (int i = 0; i < a->bookmarks.count && i < AFE_BOOKMARKS_MAX; i++) {
                afe_bookmark_label(a, i, labels[i], sizeof labels[i]);
                IT(labels[i], AFE_M_BM_FIRST + i, NULL, 0, false, i == cur);
            }
            SEP();
            IT("管理收藏夹…", AFE_M_BM_MANAGE, "b", MK_CMD | MK_ALT, false, false);
            break;
        }
        case AFE_MENU_HELP:
            IT("快捷键", AFE_M_SHORTCUTS, NULL, 0, false, false);
            break;
        default:
            break;
        }
#undef IT
#undef SEP
    }
    *count = n;
    return items;
}

void afe_menu_perform(int action) {
    if (!g_app) return;
    g_app->menu.action = action;
    if (g_app->ui) cui_request_redraw(g_app->ui);    /* 菜单可能改了界面：让下一帧画出来 */
}

void afe_menu_run(afe_app *a) {
    int action = a->menu.action;
    if (!action) return;
    a->menu.action = 0;
    afe_pane *p = afe_active(a);
    switch (action) {
    case AFE_M_ABOUT:      a->dialogs.about = true; break;
    case AFE_M_SETTINGS:   afe_settings_open(a); break;
    case AFE_M_NEW_TAB:    afe_new_tab(a); break;
    case AFE_M_NEW_FOLDER: afe_new_folder(a); break;
    case AFE_M_NEW_FILE:   afe_new_file(a); break;
    case AFE_M_OPEN:       afe_open_item(a, p->sel.cursor); break;
    case AFE_M_QUICKLOOK:  afe_quicklook_toggle(a); break;
    case AFE_M_REVEAL:     afe_reveal(a); break;
    case AFE_M_TERMINAL:   afe_terminal(a); break;
    case AFE_M_USAGE:      afe_usage_open(a); break;
    case AFE_M_GLOBAL_SEARCH: afe_global_search_open(a); break;
    case AFE_M_RENAME:     afe_rename(a); break;
    case AFE_M_TRASH:      afe_trash(a); break;
    case AFE_M_DELETE:     afe_delete(a); break;
    case AFE_M_CLOSE_TAB:                           /* 同访达：关掉开着的标签页；只剩这一张就关窗口（⌘W 从来如此）*/
        if (a->browser.count > 1) afe_close_tab(a, a->browser.active);
        else if (!afe_native_resident_close_last()) cui_app_quit(NULL);   /* 常驻时收进状态栏，程序不退 */
        break;
    case AFE_M_COPY:       afe_clip_copy(a, false); break;
    case AFE_M_CUT:        afe_clip_copy(a, true); break;
    case AFE_M_PASTE:      afe_paste(a); break;
    case AFE_M_DUPLICATE:  afe_duplicate(a); break;
    case AFE_M_COPY_PATH:  afe_copy_path(a); break;
    case AFE_M_SELECT_ALL: afe_select_all(a); break;
    case AFE_M_CLEAR_SEL:  afe_clear_selection(a); break;
    case AFE_M_FILTER:     a->focus_search = true; break;
    case AFE_M_VIEW_LIST:  afe_set_view(a, AFE_VIEW_LIST); break;
    case AFE_M_VIEW_GRID:  afe_set_view(a, AFE_VIEW_GRID); break;
    case AFE_M_VIEW_THUMB: afe_set_view(a, AFE_VIEW_THUMB); break;
    case AFE_M_VIEW_PHOTOS: afe_set_view(a, AFE_VIEW_PHOTOS); break;
    case AFE_M_VIEW_COLUMNS: afe_set_view(a, AFE_VIEW_COLUMNS); break;
    case AFE_M_TOGGLE_HIDDEN: afe_toggle_hidden(a); break;
    case AFE_M_TOGGLE_PERF:   afe_set_show_perf(a, !a->status.show_perf); break;
    case AFE_M_TASKS:         afe_tasks_toggle(a); break;
    case AFE_M_BACK:       afe_back(a); break;
    case AFE_M_FORWARD:    afe_forward(a); break;
    case AFE_M_UP:         afe_up(a); break;
    case AFE_M_GOTO:       afe_goto_open(a); break;
    case AFE_M_HOME:       afe_go(a, getenv("HOME"), true); break;
    case AFE_M_DESKTOP: {
        const char *home = getenv("HOME");
        char desktop[AFE_PATH_MAX];
        snprintf(desktop, sizeof desktop, "%s/Desktop", home ? home : "");
        afe_go(a, desktop, true);
        break;
    }
    case AFE_M_ROOT:       afe_go(a, "/", true); break;
    case AFE_M_RELOAD:     afe_reload(a); break;
    case AFE_M_BM_TOGGLE:  afe_bookmark_toggle(a, p->dir.path); break;
    case AFE_M_BM_MANAGE:  afe_bmgr_open(a, -1); break;
    case AFE_M_SHORTCUTS:  a->dialogs.shortcuts = true; break;
    default: {
        int i = action - AFE_M_BM_FIRST;            /* 收藏夹里的第几项 */
        if (i >= 0 && i < a->bookmarks.count) afe_defer_go(a, a->bookmarks.items[i].path);
        break;
    }
    }
}
