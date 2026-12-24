#ifndef AFE_NATIVE_H
#define AFE_NATIVE_H

#include "../menu.h"
#include "../openwith.h"
#include "media.h"
#include <cui/cui_app.h>

#define AFE_NATIVE_FONT_NAME_MAX 128
#define AFE_NATIVE_FONT_PATH_MAX 1024
typedef struct {
    char name[AFE_NATIVE_FONT_NAME_MAX];
    char path[AFE_NATIVE_FONT_PATH_MAX];
} afe_native_font;
/* 本机装了哪些字体（macOS 用 CoreText 查，拿到文件路径）。只返回 face 0 是
 * TrueType（glyf）轮廓、CUI 能加载的字体，名字取文件里的 family 名。返回写入条数 */
int afe_native_fonts_installed(afe_native_font *out, int max);

/* native_mac.m：建系统菜单栏，去掉标题栏。标了「自测」的只有自测用 */
bool afe_native_init(cui_app *ca, afe_app *a);
/* 当前版本：打包后的 .app 读 Info.plist 的 CFBundleShortVersionString；
 * 裸二进制读不到 bundle 信息时用构建期注入的版本（AFE_VERSION），再不行就是 "dev" */
const char *afe_native_app_version(void);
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
/* 系统「减少动效」开着没有：开着的时候 CUI 的过渡和弹簧都一步到位 */
bool afe_native_reduce_motion(void);

/* 常驻系统状态栏：右上角一个文件夹图标，关掉窗口（红按钮、⌘W 关到最后一页）只是收起来，
 * 图标左键调出或收起主窗口，右键弹小菜单（开/收窗口、设置…、退出）；⌘Q 和菜单里的退出照旧
 * 是真退出。应用的身份跟着主窗口走：开着是普通应用（菜单栏在），收起来才算 accessory */
void afe_native_set_resident(bool on);                        /* 开或关（加减状态栏图标；应用的身份跟着主窗口走：开着 Regular、收起 Accessory），settings.c 的开关实时调它 */
bool afe_native_resident_close_last(void);                    /* ⌘W 关到最后一页：常驻时把窗口收起来返回 true（别退出），不常驻返回 false */
bool afe_native_window_visible(void);                         /* 窗口这会儿显示着没有（自测的转储用）*/
bool afe_native_test_resident_active(void);                   /* 自测：常驻的原生这头换过去了没有 */
int  afe_native_activation_policy(void);                      /* 自测：应用此刻的身份（0 Regular 1 Accessory 2 Prohibited）*/
void afe_native_test_status_show(void);                       /* 自测：照状态栏「打开」的真实开窗步骤把窗口亮出来（不走自测接管的 show_main_window）*/
void afe_native_test_hide_app(void);                          /* 自测：走系统菜单「隐藏」（⌘H）同一条 sendAction 入路藏应用 */
void afe_native_test_unhide_app(void);                        /* 自测：再显示出来（unhide:）*/
typedef enum {
    AFE_NATIVE_PRIVACY_ALL_FILES = 0,          /* 完全磁盘访问 */
    AFE_NATIVE_PRIVACY_FILES_AND_FOLDERS       /* 文件与文件夹 */
} afe_native_privacy_pane;
typedef enum {
    AFE_NATIVE_VOLUME_REMOVABLE = 0,           /* 可移除卷 */
    AFE_NATIVE_VOLUME_NETWORK                  /* 网络卷 */
} afe_native_volume_kind;
bool afe_native_open_disk_access(void);                       /* 打开系统隐私设置和授权引导（完全磁盘访问）*/
bool afe_native_open_privacy_pane(afe_native_privacy_pane pane); /* 打开系统隐私设置的指定页面 */
/* 当前挂载的指定类型卷的根路径（最多 max 条），返回写入条数；后台线程可调用 */
int  afe_native_mounted_volumes(afe_native_volume_kind kind, char out[][AFE_PATH_MAX], int max);
bool afe_native_request_file_access(const char *path);        /* 触发一次真实访问，让 macOS 弹系统授权 */
int  afe_native_path_access_error(const char *path);          /* 试读路径（目录会真正读目录项）：能读返回 0，否则返回 errno */
void afe_native_show_window(void);                            /* 把主窗口调出来（收着的、最小化的都算）：状态栏图标左键和系统发来路径时都用它 */

/* 系统级的「打开文件夹」默认处理人（macOS 是 LaunchServices；别的平台一律不支持）。
 * 只有走 LaunchServices 的入口会跟着变：open 命令、别的应用的「打开文件夹」、Spotlight 的
 * 「打开」。访达窗口里双击文件夹、Dock 的访达图标、「在访达中显示」都还是访达，改不了 */
void afe_native_register_open_events(void);   /* 注册系统打开事件（odoc Apple Event）：路径到了就调 afe_open_paths_from_system */
bool afe_native_default_folder_app(void);     /* 现在的默认处理人是不是本程序（查不到也返回 false）*/
bool afe_native_set_default_folder_app(bool ours);   /* 设成自己（true）或恢复访达（false）。系统可能弹确认框问用户，结果不在这里等 */

/* 用系统的选择框挑一个文件夹（贴在窗口上的一张表单，程序照常走帧）。挑好了在界面线程上调 done；取消就不调 */
void afe_native_pick_folder(afe_app *a, void (*done)(afe_app *a, const char *path));

/* 把一段文本放进系统剪贴板（技能的回答 output=clipboard 时用；skills/run.c 在界面线程上调）。
 * 放进去了返回 true */
bool afe_native_clipboard_set(const char *text);
/* 现在是不是确定接在电源上（闲时磁盘统计只在确定接电时跑）。查不到时返回 false，先等下一次查询 */
bool afe_native_on_power(void);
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
/* 应用图标（NSWorkspace iconForFile:），px × px 的非预乘 RGBA；失败时 *out 清空。后台线程专用 */
bool afe_native_app_icon(const char *path, int px, afe_bitmap *out);

#endif /* AFE_NATIVE_H */
