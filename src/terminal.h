#ifndef AFE_TERMINAL_H
#define AFE_TERMINAL_H

#include "base.h"

typedef struct {
    unsigned found;              /* terminal.c 的检测结果的位图，每一位对应 afe_terminals 的一项 */
    bool scanning;               /* 后台线程正在检测装了哪些终端 */
} afe_terminal_state;

/* ------------------------------------------------------------------ */
/* terminal.c —— "在终端中打开"用哪个终端                               */
/* ------------------------------------------------------------------ */
typedef struct afe_terminal_app { const char *label, *bundle, *command; } afe_terminal_app;
/* 认得的终端。命令里的 -b 是 bundle id：应用改名、挪了地方都不受影响。
 * 多数终端把文件夹直接交给它就行；kitty 这些不认"打开这个文件夹"，要用自己的选项
 * 指定工作目录，而 --args 后面的参数只在启动新实例时才传得进去，所以要带 -n。
 * 最多 32 项（检测结果按位存） */
extern const afe_terminal_app afe_terminals[];
extern const int afe_terminal_count;
int  afe_terminal_preset_of(const char *command);   /* 是哪个终端的默认命令；自定义返回 -1 */
/* "在终端中打开"实际用的命令：设置里的那一行，没设过就是系统自带的终端 */
const char *afe_terminal_command(const afe_app *a);
/* 在后台线程上查一遍表里的终端装了哪些，结果写进 a->terminal.found（不改设置）*/
void afe_terminal_scan(afe_app *a);
/* 命令有没有问题（是空的、引号没成对、拆出来放不下）：有问题时 err 里写原因，返回 false */
bool afe_command_check(const char *command, char *err, size_t errcap);
/* 执行一条外部命令：{path} 换成 path，拆成参数表后直接启动，不经 shell，所以路径里有
 * 空格、引号、$ 都只是路径的一部分。在后台任务里跑，等它退出并收掉它的进程（不留僵尸
 * 进程），退出码不是 0 就把它的输出拿到提示条里说。what 说明这是在做什么（"打开终端"），
 * hint 是那种失败时附在后面的一句（"可以在设置里换一个"）。
 * success_msg 为 true 时成功也说一声（设置里的"试一下"），平时成功不出声。
 * 过了几秒还没退出的命令（直接跑在前台的程序）当作成功，不再等它 */
void afe_launch_command(afe_app *a, const char *command, const char *path,
                        const char *what, const char *hint, bool success_msg);
/* 同上，用的是设置里选定的终端。path 是文件夹时就在它里面开，是文件时在它所在的文件夹里开 */
void afe_terminal_open(afe_app *a, const char *path);
/* 同 afe_launch_command，只是直接给参数表（不经 shell，也没有 {path}）：一条命令要带好几个路径时用它 */
void afe_launch_argv(afe_app *a, const char *const *argv, int argc, const char *what,
                     const char *hint, bool success_msg);
void afe_open_releases(afe_app *a);

#endif /* AFE_TERMINAL_H */
