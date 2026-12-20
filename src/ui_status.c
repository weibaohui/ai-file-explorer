/*
 * ui_status.c —— 状态栏右下角的内存占用量，和点开以后的「运行状态」小窗
 *
 * 状态栏上的内存读数：这个进程现在占了多少内存，装在一个小胶囊里。点它弹出「运行状态」：内存占用、
 * 本程序自己的 CPU 占用、读盘耗时、帧耗时、当前文件夹所在磁盘的可用空间都在里面（原来这几个数摊在状态栏上）。
 *
 * 内存取的是 phys_footprint，同「活动监视器」里"内存"那一栏的数。问系统是一次系统调用，不贵，
 * 可也不在每一帧里问（帧耗时是要量的，别让它掺进来）：最多两秒问一次，小窗刚点开的时候现问一次。
 * 界面睡着的时候不问，也不会为了刷新它把界面叫醒——没有输入、没有后台任务的时候，这些数本来就不会变。
 *
 * CPU 占用只在小窗开着的时候量（res.c）。刚打开的头半秒界面本来就在为它淡入出帧，那一段不算；
 * 从那以后量一个整秒才有数，读数出来之前界面为它多醒一帧（每次打开最多这一帧）。这是小窗唯一一处
 * 为了取数把界面叫醒——CPU 这个数恰恰是用来看「闲着的时候费不费 CPU」的，不量一下就没有。
 *
 * 小窗用的是 CUI 的弹出层：按 Esc、点别处，CUI 自己会收起来，这里跟着把 a->status.open 改回去
 * （同 ui_favorites.c 的级联菜单）。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <stdio.h>
#include <string.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#endif

#define STATUS_POPOVER   "runstatus"
#define STATUS_PILL      "mempill"
#define MEM_SAMPLE_EVERY 2.0                     /* 秒：两次问系统之间至少隔这么久 */
#define PILL_H           22.0f                   /* 同状态栏里别的项目一样高 */
#define PILL_PAD         8.0f                     /* 胶囊两头留的空 */
#define PILL_ICON        12.0f
#define PILL_GAP         5.0f

/* 这个进程现在占多少内存（字节）。问不到返回 -1 */
static int64_t memory_footprint(void) {
#if defined(__APPLE__)
    struct task_vm_info info;                  /* task_vm_info_t 是指向它的指针类型 */
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return -1;
    return (int64_t)info.phys_footprint;
#else
    return -1;
#endif
}

int64_t afe_memory_footprint(void) {
    int64_t bytes = memory_footprint();
    afe_diag_memory(bytes);
    return bytes;
}

/* 该问了才问（force：不管上一次是什么时候问的）。mem_bytes 是 0 说明还一次都没问过 */
static void sample_memory(cui_ctx *ui, afe_app *a, bool force) {
    double now = cui_time(ui);
    if (!force && a->status.mem_bytes != 0 && now - a->status.mem_sampled_at < MEM_SAMPLE_EVERY) return;
    a->status.mem_bytes = memory_footprint();
    afe_diag_memory(a->status.mem_bytes);
    a->status.mem_sampled_at = now;
}

static void memory_text(const afe_app *a, char *out, size_t cap) {
    if (a->status.mem_bytes > 0) afe_fmt_size((uint64_t)a->status.mem_bytes, out, cap);
    else snprintf(out, cap, "—");
}

static float pill_text_size(cui_ctx *ui) {
    const cui_theme *t = cui_theme_get(ui);
    return t->text_sm * t->font_scale;           /* 同状态栏里别的项目的字 */
}

/* 画图回调是 CUI 在这一帧后面才调的：文字要拷进来，不能存指针（指着的内存在那之前就没了） */
typedef struct { char text[32]; bool hot, pressed, focused; } pill_paint;

/* 胶囊本身：底色、图标、那个数。不用 cui_status_bar_item：它按文字给项目起编号，这个数一变
 * 就成了另一个项目（鼠标停在上面的高亮会闪一下，小窗也就找不着锚点了）；所以自己画，编号固定。
 * 鼠标停在上面、按下去的时候底色深一点；键盘的焦点在它上面时外面一圈描边 */
static void paint_pill(cui_ctx *ui, cui_rect r, void *user) {
    const pill_paint *d = user;
    cui_color fg = cui_color_of(ui, d->hot ? CUI_COLOR_FOREGROUND : CUI_COLOR_TEXT_SECONDARY);
    cui_color rest = cui_color_of(ui, CUI_COLOR_SURFACE_MUTED);
    cui_color bg = d->pressed ? cui_mix(rest, cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.16f)
                  : d->hot     ? cui_mix(rest, cui_color_of(ui, CUI_COLOR_FOREGROUND), 0.08f)
                               : rest;
    cui_draw_rect(ui, r, CUI_CORNERS(r.h * 0.5f), bg);
    if (d->focused) {
        cui_draw_rect_border(ui, (cui_rect){ r.x + 0.5f, r.y + 0.5f, r.w - 1.0f, r.h - 1.0f }, CUI_CORNERS(r.h * 0.5f),
                             cui_alpha(bg, 0.0f), cui_color_of(ui, CUI_COLOR_ACCENT), 1.5f);
    }
    cui_draw_icon(ui, CUI_ICON_LAYERS, (cui_rect){ r.x + PILL_PAD, r.y, PILL_ICON, r.h }, PILL_ICON, fg);
    float size = pill_text_size(ui);
    cui_draw_text(ui, CUI_FONT_BODY, size,
                  (cui_vec2){ r.x + PILL_PAD + PILL_ICON + PILL_GAP, r.y + (r.h - size) * 0.5f },
                  fg, d->text, (int)strlen(d->text));
}

