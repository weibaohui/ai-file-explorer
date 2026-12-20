#ifndef AFE_STATUS_H
#define AFE_STATUS_H

#include "base.h"
#include "diagnostics.h"
#include <cui/cui.h>

typedef struct {
    bool show_perf;                 /* 状态栏右下角显示内存占用量（⌘I 切换）。键名和字段名是早先"性能信息"时候留下的 */
    /* 性能统计（main.c 写入） */
    double frame_ms_avg, frame_ms_max;
    double frame_ms_max_steady;      /* 启动头几帧之后的峰值：日常使用时最慢的一帧 */
    uint64_t frames;

    /* 运行状态（ui_status.c）：状态栏右下角的内存占用量，和点开以后的「运行状态」小窗 */
    bool open;                /* 小窗开着。CUI 那边按 Esc、点了别处把它收起来，下一帧跟着改回去 */
    int64_t mem_bytes;               /* 这个进程现在占的内存（字节）；0 是还没问过，-1 是问不到 */
    double mem_sampled_at;           /* 上一次问系统是什么时候（秒，cui_time） */
    bool pill_hot, pill_pressed;   /* 上一帧鼠标在不在那个胶囊上、按没按下（画胶囊的底色用）*/

    /* 本程序自己的 CPU 占用（res.c 写）：「运行状态」小窗开着的时候才量 */
    bool res_started;         /* 这次打开小窗以后，CPU 的取样窗口起过算了没有（ui_status.c 用）*/
    float self_cpu;                  /* 最近一个整秒的平均 CPU 占用（%）；-1 是还没量出来 */
    double res_t0;                   /* 这个取样窗口从哪一刻开始（秒，cui_time）；0 还没开始 */
    double res_fade_until;           /* 小窗刚打开、界面还在为它淡入出帧的这一段到哪一刻为止；0 没有 */
    uint64_t res_cpu_ns;             /* 那一刻累计用掉的处理器时间（纳秒）*/
} afe_status_state;

void afe_set_show_perf(afe_app *a, bool on);     /* 状态栏右下角的内存占用量：改了就存盘 */
int64_t afe_memory_footprint(void);
void afe_res_restart(afe_app *a, double now, bool after_fade);   /* CPU 占用重新量一个整秒，读数先清掉。after_fade：小窗刚打开，
                                                                 * 等它淡入完了再起算（res.c）*/
void afe_res_sample(afe_app *a, double now);     /* now 是此刻（秒，cui_time）。窗口还没开始就记下起点，满了一个整秒才真问系统 */
afe_resource_sample afe_res_total(void);
void afe_res_set_baseline(afe_resource_sample sample);
void afe_res_set_total(afe_resource_sample sample);
float afe_res_wait(const afe_app *a, double now);   /* 离 CPU 的读数出来还要等几秒；已经有了（或者没在量）是 0 */

void afe_ui_status_bar(cui_ctx *ui, afe_app *a);
void afe_ui_status(cui_ctx *ui, afe_app *a);          /* ui_status.c：状态栏右下角的内存占用量，和点开以后的「运行状态」小窗。
                                                       * 由 afe_ui_status_bar 在状态栏里、靠右的那一头调用 */

#endif /* AFE_STATUS_H */
