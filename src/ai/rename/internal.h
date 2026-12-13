#ifndef AFE_RENAME_INTERNAL_H
#define AFE_RENAME_INTERNAL_H
#include "../ai_internal.h"

long long afe_rename_now_ms(void);
afe_job *afe_rename_run(afe_app *a, afe_job_work work, afe_job_done done, void *user, const char *title);
void afe_rename_worker_finished(void);
#endif
