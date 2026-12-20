/*
 * ai_stub.c —— 不带 AI 的构建（cmake -DAFE_ENABLE_AI=OFF）里，ai.h 的那几个入口
 *
 * 什么也不做，afe_app.ai 一直是 NULL。程序别的地方不用管有没有带 AI，照常调。
 * 这里不碰任何设置，也不发任何请求
 */
#include "ai.h"
#include "../app.h"

void afe_ai_init(afe_app *a) { a->ai = NULL; }
void afe_ai_release(afe_app *a) { a->ai = NULL; }
void afe_ai_frame(cui_ctx *ui, afe_app *a) {}
void afe_ai_toolbar(cui_ctx *ui, afe_app *a) {}
void afe_ai_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item) {}
void afe_ai_organize_begin(afe_app *a, afe_pane *p) {}
void afe_ai_dupe_begin(afe_app *a, afe_pane *p) {}
void afe_ai_dupe_dismiss(afe_app *a) {}
void afe_ai_filter_toolbar(cui_ctx *ui, afe_app *a, afe_pane *p) {}
bool afe_ai_ready(const afe_app *a) { return false; }
void afe_ai_settings(cui_ctx *ui, afe_app *a) {}
void afe_ai_settings_open(afe_app *a) {}
void afe_ai_menus_settings(cui_ctx *ui, afe_app *a) {}
void afe_skills_refresh(afe_app *a, bool manual) { (void)a; (void)manual; }
cui_rect afe_ai_button_rect(const afe_app *a) { cui_rect r = { 0, 0, 0, 0 }; return r; }
cui_rect afe_ai_filter_button_rect(const afe_app *a) { cui_rect r = { 0, 0, 0, 0 }; return r; }
bool afe_ai_filter_open(const afe_app *a) { return false; }
bool afe_ai_busy(const afe_app *a) { return false; }
void afe_ai_dump(const afe_app *a) {}
