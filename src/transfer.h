#ifndef AFE_TRANSFER_H
#define AFE_TRANSFER_H

#include "nav.h"
#include "conflict.h"
#include <cui/cui.h>

/* 只借用剪贴板或传输计划中的名字，集合自身只拥有槽位。 */
typedef struct {
    const char **slots;
    size_t cap;
    bool caseless;
} afe_name_set;

/* 应用的文件剪贴板（拷贝/剪切）。只在本程序内有效，不写系统剪贴板 */
typedef struct afe_clip {
    bool valid;
    bool cut;                     /* true = 剪切：粘贴后把源文件移走 */
    char dir[AFE_PATH_MAX];       /* 来源文件夹 */
    char **names;  int count;     /* 来源文件夹里的条目名 */
    afe_name_set cut_names;
} afe_clip;
typedef struct afe_transfer afe_transfer;   /* 传输请求由 transfer.c 独占 */

typedef struct {
    afe_clip clip;                    /* 文件剪贴板 */
    afe_transfer *pending;      /* 等用户选同名处理方式的搬运 */
    uint64_t clip_revision;          /* 预检期间重新拷贝或剪切过，旧任务不得清空新版 */
} afe_transfers_state;

/* 粘贴时遇到同名项目的处理方式 */
typedef enum { AFE_CONFLICT_ASK = 0, AFE_CONFLICT_SKIP, AFE_CONFLICT_KEEP_BOTH, AFE_CONFLICT_REPLACE } afe_conflict_policy;

/* 文件剪贴板：⌘C 拷贝、⌘X 剪切，⌘V 粘贴到当前文件夹；⌘D 原地制作副本 */
void afe_clip_copy(afe_app *a, bool cut);
void afe_clip_clear(afe_app *a);
bool afe_clip_cut_item(const afe_app *a, const afe_pane *p, const char *name);  /* 这一项在等着被剪切走 */
void afe_paste(afe_app *a);
void afe_paste_to(afe_app *a, const char *dst_dir);
void afe_bench_transfer_clear(afe_app *a);
void afe_duplicate(afe_app *a);
/* 预检结果只读，示例名在调用 afe_paste_resolve 前有效。 */
typedef struct {
    bool move;
    int count, shown;
    const char *examples[5];
    const char *destination;
} afe_conflicts;
const afe_conflicts *afe_paste_conflicts(const afe_app *a);
void afe_transfers_tick(cui_ctx *ui, afe_app *a);
void afe_transfers_release(afe_app *a);
/* 同名冲突对话框的四个按钮 */
void afe_paste_resolve(afe_app *a, afe_conflict_policy policy);

#endif /* AFE_TRANSFER_H */