/* 小窗里的一行：名字在左，数在右（等宽字体，上下对得齐） */
static void status_row(cui_ctx *ui, const char *label, const char *value) {
    cui_row(ui, .width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_CENTER) {
        cui_text(ui, label, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        cui_spacer(ui);
        cui_text(ui, value, .size = 12, .font = CUI_FONT_MONO, .tabular = true);
    }
}

/* 画在状态栏里、靠右的那一头（afe_ui_status_bar 调）。show_perf 关着就只管把小窗收起来 */
void afe_ui_status(cui_ctx *ui, afe_app *a) {
    afe_pane *p = afe_active(a);
    if (a->test.enabled) a->test.status_pill = (cui_rect){ 0, 0, 0, 0 };

    if (a->status.show_perf) {
        char mem[64];
        sample_memory(ui, a, false);
        memory_text(a, mem, sizeof mem);
        float size = pill_text_size(ui);
        cui_text_metrics tm = cui_measure_text(ui, CUI_FONT_BODY, size, mem, (int)strlen(mem));
        pill_paint d = { "", a->status.pill_hot, a->status.pill_pressed,
                         cui_focus_visible(ui, cui_make_id(ui, STATUS_PILL)) };
        snprintf(d.text, sizeof d.text, "%s", mem);
        /* focusable：Tab 能走到它上面，回车或空格点它。鼠标在不在上面、按没按下是上一帧的：
         * 画的时候要知道，CUI 画完才告诉你这一帧的 */
        cui_canvas_result r = cui_canvas_ex(ui, STATUS_PILL,
                                            CUI_PX(PILL_PAD + PILL_ICON + PILL_GAP + tm.width + PILL_PAD), CUI_PX(PILL_H),
                                            paint_pill, &d, sizeof d, &(cui_canvas_opts){ .focusable = true });
        a->status.pill_hot = r.hovered;
        a->status.pill_pressed = r.pressed;
        if (r.hovered) cui_set_cursor(ui, CUI_CURSOR_HAND);
        /* 小窗开着的时候不弹提示：鼠标还停在胶囊上，提示会盖住小窗的下半截 */
        if (!a->status.open) cui_tooltip(ui, "内存占用：点开看运行状态");
        if (r.clicked) {
            a->status.open = !a->status.open;
            sample_memory(ui, a, true);           /* 刚点开：现问一次，小窗里的数是此刻的 */
        }
        if (a->test.enabled) a->test.status_pill = cui_get_rect(ui, cui_last_id(ui));
    } else {
        a->status.open = false;                   /* 数都不显示了，小窗也收起来 */
        a->status.pill_hot = a->status.pill_pressed = false;
    }

    /* 小窗的开和关都跟着 a->status.open（自测也是改它） */
    bool open = cui_popover_is_open(ui, STATUS_POPOVER);
    if (a->status.open && !open) cui_popover_open(ui, STATUS_POPOVER);
    if (!a->status.open && open) cui_popover_close(ui, STATUS_POPOVER);

    /* 小窗开着才量 CPU 占用（res.c）。刚打开（点的、还是自测直接改 status.open 都算）的时候重新起算，等它淡入完了
     * 再量一个整秒；读数出来之前隔这么久补一帧来取 */
    if (a->status.open) {
        double now = cui_time(ui);
        if (!a->status.res_started) afe_res_restart(a, now, true);
        a->status.res_started = true;
        afe_res_sample(a, now);
        float wait = afe_res_wait(a, now);
        if (wait > 0.0f) cui_request_wakeup(ui, wait);
    }

    /* 刚打开和正在收起的那几帧弹出层是有的、还没画满：照常把内容画出来，淡入淡出才连得上 */
    cui_popover(ui, STATUS_POPOVER, .placement = CUI_PLACE_TOP_END, .width = 280, .pad = 14, .gap = 10) {
        cui_row(ui, .width = CUI_FILL, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, "运行状态", .size = 13, .font = CUI_FONT_MEDIUM);
            cui_spacer(ui);
            if (cui_icon_button(ui, CUI_ICON_X, .size = CUI_SIZE_SM, .tooltip = "关掉")) a->status.open = false;
        }

        char v[96];
        memory_text(a, v, sizeof v);
        cui_metric(ui, "内存占用", v, .icon = CUI_ICON_LAYERS);

        /* CPU 是点开以后量的一个整秒的平均，100% 算占满一个核；没量出来之前是「—」 */
        if (a->status.self_cpu < 0.0f) snprintf(v, sizeof v, "—");
        else snprintf(v, sizeof v, "%.1f%%", a->status.self_cpu);
        status_row(ui, "CPU 占用", v);


        snprintf(v, sizeof v, "%.1f ms", p->dir.load_ms);
        status_row(ui, "读盘耗时", v);
        snprintf(v, sizeof v, "%.2f ms（最慢 %.2f ms）", a->status.frame_ms_avg, a->status.frame_ms_max);
        status_row(ui, "帧耗时", v);
        if (p->dir.have_space) {
            afe_fmt_size(p->dir.free_bytes, v, sizeof v);
            status_row(ui, "可用空间", v);
        }
    }

    /* 画着的时候 CUI 把它收起来了（按了 Esc、点了别处，或者点了右上角的 ×）：跟着改回去。
     * 下一帧起上面就不会再去打开它。收起来了，下次再开的时候 CPU 占用要重新起算 */
    if (a->status.open && !cui_popover_is_open(ui, STATUS_POPOVER)) a->status.open = false;
    if (!a->status.open) a->status.res_started = false;
}
