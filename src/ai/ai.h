/*
 * ai.h —— AI 文件管理对外的那几个入口
 *
 * 给 state.c、ui_shell.c、views/file_area.c、ui_settings.c、tests/scenarios/ 用。应用这边只认一个不透明的 afe_ai
 * （afe_app.ai）：任务、方案、设置里正在编辑的内容都在它里面，具体的类型见 ai_internal.h，
 * 实现见同目录的各个文件和 ui/ 子目录。
 *
 * 模型只提方案，能不能改由程序说了算：模型那边回来的只是一串「哪个文件（编号）改成什么名字」，
 * 真实的路径、文件的身份、能动的范围都由程序自己拿着，改盘上的东西永远在用户点了确认以后，
 * 由程序逐项核对着做（见 rename/execute.c）。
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
/* 空白处右键菜单里的「AI 整理此文件夹…」：整个文件夹的归组方案（建目录 + 挪位置），不改名字 */
void afe_ai_organize_begin(afe_app *a, afe_pane *p);
/* 空白处右键菜单里的「查找重复文件…」：本地扫描找完全重复（不用模型也能用），面板里确认后清走 */
void afe_ai_dupe_begin(afe_app *a, afe_pane *p);
/* 搜索框旁边的 ✦ 按钮和它的弹层：一句话 → AI 翻译成筛选条件 → 本地 afe_set_filter 生效 */
void afe_ai_filter_toolbar(cui_ctx *ui, afe_app *a, afe_pane *p);
/* AI 功能现在能不能用（开关、地址、模型、密钥都齐了）：菜单灰不灰用它 */
bool afe_ai_ready(const afe_app *a);

/* 设置框里的「AI」那一栏；设置框刚打开的时候调一次 afe_ai_settings_open，把存着的值抄进输入框 */
void afe_ai_settings(cui_ctx *ui, afe_app *a);
void afe_ai_settings_open(afe_app *a);
/* 标题栏里 AI 按钮上一帧的矩形（没画出来高为 0）：afe_title_blank 判断哪一块不是空白处要用 */
cui_rect afe_ai_button_rect(const afe_app *a);
/* 同上，搜索框旁边「AI 筛选」按钮的矩形，和它的弹层开没开（开着时标题栏那一行哪儿都不拖）*/
cui_rect afe_ai_filter_button_rect(const afe_app *a);
bool afe_ai_filter_open(const afe_app *a);
/* 设置框「AI 菜单」那一栏：列出识别到的技能包，开关、打开目录、重新扫描 */
void afe_ai_menus_settings(cui_ctx *ui, afe_app *a);

/* 技能扩展目录重新扫描；更新完 zip 后从应用层调用 */
void afe_skills_refresh(afe_app *a, bool manual);

/* 扩展更新用的 GET 入口：应用层只认 ai.h，不直接进 client */
bool afe_ext_http_latest(const char *url, const volatile int *cancel, char *json, size_t cap,
                         size_t *len, char *error, size_t error_cap, int *status);
bool afe_ext_http_download(const char *url, const volatile int *cancel, const char *path,
                           size_t max_bytes, char *error, size_t error_cap);

bool afe_ai_busy(const afe_app *a);                   /* 有任务正在改盘上的文件：这时候不能走、不能再开一个 */
void afe_ai_dump(const afe_app *a);                   /* 自测的转储：SET ai… 和 AIOP 行 */

#endif /* AFE_AI_H */
