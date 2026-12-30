#ifndef AFE_RENAME_INTERNAL_H
#define AFE_RENAME_INTERNAL_H
#include "../ai_internal.h"
#include "../../ops.h"

#define DUPE_WAKE_MS 120               /* 重复文件清理的任务多久叫醒界面看一眼（dupe_*.c）*/

long long afe_rename_now_ms(void);
afe_job *afe_rename_run(afe_app *a, afe_job_work work, afe_job_done done, void *user, const char *title);
void afe_rename_worker_finished(void);

/* 重复文件清理按职责分在 dupe*.c 四个文件里，下面是它们之间的接力。对外仍然只有
 * ai_internal.h 里那几个 afe_ai_dupe_* 函数 */
int  dupe_count_selected(const afe_ai_dupe *d);
void dupe_scan_caveat(const afe_ai_dupe *d, char *out, size_t cap);
bool dupe_scan_start(afe_app *a, afe_ai_dupe *d);
bool dupe_advise_start(afe_app *a, afe_ai_dupe *d);
#endif
