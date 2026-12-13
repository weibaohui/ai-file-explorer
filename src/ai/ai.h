/*
 * ai.h —— AI 文件管理对外的那几个入口
 *
 * 给 state.c、ui_shell.c、views/file_area.c、ui_settings.c、tests/selftest.c 用。应用这边只认一个不透明的 afe_ai
 * （afe_app.ai）：任务、方案、设置里正在编辑的内容都在它里面，具体的类型见 ai_internal.h，
 * 实现见同目录的各个文件和 ui/ 子目录。
 *
 * 模型只提方案，能不能改由程序说了算：模型那边回来的只是一串「哪个文件（编号）改成什么名字」，
 * 真实的路径、文件的身份、能动的范围都由程序自己拿着，改盘上的东西永远在用户点了确认以后，
 * 由程序逐项核对着做（见 ai_task.c）。
 *
 * 不带 AI 的构建（cmake -DAFE_ENABLE_AI=OFF）里 afe_app.ai 一直是 NULL，这里的函数都是
 * ai_stub.c 里的空实现，调用的地方不用管有没有带 AI。
 */
#ifndef AFE_AI_H
#define AFE_AI_H

#include "../nav.h"
#include <cui/cui.h>

void afe_ai_init(afe_app *a);                         /* 启动：建 a->ai */
void afe_ai_release(afe_app *a);                      /* 退出：正在跑的后台任务叫停 */

/* 每帧一次，在根布局那一行的最后调：面板开着就在最右边画它（没开着什么都不画，布局同没带 AI 时一样）*/
void afe_ai_frame(cui_ctx *ui, afe_app *a);
/* 标题栏里的 AI 按钮：打开、收起面板 */
void afe_ai_toolbar(cui_ctx *ui, afe_app *a);
/* 行的右键菜单里的「AI 智能操作 ›」和它的级联菜单。在 afe_ui_item_menu 里调 */
void afe_ai_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item);

/* 设置框里的「AI」那一栏；设置框刚打开的时候调一次 afe_ai_settings_open，把存着的值抄进输入框 */
void afe_ai_settings(cui_ctx *ui, afe_app *a);
void afe_ai_settings_open(afe_app *a);
/* 设置框马上要打开了：切到左边的「AI」那一栏（以前是滚到最后）*/
void afe_ai_settings_scroll_to(afe_app *a);
/* 标题栏里 AI 按钮上一帧的矩形（没画出来高为 0）：afe_title_blank 判断哪一块不是空白处要用 */
cui_rect afe_ai_button_rect(const afe_app *a);
/* 设置框刚画出来的时候调：从右键菜单的「AI 设置…」进来的话，切到「AI」那一栏 */
void afe_ai_settings_reveal(cui_ctx *ui, afe_app *a);
/* 设置框「AI 菜单」那一栏：列出识别到的技能包，开关、打开目录、重新扫描 */
void afe_ai_menus_settings(cui_ctx *ui, afe_app *a);

bool afe_ai_busy(const afe_app *a);                   /* 有任务正在改盘上的文件：这时候不能走、不能再开一个 */
void afe_ai_dump(const afe_app *a);                   /* 自测的转储：SET ai… 和 AIOP 行 */

#endif /* AFE_AI_H */
