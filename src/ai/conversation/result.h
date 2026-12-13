#ifndef AFE_AI_RESULT_H
#define AFE_AI_RESULT_H
#include "../ai_internal.h"

/* text 交给对话，即使分配失败也由被调用方释放。 */
bool afe_result_push(afe_ai_result *res, bool mine, char *text, const char *model);
void afe_result_archive(afe_app *a, afe_ai_result *res);
#endif
