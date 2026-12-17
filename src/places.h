#ifndef AFE_PLACES_H
#define AFE_PLACES_H

#include "base.h"

typedef struct afe_place {
    char label[96];
    char path[AFE_PATH_MAX];
    const char *icon;
    bool is_volume;
} afe_place;

/* 侧栏「个人收藏」里内置的几项，表里的顺序就是侧栏里的顺序。
 * id 是固定的英文短名：设置里记「哪几项不在侧栏显示」用的就是它，改名字、换图标都不影响 */
typedef struct afe_favorite { const char *id, *label, *rel, *icon; } afe_favorite;
extern const afe_favorite afe_favorites[];
extern const int afe_favorite_count;

typedef struct {
    bool hidden;
    float width;                      /* 用户拖过的侧栏宽度；0 表示还没拖过，仍用默认值 */
    bool split_drag;                  /* 正在拖侧栏宽度 */
    bool split_hot;                   /* 鼠标悬在宽度把手上（上一帧）*/
    float split_w0, split_mx0;        /* 拖动开始时的宽度和鼠标位置 */
    double split_click_t;             /* 上一次点把手的时间：连点两下恢复默认宽度 */
    afe_place places[48];
    unsigned favorite_exists;         /* 位 i：afe_favorites[i] 这个文件夹在不在。每次重建 places 时看一眼，界面不为此读盘 */
    int place_count;
    afe_job *scan_job;
    bool volume_ejecting;             /* 侧栏上有一个卷正在推出：按钮先不接第二次 */
    afe_job *volume_eject_job;        /* 推出用的后台任务，NULL 没有 */
} afe_sidebar_state;

void afe_places_rebuild(afe_app *a);
/* 个人收藏的第 index 项现在进不进侧栏：这个机器上有这个文件夹，并且设置里没把它关掉 */
bool afe_favorite_shown(const afe_app *a, int index);
/* 设置里把个人收藏的一项从侧栏去掉 / 加回来：马上生效，并且存盘 */
void afe_set_place_hidden(afe_app *a, int index, bool hidden);
#define AFE_DBG_FAVORITE 3          /* 自测去点的是「下载」（afe_favorites 里的序号）*/
/* 侧栏卷行上的「推出」（本地磁盘没有这个按钮）：放到后台去卸载并弹出，完事把开在这个卷上的
 * 页签挪回本地磁盘、位置列表重读一遍；推不出来（卷还在被用）提示条说原因 */
void afe_volume_eject(afe_app *a, const char *path);

#endif /* AFE_PLACES_H */
