#ifndef AFE_SETTINGS_H
#define AFE_SETTINGS_H

#include "base.h"
#include <stdio.h>

/* 设置项由字符串键和值组成，读写由 settings.c 负责。 */
#define AFE_SETTINGS_MAX   64       /* 最多记这么多项（打开方式的规则一条占一项）*/
#define AFE_SET_VALUE_MAX 256       /* 一项的值最长这么多字符 */
typedef struct afe_setting { char key[40]; char value[AFE_SET_VALUE_MAX]; } afe_setting;   /* 键够长：open.<27 字符扩展名> 连同 NUL 是 33 字节 */

typedef struct {
    afe_setting items[AFE_SETTINGS_MAX];
    int count;
    char cmd[AFE_SET_VALUE_MAX];  /* 设置框里正在编辑的终端命令 */
    int scroll_tab;               /* 内容滚动区上次显示的页签，-1 表示刚打开设置 */
    int tab;                      /* 设置框左边竖向标签：AFE_SET_TAB_* */
} afe_settings_state;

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
/* 写文件的两个半截：begin 建好目录、打开同目录下权限 0600 的独立临时文件；end 关掉它并改名顶替正式文件
 * （写到一半出错不会留下半份）。索引和增量用 durable 版：文件 fsync 后 rename，再 fsync 父目录。 */
FILE *afe_user_data_begin(const char *file, char *tmp, size_t tmpcap);
bool  afe_user_data_end(FILE *fp, const char *file, const char *tmp);
bool  afe_user_data_end_durable(FILE *fp, const char *file, const char *tmp);
bool  afe_user_data_sync_parent(const char *file);

void afe_settings_load(afe_app *a);                        /* 启动时从文件读进来 */
const char *afe_settings_get(const afe_app *a, const char *key);   /* 没有这一项返回 "" */
/* 改一项并立刻存盘：已有的覆盖，没有的加在末尾；值为空就把这一项删掉。
 * 表满了存不进去时返回 false（内存里不变） */
bool afe_settings_set(afe_app *a, const char *key, const char *value);
bool afe_settings_set_persistent(afe_app *a, const char *key, const char *value); /* 存盘失败时保留原值 */
/* 同时改两项并只存一次盘。存盘失败时内存里留着新值（自动重试会再写），返回值是这一次有没有落盘 */
bool afe_settings_set_pair_keep(afe_app *a, const char *key1, const char *value1,
                                const char *key2, const char *value2);

bool afe_resident_on(const afe_app *a);          /* 常驻系统状态栏开着没有（默认开）*/
void afe_set_resident(afe_app *a, bool on);      /* 改了就存盘，并当场切换（native_mac.m 加减状态栏图标）*/
bool afe_anim_on(const afe_app *a);              /* 动画开着没有（默认开；系统减少动效时仍会降级）*/
void afe_set_anim(afe_app *a, bool on);          /* 改了就存盘，并当场切换（CUI 的 reduced motion）*/
void afe_settings_open(afe_app *a);   /* 打开设置对话框 */
/* 设置框左边的竖向标签。打开设置框时回到「通用」；从「打开方式 › 其他应用…」
 * 「AI 设置…」进来时会切到对应那一栏 */
typedef enum {
    AFE_SET_TAB_GENERAL = 0,          /* 通用：常驻、动画、状态栏、标签页 */
    AFE_SET_TAB_APPEARANCE,           /* 外观 */
    AFE_SET_TAB_TERMINAL,             /* 在终端中打开 */
    AFE_SET_TAB_OPENWITH,             /* 打开方式 */
    AFE_SET_TAB_SIDEBAR,              /* 侧栏的个人收藏 */
    AFE_SET_TAB_AI,                   /* AI 接口（不带 AI 的构建没有这一栏）*/
    AFE_SET_TAB_AI_MENUS,             /* AI 菜单：技能包（不带 AI 的构建没有这一栏）*/
    AFE_SET_TAB_INDEX,                /* 全局搜索索引 */
    AFE_SET_TAB_USAGE,                /* 空间分析：闲时磁盘占用 */
    AFE_SET_TAB_PERMISSIONS           /* 权限：磁盘访问权限自检 */
} afe_settings_tab;
void afe_settings_open_tab(afe_app *a, afe_settings_tab tab);

/* 照片视图的目标行高（设置里的 photo_size，96–400，默认 180）；滑块停下来以后存盘 */
float afe_settings_photo_size(const afe_app *a);
void afe_settings_save_photo_size(afe_app *a, float size);
/* 缩略图格子的边长（设置里的 thumb_size，64–256，默认 112）；滑块停下来以后存盘 */
float afe_settings_thumb_size(const afe_app *a);
void afe_settings_save_thumb_size(afe_app *a, float size);

#endif /* AFE_SETTINGS_H */
