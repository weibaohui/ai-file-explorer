/*
 * res.c —— 「运行状态」小窗里，本程序自己的 CPU 占用
 *
 * CPU 占用没有现成的数可以问系统要，是自己算的：「两次取样之间用掉的处理器时间 ÷ 实际过去的时间」，
 * 所有线程加在一起。100% 是占满一个核，几个线程一起忙会超过 100%（活动监视器也是这么算的）。
 * 处理器时间用 getrusage：proc_pid_rusage 也报，可是在 Apple 芯片上不准（2026-12 在 macOS 26 上量过：
 * 空转 300 毫秒，V0 到 V6 都只报 5 毫秒上下；getrusage 报 231 毫秒，和进程的 CPU 时钟对得上）。
 *
 * 只在小窗开着的时候量（ui_status.c 调），别的时候一次系统调用都不发。要量满一个整秒（RES_WINDOW_S）才有数：
 * 小窗刚打开那一下重新起算，读数出来之前界面为它多醒一帧来取（afe_res_wait，每次打开最多这一帧）；
 * 之后画面本来就要画的时候，离上一个窗口满了这么久才再量一次。界面睡着的时候不量，也不会为了它把界面叫醒。
 *
 * 小窗刚打开的头半秒（RES_FADE_S）界面本来就在为它淡入出帧，这一段不算：取样窗口的起点跟着最后一帧走。
 * 不然量到的头一个数是「打开小窗」自己的开销（实测 5% 上下），而这个数是用来看闲着的时候费不费 CPU 的。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "monotonic.h"

#include <sys/resource.h>

#define RES_WINDOW_S 1.0             /* 量一个整秒 */
#define RES_FADE_S    0.5            /* 小窗刚打开这么久以内是在淡入，不算进取样窗口 */

/* 到此刻为止，所有线程一共用掉的处理器时间（纳秒）。基准诊断用它扣除启动前开销。 */
static uint64_t cpu_time_ns(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return ((uint64_t)ru.ru_utime.tv_sec + (uint64_t)ru.ru_stime.tv_sec) * 1000000000ull +
           ((uint64_t)ru.ru_utime.tv_usec + (uint64_t)ru.ru_stime.tv_usec) * 1000ull;
}

static afe_resource_sample resource_sample(void) {
    struct rusage ru;
    afe_resource_sample sample = {0};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return sample;
    sample.valid = true;
    sample.user_cpu_ns = (uint64_t)ru.ru_utime.tv_sec * 1000000000ull +
                         (uint64_t)ru.ru_utime.tv_usec * 1000ull;
    sample.system_cpu_ns = (uint64_t)ru.ru_stime.tv_sec * 1000000000ull +
                           (uint64_t)ru.ru_stime.tv_usec * 1000ull;
    return sample;
}

afe_resource_sample afe_res_total(void) { return resource_sample(); }

void afe_res_set_baseline(afe_resource_sample sample) {
    afe_diag_resource_baseline(sample);
}

void afe_res_set_total(afe_resource_sample sample) {
    afe_diag_resource_total(sample);
}

void afe_res_restart(afe_app *a, double now, bool after_fade) {
    a->status.res_t0 = 0.0;
    a->status.res_fade_until = after_fade ? now + RES_FADE_S : 0.0;
    a->status.self_cpu = -1.0f;
}

void afe_res_sample(afe_app *a, double now) {
    if (a->status.res_fade_until > 0.0 && now < a->status.res_fade_until) {
        /* 小窗还在淡入：只把起点挪到这一帧（淡入的那些帧本来就要画，这里多问的一次系统调用只在这半秒里有）*/
        a->status.res_cpu_ns = cpu_time_ns();
        a->status.res_t0 = now;
        return;
    }
    if (a->status.res_t0 > 0.0 && now - a->status.res_t0 < RES_WINDOW_S) return;   /* 还没满一个整秒：不问系统 */
    uint64_t cpu = cpu_time_ns();
    if (a->status.res_t0 > 0.0 && now > a->status.res_t0)
        a->status.self_cpu = (float)((double)(cpu - a->status.res_cpu_ns) / 1000000000.0 / (now - a->status.res_t0) * 100.0);
    a->status.res_cpu_ns = cpu;
    a->status.res_t0 = now;
}

float afe_res_wait(const afe_app *a, double now) {
    if (a->status.res_t0 <= 0.0 || a->status.self_cpu >= 0.0f) return 0.0f;         /* 没在量，或者读数已经有了 */
    float wait = (float)(a->status.res_t0 + RES_WINDOW_S - now);
    return wait > 0.0f ? wait : 0.0f;
}
