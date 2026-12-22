#ifndef AFE_PERMISSIONS_H
#define AFE_PERMISSIONS_H

#include "base.h"

/* 设置 → 权限：六项磁盘访问权限的探测状态。探测在后台任务里做，只在打开权限页或点「重新检测」时触发。 */
typedef enum {
    AFE_PERM_FULL_DISK_ACCESS = 0,
    AFE_PERM_DESKTOP,
    AFE_PERM_DOCUMENTS,
    AFE_PERM_DOWNLOADS,
    AFE_PERM_REMOVABLE,
    AFE_PERM_NETWORK,
    AFE_PERM_COUNT
} afe_perm_kind;

typedef enum {
    AFE_PERM_UNKNOWN = 0,       /* 还没检测 / 正在检测 */
    AFE_PERM_GRANTED,           /* 已授权 */
    AFE_PERM_DENIED,            /* 未授权：EACCES / EPERM */
    AFE_PERM_NOT_DETECTED,      /* 未检测到：没有可检测的文件夹或卷 */
    AFE_PERM_ERROR              /* 其他错误：非权限错误，不误报成未授权 */
} afe_perm_status;

typedef struct {
    afe_perm_status status[AFE_PERM_COUNT];
    int error[AFE_PERM_COUNT];
    afe_job *job;
    unsigned runs;              /* 完成过几轮检测（自测用）*/
} afe_permissions_state;

const char *afe_perm_label(int kind);
const char *afe_perm_status_label(afe_perm_status status);
const char *afe_perm_status_key(afe_perm_status status);

void afe_permissions_probe(afe_app *a);     /* 打开权限页或点「重新检测」；已在检测就不重复启动 */
bool afe_permissions_open_settings(afe_app *a, afe_perm_kind kind);
int afe_permissions_fda_probe(void);        /* 自测：完全磁盘访问候选路径的错误保留 */
afe_perm_status afe_permissions_classify(int error); /* 自测：错误码分类 */
void afe_permissions_release(afe_app *a);

#endif /* AFE_PERMISSIONS_H */
