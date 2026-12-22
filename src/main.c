/*
 * main.c —— 入口：参数、字体、主循环、性能统计、自测注入
 *
 * 主循环不设 continuous：没有输入、没有动画时 CUI 的事件循环直接睡眠，
 * 进程不产生帧，也就不占 CPU。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "afe.h"
#include "selftest.h"
#include "monotonic.h"
#include <limits.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>                  /* _NSGetExecutablePath：找 .app 里的字体用 */
#endif

/* ------------------------------------------------------------------ */
/* 字体：给四个字体角色都挂上 CJK fallback，否则中文是豆腐块             */
/* ------------------------------------------------------------------ */

static void load_cjk_font(cui_ctx *ui) {
    const char *env = getenv("AFE_FONT");
    /* 从 .app 里双击启动时工作目录不是仓库根，相对路径的 fonts/ 找不到；
       按"可执行文件自己的位置"算出 Contents/Resources/fonts 里的那份 */
    char bundle_path[PATH_MAX];
    const char *bundle_font = NULL;
#if defined(__APPLE__)
    uint32_t len = sizeof bundle_path;
    if (_NSGetExecutablePath(bundle_path, &len) == 0) {
        char *slash = strrchr(bundle_path, '/');
        if (slash) {
            snprintf(slash, sizeof bundle_path - (size_t)(slash - bundle_path),
                     "/../Resources/fonts/NotoSansSC-Regular.otf");
            bundle_font = bundle_path;
        }
    }
#endif
    const char *candidates[] = {
        env,
        bundle_font,
        "fonts/NotoSansSC-Regular.otf",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
        "/Library/Fonts/Arial Unicode.ttf",
        NULL,
    };
    for (int i = 0; i < (int)(sizeof candidates / sizeof *candidates); i++) {
        const char *path = candidates[i];
        if (!path || !*path || access(path, R_OK) != 0) continue;
        cui_font f = cui_font_load_file(ui, path);
        if (f <= 0) continue;                      /* 失败返回 -1 */
        cui_font_add_fallback(ui, CUI_FONT_BODY, f);
        cui_font_add_fallback(ui, CUI_FONT_MEDIUM, f);
        cui_font_add_fallback(ui, CUI_FONT_DISPLAY, f);
        cui_font_add_fallback(ui, CUI_FONT_MONO, f);
        fprintf(stderr, "afe: 中文字体 = %s\n", path);
        return;
    }
    fprintf(stderr, "afe: 没找到可用的中文字体，中文会显示成方块。\n"
                    "     放一份 fonts/NotoSansSC-Regular.otf，或设 AFE_FONT 指向一个 TrueType 字体。\n");
}

/* ------------------------------------------------------------------ */
/* 性能统计                                                            */
/* ------------------------------------------------------------------ */

#define PERF_WINDOW 60

static void perf_push(afe_app *a, double ms) {
    static double win[PERF_WINDOW];
    static int n, pos;
    win[pos] = ms;
    pos = (pos + 1) % PERF_WINDOW;
    if (n < PERF_WINDOW) n++;
    double sum = 0, max = 0;
    for (int i = 0; i < n; i++) { sum += win[i]; if (win[i] > max) max = win[i]; }
    a->status.frame_ms_avg = sum / n;
    a->status.frame_ms_max = max;
    /* 头几帧要加载字体、预热缓存，不代表日常使用：稳定期里的峰值另外记一个 */
    if (a->status.frames >= 10 && ms > a->status.frame_ms_max_steady) a->status.frame_ms_max_steady = ms;
    a->status.frames++;
}

