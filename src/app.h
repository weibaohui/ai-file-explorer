#ifndef AFE_APP_H
#define AFE_APP_H

#include "browser/browser.h"
#include "diagnostics.h"
#include "places.h"
#include "thumbnails.h"
#include "transfer.h"
#include "bookmarks.h"
#include "settings.h"
#include "permissions.h"
#include "theme.h"
#include "icons.h"
#include "fonts.h"
#include "terminal.h"
#include "props.h"
#include "openwith.h"
#include "quicklook.h"
#include "input.h"
#include "status.h"
#include "menu.h"
#include "selftest.h"
#include "views/views.h"
#include "jobs.h"
#include "tasks.h"
#include "usage.h"
#include "global_search.h"
#include "appclean/appclean.h"
#include <cui/cui_app.h>

typedef struct afe_ai afe_ai;                 /* AI 文件管理的状态，定义在 src/ai/ai_internal.h */

typedef enum { SAVE_SESSION, SAVE_BOOKMARKS, SAVE_SETTINGS, SAVE_COUNT } afe_save_kind;
typedef struct { double due; unsigned attempts; } afe_save_retry;
void afe_save_result(afe_app *a, afe_save_kind kind, bool ok);
void afe_save_tick(afe_app *a, bool exiting);
void afe_settings_retry(afe_app *a);

struct afe_app {
    afe_save_retry saves[SAVE_COUNT];
    cui_ctx *ui;                      /* 当前帧的上下文，动作里需要用（剪贴板等） */
    afe_ai *ai;                       /* AI 文件管理（面板、任务、设置里正在编辑的内容）。不带 AI 的构建里是 NULL */
    cui_app *ca;                      /* CUI 的应用（窗口、事件循环）。「跟着系统换明暗」的开关在它上面，main.c 建好后记下来（theme.c 用）*/
    afe_job *jobs;                    /* 运行中的后台任务，最新的在最前 */
    afe_drag drag;                    /* 正在进行的应用内拖动 */
    afe_marquee mq;                   /* 正在进行的框选 */
    afe_openwith ow;                  /* 打开方式 */
    afe_ql ql;                        /* 快速预览 */
    afe_props props;                  /* 文件夹的「属性」面板 */
    bool focus_search;
    bool blank_hover;                /* 这一帧鼠标底下是文件区域的空白处（views/file_area.c 的 afe_ui_file_area_begin 写）*/
    /* 标题栏那一行（就是工具栏那一行）上一帧的矩形：整行，和里面三个控件的。
     * 鼠标在空白处按下时窗口被拖走，不交给界面（afe_title_blank，由 native_mac.m 来问）*/
    struct { cui_rect row, tools, search, filter, gear, global; } title;
    cui_rect filearea;                /* 文件区域上一帧的矩形。native_mac.m 只把这一片里的 ⌃ 点接成加选（afe_in_file_area）*/

    afe_browser_state browser;
    afe_sidebar_state sidebar;
    afe_images_state images;
    afe_job *photo_scan_job;
    afe_icons_state icons;
    afe_fonts_state fonts;
    afe_transfers_state transfers;
    afe_bookmarks_state bookmarks;
    afe_settings_state settings;
    afe_permissions_state permissions;
    afe_theme_state theme;
    afe_terminal_state terminal;
    afe_pending_state pending;
    afe_status_state status;
    afe_menu_state menu;
    afe_test_state test;
    afe_filter_state filter;
    afe_tabbar_state tabbar;
    afe_list_columns list_columns;
    afe_dialogs_state dialogs;
    afe_notice_state notice;
    afe_task_state tasks;             /* 任务管理器：历史、面板开没开 */
    afe_usage usage;                  /* 闲时磁盘占用索引（usage.c） */
    afe_global_search globalsearch;   /* 可选的全局文件名索引（global_search.c） */
    afe_appclean_state appclean;      /* 应用清理：关联分析、大小、移到废纸篓 */
    struct afe_ext_update *ext_update; /* 扩展 Release 更新的后台状态 */
};

void afe_app_init(afe_app *a, const char *start_path);
void afe_app_free(afe_app *a);

typedef enum { AFE_ENTRY_FOLDER, AFE_ENTRY_FILE, AFE_ENTRY_RENAME } afe_entry_action;
void afe_entry_submit(afe_app *a, afe_entry_action action);
void afe_entry_rename_resolve(afe_app *a, afe_conflict_policy policy);
void afe_entry_release(afe_app *a);
void afe_new_folder(afe_app *a);
void afe_new_file(afe_app *a);
/* 前往文件夹：⌘⇧G 弹出对话框，输入一个路径，在新标签页里打开（见 afe_path_resolve）。
 * 输入的是文件时，打开它所在的文件夹并选中它；找不到的、不是文件夹也不是文件的，把原因写在对话框里 */
void afe_goto_open(afe_app *a);
void afe_goto_submit(afe_app *a);
/* 系统送来要打开的路径（设了「打开文件夹的默认应用」之后，LaunchServices 用 odoc Apple Event
 * 送来；open 命令、别的应用的「打开文件夹」都走这条路）：每个路径开一张新标签页，文件夹直接开，
 * 文件开它所在的文件夹并选中它（同 ⌘⇧G 的行为）；常驻把窗口收着的时候，先把窗口调出来 */
void afe_open_paths_from_system(afe_app *a, const char *const *paths, int n);
void afe_rename(afe_app *a);
void afe_trash(afe_app *a);           /* 移到废纸篓：直接执行，不弹确认框（可在访达里恢复）*/
void afe_trash_confirm(afe_app *a);   /* 提交移到废纸篓的后台任务 */
void afe_delete(afe_app *a);          /* 彻底删除选中项：先弹确认框 */
void afe_delete_confirm(afe_app *a);  /* 确认框里点了"删除"：放到后台去删 */
void afe_delete_start(afe_app *a);    /* 自测基准：跳过对话框，直接提交已选中的删除任务 */
void afe_quicklook_delete(afe_app *a);          /* 快速预览里 ⌥⌘⌫：彻底删除正在预览的这一项，先弹确认框 */
void afe_quicklook_delete_confirm(afe_app *a);  /* 确认框里点了"删除"：放到后台去删 */
void afe_copy_path(afe_app *a);       /* 把路径当文本拷进系统剪贴板（⌥⌘C）*/
void afe_reveal(afe_app *a);
void afe_reveal_path(afe_app *a, const char *path);   /* 在访达中显示指定的路径 */
void afe_terminal(afe_app *a);        /* 在设置里选定的终端里打开当前文件夹 */
void afe_note(afe_app *a, const char *msg, cui_tone tone);

#endif /* AFE_APP_H */
