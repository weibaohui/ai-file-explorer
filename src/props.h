#ifndef AFE_PROPS_H
#define AFE_PROPS_H

#include "base.h"
#include <cui/cui.h>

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
    bool auto_size;                 /* 重新开始时：基本信息一读到就自动开始统计大小 */
    /* 自测：最近一次统计被叫停时看到了多少项、从叫停到工作线程收手隔了多少毫秒（-1 没量）*/
    int dbg_stopped, dbg_seen;
    double dbg_stop_ms;
    cui_rect dbg_btn;               /* 「计算大小 / 停止 / 重新计算」那个按钮上一帧的矩形 */
} afe_props;

/* ------------------------------------------------------------------ */
/* 属性面板（props.c 读信息和统计大小，ui_props.c 画面板）              */
/* ------------------------------------------------------------------ */
void afe_properties(afe_app *a);                           /* 右键菜单里的「属性」：说的是选中的那个文件夹 */
void afe_props_show(afe_app *a, const char *path);         /* 打开面板，说的是这个文件夹 */
void afe_props_show_size(afe_app *a, const char *path);    /* 打开面板并自动开始「计算大小」（任务管理器重跑用）*/
void afe_props_close(afe_app *a);                          /* 关掉面板；正在统计的话立刻叫停 */
void afe_props_size_start(afe_app *a);                     /* 「计算大小」 */
void afe_props_size_stop(afe_app *a);                      /* 「停止」：面板不关，统计不算了 */
void afe_props_frame(cui_ctx *ui, afe_app *a);             /* 每帧一次：面板已经关了就把后台任务收掉 */
void afe_props_release(afe_app *a);                        /* 退出 */
void afe_ui_props_dialog(cui_ctx *ui, afe_app *a);         /* ui_props.c */

#endif /* AFE_PROPS_H */