static void usage(const char *argv0) {
    printf("用法: %s [目录] [选项]\n"
           "  目录              启动时打开的文件夹（默认主目录）\n"
           "  --shot <png>      渲染若干帧后截图并退出（等价于 CUI_SCREENSHOT）\n"
           "  --hidden          不显示窗口（配合 --shot 做离屏自检）\n"
           "  --help            显示这段说明\n"
           "环境变量:\n"
           "  AFE_FONT          中文字体路径（TrueType；CFF 的 .ttc 读不了）\n"
           "  AFE_SELFTEST      自测场景名，配合 --shot 使用\n"
           "  AFE_SELFTEST_ARG  自测用的第二个文件夹（粘贴、移动的目标）\n"
           "  AFE_TEST_SIZE     自测用的窗口大小，比如 760x480（看小窗口里的排布）\n"
           "  AFE_BOOKMARKS_FILE  收藏夹的存盘位置（默认在 ~/.FileExplorer/）\n"
           "  AFE_SETTINGS_FILE  设置的存盘位置（和收藏夹在同一个文件夹里，叫 settings.conf）\n"
           "  AFE_PALETTE_FILE   自定义配色的存盘位置（默认 theme-colors.conf）\n"
           "  AFE_SESSION_FILE   上次开着的标签页的存盘位置（同一个文件夹里，叫 session.txt）\n"
           "  AFE_USAGE_DIR      闲时占用索引的目录（默认在 ~/.FileExplorer/usage/）\n"
           "  AFE_USAGE_LIST     重点监控对象列表的存盘位置（默认 usage.txt）\n"
           "  AFE_THUMB_CACHE_DIR  缩略图磁盘缓存目录（默认在系统缓存目录下）\n"
           "  AFE_THUMB_WORKERS    缩略图解码并发数（1 或 2；默认接电 2、电池 1）\n"
           "  CUI_SCREENSHOT_FRAMES  截图前渲染多少帧（默认 90）\n"
           "  AFE_THEME=light|dark 截图时固定成深色或浅色主题（平时按设置里「外观」选的，没设置过就跟着系统）\n",
           argv0);
}

