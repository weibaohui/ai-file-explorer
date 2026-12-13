/* 自测执行时序。常规启动时场景为 NULL。 */
#ifndef AFE_SELFTEST_H
#define AFE_SELFTEST_H
#include "afe.h"

void afe_selftest_step(cui_ctx *ui, afe_app *a, const char *scenario, uint64_t frame);
void afe_selftest_finish(afe_app *a, const char *scenario);
#endif
