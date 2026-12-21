#ifndef AFE_OPENWITH_H
#define AFE_OPENWITH_H

#include "nav.h"
#include "settings.h"
#include <cui/cui.h>

/* 打开方式（openwith.c）：一个应用。名字是应用包的文件名去掉 .app（系统的应用跟着系统语言）*/
#define AFE_OW_NAME_MAX 96
#define AFE_OW_ICON_MAX 512
typedef struct afe_ow_app { char name[AFE_OW_NAME_MAX]; char path[AFE_PATH_MAX]; } afe_ow_app;

/* 问过系统的「哪些应用能打开这种文件」。按文件类型各记一份，见 afe_openwith_list */
typedef struct afe_ow_list {
    char key[AFE_NAME_MAX + 8];       /* 扩展名（小写）；文件夹是 "\x01"；没有扩展名的文件是名字本身 */
    afe_ow_app def;                   /* 系统默认的应用，path[0] == 0 是没有 */
    afe_ow_app *apps;  int count;     /* 其余能打开的（按名字排好了），没有是 NULL */
    bool loading;                     /* 后台线程正在问 */
    double stamp;                     /* 上次问到结果的时刻 */
} afe_ow_list;

/* 应用图标贴图，按完整路径记着。loading = true 时不重复发后台任务；missing = true 是失败记号 */
typedef struct {
    char path[AFE_PATH_MAX];
    cui_texture tex;
    afe_job *job;
    uint64_t token;
    unsigned loads;                   /* 这个路径实际排过后台取图几次（自测用来确认缓存命中）*/
    double used;
    double next_retry;                /* 后台任务起不来时过一会儿再试；真正的读取失败仍单独缓存 */
    bool loading, missing;
} afe_ow_icon;

typedef enum {
    AFE_OW_ICON_READY,
    AFE_OW_ICON_LOADING,
    AFE_OW_ICON_MISSING
} afe_ow_icon_status;

typedef struct afe_openwith {
    afe_ow_list lists[16];
    int list_count;
    /* 规则一行一条，画设置框用的：应用的名字、还在不在。打开设置框和规则变了的时候重算一遍
     * （afe_openwith_refresh），画的时候不用再去问系统 */
    struct { char ext[40]; char label[AFE_OW_NAME_MAX]; bool missing; } rows[AFE_SETTINGS_MAX];
    int rows_n;
    afe_ow_icon icons[AFE_OW_ICON_MAX];       /* 菜单里用到的应用图标；退出时放掉贴图 */
    int icon_count;
    int icon_jobs, icon_loaded, icon_failed;  /* 自测：排过的取图任务、上传成功的贴图、失败的次数 */
    int icon_denied, icon_evicted, icon_retries; /* 自测：读取失败、缓存淘汰和提交失败重试的表现 */
    int icon_live;                            /* 自测：最后一次触达时缓存里的路径数 */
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

/* ------------------------------------------------------------------ */
/* openwith.c —— 打开方式：这类文件用哪个应用打开                       */
/* ------------------------------------------------------------------ */
/* 文件的扩展名（换成小写、不带点）。没有扩展名返回 false（".bashrc" 这种开头的点不算）*/
bool afe_open_ext(const char *name, char *out, size_t cap);
/* 规则：设置里一行一条，open.<扩展名> = 应用的路径。没有规则返回 NULL。
 * 只管本程序里双击、「打开」，不改系统的默认关联 */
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
afe_ow_icon_status afe_ow_icon_query(afe_app *a, const char *path);
void afe_openwith_release(afe_app *a);                    /* 退出之前：把记着的列表放掉 */
void afe_open_with_targets(afe_app *a, afe_pane *p, int item, const char *app, const char *ext);   /* 右键「打开方式」选中的应用 */
void afe_ui_openwith_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item);   /* 右键菜单里的「打开方式 ›」和它的级联菜单 */
void afe_ui_openwith_settings(cui_ctx *ui, afe_app *a);                      /* 设置框里「打开方式」那一栏 */

#endif /* AFE_OPENWITH_H */