int main(int argc, char **argv) {
    const double startup_t0 = afe_now_ms();
    const afe_resource_sample startup_cpu = afe_res_total();
    afe_res_set_baseline(startup_cpu);
    const char *start = NULL;
    const char *shot = NULL;
    bool hidden = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) { usage(argv[0]); return 0; }
        else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot = argv[++i];
        else if (!strcmp(argv[i], "--hidden")) hidden = true;
        else if (argv[i][0] == '-') { fprintf(stderr, "未知选项: %s\n", argv[i]); usage(argv[0]); return 2; }
        else start = argv[i];
    }
    if (shot)
        setenv("CUI_SCREENSHOT", shot, 1);
    if (getenv("AFE_HIDDEN")) hidden = true;

    /* 截图、自测模式只给自动化用：没指定存盘位置的收藏、设置、标签页和配色指到写不了的地方，
     * 免得哪个场景忘了把环境变量指到沙盒，就把测试数据写进用户真的文件 */
    const char *screenshot = getenv("CUI_SCREENSHOT");
    bool migration_selftest = getenv("AFE_SELFTEST") && getenv("AFE_MIGRATION_SELFTEST") != NULL;
    if ((shot || (screenshot && *screenshot) || getenv("AFE_SELFTEST")) && !migration_selftest) {
        static const char *const files[] = {"AFE_BOOKMARKS_FILE", "AFE_SETTINGS_FILE", "AFE_SESSION_FILE", "AFE_PALETTE_FILE",
                                            "AFE_USAGE_LIST", "AFE_USAGE_DIR", "AFE_USAGE_ROOT",
                                            "AFE_THUMB_CACHE_DIR"};
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
            if (!getenv(files[i]) || !*getenv(files[i])) setenv(files[i], "/dev/null/afe-selftest", 1);
        const char *palette_file = getenv("AFE_PALETTE_FILE");
        if (!palette_file || !*palette_file) setenv("AFE_PALETTE_FILE", "/dev/null/afe-selftest", 1);
    }
    if (getenv("AFE_SELFTEST") && !migration_selftest) {
        static const char *const files[] = {"AFE_PALETTE_FILE", "AFE_USAGE_LIST", "AFE_USAGE_DIR",
                                            "AFE_USAGE_ROOT", "AFE_THUMB_CACHE_DIR"};
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
            if (!getenv(files[i]) || !*getenv(files[i])) setenv(files[i], "/dev/null/afe-selftest", 1);
        const char *palette_file = getenv("AFE_PALETTE_FILE");
        if (!palette_file || !*palette_file) setenv("AFE_PALETTE_FILE", "/dev/null/afe-selftest", 1);
    }

    static afe_app app;
    afe_app_init(&app, start);

    /* 自测用：AFE_TEST_SIZE=760x480 把窗口画成别的大小，看小窗口里的排布 */
    int win_w = 1280, win_h = 800;
    bool test_window = hidden || shot || getenv("AFE_SELFTEST");
    if (!test_window && screenshot && *screenshot) test_window = true;
    int test_min_width = test_window ? 720 : 760;
    {
        const char *size = getenv("AFE_TEST_SIZE");
        int w, h;
        if (size && sscanf(size, "%dx%d", &w, &h) == 2 && w >= test_min_width && h >= 480) {
            win_w = w; win_h = h;
        }
    }
    /* 一开窗就是设置里选的外观：明暗和主题色在建窗口的时候就交给 CUI（建好再换，CUI 会放一段从旧到新的过渡）。
     * 自测、截图用的 AFE_THEME=light|dark 比设置优先 */
    bool follow_system;
    cui_theme_mode theme = afe_theme_startup(&app, &follow_system);
    cui_app *ca = cui_app_create(&(cui_app_desc){
        .title = "FileExplorer",
        .width = win_w, .height = win_h,
        .min_width = test_min_width, .min_height = 480,
        .theme = theme, .accent = afe_theme_accent(&app),
        .follow_system_theme = follow_system,
        .hidden = hidden,
    });
    if (!ca) { fprintf(stderr, "afe: 无法创建窗口\n"); afe_app_free(&app); return 1; }
    app.ca = ca;

    /* 菜单在屏幕顶部的系统菜单栏里（menu.c 描述内容，native_mac.m 建出来）；窗口没有标题栏也归 native_mac.m */
    afe_menu_attach(&app);
    app.menu.native = afe_native_init(ca, &app);
    /* 输入法的候选窗、系统菜单栏里的菜单是 macOS 按应用自己的外观画的：界面的明暗换了，它们也得跟着换。
     * 要排在 afe_native_init 后面——它记下了窗口 */
    afe_native_appearance(follow_system, theme == CUI_THEME_DARK);
    /* 常驻状态栏：右上角一个文件夹图标，关窗口只是收起来；窗口开着时还是普通应用（屏幕顶上是
     * 本应用的菜单栏），收起来才换成 accessory。默认开着，设置里可以关。
     * 要排在 afe_native_init 后面——它把窗口代理换好了 */
    afe_native_set_resident(afe_resident_on(&app));

    const char *selftest = getenv("AFE_SELFTEST");
    bool fonts_done = false;
    char title[512] = "";

    afe_diag_memory(afe_memory_footprint());
    bool first_frame_done = false;
    bool startup_loaded_done = false;
    while (cui_app_frame(ca)) {
        cui_ctx *ui = cui_app_ui(ca);
        app.ui = ui;
        /* 自测按帧点控件：统一走 reduced motion，免得过渡动画把固定帧的点击带偏。 */
        cui_set_reduced_motion(ui, (selftest && *selftest) || !afe_anim_on(&app) ||
                                   afe_native_reduce_motion());
        if (!fonts_done) { load_cjk_font(ui); fonts_done = true; }
        cui_color base_palette[CUI_TOKEN_COUNT];
        bool custom_palette = afe_theme_begin_palette(&app, base_palette);

        afe_selftest_step(ui, &app, selftest, cui_frame_count(ui));

        double t0 = afe_now_ms();
        afe_ui_frame(ui, &app);
        perf_push(&app, afe_now_ms() - t0);
        if (!first_frame_done) {
            afe_diag_startup(afe_now_ms() - startup_t0, -1.0);
            first_frame_done = true;
        }
        if (!startup_loaded_done && !app.browser.tabs[0].loading && !app.browser.tabs[0].index_job) {
            afe_diag_startup(-1.0, afe_now_ms() - startup_t0);
            startup_loaded_done = true;
        }

        /* 窗口标题跟着当前目录走，只在变了的时候写 */
        afe_pane *p = afe_active(&app);
        char want[512];
        snprintf(want, sizeof want, "%s — FileExplorer", p->dir.path);
        if (strcmp(want, title)) {
            snprintf(title, sizeof title, "%s", want);
            cui_app_set_title(ca, title);
        }
        if (custom_palette) afe_theme_end_palette(&app, base_palette);
        else if (app.theme.pending) cui_end_frame(ui);
        if (app.theme.pending) afe_theme_apply(&app);
    }

    afe_selftest_finish(&app, selftest);

    afe_quicklook_release(&app);    /* 预览占着的贴图要在图形环境还在的时候放掉 */
    afe_theme_release(&app);
    afe_openwith_release(&app);     /* 应用图标贴图也一样，得在 CUI 上下文销毁前放掉 */
    afe_thumbs_release(&app);       /* 缩略图缓存里的贴图一样 */
    afe_icons_release(&app);        /* 套餐贴图一样要在 CUI 上下文销毁前放掉 */
    cui_app_destroy(ca);
    afe_app_free(&app);
    afe_res_set_total(afe_res_total());
    if (!first_frame_done) afe_diag_startup(afe_now_ms() - startup_t0, -1.0);
    afe_diag_finish();
    return 0;
}
