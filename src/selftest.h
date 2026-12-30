#ifndef AFE_SELFTEST_H
#define AFE_SELFTEST_H

#include "nav.h"
#include "permissions.h"
#include <cui/cui.h>

typedef struct {
    cui_rect status_pill;        /* 自测用：状态栏右下角那个内存占用量上一帧的矩形（没画出来就是高为 0）*/
    /* 自测：记录布局矩形，供合成输入注入用 */
    bool enabled;
    bool dumped;                     /* 自测的视图转储已经打过一次 */
    cui_rect row[6];
    cui_rect resident;           /* 设置框里的「常驻系统状态栏」勾选框 */
    cui_id resident_id;          /* 同上的控件编号（自测滚动到它）*/
    /* 自测用：上一帧的控件矩形，合成输入照着它去点。各格是谁写的、存的是什么：
     *   [0] [1] 列表的第一、二行      [2] 设置框里第一个第三方的终端
     *   [3] 标签栏：选色的画布，或右键菜单里的「关闭其他标签页」
     *   [4] 设置框里的「启动时恢复上次的标签页」
     *   [5] 设置框里个人收藏那一栏的第 AFE_DBG_FAVORITE 项的勾选框
     * 一格只能有一个地方写，不然会互相盖掉 */
    int row_count;
    int pick;                     /* 自测用：设置框里记下的那个单选项是表里的第几项（矩形在 row[2]），0 没有 */
    int dump_after;                   /* 自测用：视图转储最早等到第几帧（场景里有稍后发生的动作时用）*/
    char ai_disk[192];                /* 自测用：AI 方案路径直接跑一次磁盘核对的结果（conflict 名|原因）*/
    int fg[3];                    /* 自测用：termfg 场景的三个观测值（见 tests/enabled.c）*/
    bool menu_seen;               /* 自测用：modclick 场景里，这中间右键菜单开过没有 */
    cui_rect list;                /* 自测用：文件区域上一帧的矩形（空白处右键点在它的空白部分）*/
    cui_rect menu[3];             /* 自测用：空白处右键菜单里「新建文件夹」「新建文件」「粘贴」上一帧的矩形
                                       * （高为 0 就是这一帧没画出来。每帧开头清零，见 tests/enabled.c 的 afe_selftest_step）*/
    int q;                      /* 自测用：快速预览解码结果的抽查值（见 quicklook.c 的 probe）*/
    cui_rect ql;                /* 自测用：预览面板里那张画面上一帧的矩形（滚轮要打在上面）*/
    /* 自测用：收藏夹相关的上一帧矩形（ui_favorites.c 写；高为 0 就是这一帧没画出来）。
     *   [0] 标签页右键菜单里的「跳转到收藏的文件夹」
     *   [1] 级联菜单里的第一项（级联菜单开没开，看它的高）
     *   [2] 级联菜单里最后一个收藏的下一行（收藏多了要在里面滚动时是最后一个收藏，平时是「收藏这个文件夹」）
     *   [3] 级联菜单最底下的「管理收藏夹…」*/
    cui_rect fav[4];
    int key[2];                  /* 自测用：⌘ 键被谁接走了（afe_native_test_key 的返回值：1 窗口里的视图，2 系统菜单）*/
    int gridkeys[9];             /* 自测用：gridkeys 场景记下的列数，↓、↑、→、行尾 →、Shift+↓ 后的光标和选中数，
                                  * 以及清空后两次 Shift+→ 的选中数和光标行 */
    /* 自测用：路径栏的分隔箭头和点开它的同级菜单（ui_shell.c 每帧重写）。
     *   pathsep[k] 第 k 段后面那枚分隔箭头上一帧的矩形（高 0 是没画：路径太短、或那段折叠进「…」了）
     *   pathitem[i] 同级菜单里头几项上一帧的矩形；pathitem_last 是最后一项上一帧的矩形
     *   pathmenu_panel 菜单面板本身的矩形；pathmenu_open 菜单开没开（收起时的淡出也算开着） */
    cui_rect pathsep[8];
    int pathsep_n;
    cui_rect pathitem[8];
    cui_rect pathitem_last;
    cui_rect pathmenu_panel;
    int pathitem_n, pathitem_checked;    /* 菜单画了几项、哪一项标着当前所在的文件夹（-1 没有） */
    bool pathmenu_open;
    int cmdh_mid[2];             /* 自测用：cmdhshow 场景在 unhide 之前那一刻记下的 policy 和 winshown——
                                  * 一起断言才证明这次进程里 hide 真的生效了（不然末态碰巧也是同一个值）*/
    /* 自测用：「打开文件夹」的默认处理人（ui_settings.c 写矩形；原生层记账，不真的动系统）。
     * defapp_last 记最后一次要设成谁（ours / finder），sysopen_last 记最近一次系统发来的路径表（| 隔开） */
    cui_rect set_defaultbtn;     /* 设置框里「设为默认 / 恢复访达」按钮上一帧的矩形（高为 0 是没画出来）*/
    int defapp_calls;            /* 设默认 / 恢复访达被调了几次 */
    char defapp_last[8];
    int sysopen_calls;           /* 系统发来路径开标签（afe_open_paths_from_system）被调了几次 */
    char sysopen_last[1024];
    int disk_auth_calls;
    char disk_auth_last[1024];
    int disk_settings_calls;
    char disk_settings_last[64];
    char disk_settings_log[256];
    char disk_auth_display[256];
    char disk_auth_scope[256];
    /* 自测用：设置 →「权限」页。perm_inject 打开时后台探测直接用 perm_errors 里的错误码，
     * 不碰真实 TCC / 挂载卷；perm_fail_jobs 让接下来这么多次探测不启动任务。 */
    bool perm_inject;
    int perm_errors[AFE_PERM_COUNT];
    int perm_fail_jobs;
    int perm_probe_starts;
    int perm_probe_runs;
    int perm_start_fail_seen;
    int perm_done_calls;         /* 自测：权限任务完成回调一共跑了几次（包括晚到的旧任务）*/
    int perm_delay_ms;           /* 自测：权限任务在后台先等这么久，便于在它完成前取消或换新任务 */
    int perm_cancel_seen;        /* 自测：观察到取消后的终态（AFE_PERM_ERROR / ECANCELED）*/
    afe_perm_status perm_cancel_status;
    int perm_cancel_error;
    cui_rect perm_btn[AFE_PERM_COUNT];
    cui_rect perm_recheck;
    int fail_load_jobs;          /* 自测用：接下来这么多次目录读取不启动任务 */
    int load_commits;            /* 自测用：目录读取结果真正提交到页签的次数（启动失败不算） */
    int show_calls;              /* 调出主窗口被要了几次（自测里不真的显示窗口）*/
    cui_rect filter_type;             /* 筛选面板「类型」入口上一帧的矩形 */
    /* 自测用：空间分析顶栏、过滤行、状态栏和搜索/视图控件的上一帧矩形。高为 0 是这一帧没画 */
    cui_rect usage_toolbar, usage_filter, usage_status, usage_capacity;
    cui_rect usage_search, usage_search_icon;
    cui_rect usage_view_icon[2], usage_category_button;
    cui_rect usage_menu_item_rect;   /* 打开的 usage 菜单里聚焦项的矩形，用于自测点击 */
    int usage_search_focus, usage_view_icons, usage_cat_compact, usage_status_compact,
        usage_crumbs;
    int usage_search_click, usage_search_k, usage_search_f, usage_cat_keyboard;
    int usage_cat_full;              /* 分类键盘→鼠标→Escape 全链路交互完成 */
    int usage_menu_focus;            /* 打开的 usage 菜单里聚焦项序号，-1 是没聚焦 */
    int usage_cat_popover;           /* 分类 popover 在上一帧渲染时是否打开 */
    int usage_vol_popover;           /* 卷 popover 在上一帧渲染时是否打开 */
    int usage_cat_selected, usage_vol_selected; /* 菜单里选中过一项（回车或点击） */
    int usage_cat_trigger_focus, usage_vol_trigger_focus; /* 触发按钮有焦点 */
    cui_id usage_search_id, usage_search_icon_id, usage_category_trigger_id,
           usage_volume_trigger_id;
    cui_rect filter_item[8];          /* 类型级联菜单里头几项上一帧的矩形 */
    bool filter_menu;                 /* 类型级联菜单这次运行里展开过 */
    int filter_picked;                /* 最近一次从级联菜单里选中的枚举值 */
    cui_rect filter_apply, sidebar_toggle;
    cui_rect view_mode[AFE_VIEW_COUNT], view_size, view_slider;
    int title;                   /* 自测用：标题栏那一行上几个地方按鼠标，哪些算空白处（titlehit 场景）*/
    cui_rect ctx[5];              /* 自测用：右键菜单里「打开」「在访达中显示」「重命名」「彻底删除…」「属性」上一帧的矩形 */
    int argv;                    /* 自测用：最近一次 afe_launch_argv 带了几个参数 */
    int launches;                /* 自测用：自测里一共让 afe_launch_argv 启动过几次（它不真的启动）*/
    char args[2][1024];          /* 自测用：头一次、最近一次 afe_launch_argv 的参数表，参数之间用 | 隔开 */
    cui_rect del_btn;            /* 自测用：「彻底删除」确认框里那个「删除」按钮上一帧的矩形 */
    cui_rect disk_auth_retry, disk_auth_settings, disk_auth_copy;
    cui_rect thumb;              /* 自测用：缩略图视图里头一个画出来的格子上一帧的矩形 */
    cui_rect thumb_img;          /* 自测用：缩略图视图里头一个解出贴图的格子，图片画布上一帧的矩形
                                            * （画布只在贴图解出来后才画，w 为 0 就是还没就绪）*/
    cui_rect photo;              /* 自测用：照片视图里头一张照片上一帧的矩形 */
    cui_rect photo_img;          /* 自测用：照片视图里头一张解出贴图的照片，画布上一帧的矩形 */
    int img_click_at;            /* 自测用：双击图片场景里贴图就绪的那一帧（0=还没就绪：点之前一直等它）*/
    cui_rect tabcolor_item;      /* 自测用：标签页右键菜单里「颜色…」上一帧的矩形 */
    int tabcolor;                /* 自测用：挑颜色这一档的状态：1 正在挑，2 选择框开着，4 这次运行里它开出来过 */
    int props_delay_us;          /* 自测用：属性面板统计大小时每看 128 项睡这么久（把统计拖慢，好在中途叫停）*/
    double props_cancel_ms;      /* 自测用：叫停那一刻（毫秒，props.c 的时钟）*/
    double props_scan_start_ms;  /* 自测用：这一趟统计是哪一刻开始的（0 没在算）*/
    double props_scan_ms;        /* 自测用：这一趟统计从头到尾用了多久 */
    int props_scan_frames;       /* 自测用：开始时记下已经出了多少帧，收尾时换成那段时间里出的帧数 */
    int transfer_total_items;    /* 自测用：传输准备定的顶层/递归总量 */
    double props_scan_peak_ms;   /* 自测用：那段时间里最慢的一帧 */
    /* 自测用：「打开方式 ›」里各个应用上一帧的矩形和它们是哪个应用（ui_openwith.c 每帧重写）*/
    int ow_count;
    struct { cui_rect rect; char path[AFE_PATH_MAX]; } ow[12];
    cui_rect ow_row;             /* 自测用：右键菜单里「打开方式」那一项上一帧的矩形 */
    cui_rect ow_other;           /* 自测用：级联菜单里「其他应用…」上一帧的矩形 */
    cui_rect ow_reset;           /* 自测用：级联菜单里「恢复系统默认」上一帧的矩形 */
    cui_rect ow_add[3];          /* 自测用：设置框里扩展名输入框、应用下拉框、「添加」上一帧的矩形 */
    cui_rect ow_rm[2];            /* 自测用：设置框里头两条规则各自的「移除」上一帧的矩形 */
    char ow_sel_path[AFE_PATH_MAX];   /* 自测用：设置框里下拉框此刻选中的应用是哪个 */
    char ow_first_path[AFE_PATH_MAX]; /* 自测用：设置框里下拉框的选项里头一个应用是哪个 */
    bool ow_textedit;            /* 自测用：「打开方式 ›」的列表里有没有系统自带的「文本编辑」（哪台 Mac 上都有）*/
    bool ow_textedit_icon;       /* 自测用：文本编辑这一行的应用图标贴图就绪没有（加载或失败都是 0）*/
    bool ow_textedit_paint;      /* 自测用：文本编辑这一行的真实图标贴到菜单图标节点上了没有 */
    int ow_textedit_loads;       /* 自测用：文本编辑这个路径排过几次后台取图 */
    int ow_first_icon;           /* 自测用：级联菜单头一行的图标状态（AFE_OW_ICON_*，-1 没画）*/
    cui_rect exec;               /* 自测用：看得见的头一个可执行文件，它那个「可执行」徽标上一帧的矩形
                                        * （列表视图里徽标在名称列末尾，图标视图里在名字底下。高为 0 就是这一帧没画出来）*/
    unsigned list_cols;              /* 自测用：列表视图这一帧画了哪几列（位号同 afe_sort_key，view_list.c 每帧写）*/
    cui_rect list_hdr[AFE_SORT_COUNT]; /* 自测用：列表表头矩形，下标同 afe_sort_key（高 0 是没画）*/
    int list_order[AFE_SORT_COUNT];  /* 自测用：列表列序，下标是显示位置 */
    int list_insert;                 /* 自测用：列拖动的插入缝隙，-1 没有指示 */
    int list_drag;                   /* 自测用：正在拖的列（同 afe_sort_key），-1 没有 */
    cui_rect theme_seg;          /* 自测用：设置框「外观」里那一段选择器上一帧的矩形（ui_settings.c 每帧重写）*/
    cui_rect accent[CUI_ACCENT_COUNT];   /* 自测用：主题色的色块上一帧的矩形，下标同 cui_accent */
    cui_rect palette_preset;
    cui_rect palette_picker;
    cui_rect palette_save;
    cui_rect palette_reset;
    cui_rect theme_open;
    cui_rect theme_rescan;
    cui_rect theme_download;
    cui_rect theme_confirm;
    cui_rect theme_cancel;
    cui_rect icon_pack;
    cui_rect font_select;        /* 自测用：设置 → 外观里字体下拉框上一帧的矩形 */
    cui_rect ai_skills_open;
    cui_rect ai_skills_rescan;
    cui_rect ai_skills_download;
    cui_rect ai_skills_confirm;
    cui_rect ai_skills_cancel;
    cui_rect set_tab[12];        /* 自测用：设置框左边竖向标签上一帧的矩形（下标同 AFE_SET_TAB_*）*/
    const char *eject_find;       /* 自测用：要找的卷名，侧栏里对上号的才记 */
    cui_rect eject;               /* 自测用：那个卷行上「推出」按钮上一帧的矩形（本地磁盘不给按钮） */
    int eject_before_click;       /* 推出完成后侧栏会重建，转储时保留点击前的按钮数 */
    int eject_n;                  /* 自测用：这一帧侧栏上有几个「推出」按钮 */
    void *delete_req;             /* 自测基准用：最近一次彻底删除的请求，完成标志由 delete.c 写 */
    struct {
        char src_dir[AFE_PATH_MAX], dst_dir[AFE_PATH_MAX];
        int done;
    } bench_transfer;
} afe_test_state;

void afe_selftest_step(cui_ctx *ui, afe_app *a, const char *scenario, uint64_t frame);
void afe_selftest_finish(afe_app *a, const char *scenario);

#endif /* AFE_SELFTEST_H */
