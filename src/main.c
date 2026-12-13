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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>    /* 自测造一份样本 PDF 用 */
#include <limits.h>
#include <mach-o/dyld.h>                  /* _NSGetExecutablePath：找 .app 里的字体用 */
#endif
#ifdef AFE_ENABLE_AI
#include "ai/ai.h"            /* 自测的转储和 airename* 场景要看 AI 的任务走到了哪一步 */
#include "ai/ai_internal.h"
#endif

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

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
    a->frame_ms_avg = sum / n;
    a->frame_ms_max = max;
    /* 头几帧要加载字体、预热缓存，不代表日常使用：稳定期里的峰值另外记一个 */
    if (a->frames >= 10 && ms > a->frame_ms_max_steady) a->frame_ms_max_steady = ms;
    a->frames++;
}

/* ------------------------------------------------------------------ */
/* 自测：按帧注入合成输入，配合 CUI_SCREENSHOT 验证交互                 */
/* ------------------------------------------------------------------ */

/* 自测用的样本文件，只造在沙盒里（快速预览要用真的图片和 PDF 才能验证解码）：
 *   sample.bmp   64×48 的小图。BMP 不压缩、好写：上半是从红到青的渐变（带绿），
 *                下半是从红到蓝的渐变（不带绿）。左上角那个点必须是带绿的，解倒了就不是
 *   sample.pdf   三页，每页顶上一条红带、左下一个蓝方块、中间一个绿圆。PDF 的 y 朝上，
 *                红带写在 y 大的地方，渲染出来应该在上面
 *   notes.txt    文本：有中文、有空行、有 tab、有一行很长，一共 44 行
 *   song.mp3     假的，只有 100 个字节：预览只能给信息
 *   broken.pdf   随机字节：读不出来，预览应该说打不开 */
static void selftest_make_media(const char *dir) {
    char path[AFE_PATH_MAX];
    enum { W = 64, H = 48, STRIDE = W * 3 };
    uint32_t total = 54 + STRIDE * H;
    uint8_t *bmp = calloc(1, total);
    if (bmp) {
        bmp[0] = 'B';
        bmp[1] = 'M';
        memcpy(bmp + 2, &total, 4);
        bmp[10] = 54;                                /* 像素从哪里开始 */
        uint32_t header = 40;
        memcpy(bmp + 14, &header, 4);
        int32_t w = W, h = H;
        memcpy(bmp + 18, &w, 4);
        memcpy(bmp + 22, &h, 4);
        uint16_t planes = 1, bits = 24;
        memcpy(bmp + 26, &planes, 2);
        memcpy(bmp + 28, &bits, 2);
        for (int row = 0; row < H; row++) {          /* BMP 从下往上存：文件里第一行是图片最下面一行 */
            int y = H - 1 - row;
            for (int x = 0; x < W; x++) {
                uint8_t *px = bmp + 54 + (size_t)row * STRIDE + x * 3;   /* 依次是 B G R */
                px[0] = (uint8_t)(255 - x * 4);
                px[1] = y < H / 2 ? 255 : 0;
                px[2] = (uint8_t)(x * 4);
            }
        }
        snprintf(path, sizeof path, "%s/sample.bmp", dir);
        FILE *fp = fopen(path, "wb");
        if (fp) { fwrite(bmp, 1, total, fp); fclose(fp); }
        free(bmp);
    }

#if defined(__APPLE__)
    snprintf(path, sizeof path, "%s/sample.pdf", dir);
    CFStringRef cfs = CFStringCreateWithFileSystemRepresentation(NULL, path);
    CFURLRef url = cfs ? CFURLCreateWithFileSystemPath(NULL, cfs, kCFURLPOSIXPathStyle, false) : NULL;
    if (cfs) CFRelease(cfs);
    if (url) {
        /* 纸是 300×200 的横版（不说的话默认是 Letter 竖版，画的东西就挤在左下角了）*/
        CGRect paper = CGRectMake(0, 0, 300, 200);
        CGContextRef pdf = CGPDFContextCreateWithURL(url, &paper, NULL);
        if (pdf) {
            for (int page = 1; page <= 3; page++) {
                CGPDFContextBeginPage(pdf, NULL);
                CGContextSetRGBFillColor(pdf, 1, 0, 0, 1);
                CGContextFillRect(pdf, CGRectMake(0, 160, 300, 40));       /* 顶上一条红带 */
                CGContextSetRGBFillColor(pdf, 0, 0, 1, 1);
                CGContextFillRect(pdf, CGRectMake(20, 20, 60, 60));        /* 左下一个蓝方块 */
                CGContextSetRGBFillColor(pdf, 0, 0.8, 0, 1);
                CGContextFillEllipseInRect(pdf, CGRectMake(120, 60, 80, 80));
                CGPDFContextEndPage(pdf);
            }
            CGPDFContextClose(pdf);
            CGContextRelease(pdf);
        }
        CFRelease(url);
    }
#endif

    snprintf(path, sizeof path, "%s/notes.txt", dir);
    FILE *fp = fopen(path, "w");
    if (fp) {
        fputs("第一行：中文\n\n带\t制表符的一行\n", fp);
        for (int i = 0; i < 600; i++) fputc('x', fp);
        fputc('\n', fp);
        for (int i = 1; i <= 40; i++) fprintf(fp, "第 %d 行\n", i);
        fclose(fp);
    }
    /* seq0 … seq5：宽度各不一样的小图。连着快速换项目时，最后贴出来的必须是最后那一项的 */
    for (int i = 0; i < 6; i++) {
        enum { SW = 64, SH = 48 };
        int w = SW + i, stride = (w * 3 + 3) / 4 * 4;
        uint32_t total = 54 + stride * SH;
        uint8_t *b = calloc(1, total);
        if (!b) break;
        b[0] = 'B';
        b[1] = 'M';
        memcpy(b + 2, &total, 4);
        b[10] = 54;
        uint32_t header = 40;
        memcpy(b + 14, &header, 4);
        int32_t w32 = w, h32 = SH;
        memcpy(b + 18, &w32, 4);
        memcpy(b + 22, &h32, 4);
        uint16_t planes = 1, bits = 24;
        memcpy(b + 26, &planes, 2);
        memcpy(b + 28, &bits, 2);
        for (size_t p = 54; p < total; p++) b[p] = (uint8_t)(i * 40);
        snprintf(path, sizeof path, "%s/seq%d.bmp", dir, i);
        FILE *sf = fopen(path, "wb");
        if (sf) { fwrite(b, 1, total, sf); fclose(sf); }
        free(b);
    }

    snprintf(path, sizeof path, "%s/song.mp3", dir);
    fp = fopen(path, "wb");
    if (fp) { for (int i = 0; i < 100; i++) fputc(i & 0xFF, fp); fclose(fp); }
    snprintf(path, sizeof path, "%s/broken.pdf", dir);
    fp = fopen(path, "wb");
    if (fp) { for (int i = 0; i < 400; i++) fputc((i * 37) & 0xFF, fp); fclose(fp); }
}

/* 自测打印用：矩形写成 "x y w h" */
static void print_rect(const char *name, cui_rect r) { printf("SET %s=%.0f %.0f %.0f %.0f\n", name, r.x, r.y, r.w, r.h); }

/* 自测：在标题栏那一行上的几个地方各按一下鼠标，记下哪些算空白处（该拖窗口的）。
 * 从低位到高位：红黄绿按钮底下、工具栏上、文件名过滤框上、设置按钮上、过滤框和漏斗按钮之间、
 * 这一行的最右边、这一行的下面（标签栏）、最左边、红黄绿按钮组中央、漏斗按钮上 */
static void selftest_title_hits(afe_app *a) {
    cui_rect r = a->title.row, tools = a->title.tools, s = a->title.search, f = a->title.filter, g = a->title.gear;
    cui_rect lights;
    bool has_lights = afe_native_lights(&lights);
    float mid = r.y + r.h * 0.5f;
    float edge = r.x + r.w - 4;
    a->dbg_title = (afe_native_test_blank(34, r.y + r.h - 4) ? 1 : 0) |
                   (afe_native_test_blank(tools.x + tools.w * 0.5f, tools.y + tools.h * 0.5f) ? 2 : 0) |
                   (afe_native_test_blank(s.x + s.w * 0.5f, s.y + s.h * 0.5f) ? 4 : 0) |
                   (afe_native_test_blank(g.x + g.w * 0.5f, g.y + g.h * 0.5f) ? 8 : 0) |
                   (afe_native_test_blank((s.x + s.w + f.x) * 0.5f, mid) ? 16 : 0) |
                   (afe_native_test_blank(edge, mid) ? 32 : 0) |
                   (afe_native_test_blank(edge, r.y + r.h + 4) ? 64 : 0) |
                   (afe_native_test_blank(2, mid) ? 128 : 0) |
                   (has_lights && afe_native_test_blank(lights.x + lights.w * 0.5f,
                                                       lights.y + lights.h * 0.5f) ? 256 : 0) |
                   (afe_native_test_blank(f.x + f.w * 0.5f, mid) ? 512 : 0);
}

/* 自测：右键点第 tab 个标签页，等菜单出来（第 200 帧），把鼠标挪到「跳转到收藏的文件夹」上，级联菜单就展开了 */
static void selftest_tab_jump(cui_ctx *ui, afe_app *a, uint64_t frame, int tab) {
    if (frame == 100) {
        cui_rect r = a->tab_rects[tab];
        cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
    }
    if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
    if (frame == 200) {
        cui_rect r = a->dbg_fav[0];
        cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    }
}

/* 自测：第 at 帧把鼠标挪到一个上一帧的矩形中间，下一帧按下左键，再下一帧松开 */
static void selftest_click_rect(cui_ctx *ui, cui_rect r, uint64_t frame, uint64_t at) {
    if (frame == at) cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
}

/* 自测：第 at 帧在视图里第 row 项上按一下左键（列表的一行，或者图标视图的格子——它的矩形按位置查）。
 *   kind 0  鼠标输入直接交给 CUI
 *   kind 1  带着 ⌃ 的鼠标事件排进应用的事件队列，走真的系统派发：native_mac.m 的监视器得把它接成普通的左键
 *   kind 2  同上，只是事件来的时候已经是右键的样子（⌃ 点到程序手里可能就是这样）。
 * 排进去的事件这一帧结束后才派发，界面下一帧才收到按下，所以松开要晚两帧再排 */
static void selftest_click_item(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int row, bool grid, int kind) {
    cui_rect r;
    if (grid) {
        cui_push_id_int(ui, row);
        r = cui_get_rect(ui, cui_make_id(ui, "cell"));
        cui_pop_id(ui);
    } else {
        r = a->dbg_row_count > 0 ? a->dbg_row[0] : (cui_rect){ 0, 0, 0, 0 };
        r.y += (float)row * AFE_ROW_H;
    }
    if (kind == 0) { selftest_click_rect(ui, r, frame, at); return; }
    float x = r.x + r.w * 0.5f, y = r.y + r.h * 0.5f;
    if (frame == at + 1) afe_native_test_ctrl_click(x, y, true, kind == 2);
    if (frame == at + 3) afe_native_test_ctrl_click(x, y, false, kind == 2);
}

/* 自测：走真的路径给第 tab 个标签页选颜色——第 at 帧右键点它，菜单出来以后（at + 100 帧）点「颜色…」。
 * 选择框这就贴着色条弹出来了，要去点色块用 selftest_tab_swatch */
static void selftest_tab_color_open(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int tab) {
    if (frame == at) {
        cui_rect r = a->tab_rects[tab];
        cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
    }
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
    selftest_click_rect(ui, a->dbg_tabcolor_item, frame, at + 100);
}

/* 自测：第 at 帧把鼠标挪到选择框里第 swatch 块色块上（0 是"无颜色"），下一帧按下左键，再下一帧松开。
 * 色块的排法见 ui_tabs.c 的 paint_swatches */
static void selftest_tab_swatch(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int swatch) {
    cui_rect r = a->dbg_row[3];                    /* 选择框里那一排色块上一帧的矩形 */
    r.x += 3 + (float)swatch * 30;
    r.y += 3;
    r.w = r.h = 22;
    selftest_click_rect(ui, r, frame, at);
}

/* 自测：第 at 帧在矩形 on 的中间按右键，菜单弹出来以后（at + 100 帧）点菜单里的第 item 项。
 * 菜单项的矩形是上一帧的（afe_ui_item_menu 记在 dbg_ctx 里） */
static void selftest_ctx_click(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, cui_rect on, int item) {
    if (frame == at) cui_input_mouse_move(ui, on.x + on.w * 0.5f, on.y + on.h * 0.5f);
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
    selftest_click_rect(ui, a->dbg_ctx[item], frame, at + 100);
}

/* 自测：文件区域里一块空白处的坐标。where：
 *   0 内容下面的空白（窗口够高时）
 *   1 图标视图里某一排格子右边的空当（从最后一排往上，找露在外面的那一排）
 *   2 文件区域的最下面（贴着状态栏） */
static cui_vec2 selftest_blank_point(cui_ctx *ui, afe_app *a, int where) {
    cui_rect r = a->dbg_list;                    /* 文件区域上一帧的矩形 */
    cui_vec2 m = { r.x + r.w * 0.5f, r.y + r.h - 12.0f };
    afe_pane *p = afe_active(a);
    if (where == 1 && p->grid_cols > 0) {
        /* 小窗口里最后一排可能在可视区下面，所以从最后一排往上找：这一排要露在外面，右边也要真的有空当 */
        int cols = p->grid_cols;
        int rows = (p->dir.view_count + cols - 1) / cols;
        float right = r.x + r.w, y = r.y + 20.0f;
        for (int row = rows - 1; row >= 0; row--) {
            int last = p->dir.view_count - row * cols;               /* 这一排有几个格子 */
            if (last > cols) last = cols;
            right = r.x + 10.0f + (float)last * (AFE_GRID_CELL_W + AFE_GRID_GAP) - AFE_GRID_GAP;   /* 最右边那个格子的右边缘 */
            y = r.y + 10.0f + (float)row * AFE_GRID_ROW_H + AFE_GRID_CELL_H * 0.5f;
            if (y < r.y + r.h - 4.0f && right < r.x + r.w - 14.0f) break;
        }
        if (right >= r.x + r.w - 14.0f) { right = r.x + r.w; y = r.y + 20.0f; }   /* 每一排都排到了边：点右边的留白 */
        m.x = (right + r.x + r.w - 10.0f) * 0.5f;                    /* 格子和右边的留白之间 */
        m.y = y;
    } else if (where == 2) {
        m.y = r.y + r.h - 4.0f;
    }
    return m;
}

/* 自测：第 at 帧把鼠标挪到一块空白处，下一帧按下右键，再下一帧松开 */
static void selftest_blank_right_click(cui_ctx *ui, afe_app *a, uint64_t frame, uint64_t at, int where) {
    if (frame == at) {
        cui_vec2 m = selftest_blank_point(ui, a, where);
        cui_input_mouse_move(ui, m.x, m.y);
    }
    if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
    if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
}

/* 自测：打开「前往文件夹」，等对话框淡入完（第 100 帧）把 text 打进去，第 130 帧回车 */
static void selftest_goto(cui_ctx *ui, afe_app *a, uint64_t frame, const char *text) {
    if (frame == 5) { afe_goto_open(a); a->dump_after = 220; }
    if (frame == 100) cui_input_text(ui, text);
    if (frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
    if (frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
}

static int g_watch_ms;   /* watch 场景：从写盘到被文件监听叫醒隔了多少毫秒（转储完补打一行）*/

/* 自测的转储（AFE_DUMP_VIEW）：当前视图、后台任务、设置……的快照，一行一项，给 selftest.sh 核对。
 * 平时在场景走到点、后台任务都跑完的那一帧打（见 selftest_step 开头）；到了帧数上限还没打上的时候
 * main.c 临走前也打一份，别让自测拿到一手空（机器特别忙时启动时检测终端的那个任务会拖过帧数上限）*/
static void dump_view(afe_app *a, uint64_t frame) {
    afe_pane *p = afe_active(a);
    printf("VIEW %d %.3f %.3f %.3f %.3f\n", p->dir.view_count, p->dir.load_ms,
           a->frame_ms_avg, a->frame_ms_max, a->frame_ms_max_steady);
    for (int r = 0; r < p->dir.view_count && r < 500; r++) {
        int i = p->dir.view[r];
        printf("%s%s\n", p->sel.flags[i] ? "* " : "", afe_entry_name(&p->dir, i));
    }
    for (afe_job *j = a->jobs; j; j = j->app_next) {
        uint64_t db = 0, tb = 0;
        int di = 0, ti = 0;
        bool measured = false;
        afe_job_read(j, &db, &tb, &di, &ti, &measured);
        printf("JOB %s | %llu / %llu 字节 | %d / %d 项 | %s\n", j->title,
               (unsigned long long)db, (unsigned long long)tb, di, ti, measured ? "已统计" : "统计中");
    }
    for (int i = 0; i < a->bookmark_count; i++) printf("BM %s\n", a->bookmarks[i].path);
    for (int i = 0; i < a->bookmark_count; i++) printf("BMN %d %s\n", i, a->bookmarks[i].name);   /* 自己起的名字，没起的是空的 */
    /* 收藏夹的管理窗口（bmgr* 场景）：开没开、选中的是第几个、列出来的是第几个（按顺序，空格隔开）、
     * 名字、路径两栏里的字，路径那一栏的报错，搜索框里的字，标成「不在了」的是第几个、还有几个没看过，
     * 上一帧画出来几行，AFE_SELFTEST_PICK 里还剩几个没用 */
    printf("SET bm_open=%d\n", a->bmgr.open ? 1 : 0);
    printf("SET bm_sel=%d\n", a->bmgr.sel);
    {
        char line[AFE_BOOKMARKS_MAX * 4];
        size_t used = 0;
        line[0] = 0;
        for (int i = 0; i < a->bmgr.shown_n && used < sizeof line; i++)
            used += (size_t)snprintf(line + used, sizeof line - used, "%s%d", i ? " " : "", a->bmgr.shown[i]);
        printf("SET bm_shown=%s\n", line);
        used = 0; line[0] = 0;
        int unknown = 0, rows = 0;
        for (int i = 0; i < a->bookmark_count && used < sizeof line; i++) {
            if (!((a->bmgr.checked >> i) & 1u)) unknown++;
            else if (!((a->bmgr.exists >> i) & 1u)) used += (size_t)snprintf(line + used, sizeof line - used, "%s%d", used ? " " : "", i);
            rows += a->bmgr.dbg_rows[i].h > 0;
        }
        printf("SET bm_gone=%s\n", line);
        printf("SET bm_unknown=%d\n", unknown);
        printf("SET bm_rows=%d\n", rows);
    }
    printf("SET bm_name=%s\n", a->bmgr.edit_name);
    printf("SET bm_path=%s\n", a->bmgr.edit_path);
    printf("SET bm_err=%s\n", a->bmgr.path_err);
    printf("SET bm_search=%s\n", a->bmgr.search);
    printf("SET bm_picks=%d\n", a->bmgr.dbg_pick_todo);
    printf("SET bm_checks=%d\n", a->bmgr.checks);   /* 这个进程里一共看过几回它们在不在 */
    /* 每一项的权限（exec*、sortmode 场景）：视图里的顺序，一项是 名字:权限:ls -l 那一串:带不带执行位。
     * 权限是 chmod 的写法（755、644，带 setuid 这些位的四位），指向的东西读不到的替身是「—」。
     * execbadge：看得见的头一个可执行文件，它的「可执行」徽标上一帧画出来没有；
     * cols：列表视图画了哪几列（位号同 afe_sort_key，窄窗口里会收起几列）；sort：按哪一列排、降不降序 */
    printf("SET modes=");
    for (int r = 0; r < p->dir.view_count && r < 500; r++) {
        int i = p->dir.view[r];
        char mode[16], rwx[12];
        afe_fmt_mode(p->dir.items[i].mode, mode, sizeof mode);
        afe_mode_string(p->dir.items[i].mode, rwx);
        printf("%s%s:%s:%s:%d", r ? " " : "", afe_entry_name(&p->dir, i), mode,
               p->dir.items[i].mode ? rwx : "-", p->dir.items[i].is_exec ? 1 : 0);
    }
    printf("\n");
    printf("SET execbadge=%d\n", a->dbg_exec.h > 0 ? 1 : 0);
    printf("SET cols=%u\n", a->list_cols);
    printf("SET sort=%d %d\n", (int)p->sort, p->sort_desc ? 1 : 0);
    /* 外观（theme*、accent* 场景）：设置里选的是哪种明暗（system / light / dark）、界面此刻是不是深色（1 / 0）；
     * 现在用的主题色，竖线隔开三栏：CUI 给它起的名字、设置里代表它的色块画的颜色、界面上实际用的颜色（rrggbb）——
     * 对比默认主题色的色块和界面实际配色。 */
    if (a->ui) {                     /* 每一帧开头都记下了当帧的上下文；一帧都没画过就不打这两行 */
        cui_ctx *ui = a->ui;
        printf("SET theme=%s %d\n", afe_theme_mode_name(afe_theme_mode(a)), cui_get_theme_mode(ui) == CUI_THEME_DARK);
        cui_accent acc = cui_get_accent(ui);
        cui_color sw = afe_theme_swatch(ui, acc), used = cui_token_color(ui, CUI_TOKEN_ACCENT);
        printf("SET accent=%s|%02x%02x%02x|%02x%02x%02x\n", cui_accent_name(acc), sw.r, sw.g, sw.b, used.r, used.g, used.b);
        cui_color bg = cui_token_color(ui, CUI_TOKEN_BACKGROUND);
        printf("SET palette=%s|%02x%02x%02x\n", afe_theme_preset_label(afe_theme_preset(a)), bg.r, bg.g, bg.b);
    }
    printf("SET terminal=%s\n", afe_terminal_command(a));   /* 实际生效的命令 */
    printf("SET show_perf=%d\n", a->show_perf);
    printf("SET resident=%d\n", afe_resident_on(a));        /* 常驻状态栏开着没有 */
    printf("SET anim=%d\n", afe_anim_on(a));                /* 动画开着没有（默认关）*/
    printf("SET residentnat=%d\n", afe_native_test_resident_active());   /* 原生这头真的换过去了没有 */
    printf("SET winshown=%d\n", afe_native_window_visible());   /* 窗口显示着没有（常驻的 residentclose 场景要看）*/
    printf("SET watch=%ld\n", afe_watch_reload_count());   /* 文件监听（别的程序动文件夹）触发过几次重扫 */
    if (a->dbg_resident.w > 0) print_rect("dbg_resident", a->dbg_resident);   /* 设置框里的「常驻系统状态栏」勾选框 */
    /* 运行状态（status* 场景）：状态栏右下角那个内存占用量画出来没有、「运行状态」小窗开着没有、
     * 问到的内存是多少（字节；-1 是问不到），还有小窗里那几行数，竖线隔开：读盘耗时、帧耗时、
     * 最近 60 帧里最慢的一帧、当前文件夹所在磁盘的可用空间（没有这项信息时最后一栏是 -1）*/
    printf("SET mempill=%d\n", a->dbg_status_pill.h > 0 ? 1 : 0);
    printf("SET status_open=%d\n", a->status_open);
    printf("SET mem=%lld\n", (long long)a->mem_bytes);
    printf("SET perf=%.3f|%.3f|%.3f|%lld\n", p->dir.load_ms, a->frame_ms_avg, a->frame_ms_max,
           p->dir.have_space ? (long long)p->dir.free_bytes : -1LL);
    /* 本程序自己的 CPU 占用（selfres、selfbusy 场景）：百分数乘 10 取整（-10 是还没量出来） */
    printf("SET self=%d\n", (int)(a->self_cpu < 0.0f ? -10.0f : a->self_cpu * 10.0f + 0.5f));
    printf("SET settings_open=%d\n", a->dlg_settings);
    printf("SET set_tab=%d\n", a->set_tab);
    printf("SET pick=%d\n", a->dbg_pick > 0 ? a->dbg_pick - 1 : 0);
    printf("SET session_restore=%d\n", afe_session_restore_on(a));
    printf("SET tab_menu_open=%d\n", a->dbg_fg[0]);
    printf("SET tab_pick=%d\n", a->dbg_tabcolor);   /* 给标签页挑颜色：1 正在挑，2 选择框开着，4 这次运行里它开出来过 */
    /* 「前往文件夹」的对话框还开没开、里面是什么、上次回车时说了什么 */
    printf("SET goto_open=%d\n", a->dlg_goto);
    printf("SET goto_err=%s\n", a->goto_err);
    printf("SET goto_text=%s\n", a->goto_text);
    /* 标签页右键菜单的级联菜单这一帧画出来没有（看它第一项的矩形）；bmname 是每个收藏显示的名字 */
    printf("SET jump=%d\n", a->dbg_fav[1].h > 0);
    for (int i = 0; i < a->bookmark_count; i++) {
        char label[AFE_NAME_MAX + 96];
        afe_bookmark_label(a, i, label, sizeof label);
        printf("SET bmname%d=%s\n", i, label);
    }
    /* 个人收藏里现在进侧栏的那几项，按顺序 */
    char fav[128];
    size_t used = 0;
    fav[0] = 0;
    for (int i = 0; i < afe_favorite_count; i++)
        if (afe_favorite_shown(a, i)) used += (size_t)snprintf(fav + used, sizeof fav - used, "%s%s", used ? "," : "", afe_favorites[i].id);
    printf("SET fav=%s\n", fav);
    printf("SET blankmenu=%d\n", a->dbg_menu[0].h > 0);         /* 空白处的右键菜单这一帧画出来没有 */
    printf("SET view=%d\n", (int)p->view);                      /* 0 列表视图，1 图标视图，2 缩略图 */
    printf("SET thumb=%d %d\n", a->thumb_n, a->thumb_qn);       /* 缓存里几张、还排着几张 */
    printf("SET thumbcell=%.0f %.0f\n", a->dbg_thumb.w, a->dbg_thumb.h);   /* 缩略图视图头一个格子的大小 */
    {
        int known = 0, images = 0;
        const afe_pane *dp = p;
        for (int i = 0; i < dp->dir.count; i++)
            if (dp->dir.items[i].kind == AFE_KIND_IMAGE) {
                images++;
                if (dp->photo_w && dp->photo_w[i]) known++;
            }
        printf("SET photo=%d %d\n", known, images);            /* 尺寸扫出来几张 / 一共有几张图片 */
        printf("SET photocell=%.0f %.0f\n", a->dbg_photo.w, a->dbg_photo.h);   /* 照片视图头一张照片的大小 */
    }
    printf("SET key0=%d key1=%d\n", a->dbg_key[0], a->dbg_key[1]);  /* ⌘ 键被谁接走了（nkey 场景）*/
    printf("SET filter=%d %d %d %d\n", p->filter.type, p->filter.size, p->filter.date, a->filter_open);
    printf("SET sidebar=%d %.0f\n", a->sidebar_hidden, a->filearea.x);
    printf("SET nmenu=%d\n", a->native_menu);                        /* 屏幕顶上的系统菜单栏建出来了没有 */
    /* 没有标题栏的窗口：红黄绿按钮占的那块地方（没有就是 none），标题栏那一行和里面三个控件上一帧的矩形，
     * 以及那一行上几个地方按鼠标算不算空白处（titlehit 场景写进 dbg_title）*/
    {
        cui_rect l;
        if (afe_native_lights(&l)) print_rect("lights", l);
        else printf("SET lights=none\n");
        print_rect("title", a->title.row);
        print_rect("ttools", a->title.tools);
        print_rect("tsearch", a->title.search);
        print_rect("tgear", a->title.gear);
        printf("SET thits=%d\n", a->dbg_title);
    }
    /* 框选：上一帧看得见的行、选了几项、矩形正在不在画、矩形的形状；
     * 多选以后右键：「重命名」点没点得出对话框、在访达中显示的那条命令带了几个参数 */
    printf("SET vis=%d %d\n", p->vis_first, p->vis_last);
    printf("SET sel=%d\n", p->sel.count);
    printf("SET ctrl=%d\n", afe_native_test_ctrl_taken());        /* ⌃ 点被截下来几次（按下、松开各算一次）*/
    printf("SET menuseen=%d\n", a->dbg_menu_seen ? 1 : 0);                     /* modclick：这中间右键菜单开过没有 */
    printf("SET mq=%d\n", a->mq.active ? 1 : 0);
    print_rect("mqrect", a->mq.rect);
    /* 打开方式：右键菜单里「打开方式 ›」开没开、这一帧画出来没有、列了哪些应用（OW 行，头一行是「打开」
     * 会用的那个）；OWRULE 行是设置里的规则（扩展名 应用）；设置框那一栏里的内容；
     * 自测里启动命令只记参数不真的启动：launches 是几次，args0 / args1 是头一次和最近一次的参数 */
    printf("SET owopen=%d\n", a->ow.open ? 1 : 0);
    printf("SET owshown=%d\n", a->dbg_ow[0].rect.h > 0 ? 1 : 0);
    printf("SET owlist=%d\n", a->dbg_ow_count);
    printf("SET owtextedit=%d\n", a->dbg_ow_textedit ? 1 : 0);
    for (int i = 0; i < a->dbg_ow_count && i < 12; i++) printf("OW %d %s\n", i, a->dbg_ow[i].path);
    for (int i = 0; i < afe_open_rule_count(a); i++) {
        char ext[40], app[AFE_PATH_MAX];
        if (afe_open_rule_at(a, i, ext, sizeof ext, app, sizeof app)) printf("OWRULE %s %s\n", ext, app);
    }
    printf("SET owext=%s\n", a->ow.ext);
    printf("SET owerr=%s\n", a->ow.err);
    printf("SET owsel=%d\n", a->ow.sel);
    printf("SET owselpath=%s\n", a->dbg_ow_sel_path);
    printf("SET owfirst=%s\n", a->dbg_ow_first_path);
    printf("SET owinst=%d\n", a->ow.installed_count);
    printf("SET launches=%d\n", a->dbg_launches);
    printf("SET args0=%s\n", a->dbg_args[0]);
    printf("SET args1=%s\n", a->dbg_args[1]);
    printf("SET ctx=%d\n", (uint64_t)frame <= a->menu_open_frame + 1 ? 1 : 0);   /* 行的右键菜单此刻开没开（上一帧还画着就是开着）*/
    /* 属性面板（prop* 场景）：开没开、说的是哪个文件夹；基本信息（读到没有|权限位|所有者|群组|直接包含几项|
     * 隐藏|锁着|创建时间|修改时间|读不了时的 errno|是不是替身|替身指向哪里）；大小（状态|字节|磁盘占用|文件数|文件夹数|没读到的|
     * 最近这一次是不是被叫停的|它看了几项）；量的几个数（这一趟统计用了多久|期间界面出了多少帧|最慢的一帧|
     * 从叫停到工作线程收手隔了多久）*/
    printf("SET props=%d\n", a->dlg_props);
    printf("SET prop_path=%s\n", a->props.path);
    printf("SET prop_info=%d|%o|%s|%s|%d|%d|%d|%lld|%lld|%d|%d|%s|%llu|%d\n", a->props.state, (unsigned)(a->props.info.mode & 07777),
           a->props.info.owner, a->props.info.group, a->props.info.direct, a->props.info.hidden ? 1 : 0,
           a->props.info.locked ? 1 : 0, (long long)a->props.info.birth, (long long)a->props.info.mtime, a->props.info.err,
           a->props.info.is_link ? 1 : 0, a->props.info.target,
           (unsigned long long)a->props.info.size, a->props.info.is_dir ? 1 : 0);
    printf("SET prop_size=%d|%llu|%llu|%d|%d|%d|%d|%d\n", a->props.size_state,
           (unsigned long long)a->props.size.bytes, (unsigned long long)a->props.size.disk, a->props.size.files,
           a->props.size.dirs, a->props.size.unreadable, a->props.dbg_stopped, a->props.dbg_seen);
    printf("SET prop_meas=%.0f|%d|%.3f|%.1f\n", a->dbg_props_scan_ms, a->dbg_props_scan_frames,
           a->dbg_props_scan_peak_ms, a->props.dbg_stop_ms);
    printf("SET rename_open=%d\n", a->dlg_rename);
    printf("SET ql_delete_open=%d\n", a->dlg_ql_delete);   /* 快速预览里 ⌥⌘⌫ 弹出来的确认框 */
    printf("SET dbg_eject_n=%d\n", a->dbg_eject_n);       /* 侧栏里有几个「推出」按钮（本地磁盘不算） */
    printf("SET reveal=%d\n", a->dbg_argv);
    if (getenv("AFE_DUMP_MENU")) afe_native_menu_dump();        /* NMENU 行：系统菜单栏里此刻有什么 */
    /* QL <开没开> <面板里是什么> <项目名> <贴图宽> <贴图高> <第几页> <共几页> <行数> <文件夹列了几项> <抽查值> <缩放×1000> */
    printf("QL %d %s %s %d %d %d %d %d %d %d %d\n", a->ql.open, afe_ql_mode_name(a->ql.mode), a->ql.name,
           a->ql.tex_w, a->ql.tex_h, a->ql.page, a->ql.pages_total, a->ql.line_count, a->ql.shown, a->dbg_q,
           (int)(a->ql.zoom * 1000.0f));
    /* TAB <序号> <是不是开着的 0/1> <锁没锁 0/1> <颜色序号> <文件夹> */
    for (int i = 0; i < a->tab_count; i++)
        printf("TAB %d %d %d %d %s\n", i, i == a->tab_active, a->tabs[i].locked, a->tabs[i].color,
               a->tabs[i].dir.path);
    /* <序号> <名字> <bundle id> <装没装> <命令里带着自己的 bundle id> */
    for (int i = 0; i < afe_terminal_count; i++)
        printf("TERM %d %s %s %d %d\n", i, afe_terminals[i].label, afe_terminals[i].bundle,
               (a->term_found & (1u << i)) != 0,
               strstr(afe_terminals[i].command, afe_terminals[i].bundle) != NULL);
    if (a->note[0]) printf("NOTE %s\n", a->note);
#ifdef AFE_ENABLE_AI
    afe_ai_dump(a);                /* SET ai… 和 AIOP 行（密钥只说有没有、多长，不打印本身）*/
#endif
    fflush(stdout);
}

#ifdef AFE_ENABLE_AI
/* 自测：AI 智能重命名的一串动作。场景名是 airename-<动作>+<动作>+…，每个动作等上一步的效果出来了再做：
 *   sel        选中当前文件夹里的全部项目
 *   selone:<名字>  只选中叫这个名字的那一项（别的都去掉）
 *   begin      直接建任务（同右键菜单里选了「智能重命名…」）
 *   menu       走真的路：右键第一行 → 鼠标停到「AI 智能操作」上 → 点级联菜单里的「智能重命名…」
 *   menuset    同上，点的是级联菜单里的「AI 设置…」（设置框打开，滚到 AI 那一栏）
 *   start      点「开始分析」
 *   confirm    等方案出来以后点「确认重命名」
 *   undo       等做完以后点「撤销改名」
 *   stop       改名进行中、已经改了至少一项的时候点「叫停」（配 AFE_TEST_AI_EXEC_DELAY 把改名拖慢）
 *   cancel     分析进行中点「取消」（配会拖时间的假模型 mock-slow）
 *   deselect   方案出来以后去掉头一行的勾
 *   edit       方案出来以后点进头一行的新名字，全选，换成「手改的名字」（扩展名不动）
 *   editat     同上，改的是 AFE_AI_TEST_EDIT 写的那几项（"第几行:新名字"，几项之间用 + 隔开）；直接调函数，不走输入框
 *   reset      点「重置」
 *   text       开始分析以前勾上「附带文本文件的开头」
 *   swap       方案出来以后、确认以前：把头一个文件的内容改掉（像别的程序动过它）。确认以后这一项该被跳过
 *   taken      方案出来以后、确认以前：在文件夹里放一个同名的文件。确认以后该停下来回到方案，什么也不改
 *   orig       改完以后：在文件夹里放一个文件，占着头一项原来的名字（配 undo：这一项该撤销不成，也不盖掉它）
 *   grab       改名进行中、已经改了一项以后：抢在第二项前面把它的目标名字占掉（配 AFE_TEST_AI_EXEC_DELAY）。
 *              这一项该改名失败，别的照改
 *   go         分析进行中在子文件夹里开一个新标签页（配会拖时间的假模型 mock-slow）：任务的范围不该跟着变
 *   quit       改名进行中、已经改了一项的时候退出程序（配 AFE_TEST_AI_EXEC_DELAY）。退出以前该等改名的那一线程收手
 *   toggle     开关面板（直接调函数）
 *   addfile:<相对路径>  在这个文件夹里放一个文件（路径里可以带一层文件夹）：像别的程序在分析以后动过这个文件夹
 *   btn        点标题栏里那个 AI 按钮
 *   undocall   做完以后直接调一次「撤销」（撤销过一次了，按钮已经收起来了：函数自己该拦住）
 *   done       点「完成」
 * aiset-… 是设置框里的几步（场景一开始先打开设置框，滚到 AI 那一栏； airename-…+menuset 以后也能接这几步）：
 *   on             点「启用 AI 功能」
 *   url:<地址>     把接口地址换成这个（点进输入框、全选、打字）
 *   ping           点「测试连接」，等它回来
 * 这些场景会改文件：只在当前文件夹确实是调用方指定的沙盒时才跑。全部做完 30 帧以后打转储；
 * 设了 AFE_AI_EARLY 的，转储一打完就退出（不为截图的场景不用干等到帧数上限）*/
static void selftest_ai(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const char *in) {
    afe_ai *ai = a->ai;
    static char steps[12][128];
    static int nsteps, idx, armed;
    static uint64_t since, at;   /* 当前这一步的条件是哪一帧齐的（0 是还没齐）、从哪一帧开始动手 */
    static bool acting, next;    /* 正在动手；这一步做完了 */
    static double t_dialog;      /* 设置框是哪一刻打开的（按时间等它淡入、滚到位：帧来得快慢不等）*/
    static uint64_t quit_at;     /* 转储打完以后哪一帧退出（AFE_AI_EARLY）*/
    static bool executed;        /* 这个任务动手改过文件了（改完又回到方案的那种也算）*/
    if (!ai) return;
    bool settings = !strncmp(what, "aiset", 5);
    if (frame == 5) {
        nsteps = idx = armed = 0;
        since = at = 0;
        acting = next = false;
        quit_at = 0;
        executed = false;
        t_dialog = 0;
        const char *p = strchr(what, '-');
        for (const char *s = p ? p + 1 : what; *s && nsteps < 12; ) {
            const char *plus = strchr(s, '+');
            size_t len = plus ? (size_t)(plus - s) : strlen(s);
            if (len >= sizeof steps[0]) len = sizeof steps[0] - 1;
            memcpy(steps[nsteps], s, len);
            steps[nsteps][len] = 0;
            nsteps++;
            if (!plus) break;
            s = plus + 1;
        }
        a->dump_after = 1000000;                  /* 什么时候打由这里定（转储另外还要等没有要盯的后台任务）*/
        afe_ai_test_delay_ms = atoi(getenv("AFE_TEST_AI_EXEC_DELAY") ? getenv("AFE_TEST_AI_EXEC_DELAY") : "0");
        if (settings) {                             /* 同右键菜单里的「AI 设置…」：打开设置框，滚到 AI 那一栏 */
            afe_settings_open(a);
            afe_ai_settings_scroll_to(a);
        }
    }
    /* 设置框是淡入的，AI 那一栏还要滚一下：按时间等它稳下来（帧来得快慢不等，不能按帧数等）再动设置框里的东西 */
    if (a->dlg_settings) { if (!t_dialog) t_dialog = now_ms(); } else t_dialog = 0;
    bool settled = a->dlg_settings && now_ms() - t_dialog >= 1000.0;
    /* 只在沙盒里动文件：当前文件夹得是调用方给的那个，或者它里面的文件夹（go 这一步会切到子文件夹去）*/
    const char *active = afe_active(a)->dir.path;
    size_t inlen = in ? strlen(in) : 0;
    if (!inlen || strncmp(active, in, inlen) || (active[inlen] && active[inlen] != '/')) return;
    if (next) { idx++; since = 0; acting = false; next = false; }   /* 上一步在上一帧做完了 */
    afe_ai_task *t = ai->task;
    int state = t ? t->state : -1;
    bool idle = !ai->job;
    bool result = state == AFE_AI_DONE || state == AFE_AI_PARTIAL || state == AFE_AI_RECOVERY;

    if (idx >= nsteps) {
        if (!armed) { armed = 1; a->dump_after = (int)frame + 30; }
        /* 自己约着下一帧（同属性那几个场景，见 wakeprops 前面的说明）*/
        cui_request_wakeup(ui, 0.01f);
        /* 自测只看转储、不看画面的那些场景（AFE_AI_EARLY）：转储打完就走，不用等到截图的那一帧 */
        if (getenv("AFE_AI_EARLY") && a->dumped) {
            if (!quit_at) quit_at = frame + 3;
            if (frame >= quit_at) cui_app_quit(NULL);
        }
        return;
    }
    /* 截图模式、隐藏模式下帧来得很慢的地方也要走得动：全程自己约着 */
    cui_request_wakeup(ui, 0.01f);
    const char *st = steps[idx];

    if (state == AFE_AI_EXECUTING) executed = true;

    /* 这一步等不到了：任务已经走过它能动手的那一步（分析没成，后面的「确认」就永远等不到方案）。
     * 不干等：这一串到此为止，剩下的步骤不做。need 是这一步最早能在哪个阶段动手：
     * 0 建好了清单，1 分析中，2 方案，3 改名中，4 改完了；没有任务也行的步骤是 -1 */
    static const char *const at2[] = { "confirm", "deselect", "edit", "editat", "reset", "swap", "taken", NULL };
    static const char *const at3[] = { "stop", "grab", "quit", NULL };
    static const char *const at4[] = { "orig", "undo", "undocall", NULL };
    int need = !strcmp(st, "start") || !strcmp(st, "text") ? 0 : !strcmp(st, "go") ? 1 : -1;
    for (int i = 0; need < 0 && at2[i]; i++) need = !strcmp(st, at2[i]) ? 2 : need;
    for (int i = 0; need < 0 && at3[i]; i++) need = !strcmp(st, at3[i]) ? 3 : need;
    for (int i = 0; need < 0 && at4[i]; i++) need = !strcmp(st, at4[i]) ? 4 : need;
    int stage = state < 0 ? 0 : state == AFE_AI_CREATED ? 0 : state == AFE_AI_ANALYZING ? 1 : state == AFE_AI_REVIEWING ? 2
             : state == AFE_AI_EXECUTING ? 3 : state == AFE_AI_FAILED || state == AFE_AI_CANCELLED ? 5 : 4;
    bool hopeless = need >= 0 && (stage >= 5 || (need == 0 ? stage > 0 : need == 3 ? executed && stage != 3 : stage > need));
    if (hopeless && !acting) { idx = nsteps; return; }    /* 正在动手的那几帧不算：比如「开始分析」点下去，任务就离开「建好了」了 */

    /* 这一步的条件齐了没有。齐了先记下是哪一帧，隔 20 帧再动手：控件的矩形是上一帧的，
     * 面板淡入、列表排好也要几帧。中途条件又不成立了（比如任务换了一个）就重新等 */
    bool ready = false;
    uint64_t wait = 20;
    int done_items = 0;
    if (ai->job) afe_job_read(ai->job, NULL, NULL, &done_items, NULL, NULL);
    if (!strcmp(st, "sel") || !strcmp(st, "begin") || !strcmp(st, "toggle") || !strcmp(st, "menu") || !strcmp(st, "menuset") ||
        !strncmp(st, "selone:", 7) || !strncmp(st, "addfile:", 8))
        ready = frame >= 8;
    else if (!strcmp(st, "start") || !strcmp(st, "text")) ready = state == AFE_AI_CREATED;
    else if (!strcmp(st, "confirm")) ready = state == AFE_AI_REVIEWING && idle;
    else if (!strcmp(st, "undo")) ready = result && idle && ai->dbg_undo.h > 0;
    else if (!strcmp(st, "stop")) { ready = state == AFE_AI_EXECUTING && done_items >= 1; wait = 2; }
    else if (!strcmp(st, "cancel")) ready = state == AFE_AI_ANALYZING;
    else if (!strcmp(st, "deselect") || !strcmp(st, "edit") || !strcmp(st, "editat") || !strcmp(st, "reset") ||
             !strcmp(st, "swap") || !strcmp(st, "taken"))
        ready = state == AFE_AI_REVIEWING && idle;
    else if (!strcmp(st, "orig")) ready = result && idle && t && t->op_n > 0;
    else if (!strcmp(st, "grab")) { ready = state == AFE_AI_EXECUTING && done_items >= 1 && t && t->op_n > 1; wait = 2; }
    else if (!strcmp(st, "go")) ready = state == AFE_AI_ANALYZING;
    else if (!strcmp(st, "quit")) { ready = state == AFE_AI_EXECUTING && done_items >= 1; wait = 2; }
    else if (!strcmp(st, "done")) ready = state >= 0 && state != AFE_AI_EXECUTING && idle && ai->dbg_done.h > 0;
    else if (!strcmp(st, "on")) ready = settled && ai->dbg_switch.h > 0;
    else if (!strncmp(st, "url:", 4)) ready = settled && ai->dbg_url.h > 0;
    else if (!strcmp(st, "ping")) ready = settled && ai->dbg_test.h > 0;
    else if (!strcmp(st, "btn")) ready = ai->dbg_btn.h > 0;
    else if (!strcmp(st, "undocall")) ready = result && idle;
    /* 条件齐了就记下那一帧（since），隔 wait 帧动手（at）。动手以后的几帧里条件多半已经不成立了
     * （比如点了「开始分析」，任务就不在 CREATED 了）：这几帧只管把动作做完、走到下一步，不再看条件 */
    if (!ready && !acting) { since = 0; return; }
    if (!acting) {
        if (!since) since = frame;
        /* AI 那一栏比设置框高：「测试连接」多半在折叠线下面。等着的这 20 帧里把那一行
         * 滚进可见范围（reveal 按上一帧的布局滚，喊几帧才到位），不滚的话点击会落在
         * 设置框外面，把它点没了 */
    /* 「测试连接」在 AI 那一栏的末尾：设置框加高到 500 以后它在可视区里，直接点 */
        if (frame < since + wait) return;
        acting = true;
        at = since + wait;
        if (getenv("AFE_TRACE")) fprintf(stderr, "TRACE ai step=%s at=%llu state=%d\n", st, (unsigned long long)at, state);
    }

    if (!strcmp(st, "menu") || !strcmp(st, "menuset")) {   /* 右键第一行 → 停到「AI 智能操作」→ 点级联菜单里的一项 */
        if (frame == at) {
            cui_rect row = a->dbg_row_count > 0 ? a->dbg_row[0] : (cui_rect){ 0, 0, 0, 0 };
            afe_pane *p = afe_active(a);                  /* 只选中了一项：在它上面右键（右键点到别的行上，选中的就换成那一行了）*/
            int only = -1, nsel = 0;
            for (int r = 0; p && r < p->dir.view_count; r++) {
                int i = p->dir.view[r];
                if (i >= 0 && i < p->dir.count && p->sel.flags && p->sel.flags[i]) { only = r; nsel++; }
            }
            if (nsel == 1 && only > 0 && a->dbg_row_count > 0) row.y += (float)only * AFE_ROW_H;   /* 样本都不满一屏，没滚动过 */
            cui_input_mouse_move(ui, row.x + row.w * 0.5f, row.y + row.h * 0.5f);
        }
        if (frame == at + 1) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == at + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == at + 100)                                 /* 菜单出来了：鼠标停到那一项上，级联菜单展开 */
            cui_input_mouse_move(ui, ai->dbg_row.x + ai->dbg_row.w * 0.5f, ai->dbg_row.y + ai->dbg_row.h * 0.5f);
        selftest_click_rect(ui, !strcmp(st, "menu") ? ai->dbg_item : ai->dbg_item2, frame, at + 200);
        if (frame >= at + 206) next = true;
        return;
    }
    if (!strcmp(st, "edit") || !strncmp(st, "url:", 4)) {
        /* 点进输入框，全选，打字（打进去的字替掉原来选中的）*/
        selftest_click_rect(ui, !strcmp(st, "edit") ? ai->dbg_edit : ai->dbg_url, frame, at);
        if (frame == at + 6) cui_input_key(ui, CUI_KEY_A, true, CUI_MOD_PRIMARY);
        if (frame == at + 7) cui_input_key(ui, CUI_KEY_A, false, CUI_MOD_PRIMARY);
        if (frame == at + 8) cui_input_key(ui, CUI_KEY_NONE, false, 0);   /* 松开 ⌘：按着它的时候打进去的字不算数 */
        if (frame == at + 12) cui_input_text(ui, !strcmp(st, "edit") ? "手改的名字" : st + 4);
        if (frame >= at + 16) next = true;
        return;
    }

    if (frame == at) {                            /* 不用点、直接调的那几步只做一次 */
        if (!strcmp(st, "sel")) afe_select_all(a);
        else if (!strncmp(st, "selone:", 7)) afe_select_by_name(a, st + 7);
        else if (!strncmp(st, "addfile:", 8)) {
            /* 在任务所在的文件夹里放一个文件。名字里可以带一层文件夹（sub/新文件.txt）：
             * 像别的程序在分析以后往这个文件夹里放过东西 */
            char rel[512], dir[AFE_PATH_MAX], *slash;
            snprintf(rel, sizeof rel, "%s", st + 8);
            if ((slash = strchr(rel, '/'))) *slash = 0;
            afe_path_join(dir, sizeof dir, in, rel);
            int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dfd >= 0) {
                int fd = openat(dfd, slash ? slash + 1 : rel, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (fd >= 0) {
                    static const char text[] = "别的程序刚建的文件\n";
                    if (write(fd, text, sizeof text - 1) < 0) {}
                    close(fd);
                }
                close(dfd);
            }
        }
        else if (!strcmp(st, "begin")) afe_ai_task_begin(a, afe_active(a));
        else if (!strcmp(st, "toggle")) afe_ai_panel_toggle(a);
        else if (!strcmp(st, "undocall")) afe_ai_task_undo(a);
        else if (!strcmp(st, "editat")) {
            const char *e = getenv("AFE_AI_TEST_EDIT");
            if (e) {
                char buf[400];
                snprintf(buf, sizeof buf, "%s", e);
                for (char *item = strtok(buf, "+"); item; item = strtok(NULL, "+")) {
                    char *colon = strchr(item, ':');
                    if (colon) { *colon = 0; afe_ai_task_edited(a, atoi(item), colon + 1); }
                }
            }
        } else if (!strcmp(st, "orig") && t && t->op_n > 0) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[0].from);
            FILE *fp = fopen(path, "w");          /* 改完以后，别人在文件夹里放了一个文件，正好叫它原来的名字 */
            if (fp) { fputs("别的程序刚建的文件\n", fp); fclose(fp); }
        } else if (!strcmp(st, "grab") && t && t->op_n > 1) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[1].to);
            FILE *fp = fopen(path, "w");          /* 核对完了、还没轮到第二项：有人抢先占了它的目标名字 */
            if (fp) { fputs("别人抢先占了这个名字\n", fp); fclose(fp); }
        } else if (!strcmp(st, "go")) {
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/sub", in);
            afe_tab_open(a, path, NULL);          /* 用户这时切到了别的文件夹 */
        } else if (!strcmp(st, "quit")) {
            cui_app_quit(NULL);                   /* 用户这时退出了程序 */
        } else if (!strcmp(st, "swap") && t && t->op_n > 0) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[0].from);
            FILE *fp = fopen(path, "w");          /* 像别的程序动过它：内容、大小、修改时间都变了 */
            if (fp) { fputs("被别的程序改过了\n", fp); fclose(fp); }
        } else if (!strcmp(st, "taken") && t && t->op_n > 0) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, in, t->ops[0].to);
            FILE *fp = fopen(path, "w");          /* 分析完以后，文件夹里冒出来一个同名的 */
            if (fp) { fputs("别人先占了这个名字\n", fp); fclose(fp); }
        }
    }
    /* 要点的那几步：按下、松开分在三帧里（selftest_click_rect），做完再走下一步 */
    cui_rect r = ai->dbg_start;
    if (!strcmp(st, "confirm")) r = ai->dbg_confirm;
    else if (!strcmp(st, "undo")) r = ai->dbg_undo;
    else if (!strcmp(st, "stop") || !strcmp(st, "cancel")) r = ai->dbg_cancel;
    else if (!strcmp(st, "deselect")) r = ai->dbg_chk;
    else if (!strcmp(st, "reset")) r = ai->dbg_reset;
    else if (!strcmp(st, "text")) r = ai->dbg_text;
    else if (!strcmp(st, "done")) r = ai->dbg_done;
    else if (!strcmp(st, "on")) r = ai->dbg_switch;
    else if (!strcmp(st, "ping")) r = ai->dbg_test;
    else if (!strcmp(st, "btn")) r = ai->dbg_btn;
    if (!strcmp(st, "start") || !strcmp(st, "confirm") || !strcmp(st, "undo") || !strcmp(st, "stop") ||
        !strcmp(st, "cancel") || !strcmp(st, "deselect") || !strcmp(st, "reset") || !strcmp(st, "text") ||
        !strcmp(st, "done") || !strcmp(st, "on") || !strcmp(st, "ping") || !strcmp(st, "btn")) {
        if (frame == at && getenv("AFE_TRACE"))
            fprintf(stderr, "TRACE ai click %s rect=%.0f %.0f %.0f %.0f\n", st, r.x, r.y, r.w, r.h);
        /* 带说明的勾选框、开关：记下的矩形连说明文字一起，中心不在那个框上。点它左上角的那一块 */
        if (!strcmp(st, "text") || !strcmp(st, "on")) r = (cui_rect){ r.x, r.y, AFE_MIN(r.w, 20.0f), AFE_MIN(r.h, 20.0f) };
        selftest_click_rect(ui, r, frame, at);
    }
    if (frame >= at + 4) next = true;
}
#endif /* AFE_ENABLE_AI */

/* 收藏夹的管理窗口（ui_bookmarks.c）。bmgr 是只打开看一眼；bmgr-步骤+步骤… 依次做：
 *   open[:n]     打开窗口（先选中第 n 个收藏）
 *   menu         系统菜单栏 →「收藏夹」→「管理收藏夹…」
 *   tabmenu      标签页的右键菜单 →「跳转到收藏的文件夹 ›」→「管理收藏夹…」
 *   side:n       侧栏里第 n 个收藏上右键 →「管理收藏夹…」
 *   pick         点「添加…」。挑哪个文件夹由 AFE_SELFTEST_PICK 给：几个拿 | 隔开，挑一回用一个，- 是这一回取消了
 *   repath       点「更改…」（同上）
 *   row:n        点第 n 个收藏那一行；row2:n 点两下（进那个文件夹）
 *   name:<字>    点进名字那一栏，全选，打字；path:<字> 是路径那一栏；search:<字> 是搜索框
 *   remove / up / down  点那三个按钮；del 按 delete；knext / kprev 按 ↓ / ↑；enter / esc 按回车 / Esc
 *   bs           按一下退格（输入框里正在打字的时候）
 *   close        点「完成」
 * name:、path:、search: 冒号后面没字的，是全选以后按一下退格（把原来的删掉）
 * tabmenu、side:n 各占 290 / 130 帧（要等菜单出来），其余每步 16 帧。
 * 这些步骤会改收藏：书签文件由 AFE_BOOKMARKS_FILE 指到沙盒里，并且只在当前文件夹确实是调用方指定的时才做。
 * 全部做完 30 帧以后打转储（进了别的文件夹也算做完）*/
static void selftest_bmgr(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const char *in) {
    static char steps[16][160];
    static int nsteps, idx, armed;
    static uint64_t at;             /* 当前这一步从哪一帧开始 */
    afe_bmgr *m = &a->bmgr;
    if (frame == 5) {
        nsteps = idx = armed = 0;
        at = 60;
        const char *p = strchr(what, '-');
        for (const char *s = p ? p + 1 : ""; *s && nsteps < (int)(sizeof steps / sizeof steps[0]); ) {
            const char *plus = strchr(s, '+');
            size_t len = plus ? (size_t)(plus - s) : strlen(s);
            if (len >= sizeof steps[0]) len = sizeof steps[0] - 1;
            memcpy(steps[nsteps], s, len);
            steps[nsteps][len] = 0;
            nsteps++;
            if (!plus) break;
            s = plus + 1;
        }
        if (!nsteps) { snprintf(steps[0], sizeof steps[0], "open"); nsteps = 1; }   /* 光一个 bmgr：打开看一眼 */
        a->dump_after = 1000000;                 /* 什么时候打由这里定（转储另外还要等没有要盯的后台任务）*/
    }
    /* 全程自己约着下一帧（同属性那几个场景，见 wakeprops 前面的说明）*/
    cui_request_wakeup(ui, 0.02f);
    bool here = in && *in && !strcmp(afe_active(a)->dir.path, in);
    if (idx >= nsteps || !here) {
        if (!armed) { armed = 1; a->dump_after = (int)frame + 30; }
        return;
    }
    const char *st = steps[idx];
    uint64_t t = at;
    if (!strcmp(st, "tabmenu")) {                /* 右键菜单和级联菜单要从一开头就等着它们出来 */
        selftest_tab_jump(ui, a, frame, 0);
        selftest_click_rect(ui, a->dbg_fav[3], frame, 260);
        if (frame >= 290) { idx++; at = 290; }
        return;
    }
    if (frame < t) return;
    if (!strncmp(st, "side:", 5)) {
        int n = atoi(st + 5);
        cui_rect r = n >= 0 && n < 8 ? m->dbg_side[n] : (cui_rect){0, 0, 0, 0};
        if (frame == t + 1) cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        if (frame == t + 2) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == t + 3) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        selftest_click_rect(ui, m->dbg_side_menu, frame, t + 100);
        if (frame >= t + 130) { idx++; at = t + 130; }
        return;
    }
    if (!strcmp(st, "open")) afe_bmgr_open(a, -1);
    else if (!strncmp(st, "open:", 5)) afe_bmgr_open(a, atoi(st + 5));
    else if (!strcmp(st, "menu")) afe_native_menu_click("收藏夹", "管理收藏夹…");
    else if (!strcmp(st, "pick")) selftest_click_rect(ui, m->dbg_add, frame, t + 2);
    else if (!strcmp(st, "repath")) selftest_click_rect(ui, m->dbg_pick, frame, t + 2);
    else if (!strcmp(st, "remove")) selftest_click_rect(ui, m->dbg_remove, frame, t + 2);
    else if (!strcmp(st, "up")) selftest_click_rect(ui, m->dbg_up, frame, t + 2);
    else if (!strcmp(st, "down")) selftest_click_rect(ui, m->dbg_down, frame, t + 2);
    else if (!strcmp(st, "close")) selftest_click_rect(ui, m->dbg_close, frame, t + 2);
    else if (!strncmp(st, "row:", 4) || !strncmp(st, "row2:", 5)) {
        bool twice = !strncmp(st, "row2:", 5);
        int n = atoi(st + (twice ? 5 : 4));
        cui_rect r = n >= 0 && n < AFE_BOOKMARKS_MAX ? m->dbg_rows[n] : (cui_rect){0, 0, 0, 0};
        selftest_click_rect(ui, r, frame, t + 1);
        if (twice) selftest_click_rect(ui, r, frame, t + 7);
    } else if (!strncmp(st, "name:", 5) || !strncmp(st, "path:", 5) || !strncmp(st, "search:", 7)) {
        /* 点进输入框，全选，打字（打进去的字替掉原来选中的）*/
        cui_rect r = !strncmp(st, "name:", 5) ? m->dbg_name : !strncmp(st, "path:", 5) ? m->dbg_path : m->dbg_search;
        selftest_click_rect(ui, r, frame, t + 1);
        if (frame == t + 6) cui_input_key(ui, CUI_KEY_A, true, CUI_MOD_PRIMARY);
        if (frame == t + 7) cui_input_key(ui, CUI_KEY_A, false, CUI_MOD_PRIMARY);
        if (frame == t + 8) cui_input_key(ui, CUI_KEY_NONE, false, 0);   /* 松开 ⌘：按着它的时候打进去的字不算数 */
        if (*(strchr(st, ':') + 1)) {               /* 冒号后面没字：全选以后按一下退格，把原来的删掉 */
            if (frame == t + 11) cui_input_text(ui, strchr(st, ':') + 1);
        } else {
            if (frame == t + 11) cui_input_key(ui, CUI_KEY_BACKSPACE, true, 0);
            if (frame == t + 12) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
        }
    } else if (!strcmp(st, "del") || !strcmp(st, "bs") || !strcmp(st, "knext") || !strcmp(st, "kprev") ||
               !strcmp(st, "enter") || !strcmp(st, "esc")) {
        cui_key k = !strcmp(st, "del") ? CUI_KEY_DELETE : !strcmp(st, "bs") ? CUI_KEY_BACKSPACE :
                    !strcmp(st, "knext") ? CUI_KEY_DOWN : !strcmp(st, "kprev") ? CUI_KEY_UP :
                    !strcmp(st, "enter") ? CUI_KEY_ENTER : CUI_KEY_ESCAPE;
        if (frame == t + 4) cui_input_key(ui, k, true, 0);
        if (frame == t + 5) cui_input_key(ui, k, false, 0);
    }
    if (frame >= t + 16) { idx++; at = t + 16; }
}

static void selftest_step(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame) {
    if (!what) return;
    a->selftest = true;
    const char *arg = getenv("AFE_SELFTEST_ARG");    /* 第二个文件夹：粘贴、移动的目标 */
    if (!arg) arg = afe_active(a)->dir.path;
    /* 会动文件的场景只在当前目录确实是调用方指定的沙盒时才跑（AFE_SELFTEST_IN 是起始文件夹）：
     * 启动目录不对的时候宁可不跑，也别在别处拷贝、删除 */
    const char *in = getenv("AFE_SELFTEST_IN");
    bool in_src = in && !strcmp(in, afe_active(a)->dir.path);
    bool in_dst = !strcmp(arg, afe_active(a)->dir.path);

    /* AFE_DUMP_VIEW：把当前视图、后台任务进度和设置打到标准输出，给 selftest.sh 核对。
     * VIEW 行是统计，其后每行一个项目，选中的前面带 *；JOB 行是还在跑的后台任务；
     * BM 行是收藏夹里的文件夹，BMN 行是它的序号和自己起的名字（没起的是空的）；SET 行是设置里的值；
     * TERM 行是终端表（装没装、命令对不对得上）；
     * TAB 行是开着的标签页；NOTE 行是最近一次提示条的内容。
     * 默认等到第 40 帧之后、且没有要盯的后台任务的第一帧再打（结果不依赖机器快慢）；
     * 设了 AFE_DUMP_FRAME 就在那一帧准时打，用来看进行中的进度 */
    bool dump_now = false;
    if (getenv("AFE_DUMP_VIEW")) {
        if (getenv("AFE_DUMP_FRAME")) dump_now = (long)frame == atol(getenv("AFE_DUMP_FRAME"));
        else if (frame >= 40 && (long)frame >= a->dump_after && !a->dumped && !afe_jobs_waiting(a)) { dump_now = true; a->dumped = true; }
    }
    if (dump_now) dump_view(a, frame);
    cui_rect r = a->dbg_row_count > 0 ? a->dbg_row[0] : (cui_rect){0, 0, 0, 0};
    cui_rect r1 = a->dbg_row_count > 1 ? a->dbg_row[1] : r;
    float cx = r.x + r.w * 0.5f, cy = r.y + r.h * 0.5f;
    float cx1 = r1.x + r1.w * 0.5f, cy1 = r1.y + r1.h * 0.5f;

    if (!strcmp(what, "click")) {
        if (frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 12) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "menu")) {
        if (frame == 10) cui_input_mouse_move(ui, cx1, cy1);
        if (frame == 11) { cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true); }
        if (frame == 12) { cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false); }
    } else if (!strcmp(what, "open")) {
        if (frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (frame == 11 || frame == 13) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 12 || frame == 14) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "grid")) {
        if (frame == 5) afe_set_view(a, AFE_VIEW_GRID);
    } else if (!strcmp(what, "hidden")) {
        if (frame == 5) afe_toggle_hidden(a);
    } else if (!strcmp(what, "query")) {
        if (frame == 5) afe_set_query(a, "e");
    } else if (!strcmp(what, "dialog")) {
        if (frame == 5) afe_new_folder(a);
    } else if (!strcmp(what, "tabs")) {
        if (frame == 5) afe_new_tab(a);
    } else if (!strcmp(what, "shortcuts")) {
        if (frame == 5) a->dlg_shortcuts = true;
    } else if (!strcmp(what, "sort")) {
        if (frame == 5) afe_sort_click(a, AFE_SORT_MTIME);
    } else if (!strcmp(what, "sortmode") || !strcmp(what, "sortmodedesc")) {
        /* 按「权限」列排序：点表头一次升序，sortmodedesc 再点一次降序 */
        if (frame == 5) afe_sort_click(a, AFE_SORT_MODE);
        if (!strcmp(what, "sortmodedesc") && frame == 6) afe_sort_click(a, AFE_SORT_MODE);
    } else if (!strcmp(what, "execgrid") || !strcmp(what, "execnonegrid")) {
        /* 图标视图里可执行文件的徽标（execnonegrid 换到一个没有可执行文件的文件夹：不该有徽标）*/
        if (frame == 5) afe_set_view(a, AFE_VIEW_GRID);
    } else if (!strcmp(what, "execclick") || !strcmp(what, "execclickgrid")) {
        /* 点在「可执行」徽标上：和点在这一行（格子）别处一样，是选中这一项，徽标不吃掉这一下 */
        if (frame == 5) { a->dump_after = 160; if (!strcmp(what, "execclickgrid")) afe_set_view(a, AFE_VIEW_GRID); }
        selftest_click_rect(ui, a->dbg_exec, frame, 100);
    } else if (!strcmp(what, "empty")) {
        if (frame == 5) afe_set_query(a, "zzz-no-such-file");
    }
    else if (!strcmp(what, "cut")) {                 /* 以下都会动文件，见上面的 in_src / in_dst */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, true); }
    } else if (!strcmp(what, "gridcut")) {           /* 图标视图里剪切项的样子 */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, true); }
        if (frame == 6) afe_set_view(a, AFE_VIEW_GRID);
    } else if (!strcmp(what, "copy")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
    } else if (!strcmp(what, "move")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, true); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
    } else if (!strcmp(what, "cancel")) {          /* 粘贴后过一会儿点"取消" */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 8) afe_go(a, arg, true);
        if (in_dst && frame == 12) afe_paste(a);
        if (frame == 24) afe_job_cancel(a->jobs);
    } else if (!strcmp(what, "conflict")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 10) afe_paste(a);
    } else if (!strcmp(what, "keepboth")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); }
        if (in_src && frame == 10) afe_paste(a);
        if (frame == 14) afe_paste_resolve(a, AFE_CONFLICT_KEEP_BOTH);
    } else if (!strcmp(what, "duplicate")) {
        if (in_src && frame == 5) { afe_select_by_name(a, "报告.pdf"); afe_duplicate(a); }
    } else if (!strcmp(what, "delete")) {
        if (in_src && frame == 5) { afe_select_all(a); afe_delete(a); }
    } else if (!strcmp(what, "deletego")) {
        if (in_src && frame == 5) { afe_select_by_name(a, "a.txt"); afe_delete(a); }
        if (frame == 8) afe_delete_confirm(a);
    } else if (!strcmp(what, "deletefolder")) {
        /* 选中文件夹 sub 彻底删除：里面的 deeper、inner.txt 都得跟着没 */
        if (in_src && frame == 5) { afe_select_by_name(a, "sub"); afe_delete(a); }
        if (frame == 8) afe_delete_confirm(a);
    } else if (!strcmp(what, "newfile")) {
        if (in_src && frame == 5) afe_new_file(a);
    }
    /* 收藏夹：把第一行（sub 文件夹）按住拖到侧栏上再松手；(60, 300) 在侧栏里。
     * 书签文件由 AFE_BOOKMARKS_FILE 指到沙盒里，不会动到真的 */
    else if (!strcmp(what, "drag")) {
        if (in_src && frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (in_src && frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (in_src && frame == 12) cui_input_mouse_move(ui, 60, 300);
        if (in_src && frame == 16) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "dragmid")) {         /* 拖到侧栏上、还没松手：用来看浮层 */
        if (in_src && frame == 10) cui_input_mouse_move(ui, cx, cy);
        if (in_src && frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (in_src && frame == 12) cui_input_mouse_move(ui, 60, 300);
    } else if (!strcmp(what, "dragfile")) {        /* 把第二行（a.txt）拖到侧栏上：文件加不了 */
        if (in_src && frame == 10) cui_input_mouse_move(ui, cx1, cy1);
        if (in_src && frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (in_src && frame == 12) cui_input_mouse_move(ui, 60, 300);
        if (in_src && frame == 16) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "finderdrop")) {      /* 访达拖进来两个东西，落在侧栏上 */
        if (in_src && frame == 10) {
            static char p1[AFE_PATH_MAX], p2[AFE_PATH_MAX];
            snprintf(p1, sizeof p1, "%s/sub", in);
            snprintf(p2, sizeof p2, "%s/a.txt", in);
            const char *paths[2] = {p1, p2};
            cui_input_file_hover(ui, true, 60, 300);
            cui_input_file_drop(ui, paths, 2, 60, 300);
        }
    } else if (!strcmp(what, "finderhover")) {     /* 访达的文件正拖着悬在侧栏上 */
        if (frame >= 10 && frame <= 60) cui_input_file_hover(ui, true, 60, 300);
    } else if (!strcmp(what, "finderout")) {       /* 访达拖进来的东西落在了列表上，不在侧栏上 */
        if (in_src && frame == 10) {
            static char p1[AFE_PATH_MAX];
            snprintf(p1, sizeof p1, "%s/sub", in);
            const char *paths[1] = {p1};
            cui_input_file_drop(ui, paths, 1, 700, 500);
        }
    } else if (!strcmp(what, "bmremove")) {        /* 加两个书签，再移除第一个 */
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, in);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_save(a);
        }
        if (frame == 8) afe_bookmarks_remove(a, 0);
    }
    /* 设置与终端。都不会真的把终端打开：命令用的是 touch、true、sleep。
     * 以下凡是启动命令的都只在自己的沙盒里跑（in_src）*/
    else if (!strcmp(what, "settings")) {        /* 设置对话框的样子（截图）*/
        if (frame == 5) afe_settings_open(a);
    } else if (!strncmp(what, "settab", 6)) {   /* 临时调试：settab<数字> 点第 k 项；settabs:3,1,6 依次点这几项 */
        int seq[16], n = 0;
        if (what[6] == 's' || what[6] == 'f') {
            for (const char *p = what + 8; *p && n < 16; p++) {
                if (*p >= '0' && *p <= '6') seq[n++] = *p - '0';
            }
        } else if (what[6] >= '0' && what[6] <= '6') {
            seq[n++] = what[6] - '0';
        }
        if (frame == 5) { afe_settings_open(a); a->dump_after = 100 + (uint64_t)n * (what[6] == 'f' ? 3 : 40) + 60; }
        for (int i = 0; i < n; i++)
            selftest_click_rect(ui, a->dbg_set_tab[seq[i]], frame, 100 + (uint64_t)i * (what[6] == 'f' ? 3 : 40));
    } else if (!strncmp(what, "settabr", 7) && what[7] >= '0' && what[7] <= '6') {   /* 临时调试：走真的 AppKit 事件队列点第 k 项 */
        int k = what[7] - '0';
        if (frame == 5) { afe_settings_open(a); a->dump_after = 170; }
        if (frame == 20) afe_native_test_show_transparent();
        if (frame == 100 || frame == 103) {
            cui_rect r = a->dbg_set_tab[k];
            afe_native_test_ctrl_click(r.x + r.w * 0.5f, r.y + r.h * 0.5f, frame == 100, false);
        }
    } else if (!strcmp(what, "termscan")) {      /* 装了哪些终端 */
        if (frame == 5) afe_terminal_scan(a);
    } else if (!strcmp(what, "setpick")) {       /* 在设置框里点一个第三方终端的单选项。
                                                 * 截图模式头几十帧跑得飞快，对话框那时还在淡入，
                                                 * 所以等到第 100 帧再点，转储也要等点击之后 */
        if (frame == 5) { afe_settings_open(a); a->dump_after = 110; }
        selftest_click_rect(ui, a->dbg_set_tab[AFE_SET_TAB_TERMINAL], frame, 60);
        if (frame == 100) {
            cui_rect r = a->dbg_row[2];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "setkey")) {         /* ⌘, 打开设置 */
        if (frame == 5) cui_input_key(ui, CUI_KEY_COMMA, true, CUI_MOD_PRIMARY);
        if (frame == 6) cui_input_key(ui, CUI_KEY_COMMA, false, CUI_MOD_PRIMARY);
    } else if (!strcmp(what, "setterm")) {
        if (frame == 5) afe_settings_set(a, "terminal", afe_terminals[1].command);
    } else if (!strcmp(what, "setperf")) {
        if (frame == 5) afe_set_show_perf(a, false);
    } else if (!strcmp(what, "statusclick")) {     /* 点状态栏右下角的内存占用量：弹出「运行状态」 */
        if (frame == 5) a->dump_after = 160;        /* 转储要等点击以后（小窗淡入完的那一帧再看截图）*/
        if (frame == 100) {                         /* 照上一帧记下的矩形去点 */
            cui_rect r = a->dbg_status_pill;
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "statusesc")) {       /* 选着一项，开着「运行状态」按 Esc：只收起小窗，选中的不取消 */
        if (frame == 5) a->dump_after = 200;
        selftest_click_item(ui, a, frame, 20, 1, false, 0);   /* 第二行是 a.txt（第一行是文件夹 sub）*/
        if (frame == 60) a->status_open = true;
        if (frame == 150) cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
        if (frame == 151) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
    } else if (!strcmp(what, "selfres")) {      /* 「运行状态」小窗里的 CPU 占用：真的点开（同 statusclick），等读数量满一个整秒再打
                                                 * （量的是小窗淡入完了以后那一个整秒，没量出来之前是「—」）。内存占用量可能在设置里关过，先打开 */
        static double t0;                       /* 点开是哪一刻。按时间等，不看帧号：空闲的时候一帧多快看机器 */
        if (frame == 5) { afe_set_show_perf(a, true); a->dump_after = 100000; }
        if (frame == 100) {                     /* 照上一帧记下的矩形去点 */
            cui_rect r = a->dbg_status_pill;
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (frame == 103) t0 = now_ms();
        if (frame > 103 && now_ms() - t0 >= 1700.0) a->dump_after = (int)frame;   /* 小窗淡入半秒、再量一个整秒 */
    } else if (!strcmp(what, "selfbusy")) {     /* 同上，但小窗是直接打开的，并且从第 6 帧起每帧故意空转 25 毫秒：CPU 的读数该明显上去 */
        if (frame == 5) { afe_set_show_perf(a, true); a->dump_after = 75; a->status_open = true; }
        if (frame >= 6) {
            double t = now_ms();
            while (now_ms() - t < 25.0) { }
        }
    } else if (!strcmp(what, "setplace")) {         /* 在设置框里点「下载」的勾选框：从侧栏去掉；再点一下又回来 */
        if (frame == 5) { afe_settings_open(a); a->dump_after = 110; }
        selftest_click_rect(ui, a->dbg_set_tab[AFE_SET_TAB_SIDEBAR], frame, 60);
        if (frame == 100) {
            cui_rect r = a->dbg_row[5];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "places")) {          /* 设置里关掉三项之后的侧栏（截图）*/
        if (frame == 5) {
            afe_set_place_hidden(a, 3, true);
            afe_set_place_hidden(a, 6, true);
            afe_set_place_hidden(a, 7, true);
        }
    } else if (!strcmp(what, "placesall")) {      /* 个人收藏全关掉：连「个人收藏」这个标题也不显示（截图）*/
        if (frame == 5) for (int i = 0; i < afe_favorite_count; i++) afe_set_place_hidden(a, i, true);
    } else if (!strcmp(what, "setsessionclick")) {   /* 在设置框里点掉"启动时恢复上次的标签页"（同 setpick，要等淡入结束）*/
        if (frame == 5) { afe_settings_open(a); a->dump_after = 110; }
        if (frame == 100) {
            cui_rect r = a->dbg_row[4];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "termopen")) {      /* 给的是文件：在它所在的文件夹里执行 */
        if (in_src && frame == 5) {
            char file[AFE_PATH_MAX];
            snprintf(file, sizeof file, "%s/sub/inner.txt", in);
            afe_settings_set(a, "terminal", "/usr/bin/touch {path}/标记6.txt");
            afe_terminal_open(a, file);
        }
    } else if (!strcmp(what, "termrun")) {       /* 各种写法的命令，{path} 都换得对 */
        if (in_src && frame == 5) {
            static char dir[AFE_PATH_MAX], file[AFE_PATH_MAX], cmd[AFE_SET_VALUE_MAX];
            snprintf(dir, sizeof dir, "%s/it's $HOME \"q\" (x)", in);
            afe_launch_command(a, "/usr/bin/touch {path}/标记1.txt", dir, "测试", NULL, false);
            afe_launch_command(a, "/usr/bin/touch \"{path}/标记 2.txt\"", dir, "测试", NULL, false);
            afe_launch_command(a, "'/usr/bin/touch' {path}/标记3.txt", dir, "测试", NULL, false);
            afe_launch_command(a, "/usr/bin/touch {path}/it\\'s.txt", dir, "测试", NULL, false);
            snprintf(cmd, sizeof cmd, "/usr/bin/touch -r %s/a.txt", in);   /* 没写 {path}：路径放最后 */
            snprintf(file, sizeof file, "%s/b.txt", in);
            afe_launch_command(a, cmd, file, "测试", NULL, false);
        }
    } else if (!strcmp(what, "termfail")) {      /* 命令跑起来了但没成功：把它自己的报错拿到提示条里 */
        if (in_src && frame == 5) afe_launch_command(a, "/usr/bin/touch /afe-no-such-dir/x", in, "打开终端", NULL, false);
    } else if (!strcmp(what, "termnoprogram")) {
        if (in_src && frame == 5) afe_launch_command(a, "/afe/no/such/program {path}", in, "打开终端", NULL, false);
    } else if (!strcmp(what, "termquote")) {     /* 引号没成对：根本不启动 */
        if (in_src && frame == 5) afe_launch_command(a, "/usr/bin/touch \"abc", in, "打开终端", NULL, false);
    } else if (!strcmp(what, "termsuccess")) {   /* 设置里的"试一下"：成功也说一声 */
        if (in_src && frame == 5) afe_launch_command(a, "/usr/bin/true", in, "打开终端", NULL, true);
    } else if (!strcmp(what, "termmissing")) {   /* 选中的终端已经不在了：挑一个这台机器上没装的 */
        static bool done;
        if (in_src && frame == 5) afe_terminal_scan(a);
        if (in_src && frame > 5 && frame < 80 && !done && !a->term_scanning) {
            for (int i = 0; i < afe_terminal_count; i++) {
                if (a->term_found & (1u << i)) continue;
                afe_settings_set(a, "terminal", afe_terminals[i].command);
                afe_terminal_open(a, in);
                break;
            }
            done = true;
        }
    } else if (!strcmp(what, "termopenfail")) { /* 自己改的命令里应用不存在：把 open 的话转给用户 */
        if (in_src && frame == 5) {
            afe_settings_set(a, "terminal", "open -b com.example.no-such-terminal {path}");
            afe_terminal_open(a, in);
        }
    }
    /* 标签页。只读目录、不动文件：in 是起始文件夹（第一个标签页），arg 是第二个 */
    else if (!strcmp(what, "tablook")) {         /* 三个标签页：锁定的、带颜色的（截图）*/
        if (frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            afe_tab_insert(a, arg, 2);
            afe_tab_insert(a, sub, 1);           /* 现在开着的是它 */
            a->tabs[0].locked = true;            /* 直接改，不要提示条 */
            a->tabs[0].color = 4;
            a->tabs[1].color = 1;
            a->tabs[2].color = 6;
        }
    } else if (!strcmp(what, "tabmenu")) {       /* 右键点第一个标签页，再点菜单里的"关闭其他标签页" */
        if (frame == 5 || frame == 6) afe_new_tab(a);
        if (frame == 5) a->dump_after = 230;
        if (frame == 100) {
            cui_rect r = a->tab_rects[0];
            cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 200) {
            cui_rect r = a->dbg_row[3];          /* 菜单项"关闭其他标签页"上一帧的矩形 */
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 201) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 202) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "tablock")) {       /* 锁定的标签页里打开文件夹：另开一个标签页 */
        if (frame == 5) a->tabs[0].locked = true;
        if (frame == 8) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            afe_go(a, sub, true);
        }
        if (frame == 14) afe_up(a);              /* 新开的那个没锁：它自己回上一级，不再多开 */
        if (frame == 20) a->tabs[0].locked = false;
        if (frame == 24) afe_switch_tab(a, 0);
        if (frame == 28) {                       /* 解除锁定以后，它自己进去 */
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            afe_go(a, sub, true);
        }
    } else if (!strcmp(what, "tabclose")) {      /* 成批关闭：锁定的不动 */
        if (frame == 5) {
            char sub[AFE_PATH_MAX], home[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            const char *h = getenv("HOME");
            snprintf(home, sizeof home, "%s", h ? h : "/");
            afe_tab_insert(a, arg, 1);           /* [SRC, DST*] */
            a->tabs[1].locked = true;
            afe_tab_insert(a, home, 2);          /* [SRC, DST(锁), home*] */
            afe_tab_insert(a, sub, 3);           /* [SRC, DST(锁), home, sub*] */
        }
        if (frame == 10) afe_close_tabs(a, 2, AFE_CLOSE_LEFT);    /* home 左边的 SRC 关了，锁定的 DST 留着 */
        if (frame == 14) afe_close_tabs(a, 1, AFE_CLOSE_RIGHT);   /* home 右边的 sub 关了 */
        if (frame == 18) afe_close_tabs(a, 0, AFE_CLOSE_OTHERS);  /* 只剩锁定的 DST */
        if (frame == 22) afe_close_tabs(a, 0, AFE_CLOSE_LEFT);    /* 左边什么都没有 */
    } else if (!strcmp(what, "tabdup")) {        /* 复制标签页；挪动标签页时开着的跟着走 */
        if (frame == 5) afe_tab_insert(a, arg, 1);          /* [SRC, DST*] */
        if (frame == 8) afe_duplicate_tab(a, 0);            /* [SRC, SRC*, DST]：复制出来的开在它右边 */
        if (frame == 14) afe_move_tab(a, 1, 2);             /* [SRC, DST, SRC*]：拖的就是开着的那页 */
        if (frame == 20) {                                  /* [SRC*, SRC, DST]：挪别的标签页，开着的只是被挤到旁边 */
            afe_switch_tab(a, 0);
            afe_move_tab(a, 2, 0);
        }
    } else if (!strcmp(what, "tabcolor")) {      /* 给标签页选颜色，走真的路径：右键 → 「颜色…」→ 点色块。两个标签页各来一次 */
        if (frame == 5) { afe_tab_insert(a, arg, 1); a->dump_after = 660; }   /* [SRC, DST*] */
        selftest_tab_color_open(ui, a, frame, 100, 0);
        selftest_tab_swatch(ui, a, frame, 300, 5);
        selftest_tab_color_open(ui, a, frame, 400, 1);
        selftest_tab_swatch(ui, a, frame, 600, 2);
    } else if (!strcmp(what, "tabpick")) {       /* 选择框开着的样子（截图）*/
        if (frame == 5) { afe_set_tab_color(a, 0, 3); a->dump_after = 270; }
        selftest_tab_color_open(ui, a, frame, 100, 0);
    } else if (!strcmp(what, "tabcoloresc")) {   /* 选择框开着的时候按 Esc：收起来，颜色不动 */
        if (frame == 5) { afe_set_tab_color(a, 0, 4); a->dump_after = 320; }
        selftest_tab_color_open(ui, a, frame, 100, 0);
        if (frame == 260 || frame == 261) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 260, 0);
    } else if (!strcmp(what, "tabcolornone")) {  /* 点第一块（无颜色）：把原来涂的颜色擦掉 */
        if (frame == 5) { afe_set_tab_color(a, 0, 4); a->dump_after = 360; }
        selftest_tab_color_open(ui, a, frame, 100, 0);
        selftest_tab_swatch(ui, a, frame, 300, 0);
    } else if (!strcmp(what, "tabcolormove")) {  /* 挑到一半前面插进来一个标签页：颜色还涂在原来那个标签页上 */
        if (frame == 5) { afe_tab_insert(a, arg, 1); a->dump_after = 460; }   /* [SRC, DST*]：给第二个挑 */
        selftest_tab_color_open(ui, a, frame, 100, 1);
        if (frame == 300) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", a->tabs[0].dir.path);
            afe_tab_insert(a, sub, 0);                      /* [sub*, SRC, DST]：它挪到了第三个 */
        }
        selftest_tab_swatch(ui, a, frame, 400, 2);
    } else if (!strcmp(what, "tabcolorclose")) { /* 挑到一半那个标签页关掉了：选择框收起来，谁也不涂 */
        if (frame == 5) { afe_tab_insert(a, arg, 1); a->dump_after = 360; }   /* [SRC, DST*] */
        selftest_tab_color_open(ui, a, frame, 100, 1);
        if (frame == 300) afe_close_tab(a, 1);
    } else if (!strcmp(what, "tabdrop") || !strcmp(what, "tabdropend") || !strcmp(what, "tabdropfile")) {
        /* 把列表第一行（sub 文件夹，tabdropfile 是 a.txt）拖到标签栏上 */
        bool onto_tab = !strcmp(what, "tabdrop"), file = !strcmp(what, "tabdropfile");
        if (frame == 5) { afe_new_tab(a); a->dump_after = 230; }   /* [SRC, home*] */
        if (frame == 6) afe_switch_tab(a, 0);
        if (frame == 100) {
            cui_rect r = a->dbg_row[file];     /* 第一行是 sub，第二行是 a.txt */
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) {
            if (onto_tab) {
                cui_rect r = a->tab_rects[0];    /* 压在第一个标签页上：开在它右边 */
                cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
            } else {                             /* 标签栏右边的空白处：开在最后 */
                cui_rect s = a->tab_strip;
                cui_input_mouse_move(ui, s.x + s.w - 60, s.y - 16);
            }
        }
        if (frame == 106) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
    } else if (!strcmp(what, "tabfinderdrop")) { /* 访达拖一个文件夹进来，落在第一个标签页上 */
        if (frame == 5) { afe_new_tab(a); a->dump_after = 230; }   /* [SRC, home*] */
        if (frame == 60) {
            static char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);   /* in 是起始文件夹（第一个标签页）；现在开着的是后加的那个 */
            const char *paths[1] = { sub };
            cui_rect r = a->tab_rects[0];
            cui_input_file_drop(ui, paths, 1, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
        }
    } else if (!strcmp(what, "tabdropmid")) {    /* 拖着文件夹悬在标签栏上（截图浮层）*/
        if (frame == 5) afe_new_tab(a);
        if (frame == 6) afe_switch_tab(a, 0);
        if (frame == 100) {
            cui_rect r = a->dbg_row[0];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) {
            cui_rect r = a->tab_rects[0];
            cui_input_mouse_move(ui, r.x + r.w * 0.4f, r.y + r.h * 0.5f);
        }
    }
    /* 收藏夹。只读目录、不动别的文件，但要往收藏里加几项：书签文件由 AFE_BOOKMARKS_FILE 指到沙盒里，
     * 所以这些场景只在起始文件夹确实是调用方指定的（in_src）时才跑。in 是第一个标签页的文件夹，arg 是第二个 */
    else if (!strcmp(what, "favmenu")) {          /* 系统菜单栏的「收藏夹」：点一个收藏，开着的标签页就过去 */
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_add(a, arg);
            afe_bookmarks_save(a);
            a->dump_after = 260;
        }
        if (frame == 200) afe_native_menu_click("收藏夹", "sub");   /* 点收藏夹里的第一项 */
    } else if (!strcmp(what, "favkey")) {         /* ⌘B：收藏，再按一次取消；侧栏里本来就有的收藏不了 */
        static bool armed = false;
        if (in_src && frame == 5) armed = true;   /* 只在自己的沙盒里按 ⌘B */
        if (armed && (frame == 10 || frame == 40 || frame == 60 || frame == 90))
            cui_input_key(ui, CUI_KEY_B, true, CUI_MOD_PRIMARY);
        if (armed && (frame == 11 || frame == 41 || frame == 61 || frame == 91))
            cui_input_key(ui, CUI_KEY_B, false, CUI_MOD_PRIMARY);
        if (armed && frame == 30) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_go(a, sub, true);
        }
        if (armed && frame == 80) {
            const char *home = getenv("HOME");
            afe_go(a, home ? home : "/", true);
        }
        if (armed && frame == 110) afe_go(a, in, true);
        if (frame == 5) a->dump_after = 150;
    } else if (!strcmp(what, "favopen") || !strcmp(what, "favjump") || !strcmp(what, "favclose") ||
               !strcmp(what, "favstay") || !strcmp(what, "favempty") || !strcmp(what, "favjumplock")) {
        /* 标签页的右键菜单 → 鼠标停在「跳转到收藏的文件夹」上，级联菜单就展开了。
         * 两个标签页 [起始文件夹, 个人文件夹*]，右键点的是没开着的第一个：跳转过去以后要切到它 */
        bool empty = !strcmp(what, "favempty");
        if (in_src && frame == 5) {
            if (!empty) {
                char sub[AFE_PATH_MAX];
                snprintf(sub, sizeof sub, "%s/sub", in);
                afe_bookmarks_add(a, sub);
                afe_bookmarks_add(a, arg);
                afe_bookmarks_save(a);
            }
            afe_new_tab(a);
            a->tabs[0].locked = !strcmp(what, "favjumplock");
            a->dump_after = 330;
        }
        selftest_tab_jump(ui, a, frame, 0);
        if (!strcmp(what, "favjump") || !strcmp(what, "favjumplock"))
            selftest_click_rect(ui, a->dbg_fav[1], frame, 260);                             /* 级联菜单的第一项 */
        if (!strcmp(what, "favstay")) selftest_click_rect(ui, a->dbg_fav[0], frame, 260);   /* 「跳转到」这一项本身 */
        if (!strcmp(what, "favempty")) selftest_click_rect(ui, a->dbg_fav[2], frame, 260);  /* 「收藏这个文件夹」 */
        if (!strcmp(what, "favclose") && frame == 260) {                                    /* 挪到别的菜单项上 */
            cui_rect r = a->dbg_row[3];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
    } else if (!strcmp(what, "favmany")) {        /* 收藏得多了，级联菜单里要滚动：滚到底，点最后一项 */
        if (in_src && frame == 5) {
            afe_bookmarks_add(a, in);             /* 起始文件夹自己也收藏了：底下就不列「收藏这个文件夹」*/
            const char *dir = getenv("AFE_SELFTEST_FAV");   /* 里面是 f01、f02……（selftest.sh 建的）*/
            for (int i = 1; i <= 40 && dir; i++) {
                char p[AFE_PATH_MAX];
                snprintf(p, sizeof p, "%s/f%02d", dir, i);
                if (afe_op_is_dir(p)) afe_bookmarks_add(a, p);
            }
            afe_bookmarks_save(a);
            afe_new_tab(a);
            a->dump_after = 360;
        }
        selftest_tab_jump(ui, a, frame, 0);
        if (frame == 240) {                                /* 鼠标挪进级联菜单（停在第一项上）*/
            cui_rect r = a->dbg_fav[1];
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 260) cui_input_scroll(ui, 0, -40);     /* 滚到底 */
        selftest_click_rect(ui, a->dbg_fav[2], frame, 300); /* 最后一项 */
    } else if (!strcmp(what, "favedge")) {        /* 标签页开到右边了：右键菜单贴着窗口右缘，级联菜单改往左展开（截图）*/
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_add(a, arg);
            afe_bookmarks_save(a);
            const char *dir = getenv("AFE_SELFTEST_FAV");
            for (int i = 1; i <= 7 && dir; i++) {         /* 连同起始文件夹一共 8 个标签页 */
                char p[AFE_PATH_MAX];
                snprintf(p, sizeof p, "%s/f%02d", dir, i);
                if (afe_op_is_dir(p)) afe_tab_insert(a, p, -1);
            }
            a->dump_after = 330;
        }
        selftest_tab_jump(ui, a, frame, a->tab_count - 1);
    } else if (!strcmp(what, "favmenutoggle")) {  /* 系统菜单栏「收藏夹」里的「收藏当前文件夹」，点两次 */
        if (frame == 5) a->dump_after = 440;
        if (frame == 200) afe_native_menu_click("收藏夹", "收藏当前文件夹");
        if (frame == 380) afe_native_menu_click("收藏夹", "取消收藏当前文件夹");
    } else if (!strcmp(what, "favlabels")) {      /* 两个同名的收藏：名字里带上上一级才分得清 */
        if (in_src && frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_bookmarks_add(a, sub);
            snprintf(sub, sizeof sub, "%s/sub", arg);
            afe_bookmarks_add(a, sub);
            afe_bookmarks_add(a, arg);
            afe_bookmarks_save(a);
        }
    }
    /* 前往文件夹。只读目录、不动文件：输入的路径都指到沙盒里（in 是起始文件夹，arg 是第二个）。
     * 每个场景打开对话框、打字、回车，看开出来的标签页对不对 */
    else if (!strcmp(what, "gotoabs") || !strcmp(what, "gotospace") || !strcmp(what, "gotoquote") ||
             !strcmp(what, "gotorel") || !strcmp(what, "gotorelname") || !strcmp(what, "gototilde") ||
             !strcmp(what, "gotodot") || !strcmp(what, "gotobad") || !strcmp(what, "gotoempty") || !strcmp(what, "gotofile") ||
             !strcmp(what, "gotohidden") || !strcmp(what, "gotofull") || !strcmp(what, "gotokey")) {
        static char text[AFE_PATH_MAX + 16];
        static bool armed = false;
        if (in_src && frame == 5) armed = true;      /* 开满标签页之后当前目录就不是起始文件夹了，先把许可记下来 */
        if (in_src && frame == 5) {
            if (!strcmp(what, "gotoabs"))            snprintf(text, sizeof text, "%s/", arg);
            else if (!strcmp(what, "gotospace"))      snprintf(text, sizeof text, "  %s  ", arg);
            else if (!strcmp(what, "gotoquote"))      snprintf(text, sizeof text, "\"%s\"", arg);
            else if (!strcmp(what, "gotorel"))        snprintf(text, sizeof text, "./sub/../sub/");
            else if (!strcmp(what, "gotorelname"))    snprintf(text, sizeof text, "sub");
            else if (!strcmp(what, "gotodot"))         snprintf(text, sizeof text, "./.hid");
            else if (!strcmp(what, "gototilde"))      snprintf(text, sizeof text, "~");
            else if (!strcmp(what, "gotobad"))        snprintf(text, sizeof text, "/no/such/dir/");
            else if (!strcmp(what, "gotofile"))       snprintf(text, sizeof text, "%s/a.txt", in);
            else if (!strcmp(what, "gotohidden"))     snprintf(text, sizeof text, "%s/.hid/.secret", in);
            else if (!strcmp(what, "gotofull"))       snprintf(text, sizeof text, "%s", arg);
            else                                     text[0] = 0;
        }
        if (in_src && frame == 5 && !strcmp(what, "gotofull"))
            for (int i = 0; i < AFE_MAX_TABS - 1; i++) afe_tab_insert(a, arg, -1);   /* 把标签页开满 */
        if (frame == 5 && !strcmp(what, "gotokey")) { /* 用 ⌘⇧G 打开，不走函数 */
            cui_input_key(ui, CUI_KEY_G, true, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
            a->dump_after = 220;
            snprintf(text, sizeof text, "%s", arg);
        }
        if (frame == 6 && !strcmp(what, "gotokey")) cui_input_key(ui, CUI_KEY_G, false, CUI_MOD_PRIMARY | CUI_MOD_SHIFT);
        if (frame == 7 && !strcmp(what, "gotokey")) cui_input_key(ui, CUI_KEY_NONE, false, 0);   /* 松开 ⌘⇧，不然打进去的字被当成快捷键 */
        if (!strcmp(what, "gotokey")) {
            if (frame == 100) cui_input_text(ui, text);
            if (frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
            if (frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
        } else {
            selftest_goto(ui, a, frame, armed ? text : "");
        }
    } else if (!strcmp(what, "gotodotdot")) {     /* 在起始文件夹的 sub 里输入 ..：开的是上一级 */
        static bool armed = false;
        if (in_src && frame == 5) {                /* 进了 sub 以后当前目录就不是起始文件夹了，先把许可记下来 */
            armed = true;
            a->dump_after = 220;
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", in);
            afe_go(a, sub, true);
        }
        if (armed && frame == 8) afe_goto_open(a);
        if (armed && frame == 100) cui_input_text(ui, "..");
        if (armed && frame == 130) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
        if (armed && frame == 131) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
    } else if (!strcmp(what, "gotolook")) {       /* 对话框刚打开、还没输入的样子（截图）*/
        if (frame == 5) afe_goto_open(a);
    } else if (!strcmp(what, "gomenu")) {         /* 系统菜单「前往」里的「前往文件夹…」*/
        if (frame == 5) a->dump_after = 200;
        if (frame == 100) afe_native_menu_click("前往", "前往文件夹…");
    } else if (!strcmp(what, "nmenu")) {          /* 系统菜单栏里的内容（什么都没选、什么都没拷贝）*/
        if (frame == 5) a->dump_after = 120;
    } else if (!strcmp(what, "nmenustate")) {     /* 全选、拷贝以后：编辑里的几项能点了 */
        if (in_src && frame == 5) { afe_select_all(a); afe_clip_copy(a, false); a->dump_after = 120; }
    } else if (!strcmp(what, "nmenudialog")) {    /* 设置框开着：应用自己的菜单项都灰了 */
        if (frame == 5) { afe_settings_open(a); a->dump_after = 120; }
    } else if (!strcmp(what, "nmenuact")) {       /* 在系统菜单里选两项：新建标签页、换成图标视图 */
        if (frame == 5) a->dump_after = 200;
        if (frame == 60) afe_native_menu_click("文件", "新建标签页");
        if (frame == 90) afe_native_menu_click("显示", "图标视图");
    } else if (!strcmp(what, "nkey")) {           /* ⌘W 归系统菜单，⌘T 归 CUI 的窗口视图：各只处理一次 */
        if (in_src && frame == 5) { afe_tab_insert(a, arg, 1); a->dump_after = 200; }   /* [起始文件夹, 第二个*] */
        if (frame == 60) a->dbg_key[0] = afe_native_test_key("w", 1);                    /* 关掉开着的第二个 */
        if (frame == 62) cui_input_key(ui, CUI_KEY_NONE, false, 0);                       /* 松开 ⌘ */
        if (frame == 120) a->dbg_key[1] = afe_native_test_key("t", 1);                   /* 新开一张，在最后 */
        if (frame == 122) cui_input_key(ui, CUI_KEY_NONE, false, 0);
    } else if (!strcmp(what, "nkeyclose")) {      /* 只剩一张标签页时按 ⌘W：关窗口（程序退出，截不到图）*/
        if (frame == 60) a->dbg_key[0] = afe_native_test_key("w", 1);
    }
#ifdef AFE_ENABLE_AI
    else if (!strcmp(what, "skillrun")) {         /* 声明式技能：右键 a.txt 走真的菜单路径（菜单开着=截图为
                                                   * 证），转换走 afe_skill_run——和菜单项同一个入口。
                                                   * 合成点击对滚动容器的坐标差是已知的脆弱点，不赌坐标 */
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 100) { cui_rect r = a->dbg_row[0]; r.y += 1.0f * AFE_ROW_H;   /* 第二行：b.txt（第一行是 a.txt）*/
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 150) afe_skill_run(a, 0);    /* 第一个技能：转换为 Markdown */
        if (frame == 152) a->dump_after = frame + 40;   /* 转换是后台任务：收工再打转储 */
    }
    else if (!strcmp(what, "skillclip")) {        /* manifest 写了 user 模板和 "output":"clipboard" 的技能：
                                                   * 右键 b.txt 走真的菜单路径，转换走 afe_skill_run（和菜单项同一个
                                                   * 入口）。回答不落盘、进剪贴板：自测用 pbpaste 对答案，正好断言
                                                   * 「发给模型的就是渲染后的模板」（假模型 mock-echo 把 user 消息原样带回）*/
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 100) { cui_rect r = a->dbg_row[0]; r.y += 1.0f * AFE_ROW_H;   /* 第二行：b.txt */
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->dump_after = frame + 40;
    }
    else if (!strcmp(what, "skillbin")) {         /* 模板里的 {{content}} 遇上二进制：换成一句说明，不装作读过。
                                                   * 没写 output 的技能照旧落在旁边的 .md 里（mock-echo 把收到的
                                                   * user 消息原样带回，.md 的内容就是渲染后的模板）；不赌行序，按名字选中 */
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "blob.bin");
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->dump_after = frame + 40;
    }
    else if (!strcmp(what, "skillimg") || !strcmp(what, "skillimgfifo")) {
        /* 按名字选中 logo.png。同一路径分别放普通文件和管道，测试图片输入和类型检查。 */
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "logo.png");
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152) a->dump_after = frame + 40;
    }
    else if (!strncmp(what, "skillpanelhist", 14)) {  /* 对话历史：b.txt 上总结一场，再换 a.txt 总结
                                                       *（b.txt 那场收进历史，当前变成 a.txt 的）。
                                                       * 后缀 pick 再从最近对话切回 b.txt 那场。
                                                       * 放在 skillpanel 那条之前：历史场景的名字以
                                                       * "skillpanel" 开头，前缀匹配会先吞掉它 */
        bool pick = !strcmp(what, "skillpanelhistpick");
        static bool ran1, ran2, done_all;
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "b.txt");
        if (frame == 150) afe_skill_run(a, 0);
        if (!ran1 && frame >= 300 && a->ai->result && !a->ai->skill_job && !a->ai->result->follow) {
            ran1 = true;
            afe_select_by_name(a, "a.txt");
        }
        if (ran1 && !ran2 && frame >= 350) { ran2 = true; afe_skill_run(a, 0); }
        if (ran2 && !done_all && a->ai->result && !a->ai->skill_job && !a->ai->result->follow) {
            done_all = true;
            if (pick) afe_ai_history_pick(a, 0);   /* 切回最近一场：b.txt 的对话 */
            a->dump_after = frame + 30;
        }
    }
    else if (!strncmp(what, "skillpanel", 10)) {  /* output=panel 的技能：回答挂进右边的 AI 面板（跟重命名
                                                   * 任务同一个框），Markdown 渲染、面板自己打开。后缀 copy
                                                   * 到点上点「复制」（剪贴板对答案），done 点「完成」（清掉
                                                   * 结果、面板收起），follow 追问一句（新的一轮，回答流式回
                                                   * 来），regen 重新生成。不赌行序，按名字选中 */
        bool copy = !strcmp(what, "skillpanelcopy"), done = !strcmp(what, "skillpaneldone");
        bool follow = !strcmp(what, "skillpanelfollow"), regen = !strcmp(what, "skillpanelregen");
        static bool followed;                          /* 只触发一次（每个场景是独立的进程）*/
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 100) afe_select_by_name(a, "b.txt");
        if (frame == 150) afe_skill_run(a, 0);
        if (frame == 152 && !copy && !done && !follow && !regen) a->dump_after = frame + 60;   /* 转换收工、面板画出来就打转储 */
        if (copy) { selftest_click_rect(ui, a->ai->dbg_copy, frame, 240); if (frame == 242) a->dump_after = frame + 40; }
        if (done) { selftest_click_rect(ui, a->ai->dbg_result_done, frame, 240); if (frame == 242) a->dump_after = frame + 40; }
        /* 追问 / 重新生成：等第一场回答挂出来了再触发（流式要一两秒），收工再打转储 */
        if (follow && frame >= 200 && !followed && a->ai->result && !a->ai->result->follow && !a->ai->skill_job) {
            followed = true;
            afe_ai_result_follow(a, "一句话概括一下");
            a->dump_after = frame + 600;
        }
        if (regen && frame >= 200 && !followed && a->ai->result && !a->ai->result->follow && !a->ai->skill_job) {
            followed = true;
            afe_ai_result_regenerate(a);
            a->dump_after = frame + 600;
        }
    }
    else if (!strcmp(what, "aimodelpick")) {      /* 模型选择器画在面板上；换模型走 afe_ai_model_use
                                                   * （选择器选中那一下的同一个入口）：名单、当前模型都该存住 */
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 150) { afe_ai_model_use(a, "mock-echo"); a->dump_after = frame + 30; }
    }
    else if (!strcmp(what, "renamemenu")) {       /* 智能重命名现在是 kind=rename 的技能：右键 →
                                                   * AI 智能操作 › 技能项，点下去建的是同一个重命名任务、
                                                   * 开的是同一个面板；「开始分析」发的 system 就是 SKILL.md
                                                   * （mock 抓到的请求体里找得到标志句） */
        if (frame == 5) a->dump_after = 1000000;
        if (frame == 60) afe_select_only(a, afe_active(a)->dir.view[0]);
        if (frame == 100) { cui_rect r = a->dbg_row[0];   /* 右键第一行（选中的就是它）*/
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 200) { cui_rect r = a->ai->dbg_row;   /* 停在「AI 智能操作」上：级联菜单展开 */
                            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f); }
        selftest_click_rect(ui, a->ai->dbg_skill[0], frame, 300);
        selftest_click_rect(ui, a->ai->dbg_start, frame, 380);
        if (frame == 382) a->dump_after = frame + 300;   /* 分析是后台任务：收工再打转储 */
    }
    else if (!strcmp(what, "aimenupack")) {       /* 设置「AI 菜单」栏：识别 meta.json + skills/ 技能包，点开关关闭 */
        if (frame == 5) { afe_settings_open(a); a->dump_after = 180; }
        selftest_click_rect(ui, a->dbg_set_tab[AFE_SET_TAB_AI_MENUS], frame, 70);
        selftest_click_rect(ui, a->ai->dbg_pack_sw[0], frame, 120);
    }
    else if (!strcmp(what, "aimenudisabled") || !strcmp(what, "aimenuenabled")) { /* 对照技能包开关前后的级联菜单 */
        if (frame == 5) a->dump_after = 200;
        if (frame == 100) { cui_rect r = a->dbg_row[0]; r.y += 1.0f * AFE_ROW_H;
                            cui_input_mouse_move(ui, r.x + 120.0f, r.y + r.h * 0.5f); }
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
        if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
        if (frame == 140) {
            cui_rect r = a->ai->dbg_row;
            cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
    }
#endif
    else if (!strcmp(what, "residentclose")) {  /* 常驻：⌘W 关最后一张只是把窗口收起来，程序还在（转储打得出来就是还活着）*/
        if (frame == 5) a->dump_after = 150;
        if (frame == 60) a->dbg_key[0] = afe_native_test_key("w", 1);
        if (frame == 62) cui_input_key(ui, CUI_KEY_NONE, false, 0);
    } else if (!strcmp(what, "residentset")) {    /* 设置里的「常驻系统状态栏」：勾选框画出来了（dbg_resident 有矩形）。
                                                   * 切换走真的 afe_set_resident（和勾选框同一个入口）：存盘 + 当场换
                                                   * 激活策略。设置框按时间淡入，先等它稳；点选框的坐标是滚动区
                                                   * 内容系的，合成鼠标点击对不上面板，所以不走点击 */
        if (frame == 5) { afe_settings_open(a); a->dump_after = 150; }
        if (frame == 100) afe_set_resident(a, !afe_resident_on(a));   /* 沙盒里种的是关：这一下开起来 */
    } else if (!strcmp(what, "titlehit")) {       /* 没有标题栏：按在标题栏那一行的空白处拖窗口，按在控件上不拖 */
        if (frame == 5) a->dump_after = 120;
        if (frame == 60) selftest_title_hits(a);
    } else if (!strcmp(what, "titledialog")) {    /* 对话框开着：那一行哪儿都不拖 */
        if (frame == 5) { afe_settings_open(a); a->dump_after = 120; }
        if (frame == 60) selftest_title_hits(a);
    } else if (!strncmp(what, "marquee", 7)) {
        /* 框选：在文件区域的空白处按下左键、拖出一个矩形，碰到的项目被选中。
         * 鼠标的动作分帧：挪到起点、按下、挪到终点、隔一会儿松开。起点是内容下面的空白，
         * 终点是某一行（图标视图是某个格子）的中间 */
        afe_pane *mp = afe_active(a);
        bool add = !strcmp(what, "marqueeadd"), esc = !strcmp(what, "marqueeesc");
        bool grid = !strncmp(what, "marqueegrid", 11), scroll = !strncmp(what, "marqueescroll", 13);
        bool hold = strstr(what, "hold") != NULL;                 /* 一直按着不松：截图里看那个矩形 */
        if (frame == 5) {
            a->dump_after = scroll ? 720 : 220;
            if (grid) afe_set_view(a, AFE_VIEW_GRID);
            if (add) afe_select_only(a, mp->dir.view[0]);          /* 原来选着第一行：加选以后它还得在 */
            if (esc) afe_select_only(a, mp->dir.view[1]);          /* 取消框选以后还原成它 */
            /* marqueescrollinstant：系统设了"减少动效"，滚动是一步到位的，自动滚动也得跟得上 */
            if (!strcmp(what, "marqueescrollinstant")) cui_set_reduced_motion(ui, true);
        }
        if (add && (frame == 10 || frame == 142))                  /* 按着 ⌘ 框选 */
            cui_input_key(ui, CUI_KEY_NONE, false, frame == 10 ? CUI_MOD_PRIMARY : 0);
        cui_rect area = a->dbg_list, row0 = a->dbg_row_count > 0 ? a->dbg_row[0] : area;
        cui_vec2 from = { area.x + area.w * 0.8f, area.y + area.h - 24.0f };
        cui_vec2 to = { area.x + area.w * 0.5f, row0.y + 3 * AFE_ROW_H + AFE_ROW_H * 0.5f };
        uint64_t up = 140;
        if (grid) {                                                /* 终点：第一排的第三个格子 */
            from = (cui_vec2){ area.x + area.w - 40.0f, area.y + 10.0f + AFE_GRID_ROW_H + AFE_GRID_CELL_H * 0.5f };
            to = (cui_vec2){ area.x + 10.0f + 2 * (AFE_GRID_CELL_W + AFE_GRID_GAP) + AFE_GRID_CELL_W * 0.5f,
                             area.y + 10.0f + AFE_GRID_CELL_H * 0.5f };
        }
        if (scroll) {                                              /* 大目录：从左边的留白按下去，拖到文件区域下面，列表自己往下滚 */
            from = (cui_vec2){ area.x + 3.0f, area.y + area.h - 60.0f };
            to = (cui_vec2){ area.x + 3.0f, area.y + area.h + 150.0f };
            up = 700;
        }
        if (frame == 100) cui_input_mouse_move(ui, from.x, from.y);
        if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
        if (frame == 102) cui_input_mouse_move(ui, to.x, to.y);
        if (esc && (frame == 130 || frame == 131)) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 130, 0);   /* 拖到一半按 Esc：取消 */
        /* 滚出去十行了就松手（滚不了那么快的话到第 700 帧也松）*/
        bool done = scroll && frame > 110 && frame < 700 && mp->vis_first >= 10;   /* 已经滚出去了 */
        if (!hold && (frame == up || done)) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        if (done) a->dump_after = (int)frame + 30;                /* 不用等到第 720 帧 */
    } else if (!strncmp(what, "multi", 5) || !strcmp(what, "menurename")) {
        /* 多选以后右键：菜单里的动作作用在全部选中项上。menurename 是对照组：只选一项时「重命名」点得出来 */
        afe_pane *mp = afe_active(a);
        bool del = !strcmp(what, "multidel"), single = !strcmp(what, "menurename");
        bool open = !strcmp(what, "multiopen"), reveal = !strcmp(what, "multireveal");
        int first = open ? 0 : 3;                 /* 从视图里的第几项开始选（前两行是 f1、f2 两个文件夹，第三行是 a.txt）*/
        int item = open ? 0 : reveal ? 1 : del ? 3 : 2;      /* 点菜单里的第几项 */
        if (in_src && frame == 5) {
            a->dump_after = del || single ? 460 : 400;
            afe_select_only(a, mp->dir.view[first]);
            if (!single) afe_select_range(a, mp->dir.view[first + 1]);
        }
        if (in_src && del) {                      /* 删的那三项用框选选出来：最后三行 */
            cui_rect area = a->dbg_list, row0 = a->dbg_row_count > 0 ? a->dbg_row[0] : area;
            float y = row0.y + 8 * AFE_ROW_H + AFE_ROW_H * 0.5f;
            if (frame == 100) cui_input_mouse_move(ui, area.x + area.w * 0.8f, area.y + area.h - 24.0f);
            if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 102) cui_input_mouse_move(ui, area.x + area.w * 0.5f, y);
            if (frame == 140) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        }
        /* 第 200 帧在选中的某一行上右键，第 300 帧点菜单里的那一项 */
        cui_rect row = a->dbg_row_count > 0 ? a->dbg_row[0] : (cui_rect){ 0, 0, 0, 0 };
        row.y += (float)(del ? 9 : first) * AFE_ROW_H;
        selftest_ctx_click(ui, a, frame, 200, row, item);
        if (del) selftest_click_rect(ui, a->dbg_del_btn, frame, 420);   /* 确认框是第 302 帧出来的，等它淡入再点「删除」 */
    } else if (!strncmp(what, "ow", 2)) {
        /* 打开方式（openwith.c）。自测里启动命令只记下参数（SET args0 / args1），不会真的去开应用。
         *   owmenu            右键 →「打开方式」：列表的样子（截图）。owpick / owpicklast 点头一行 / 最后一行
         *   owalways          按住 ⌥ 点头一行：设成这种文件的默认
         *   owreset           设过规则的：列表里多一项「恢复系统默认」，点它
         *   owother           「其他应用…」：打开设置框，扩展名先填好。owesc：Esc 只收起级联菜单
         *   owfolder(alt)     文件夹的「打开方式」（按着 ⌥ 点也不会设规则）。owunknown 系统不认识的扩展名
         *   owmany            选了三项（两个 .txt、一个 .jpg），右键其中一项 →「打开方式」：同扩展名的几项一起打开
         *   owedge / owgrid   贴着窗口右缘的、图标视图里的级联菜单（截图）
         *   owrule / owdefault  双击打开：设过规则的用规则里的应用，没设过的交给系统默认的。owmulti 选了几项一起打开
         *   owset*            设置框里那一栏：加一条、删一条、改已有的、写错了的提示、样子（截图）*/
        afe_pane *op = afe_active(a);
        static uint64_t t0 = 0;                      /* 设置框里那一栏画出来是第几帧：后面的动作从它起算 */
        bool alt = !strcmp(what, "owalways") || !strcmp(what, "owfolderalt");
        bool folder = !strncmp(what, "owfolder", 8), unknown = !strcmp(what, "owunknown");
        bool last = !strcmp(what, "owpicklast"), reset = !strcmp(what, "owreset");
            bool other = !strcmp(what, "owother"), esc = !strcmp(what, "owesc"), stay = !strcmp(what, "owstay");
        bool set = !strncmp(what, "owset", 5), add = !strcmp(what, "owsetadd"), bad = !strcmp(what, "owseterr");
        int row = folder ? 0 : unknown ? 2 : 1;      /* sub / a.zzqq / a.txt */
        if (in_src && frame == 5) {
            a->dump_after = 420;
            t0 = 0;
            if (unknown) {                           /* 系统不认识的扩展名：现建一个文件 */
                char f[AFE_PATH_MAX];
                snprintf(f, sizeof f, "%s/a.zzqq", in);
                FILE *fp = fopen(f, "w");
                if (fp) { fputc('z', fp); fclose(fp); }
                afe_reload(a);
                a->dump_after = 560;
            }
            if (!strcmp(what, "owrule") || !strcmp(what, "owmulti") || reset)
                afe_open_rule_set(a, "txt", "/System/Applications/TextEdit.app");
            if (!strcmp(what, "owrule")) afe_open_item(a, op->dir.view[1]);       /* a.txt */
            if (!strcmp(what, "owdefault")) afe_open_item(a, op->dir.view[2]);    /* b.txt */
            if (!strcmp(what, "owmulti") || !strcmp(what, "owmany")) {   /* a.txt、b.txt、照片.jpg */
                static const char *const names[] = { "a.txt", "b.txt", "照片.jpg" };
                for (int k = 0; k < 3; k++)
                    for (int i = 0; i < op->dir.count; i++)
                        if (!strcmp(afe_entry_name(&op->dir, i), names[k])) { afe_select_toggle(a, i); break; }
                if (!strcmp(what, "owmulti")) afe_open_selected(a);
            }
            if (set) {
                afe_settings_open(a);
                a->set_tab = AFE_SET_TAB_OPENWITH;
                a->dump_after = 640;
                if (!strcmp(what, "owsetremove") || !strcmp(what, "owsetedit"))
                    afe_open_rule_set(a, "md", "/System/Applications/TextEdit.app");
                if (!strcmp(what, "owsetremove")) afe_open_rule_set(a, "txt", "/System/Applications/Preview.app");
                if (!strcmp(what, "owsetlook")) {    /* 几条规则的样子：有一条指向已经不在了的应用 */
                    afe_open_rule_set(a, "txt", "/System/Applications/TextEdit.app");
                    afe_open_rule_set(a, "md", "/System/Applications/TextEdit.app");
                    afe_open_rule_set(a, "png", "/System/Applications/Preview.app");
                    afe_open_rule_set(a, "c", "/no/such/App.app");
                }
            }
        }
        if (!set) {
            /* 第 100 帧在那一行上右键，第 200 帧把鼠标挪到「打开方式」上，级联菜单展开；第 320 帧动手。
             * owedge 贴着窗口右缘右键（菜单和级联都放不下右边，得往左展开）；owgrid 在图标视图里 */
            bool edge = !strcmp(what, "owedge"), grid = !strcmp(what, "owgrid");
            cui_rect r = a->dbg_row_count > 0 ? a->dbg_row[0] : (cui_rect){ 0, 0, 0, 0 };
            if (grid) {                               /* 图标视图：a.txt 的格子（视图里的第 1 项）*/
                cui_push_id_int(ui, 1);
                r = cui_get_rect(ui, cui_make_id(ui, "cell"));
                cui_pop_id(ui);
                if (frame == 5) afe_set_view(a, AFE_VIEW_GRID);
            } else {
                r.y += (float)row * AFE_ROW_H;
            }
            if (frame == 100) cui_input_mouse_move(ui, edge ? r.x + r.w - 24.0f : r.x + r.w * 0.5f, r.y + r.h * 0.5f);
            if (frame == 101) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, true);
            if (frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_RIGHT, false);
            if (frame == 200) {
                cui_rect o = a->dbg_ow_row;
                cui_input_mouse_move(ui, o.x + o.w * 0.5f, o.y + o.h * 0.5f);
            }
            if (alt && frame >= 300 && frame <= 322) cui_input_key(ui, CUI_KEY_NONE, false, CUI_MOD_ALT);
            /* 头一行（「打开」会用的那个应用）：owpick，和按住 ⌥ 的、文件夹的、多选的那几个场景都点它 */
            if (!strcmp(what, "owpick") || alt || folder || !strcmp(what, "owmany"))
                selftest_click_rect(ui, a->dbg_ow[0].rect, frame, 320);
            if (last) {
                int k = a->dbg_ow_count < 12 ? a->dbg_ow_count - 1 : 11;
                if (k >= 0) selftest_click_rect(ui, a->dbg_ow[k].rect, frame, 320);
            }
            if (reset) selftest_click_rect(ui, a->dbg_ow_reset, frame, 320);
            if (other) selftest_click_rect(ui, a->dbg_ow_other, frame, 320);
            /* 「打开方式」这一项本身点一下：菜单和级联菜单都不收起（鼠标一直停在它上面）*/
            if (stay && (frame == 321 || frame == 322)) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, frame == 321);
            if (esc && (frame == 320 || frame == 321)) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 320, 0);
        } else if (in_src && t0 == 0 && frame >= 100 && a->dbg_ow_add[2].h > 0 && a->ow.installed_count > 0) {
            /* 对话框淡入以后那一栏才有矩形，从这一帧起排后面的动作。还得等应用列表真的从后台问回来：
             * 按钮不等列表就画出来了，机器特别忙时列表要到几百帧以后才回来——列表还没回来就在下拉框里
             * 按 ↓ 和回车，什么也选不上，「添加」加不进去（installed_count 是列表回来时才有的）*/
            t0 = frame;
        }
        if (set && t0) {
            uint64_t t = t0;
            /* owsetadd：写扩展名 → 点开下拉框 → ↓ 高亮第一项 → 回车选中 → 点「添加」。
             * owseterr：什么都不写就点「添加」是一种提示；写了带空格的扩展名、选了应用再点是另一种；
             * 退格删干净、改写成 .TXT（规范成小写的 txt），选过的应用还留着，这次加得进去 */
            if (bad) selftest_click_rect(ui, a->dbg_ow_add[2], frame, t + 2);
            if (add || bad) selftest_click_rect(ui, a->dbg_ow_add[0], frame, t + 10);
            if (add && frame == t + 12) cui_input_text(ui, "md");
            if (bad && frame == t + 20) cui_input_text(ui, "a b");
            if (add || bad) selftest_click_rect(ui, a->dbg_ow_add[1], frame, add ? t + 20 : t + 30);
            uint64_t kd = add ? t + 40 : t + 50;              /* ↓ 高亮第一项 */
            uint64_t ke = kd + 5;                             /* 回车选中 */
            if (frame == kd || frame == kd + 1) cui_input_key(ui, CUI_KEY_DOWN, frame == kd, 0);
            if (frame == ke || frame == ke + 1) cui_input_key(ui, CUI_KEY_ENTER, frame == ke, 0);
            if (add || bad) selftest_click_rect(ui, a->dbg_ow_add[2], frame, add ? t + 60 : t + 65);
            if (bad) {
                /* 选完应用，键盘焦点回到了下拉框上：改扩展名之前先再点一下输入框 */
                selftest_click_rect(ui, a->dbg_ow_add[0], frame, t + 72);
                if (frame >= t + 78 && frame <= t + 80) cui_input_key(ui, CUI_KEY_BACKSPACE, true, 0);
                if (frame == t + 81) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
                if (frame == t + 88) cui_input_text(ui, ".TXT");
                selftest_click_rect(ui, a->dbg_ow_add[2], frame, t + 98);
            }
            /* owsetedit：规则里已有的扩展名，下拉框先对到规则里的应用上 */
            if (!strcmp(what, "owsetedit")) {
                selftest_click_rect(ui, a->dbg_ow_add[0], frame, t + 10);
                if (frame == t + 20) cui_input_text(ui, "md");
            }
            if (!strcmp(what, "owsetremove")) selftest_click_rect(ui, a->dbg_ow_rm[0], frame, t + 10);
        }
    } else if (!strncmp(what, "prop", 4)) {
        /* 文件夹的「属性」面板（props.c / ui_props.c）。状态看 SET prop_* 行。
         *   props          沙盒里：右键第一行（sub）→ 菜单里点「属性」→ 等基本信息读到 → 点「计算大小」→ 等算完。
         *                  sub 里面有子文件夹、一个没权限的文件夹、两个替身（selftest.sh 事先摆好）
         *   propsbig       当前文件夹（四万个文件的那个）：打开它的属性，点「计算大小」，量统计期间界面卡不卡
         *   propsstop      同上，但把统计拖慢（每看 128 项睡 3 毫秒），统计进行了 250 毫秒时按 Esc 关掉面板：
         *                  统计必须马上停（看它停在第几项、从关面板到工作线程收手隔了多久）
         *   propsstopbtn   同上，但点的是面板上的「停止」：面板不关，按钮变回「计算大小」；再点一次，这回算完
         *   propsgone      打开一个不在了的文件夹：面板说明读不到，「计算大小」不画
         *   propsrun       只为截图：把统计拖得很慢（每看 128 项睡 20 毫秒），截到「正在统计…」的样子
         *   propshidden    沙盒里的 .vault：名字以点开头（隐藏）、锁着（uchg）的空文件夹
         *   propslink      沙盒里的 sublink：指回 sub 的替身，面板说的该是它指的那个文件夹
         *   propsfile      沙盒里的 a.txt：文件也有「属性」，大小是它自己的字节数，没有「计算大小」*/
        static int stage = 0, watch_after_close = -1, printed = 0, esc_sent = 0;
        static int first_stopped = 0, first_seen = 0;
        static uint64_t t1 = 0, t3 = 0, stop_at = 0, esc_frame = 0;
        static double t_run = -1.0, first_stop_ms = -1.0, first_scan_ms = 0.0;
        afe_props *ps = &a->props;
        bool via_menu = !strcmp(what, "props") || !strcmp(what, "propsfile"), gone = !strcmp(what, "propsgone");
        bool file_props = !strcmp(what, "propsfile");
        int ctx_row = file_props ? 2 : 0;             /* propsfile 右键第 3 行的 a.txt（sub、a.zzqq、a.txt）*/
        bool hidden_dir = !strcmp(what, "propshidden"), link_dir = !strcmp(what, "propslink");
        bool by_esc = !strcmp(what, "propsstop"), by_button = !strcmp(what, "propsstopbtn");
        if (frame == 5) {
            stage = 0;
            watch_after_close = -1;
            printed = esc_sent = 0;
            stop_at = 0;
            t_run = -1.0;
            a->dump_after = 1000000;                     /* 什么时候打由这里定：等该发生的都发生了
                                                             （转储另外还要等没有要盯的后台任务）*/
            a->dbg_props_delay_us = !strcmp(what, "propsrun") ? 20000 : by_esc || by_button ? 3000 : 0;
            char special[AFE_PATH_MAX];
            if (gone) afe_props_show(a, "/afe-selftest-no-such-dir/no-such-folder");
            else if (hidden_dir || link_dir) {
                snprintf(special, sizeof special, "%s/%s", in, hidden_dir ? ".vault" : "sublink");
                afe_props_show(a, special);
            } else if (!via_menu) afe_props_show(a, afe_active(a)->dir.path);
        }
        if (stage == 0) {
            if (via_menu) {
                cui_rect crow = a->dbg_row[0]; crow.y += (float)ctx_row * AFE_ROW_H;
                selftest_ctx_click(ui, a, frame, 40, crow, 4);   /* 右键那一行 → 第 140 帧点「属性」*/
                if (a->dlg_props && ps->state == AFE_PROPS_READY) { stage = 1; t1 = frame; }
            } else if (ps->state != AFE_PROPS_LOADING) {
                stage = 1;
                t1 = frame;
            }
        } else if (stage == 1) {
            if (gone) {
                if (frame == t1 + 20) a->dump_after = frame + 3;
            } else if (file_props || !ps->info.is_dir) {
                /* 文件的属性：大小自己就有，没有「计算大小」按钮——直接收工打转储 */
                if (frame == t1 + 20) a->dump_after = frame + 3;
            } else {
                selftest_click_rect(ui, ps->dbg_btn, frame, t1 + 30);     /* 面板淡入完，点「计算大小」*/
                if (frame == t1 + 32) stage = 2;
            }
        } else if (stage == 2) {
            if (ps->size_state == AFE_SIZE_RUNNING && t_run < 0.0) t_run = cui_time(ui);
            bool midway = t_run >= 0.0 && cui_time(ui) - t_run >= 0.25;   /* 统计进行了 250 毫秒：停在半路上 */
            if (by_esc) {
                if (midway && !esc_sent) {
                    cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);           /* 关掉面板 */
                    esc_sent = 1;
                    esc_frame = frame;
                }
                if (esc_sent && frame == esc_frame + 1) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
                if (!a->dlg_props && watch_after_close < 0)
                    watch_after_close = afe_jobs_waiting(a) ? 1 : 0;      /* 关掉以后界面还等不等它 */
                if (watch_after_close >= 0 && !ps->size_job && !ps->info_job && ps->dbg_stopped) {
                    stage = 3;                                            /* 线程收手了，收尾也做完了 */
                    a->dump_after = frame + 3;
                }
            } else if (by_button) {
                if (midway && !stop_at) stop_at = frame;
                if (stop_at) selftest_click_rect(ui, ps->dbg_btn, frame, stop_at);   /* 点「停止」：面板不关 */
                if (stop_at && frame > stop_at + 4 && !ps->size_job && ps->dbg_stopped) {
                    first_stopped = ps->dbg_stopped;                      /* 头一趟是被叫停的，记下来 */
                    first_seen = ps->dbg_seen;
                    first_stop_ms = ps->dbg_stop_ms;
                    first_scan_ms = a->dbg_props_scan_ms;
                    stage = 4;
                    t3 = frame;
                }
            } else if (ps->size_state == AFE_SIZE_DONE || (ps->size_state == AFE_SIZE_NONE && frame > t1 + 36)) {
                stage = 5;                                                /* 算完了（没点着按钮的话原样打出来看）*/
                a->dump_after = frame + 3;
            }
        } else if (stage == 4) {
            selftest_click_rect(ui, ps->dbg_btn, frame, t3 + 5);          /* 再点一次「计算大小」，这回算完 */
            if (ps->size_state == AFE_SIZE_DONE) { stage = 5; a->dump_after = frame + 3; }
        }
        if (a->dumped && !printed) {
            printed = 1;
            printf("SET prop_close_watch=%d\n", watch_after_close);       /* 关掉面板后的头一帧界面还等不等那个任务 */
            printf("SET prop_first=%d|%d|%.1f|%.0f\n", first_stopped, first_seen, first_stop_ms, first_scan_ms);
        }
        /* 这些场景全程自己约着下一帧（每秒 50 次）。截图模式也不是一直出帧：后台任务一收尾、画面不再变，
         * 事件循环就睡了（这正是要的）。可是 (1) 场景还没走完的时候要等「线程收手以后再过两帧」这种条件，
         * (2) --shot 要等帧数到了上限才拍图、程序才退，转储打完以后没有唤醒的话帧来得很慢很慢（满负载下
         * 最后几百帧走了好几分钟）。自己约着，两件事都有着落；场景就算出错，到帧数上限也一定会退出 */
        cui_request_wakeup(ui, 0.02f);
    } else if (!strncmp(what, "bmgr", 4)) {
        selftest_bmgr(ui, a, what, frame, in);
    } else if (
#ifdef AFE_ENABLE_AI
               !strncmp(what, "airename", 8) || !strncmp(what, "aiset", 5)) {
        selftest_ai(ui, a, what, frame, in);
    } else if (!strcmp(what, "wakeai")) {
        /* 同 wakeprops，量的是 AI 面板：面板开着、没有任务在跑的那一秒里界面醒了几次。
         * 这里自己每 0.5 秒约一次唤醒当心跳，所以两次上下是正常的；再多就是有别的东西在偷偷醒着。
         * WAKE <那一秒里醒了几 次> <那一秒里本程序自己的 CPU，百分数乘 10> */
        static double t0 = 0;
        static int f0 = 0, phase = 0;
        if (frame == 2) { t0 = now_ms(); phase = 1; }
        else if (phase == 1 && now_ms() - t0 >= 2500.0 && !a->term_scanning && afe_active(a)->dir.loaded) {
            if (!getenv("AFE_WAKEAI_CLOSED")) a->ai->panel = true;   /* 打开面板（没有任务）；设了 AFE_WAKEAI_CLOSED 就不开 */
            t0 = now_ms();
            phase = 2;
        } else if (phase == 2 && now_ms() - t0 >= 1000.0) {   /* 面板淡入完 */
            t0 = now_ms();
            f0 = (int)frame;
            afe_res_restart(a, cui_time(ui), false);           /* 从这一刻起量一秒本程序自己的 CPU */
            afe_res_sample(a, cui_time(ui));
            phase = 3;
        } else if (phase == 3 && now_ms() - t0 >= 1020.0) {
            afe_res_sample(a, cui_time(ui));
            printf("WAKE %d %d\n", (int)frame - f0, (int)(a->self_cpu * 10.0f + 0.5f));
            fflush(stdout);
            phase = 4;
        } else if (phase == 4) {
            cui_app_quit(NULL);
        }
        if (phase >= 1) cui_request_wakeup(ui, phase <= 2 ? 0.1f : 0.5f);    /* 心跳 */
    } else if (
#endif
               !strcmp(what, "wakeprops")) {
        /* 名字别用 prop 开头：上面那个块按前缀接场景（我叫过一次 propswake，被它接走，界面睡了再没醒过）。
         * 不带 --shot（截图模式一直出帧，量不出醒不醒）。等启动时的活儿都干完（检测终端、读目录），打开当前
         * 文件夹（四万个文件的那个）的属性，点「计算大小」，统计拖慢到三秒左右；这里自己每 0.5 秒约一次
         * 唤醒当心跳。量两段：
         *   统计进行中的 1 秒里界面醒了几次（统计自己每 120 毫秒约一次，加上心跳，十次上下）
         *   关掉面板以后的 1 秒里醒了几次（只剩心跳，两三次），线程是不是收手了
         * 结果打成 WAKE <统计中的 1 秒> <关掉以后的 1 秒> <是不是被叫停的> <停在第几项> <从关到收手多少毫秒>
         * <关掉以后那一秒本程序自己的平均 CPU，百分数乘 10>（就是「运行状态」小窗里 CPU 占用的算法） */
        static double t0 = 0, tc = 0, t_open = 0;
        static int f0 = 0, fc = 0, phase = 0;
        afe_props *ps = &a->props;
        if (frame == 2) {                    /* 赶在窗口睡着之前：不截图的隐藏模式只走 3 帧就睡 */
            t0 = now_ms();
            phase = 1;
        } else if (phase == 1 && now_ms() - t0 >= 2500.0 && !a->term_scanning && afe_active(a)->dir.loaded) {
            a->dbg_props_delay_us = 10000;   /* 启动时的活儿都干完了，再打开面板 */
            afe_props_show(a, afe_active(a)->dir.path);
            t_open = now_ms();
            phase = 2;
        } else if (phase == 2 && now_ms() - t_open >= 1000.0 && ps->state == AFE_PROPS_READY) {
            afe_props_size_start(a);        /* 面板淡入完（那期间界面本来就要出帧），开始统计 */
            t0 = now_ms();
            f0 = (int)frame;
            phase = 3;
        } else if (phase == 3 && now_ms() - t0 >= 1000.0) {
            a->dbg_fg[0] = (int)frame - f0;                            /* 统计进行中的 1 秒 */
            a->dbg_fg[2] = cui_needs_redraw(ui) ? 1 : 0;               /* 那一刻界面自己还有没有要重画的 */
            a->dlg_props = false;                                      /* 关掉面板 */
            tc = now_ms();
            fc = (int)frame;
            afe_res_restart(a, cui_time(ui), false);
            afe_res_sample(a, cui_time(ui));   /* 从这一刻记起：量关掉以后的这一秒，程序自己用了多少 CPU */
            phase = 4;
        } else if (phase == 4 && now_ms() - tc >= 1020.0) {          /* 多等 20 毫秒：取样窗口要实打实满一个整秒 */
            a->dbg_fg[1] = (int)frame - fc;                            /* 关掉以后的 1 秒 */
            phase = 5;
            afe_res_sample(a, cui_time(ui));  /* 满一秒了 */
            printf("WAKE %d %d %d %d %.1f %d %d\n", a->dbg_fg[0], a->dbg_fg[1], ps->dbg_stopped, ps->dbg_seen,
                   ps->dbg_stop_ms, a->dbg_fg[2], (int)(a->self_cpu * 10.0f + 0.5f));
            fflush(stdout);
        } else if (phase == 5) {
            cui_app_quit(NULL);
        }
        if (phase >= 1) cui_request_wakeup(ui, phase <= 2 ? 0.1f : 0.5f);  /* 心跳 */
    } else if (!strcmp(what, "watch")) {
        /* 文件监听（watch.c）：绕开应用自己的操作，直接在磁盘上写几个文件——和别的程序改的
         * 一模一样，应用自己的刷新路径看不见它们。列表里出现新名字、SET watch 涨了，就是监听
         * 自己刷的（这一路没有任何输入回放）。
         * 关键还要验「睡着也能被叫醒」：写完文件就不再约帧了（画面不动，事件循环真的睡死），
         * 能叫醒它的只剩监听投的合成事件；留一颗 30 秒的看门狗，监听万一来不了也不至于吊死，
         * 而且看门狗那帧照样往下走，watch_ms 会从几百毫秒变成三万，断言当场抓住。
         * 相位：1 等启动的活儿干完（读目录、检测终端）；2 直接写：新建 new.txt、建文件夹
         * newdir、把 b.txt 改名成 renamed.txt（动之前先选上 link：重扫完还得选着它，证明按
         * 名字恢复选中这条路在监听触发的刷新上也是通的），写完只约看门狗；3 被叫醒的头一帧：
         * 记下从写盘到醒隔了多少毫秒，然后自己约帧，等列表里出现新名字再放行转储（十五秒还
         * 等不到也放行，让断言拿实际结果说话）；4 转储完补打一行延迟，退出 */
        static double t0 = 0, t_write = 0;
        static int phase = 0, printed = 0;
        if (in_src && frame == 2) {
            a->dump_after = 1 << 30;         /* 先把转储按住：监听刷完了再放 */
            t0 = now_ms();
            phase = 1;
        } else if (phase == 1 && now_ms() - t0 >= 1500.0 && !a->term_scanning && afe_active(a)->dir.loaded) {
            char f[AFE_PATH_MAX], g[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s/new.txt", in);
            int fd = open(f, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd >= 0) close(fd);
            snprintf(f, sizeof f, "%s/newdir", in);
            mkdir(f, 0755);
            /* 先选上一个不被这次改动影响的 link：重扫完还得选着它，证明按名字恢复选中
             * 这条路在监听触发的刷新上也是通的 */
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count; i++)
                if (!strcmp(afe_entry_name(&p->dir, i), "link")) { afe_select_toggle(a, i); break; }
            snprintf(f, sizeof f, "%s/b.txt", in);
            snprintf(g, sizeof g, "%s/renamed.txt", in);
            rename(f, g);
            t_write = now_ms();
            phase = 2;
        } else if (phase == 2) {
            g_watch_ms = (int)(now_ms() - t_write);   /* 写完之后没约过帧：这一帧只能是被监听叫醒的 */
            phase = 3;
        } else if (phase == 3) {
            bool seen = false;
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count && !seen; i++)
                seen = !strcmp(afe_entry_name(&p->dir, i), "new.txt");
            if (seen || now_ms() - t_write >= 15000.0) { a->dump_after = (int)frame + 10; phase = 4; }
        } else if (phase == 4 && a->dumped) {
            if (!printed) { printed = 1; printf("SET watch_ms=%d\n", g_watch_ms); fflush(stdout); }
            cui_app_quit(NULL);
            phase = 5;
        }
        if (phase == 1) cui_request_wakeup(ui, 0.05f);           /* 心跳：等启动的活儿干完 */
        else if (phase == 2) cui_request_wakeup(ui, 30.0f);      /* 看门狗：监听叫不醒也得走到转储 */
        else if (phase == 3 || (phase == 4 && !a->dumped)) cui_request_wakeup(ui, 0.05f);   /* 醒过来了：照常走完 */
    } else if (!strcmp(what, "watchroot")) {
        /* 监听目录本身被改名走、再改回来（WatchRoot）：绕开应用直接 POSIX 操作。把页签
         * 的目录整个挪走，趁它不在监听路径上的时候往里写个新文件，再挪回原位——挪走、
         * 写文件这两步监听都收不到（不在盯着的路径上），能靠的只有挪回来那次 RootChanged：
         * 事件路径就是监听目录自己，页签靠它才知道过期，恢复后的列表里才有那个趁乱写
         * 进去的新文件。挪回来之后不再约帧（前面几步有心跳保证走得动），这一帧只能是
         * 被监听叫醒的；留一颗 30 秒的看门狗，监听万一来不了也不至于吊死。
         * 相位：1 等启动的活儿干完；2 挪走；3 趁乱写；4 挪回来，只约看门狗；5 被叫醒的
         * 头一帧记下延迟；6 等新文件刷进列表（十五秒等不到也放行，让断言拿实际结果说
         * 话）；7 转储完补打一行延迟，退出 */
        static double t0 = 0, t_op = 0;
        static int phase = 0, printed = 0, root_ms = 0;
        if (in_src && frame == 2) {
            a->dump_after = 1 << 30;         /* 先把转储按住：监听刷完了再放 */
            t0 = now_ms();
            phase = 1;
        } else if (phase == 1 && now_ms() - t0 >= 1500.0 && !a->term_scanning && afe_active(a)->dir.loaded) {
            char f[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s.away", in);
            rename(in, f);                   /* 监听着的目录本身被挪走 */
            t_op = now_ms();
            phase = 2;
        } else if (phase == 2 && now_ms() - t_op >= 700.0) {
            char f[AFE_PATH_MAX], g[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s.away", in);
            snprintf(g, sizeof g, "%s/restored.txt", f);
            int fd = open(g, O_WRONLY | O_CREAT | O_EXCL, 0644);   /* 趁乱写：这时监听看不见它 */
            if (fd >= 0) close(fd);
            t_op = now_ms();
            phase = 3;
        } else if (phase == 3 && now_ms() - t_op >= 300.0) {
            char f[AFE_PATH_MAX];
            snprintf(f, sizeof f, "%s.away", in);
            rename(f, in);                   /* 挪回原位：监听的根又出现了 */
            t_op = now_ms();
            phase = 4;
        } else if (phase == 4) {
            root_ms = (int)(now_ms() - t_op);   /* 挪回来之后没约过帧：这一帧只能是被监听叫醒的 */
            phase = 5;
        } else if (phase == 5) {
            bool seen = false;
            afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count && !seen; i++)
                seen = !strcmp(afe_entry_name(&p->dir, i), "restored.txt");
            if (seen || now_ms() - t_op >= 15000.0) { a->dump_after = (int)frame + 10; phase = 6; }
        } else if (phase == 6 && a->dumped) {
            if (!printed) { printed = 1; printf("SET watchroot_ms=%d\n", root_ms); fflush(stdout); }
            cui_app_quit(NULL);
            phase = 7;
        }
        if (phase == 1 || phase == 2 || phase == 3) cui_request_wakeup(ui, 0.1f);   /* 心跳：前面几步走得动就行 */
        else if (phase == 4) cui_request_wakeup(ui, 30.0f);      /* 看门狗：监听叫不醒也得走到转储 */
        else if (phase == 5 || (phase == 6 && !a->dumped)) cui_request_wakeup(ui, 0.05f);   /* 醒过来了：照常走完 */
    } else if (!strncmp(what, "modclick", 8)) {
        /* 按着修饰键点选（afe_click_item）。视图里的第 1 到 5 行依次是 a.txt、b.txt、link、script.sh、报告.pdf。
         *   modclickcmd / modclickshift     ⌘ 点加选、⇧ 点连选：鼠标输入直接交给 CUI。先普通点一下 a.txt，
         *                                    再按着修饰键点 link、报告.pdf（连选的是往回收：点 b.txt）
         *   modclickctrl (grid)             ⌃ 点加选：鼠标事件排进应用的事件队列，走真的系统派发（本地监视器
         *                                    截下来再交给界面；窗口不用显示）。先普通点一下 a.txt，⌃ 点 link、
         *                                    报告.pdf，再 ⌃ 点 link（去掉）
         *   modclickctrlright               同上，但事件来的时候已经是右键的样子；界面这边一直不知道 ⌃ 按着
         *                                    （比如 ⌃ 是在别的程序里按下的），修饰键是监视器从事件上带过来的
         *   modclicktoggle                  ⌘ 点刚加上，很快又点一下：是把它去掉，不是双击打开
         *   modclickblank                   选着一项，⌃ 点空白处：选择留着，不弹菜单
         *   modclickoutside                 文件区域外面（状态栏上）的 ⌃ 点不归监视器管：两种样子都原样放行，
         *                                    选择没变，什么也没弹（这一个窗口要显示出来，见下面）
         * menuseen：这中间右键菜单开过没有 */
        static bool armed = false;
        bool ctrl = strstr(what, "ctrl") != NULL, shift = strstr(what, "shift") != NULL;
        bool grid = strstr(what, "grid") != NULL, twice = !strcmp(what, "modclicktoggle");
        bool right = !strcmp(what, "modclickctrlright"), blank = !strcmp(what, "modclickblank");
        bool outside = !strcmp(what, "modclickoutside");
        int kind = right ? 2 : ctrl ? 1 : 0;
        int mod = ctrl ? CUI_MOD_CTRL : shift ? CUI_MOD_SHIFT : CUI_MOD_PRIMARY;
        if (in_src && frame == 5) {
            armed = true;
            a->dbg_menu_seen = false;
            a->dump_after = 260;
            if (grid) afe_set_view(a, AFE_VIEW_GRID);
        }
        /* 排进队列的 ⌃ 点，本地监视器在窗口没显示出来的时候也截得到，这些场景不用显示窗口。只有「状态栏上」
         * 那一个要让事件真的走到视图，窗口才显示出来（全透明）。可窗口一显示，视图就开始收真鼠标的移动
         * （NSTrackingArea）：用户正好在这块动鼠标的话，合成的鼠标位置会被冲掉、点击丢失，时好时坏。
         * 所以只给它显示，而且等它前面那下合成的点选做完了（第 42 帧）再显示 */
        if (in_src && outside && frame == 60) afe_native_test_show_transparent();
        if (armed && in_src) {
            if (frame >= 36 && frame <= 258 && afe_menu_open(ui, a)) a->dbg_menu_seen = true;
            if (twice) {
                if (frame == 38) cui_input_key(ui, CUI_KEY_NONE, false, mod);      /* ⌘ 按着 */
                selftest_click_item(ui, a, frame, 40, 1, false, 0);                /* 加上 */
                selftest_click_item(ui, a, frame, 46, 1, false, 0);                /* 很快又点一下：去掉 */
                selftest_click_item(ui, a, frame, 52, 1, false, 0);                /* 再点：又加上 */
                if (frame == 56) cui_input_key(ui, CUI_KEY_NONE, false, 0);
            } else if (blank) {
                selftest_click_item(ui, a, frame, 40, 1, false, 0);                /* 先普通点一下 */
                if (frame == 98) cui_input_key(ui, CUI_KEY_NONE, false, CUI_MOD_CTRL);
                if (frame == 101 || frame == 103) {
                    cui_vec2 m = selftest_blank_point(ui, a, 0);                   /* 内容下面的空白处 */
                    afe_native_test_ctrl_click(m.x, m.y, frame == 101, false);
                }
            } else if (outside) {
                /* 状态栏在文件区域下面：点它的文字，两种样式的 ⌃ 点各来一下 */
                selftest_click_item(ui, a, frame, 40, 1, false, 0);                /* 先普通点一下 */
                if (frame == 98) cui_input_key(ui, CUI_KEY_NONE, false, CUI_MOD_CTRL);
                if (frame == 101 || frame == 103 || frame == 161 || frame == 163) {
                    cui_rect r = a->dbg_list;
                    afe_native_test_ctrl_click(r.x + r.w * 0.5f, r.y + r.h + 12.0f, (frame & 3) == 1, frame >= 160);
                }
            } else if (right) {
                selftest_click_item(ui, a, frame, 100, 3, false, kind);            /* 什么都没选的时候 ⌃ 点 link */
                selftest_click_item(ui, a, frame, 160, 5, false, kind);
                selftest_click_item(ui, a, frame, 220, 3, false, kind);            /* 再点一下 link：去掉 */
            } else {
                selftest_click_item(ui, a, frame, 40, 1, grid, 0);                 /* 先普通点一下 */
                if (frame == 98) cui_input_key(ui, CUI_KEY_NONE, false, mod);      /* 修饰键按着 */
                selftest_click_item(ui, a, frame, 100, 3, grid, kind);
                selftest_click_item(ui, a, frame, 160, shift ? 2 : 5, grid, kind);
                if (ctrl) selftest_click_item(ui, a, frame, 220, 3, grid, kind);   /* 再点一下 link：去掉 */
                if (frame == 164 && !ctrl) cui_input_key(ui, CUI_KEY_NONE, false, 0);
            }
            if (frame == 258) cui_input_key(ui, CUI_KEY_NONE, false, 0);
        }
    } else if (!strncmp(what, "blank", 5)) {
        /* 空白处的右键菜单（文件区域里没有行、没有格子的地方）：右键 → 菜单里点一项 → 看结果。
         * 会往磁盘上写东西的场景和别的场景一样，只在沙盒里动手（in_src）*/
        static bool armed = false;
        bool grid = !strcmp(what, "blankgrid") || !strcmp(what, "blankgridopen");   /* 一开始就在图标视图里右键 */
        bool later_grid = !strcmp(what, "blankview") || !strcmp(what, "blankviewesc");   /* 菜单开着的时候换成图标视图 */
        bool edge = !strcmp(what, "blankedge");
        bool paste = !strcmp(what, "blankpaste") || !strcmp(what, "blanknopaste");
        bool dialog = !strcmp(what, "blanknew") || !strcmp(what, "blankempty") || !strcmp(what, "blankgrid");
        bool file = !strcmp(what, "blankfile");
        if (in_src && frame == 5) {
            armed = true;
            a->dump_after = dialog || file || paste ? 400 : 220;
            if (grid) afe_set_view(a, AFE_VIEW_GRID);
            if (!strcmp(what, "blanksel")) afe_select_all(a);
            if (!strcmp(what, "blankpaste")) { afe_select_all(a); afe_clip_copy(a, false); }
        }
        if (armed && in_src && !strcmp(what, "blankpaste") && frame == 8) afe_go(a, arg, true);
        bool here = armed && (in_src || (paste && in_dst));         /* 此刻在沙盒里，可以动手 */
        if (!strcmp(what, "blankclear")) {                          /* 没有菜单的时候，左键点空白处照旧取消选择 */
            if (frame == 5) a->dump_after = 60;
            if (frame == 10) cui_input_mouse_move(ui, cx, cy);
            if (frame == 11) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 12) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            if (frame == 20) { cui_vec2 m = selftest_blank_point(ui, a, 0); cui_input_mouse_move(ui, m.x, m.y); }
            if (frame == 21) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            if (frame == 22) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
        } else {
            selftest_blank_right_click(ui, a, frame, 100, edge ? 2 : grid ? 1 : 0);
            /* 菜单项上一帧的矩形：第 200 帧挪过去，202 帧松开左键 */
            if (here && dialog) selftest_click_rect(ui, a->dbg_menu[0], frame, 200);   /* 新建文件夹 */
            if (here && !strcmp(what, "blankfile")) selftest_click_rect(ui, a->dbg_menu[1], frame, 200);
            if (here && paste) selftest_click_rect(ui, a->dbg_menu[2], frame, 200);
            /* 对话框是第 202 帧打开的，等它淡入（100 帧左右）再回车 */
            if (here && (dialog || !strcmp(what, "blankfile")) && (frame == 320 || frame == 321))
                cui_input_key(ui, CUI_KEY_ENTER, frame == 320, 0);
        }
        if (!strcmp(what, "blankkeys")) {                           /* 键盘：菜单弹在鼠标旁边，哪一项都没高亮；
                                                                * ↓ 高亮第一项，回车选中「新建文件夹」，再回车建出来 */
            if (frame == 150 || frame == 151) cui_input_key(ui, CUI_KEY_DOWN, frame == 150, 0);
            if (frame == 160 || frame == 161) cui_input_key(ui, CUI_KEY_ENTER, frame == 160, 0);
            if (frame == 280 || frame == 281) cui_input_key(ui, CUI_KEY_ENTER, frame == 280, 0);
        }
        if (!strcmp(what, "blanksel") && (frame == 150 || frame == 151))   /* 选了一片，右键空白处，按 Esc 关菜单：选择不该丢 */
            cui_input_key(ui, CUI_KEY_ESCAPE, frame == 150, 0);
        if (later_grid && frame == 150) afe_set_view(a, AFE_VIEW_GRID);   /* 菜单开着换视图：菜单还得有人画，Esc 还能关 */
        if (!strcmp(what, "blankviewesc")) {
            if (frame == 5) a->dump_after = 260;
            if (frame == 200 || frame == 201) cui_input_key(ui, CUI_KEY_ESCAPE, frame == 200, 0);
        }
    }
    /* 快速预览：选中一项按空格，弹的是系统自带的那一个面板（QLPreviewPanel）。样本文件由
     * selftest_make_media 造（只造在沙盒里）。面板的内容、缩放、翻页都归系统管，这里验的是
     * 应用这一头：开、关、换项目、删掉正在看的那一项 */
    else if (!strcmp(what, "qlimg") || !strcmp(what, "qlpdf") || !strcmp(what, "qltext") || !strcmp(what, "qlfolder") ||
             !strcmp(what, "qlinfo") || !strcmp(what, "qlbad") || !strcmp(what, "qlnav") ||
             !strcmp(what, "qlclosefast") || !strcmp(what, "qlfast") || !strcmp(what, "qldelete") || !strcmp(what, "qldeletelast") ||
             !strcmp(what, "qldeletehold") || !strcmp(what, "qldeletecmd") || !strcmp(what, "qldeletealt") ||
             !strcmp(what, "qldeleteperm") || !strcmp(what, "qldeletefolder") ||
             !strcmp(what, "qldeletemulti") || !strcmp(what, "qldeletemoved")) {
        /* AFE_QL_NAME：不看样本，预览起始文件夹里指定的这一项（人眼看真实文件的效果时用）*/
        const char *custom = getenv("AFE_QL_NAME");
        const char *pick = custom ? custom : !strcmp(what, "qlfast") ? "seq0.bmp" :
                           !strcmp(what, "qlimg") ? "sample.bmp" :
                           !strcmp(what, "qlpdf") ? "sample.pdf" :
                           !strcmp(what, "qltext") ? "notes.txt" : !strcmp(what, "qlfolder") || !strcmp(what, "qldeletefolder") ? "sub" :
                           !strcmp(what, "qlinfo") ? "song.mp3" : !strcmp(what, "qlbad") ? "broken.pdf" : "a.txt";
        if (in_src && !custom && frame == 5) selftest_make_media(in);   /* 造完样本要重新读一遍目录才看得见 */
        if (frame == 6 && !custom) afe_reload(a);
        if (frame == 8) afe_select_by_name(a, pick);
        if (frame == 20) cui_input_key(ui, CUI_KEY_SPACE, true, 0);
        if (frame == 21) cui_input_key(ui, CUI_KEY_SPACE, false, 0);
        if (frame == 5) a->dump_after = 260;
        if (!strcmp(what, "qlnav") && frame == 100) cui_input_key(ui, CUI_KEY_DOWN, true, 0);
        if (!strcmp(what, "qlnav") && frame == 101) cui_input_key(ui, CUI_KEY_DOWN, false, 0);
        if (!strcmp(what, "qlclosefast")) {                  /* 还没读完就关掉：晚回来的结果要扔掉（自绘面板的年代的事，现在开着不出后台任务，留着验开关）*/
            if (frame == 24) cui_input_key(ui, CUI_KEY_SPACE, true, 0);
            if (frame == 25) cui_input_key(ui, CUI_KEY_SPACE, false, 0);
        }
        if (!strcmp(what, "qlfast") && frame >= 22 && frame <= 40 && !(frame % 2))   /* 第一张还没换稳就连着按 5 次 ↓ */
            cui_input_key(ui, CUI_KEY_DOWN, !(frame % 4), 0);
        /* 下面这些会按 delete 键挪走文件：同别的会动文件的场景一样，只在沙盒里跑（见上面的 in_src）。
         * 预览、选中不动文件，不用管 */
        if (in_src && !strcmp(what, "qldelete")) {             /* delete 键：正在预览的这一项移到废纸篓，接着预览挨着的那一项 */
            if (frame == 100) cui_input_key(ui, CUI_KEY_BACKSPACE, true, 0);   /* 键盘上那个 delete 键 */
            if (frame == 101) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
            if (frame == 150) cui_input_key(ui, CUI_KEY_DELETE, true, 0);      /* 外接键盘上的 del */
            if (frame == 151) cui_input_key(ui, CUI_KEY_DELETE, false, 0);
        }
        if (in_src && !strcmp(what, "qldeletelast") && (frame == 100 || frame == 101)) cui_input_key(ui, CUI_KEY_BACKSPACE, frame == 100, 0);
        if (in_src && !strcmp(what, "qldeletehold")) {        /* 按住不松：系统隔一会儿重复一次按下，中间没有松开 */
            if (frame >= 100 && frame <= 160 && !(frame % 4)) cui_input_key(ui, CUI_KEY_BACKSPACE, true, 0);
            if (frame == 180) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
        }
        if (!strcmp(what, "qldeletemulti") && frame == 8)     /* 上面选中的是 pick，再连选一项：两项都选中，光标在后一项上 */
            afe_move_cursor(a, 1, true);
        if (in_src && !strcmp(what, "qldeletemulti") && (frame == 100 || frame == 101)) cui_input_key(ui, CUI_KEY_BACKSPACE, frame == 100, 0);
        if (in_src && (!strcmp(what, "qldeletecmd") || !strcmp(what, "qldeletealt"))) {
            /* 按着 ⌘ 按 delete：⌘⌫、⌘del 同 delete 键。⌘⌥⌫ 是彻底删除：只弹出确认框，磁盘不动 */
            bool alt = !strcmp(what, "qldeletealt");
            int mod = alt ? CUI_MOD_PRIMARY | CUI_MOD_ALT : CUI_MOD_PRIMARY;
            cui_key k1 = alt ? CUI_KEY_DELETE : CUI_KEY_BACKSPACE, k2 = alt ? CUI_KEY_BACKSPACE : CUI_KEY_DELETE;
            if (frame == 99) cui_input_key(ui, CUI_KEY_NONE, false, mod);
            if (frame == 100) cui_input_key(ui, k1, true, mod);
            if (frame == 101) cui_input_key(ui, k1, false, 0);
            if (frame == 102) cui_input_key(ui, CUI_KEY_NONE, false, 0);
            if (frame == 149) cui_input_key(ui, CUI_KEY_NONE, false, mod);
            if (frame == 150) cui_input_key(ui, k2, true, mod);
            if (frame == 151) cui_input_key(ui, k2, false, 0);
            if (frame == 152) cui_input_key(ui, CUI_KEY_NONE, false, 0);
        }
        if (!strcmp(what, "qldeletemoved") && frame == 60)     /* 光标被挪到了别处（后台搬完文件重新读目录时会这样），面板里还是原来那一项 */
            afe_move_cursor(a, 1000000, false);
        if (in_src && !strcmp(what, "qldeletemoved") && (frame == 100 || frame == 101)) cui_input_key(ui, CUI_KEY_BACKSPACE, frame == 100, 0);
        if (in_src && (!strcmp(what, "qldeleteperm") || !strcmp(what, "qldeletefolder"))) {
            /* ⌘⌥⌫：确认框在第 102 帧左右出来，第 150 帧拿 dbg_del_btn 的矩形去点真的「删除」按钮。
             * 删完后台任务收尾：面板接着预览挨着的那一项 */
            int mod = CUI_MOD_PRIMARY | CUI_MOD_ALT;
            if (frame == 99) cui_input_key(ui, CUI_KEY_NONE, false, mod);
            if (frame == 100) cui_input_key(ui, CUI_KEY_BACKSPACE, true, mod);
            if (frame == 101) cui_input_key(ui, CUI_KEY_BACKSPACE, false, 0);
            if (frame == 102) cui_input_key(ui, CUI_KEY_NONE, false, 0);
            selftest_click_rect(ui, a->dbg_del_btn, frame, 150);
        }
    } else if (!strncmp(what, "folderfilter", 12)) {
        if (frame == 5) a->dump_after = 170;
        selftest_click_rect(ui, a->title.filter, frame, 20);
        if (frame == 55 && a->filter_open && (!strcmp(what, "folderfilter") || !strcmp(what, "folderfilterreset"))) {
            a->filter_draft.type = AFE_TYPE_EXTENSION;
            snprintf(a->filter_draft.extension, sizeof a->filter_draft.extension, " .PDF ");
            a->filter_draft.size = AFE_SIZE_UNDER_1MB;
            a->filter_draft.date = AFE_DATE_TODAY;
            afe_set_query(a, "报告");
            if (afe_active(a)->dir.view_count > 0) afe_select_only(a, afe_active(a)->dir.view[0]);
        }
        if (!strcmp(what, "folderfiltertype")) {
            selftest_click_rect(ui, a->dbg_filter_type, frame, 55);
            if (frame == 75) cui_input_key(ui, CUI_KEY_DOWN, true, 0);
            if (frame == 76) cui_input_key(ui, CUI_KEY_DOWN, false, 0);
            if (frame == 82) cui_input_key(ui, CUI_KEY_ENTER, true, 0);
            if (frame == 83) cui_input_key(ui, CUI_KEY_ENTER, false, 0);
        }
        if (!strcmp(what, "folderfilter") || !strcmp(what, "folderfiltertype"))
            selftest_click_rect(ui, a->dbg_filter_apply, frame, 110);
        if (!strcmp(what, "folderfilterreset")) {
            if (frame == 100) afe_set_filter(a, &(afe_filter){.type = AFE_TYPE_IMAGE});
            if (frame == 110) cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
            if (frame == 111) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
            if (frame == 130 && in_src) { afe_set_query(a, ""); afe_go(a, arg, true); }
        }
    } else if (!strcmp(what, "folderview")) {
        if (frame == 5) a->dump_after = 160;
        selftest_click_rect(ui, a->dbg_view_mode[AFE_VIEW_GRID], frame, 30);
        if (frame == 60 && in_src) afe_go(a, arg, true);
        if (frame == 90 && in_dst) {
            a->dbg_key[0] = (int)afe_active(a)->view;
            afe_back(a);
        }
    } else if (!strcmp(what, "sidebartoggle")) {
        if (frame == 5) a->dump_after = 150;
        selftest_click_rect(ui, a->dbg_sidebar_toggle, frame, 25);
    } else if (!strcmp(what, "thumbsizeclick")) {
        if (frame == 5) a->dump_after = 160;
        selftest_click_rect(ui, a->dbg_view_mode[AFE_VIEW_THUMB], frame, 20);
        selftest_click_rect(ui, a->dbg_view_size, frame, 65);
        cui_rect right_half = a->dbg_view_slider;
        right_half.x += right_half.w * 0.5f;
        right_half.w *= 0.5f;
        selftest_click_rect(ui, right_half, frame, 110);
    } else if (!strcmp(what, "thumb") || !strcmp(what, "thumbzoom")) {
        /* 缩略图视图：selftest_make_media 造的图片在后台解成贴图，缓存里对上号；⌘3 或菜单换过来。
         * thumbzoom 再把大小改到 200（滑块拖动的效果，视图按它重新排格子） */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) afe_set_view(a, AFE_VIEW_THUMB);
        if (frame == 5) a->dump_after = 280;            /* 解码一次一张，等队列排完再打转储 */
        if (!strcmp(what, "thumbzoom") && frame == 10) a->thumb_size = 200.0f;
    } else if (!strcmp(what, "photos") || !strcmp(what, "photosize")) {
        /* 照片视图：图片按原本的长宽比排成瀑布，尺寸后台扫头；photosize 把目标行高改到 300 */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) afe_set_view(a, AFE_VIEW_PHOTOS);
        if (frame == 5) a->dump_after = 280;
        if (!strcmp(what, "photosize") && frame == 10) a->photo_size = 300.0f;
    } else if (!strcmp(what, "voleject")) {
        /* 侧栏卷行上的「推出」：selftest.sh 先用 hdiutil 挂了一个小的盘镜像（/Volumes/afevol），
         * 侧栏的「位置」里就有它。⏏ 悬停才出现：先把鼠标挪到按钮上，再按一下。
         * 推出放到后台做（卸载+弹出），完事位置列表重读、提示条报卷名；转储等后台任务收尾再打 */
        if (frame == 5) {
            a->dbg_eject_find = getenv("AFE_EJECT_VOL");
            a->dump_after = 220;
        }
        if (frame == 100) {
            cui_rect r = a->dbg_eject;
            if (r.w > 0) cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101 || frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, frame == 101);
    } else if (!strncmp(what, "palette", 7)) {
        bool choose = !strcmp(what, "palettechoose");
        bool edit = !strcmp(what, "paletteedit") || !strcmp(what, "paletteunreadable");
        bool reset = !strcmp(what, "palettereset");
        if (frame == 5) {
            if (choose || edit || reset) {
                afe_settings_open(a);
                a->set_tab = AFE_SET_TAB_APPEARANCE;
            }
            if (!strcmp(what, "palettedark")) afe_theme_set(a, AFE_THEME_DARK);
            if (!strcmp(what, "palettelight")) afe_theme_set(a, AFE_THEME_LIGHT);
            if (!strcmp(what, "palettedefault")) afe_theme_set_preset(a, 0);
            a->dump_after = choose || edit || reset ? 200 : 60;
        }
        if (choose) {
            selftest_click_rect(ui, a->dbg_palette_preset, frame, 100);
            if (frame == 125 || frame == 126) cui_input_key(ui, CUI_KEY_DOWN, frame == 125, 0);
            if (frame == 128 || frame == 129) cui_input_key(ui, CUI_KEY_ENTER, frame == 128, 0);
        }
        if (edit) {
            cui_rect picker = a->dbg_palette_picker;
            selftest_click_rect(ui, picker, frame, 100);
            /* 选择器朝下展开，点击弹出层底部的第一个色块。 */
            cui_rect first_swatch = { picker.x + 12, picker.y + picker.h + 207, 22, 22 };
            selftest_click_rect(ui, first_swatch, frame, 125);
            /* 先关闭浮层，再提交草稿。 */
            cui_rect outside = { picker.x + 280, picker.y + picker.h + 32, 1, 1 };
            selftest_click_rect(ui, outside, frame, 135);
            selftest_click_rect(ui, a->dbg_palette_save, frame, 150);
        }
        if (reset) selftest_click_rect(ui, a->dbg_palette_reset, frame, 100);
    } else if (!strncmp(what, "theme", 5) || !strncmp(what, "accent", 6)) {
        /* 外观（theme.c）。名字里带着哪个词就做哪件事：
         *   dark / light / system   换成深色、浅色、跟随系统
         *   green / blue            主题色换成绿色、换回蓝色
         *   settings                顺手打开设置框（看「外观」那一节的样子）
         *   click                   在设置框里点：themeclick 点「深色」那一段，accentclick 点绿色的色块 */
        bool swatch = !strncmp(what, "accent", 6);
        bool dark = strstr(what, "dark") != NULL, light = strstr(what, "light") != NULL;
        bool green = strstr(what, "green") != NULL, blue = strstr(what, "blue") != NULL;
        bool dialog = strstr(what, "settings") != NULL || strstr(what, "click") != NULL;
        if (frame == 5) {
            if (dark) afe_theme_set(a, AFE_THEME_DARK);
            else if (light) afe_theme_set(a, AFE_THEME_LIGHT);
            else if (strstr(what, "system")) afe_theme_set(a, AFE_THEME_SYSTEM);
            if (green) afe_theme_set_accent(a, CUI_ACCENT_GREEN);
            else if (blue) afe_theme_set_accent(a, CUI_ACCENT_BLUE);
            if (dialog) afe_settings_open(a);
            a->dump_after = dialog ? 200 : 60;
        }
        /* 等设置框淡入完再点。先切到「外观」标签页，再点选择器或色块 */
        if (strstr(what, "click")) selftest_click_rect(ui, a->dbg_set_tab[AFE_SET_TAB_APPEARANCE], frame, 100);
        if (strstr(what, "click") && frame == 150) {
            cui_rect r = swatch ? a->dbg_accent[CUI_ACCENT_GREEN] : a->dbg_theme_seg;
            cui_input_mouse_move(ui, r.x + r.w * (swatch ? 0.5f : 5.0f / 6.0f), r.y + r.h * 0.5f);
        }
        if (strstr(what, "click") && (frame == 151 || frame == 152))
            cui_input_mouse_button(ui, CUI_MOUSE_LEFT, frame == 151);
    } else if (!strcmp(what, "restore")) {       /* 什么都不做：看启动时恢复了哪些标签页 */
    } else if (!strcmp(what, "session")) {       /* 三个标签页，锁一个、涂两个颜色：存盘，下次原样恢复 */
        if (frame == 5) {
            char sub[AFE_PATH_MAX];
            snprintf(sub, sizeof sub, "%s/sub", afe_active(a)->dir.path);
            a->tabs[0].locked = true;
            afe_set_tab_color(a, 0, 4);
            afe_tab_insert(a, arg, 1);
            afe_tab_insert(a, sub, 2);
            afe_set_tab_color(a, 2, 1);
            afe_switch_tab(a, 1);                /* 最后开着的是第二个 */
        }
    } else if (!strcmp(what, "setsession")) {    /* 把"启动时恢复上次的标签页"关掉 */
        if (frame == 5) afe_settings_set(a, "session_restore", "0");
    } else if (!strcmp(what, "termfg")) {        /* 跑在前台不退出的命令 */
        /* 结果打成 FG <过了 3 秒还等不等它> <头 0.6 秒的帧数> <之后 1.2 秒的帧数> <它退出后任务表里还剩几个>：
         *   等着它的时候界面每 16 ms 醒一次（帧数多）；过了 3 秒就不该再醒（帧数接近 0），
         *   而它退出之后子进程要被收掉、任务从表里摘掉（剩 0 个）。
         * cui_request_wakeup 每帧只记最早的那一个：后台任务每帧申请的 16 ms 会把这里约的长唤醒冲掉，
         * 所以要等到"它已经被标记成不用等了"的那一帧才约下一次，那时只剩我这一份。
         * 这个场景不能带 --shot：截图模式会一直出帧，量不出"空闲时醒不醒"。
         * 不截图的隐藏窗口启动后只走 3 帧就睡了，所以要赶在第 2 帧把命令发出去 */
        static double t0, t2, t3;
        static int f1, f2, phase;
        if (in_src && frame == 2) {
            t0 = now_ms();
            /* 没写 {path} 的命令会把路径补在最后，所以要包一层 sh：直接写 sleep 4 会变成 sleep 4 / */
            afe_launch_command(a, "/bin/sh -c \"sleep 4\" {path}", "/", "测试：前台命令", NULL, false);
        }
        if (in_src && frame > 2) {
            double t = (now_ms() - t0) / 1000.0;
            bool given_up = a->jobs && __atomic_load_n(&a->jobs->foreground, __ATOMIC_RELAXED);
            if (getenv("AFE_TRACE")) fprintf(stderr, "TRACE t=%.3f frame=%llu phase=%d jobs=%d given_up=%d redraw=%d\n", t, (unsigned long long)frame, phase, a->jobs != NULL, given_up, cui_needs_redraw(ui));
            if (phase == 0 && t >= 1.0) {
                f1 = (int)frame; phase = 1;
            } else if (phase == 1 && t >= 1.6) {
                a->dbg_fg[0] = (int)frame - f1;
                phase = 2;
            } else if (phase == 2 && (given_up || t >= 6.0)) {
                a->dbg_fg[1] = given_up ? 1 : 0;     /* 到 6 秒还没放弃也算 0，下面几项照样量 */
                f2 = (int)frame; t2 = t;
                phase = 3;
                cui_request_wakeup(ui, 1.3f);
            } else if (phase == 3 && t >= t2 + 1.2) {
                a->dbg_fg[2] = (int)frame - f2;
                t3 = t;
                phase = 4;
                cui_request_wakeup(ui, 0.6f);
            } else if (phase == 4 && t >= t3 + 0.4) {
                int left = 0;
                for (afe_job *j = a->jobs; j; j = j->app_next) left++;
                printf("FG %d %d %d %d\n", a->dbg_fg[1], a->dbg_fg[0], a->dbg_fg[2], left);
                fflush(stdout);
                phase = 5;
                cui_request_wakeup(ui, 1.0f);
            } else if (phase == 5) {
                cui_app_quit(NULL);
            } else if (phase >= 3) {
                cui_request_wakeup(ui, 0.2f);        /* 约的那次来早了：再约一次，别让测试卡死 */
            }
        }
    }
    /* 放在最后：场景代码还要用上一帧记下的矩形，清早了就读到 0 */
    memset(a->dbg_fav, 0, sizeof a->dbg_fav);   /* 这几格只说明"上一帧画没画"，每帧重新记 */
    memset(a->dbg_menu, 0, sizeof a->dbg_menu);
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
           "  CUI_SCREENSHOT_FRAMES  截图前渲染多少帧（默认 90）\n"
           "  AFE_THEME=light|dark 截图时固定成深色或浅色主题（平时按设置里「外观」选的，没设置过就跟着系统）\n",
           argv0);
}

int main(int argc, char **argv) {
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
    if (shot) setenv("CUI_SCREENSHOT", shot, 1);
    if (getenv("AFE_HIDDEN")) hidden = true;

    /* 截图、自测模式只给自动化用：没指定存盘位置的收藏、设置、标签页和配色指到写不了的地方，
     * 免得哪个场景忘了把环境变量指到沙盒，就把测试数据写进用户真的文件 */
    if (shot || getenv("AFE_SELFTEST")) {
        static const char *const files[] = {"AFE_BOOKMARKS_FILE", "AFE_SETTINGS_FILE", "AFE_SESSION_FILE", "AFE_PALETTE_FILE"};
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++)
            if (!getenv(files[i])) setenv(files[i], "/dev/null/afe-selftest", 1);
        const char *palette_file = getenv("AFE_PALETTE_FILE");
        if (!palette_file || !*palette_file) setenv("AFE_PALETTE_FILE", "/dev/null/afe-selftest", 1);
    }

    static afe_app app;
    afe_app_init(&app, start);

    /* 自测用：AFE_TEST_SIZE=760x480 把窗口画成别的大小，看小窗口里的排布 */
    int win_w = 1280, win_h = 800;
    {
        const char *size = getenv("AFE_TEST_SIZE");
        int w, h;
        if (size && sscanf(size, "%dx%d", &w, &h) == 2 && w >= 760 && h >= 480) { win_w = w; win_h = h; }
    }
    /* 一开窗就是设置里选的外观：明暗和主题色在建窗口的时候就交给 CUI（建好再换，CUI 会放一段从旧到新的过渡）。
     * 自测、截图用的 AFE_THEME=light|dark 比设置优先 */
    bool follow_system;
    cui_theme_mode theme = afe_theme_startup(&app, &follow_system);
    cui_app *ca = cui_app_create(&(cui_app_desc){
        .title = "AI 文件管理器",
        .width = win_w, .height = win_h,
        .min_width = 760, .min_height = 480,
        .theme = theme, .accent = afe_theme_accent(&app),
        .follow_system_theme = follow_system,
        .hidden = hidden,
    });
    if (!ca) { fprintf(stderr, "afe: 无法创建窗口\n"); afe_app_free(&app); return 1; }
    app.ca = ca;

    /* 菜单在屏幕顶部的系统菜单栏里（menu.c 描述内容，native_mac.m 建出来）；窗口没有标题栏也归 native_mac.m */
    afe_menu_attach(&app);
    app.native_menu = afe_native_init(ca, &app);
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

    /* 动画默认全关（对人是"飞快"）：第一帧之前就设，弹簧、渐变、过渡都一步到位 */
    cui_set_reduced_motion(cui_app_ui(ca), !afe_anim_on(&app));

    while (cui_app_frame(ca)) {
        cui_ctx *ui = cui_app_ui(ca);
        app.ui = ui;
        if (!fonts_done) { load_cjk_font(ui); fonts_done = true; }
        cui_color base_palette[CUI_TOKEN_COUNT];
        bool custom_palette = afe_theme_begin_palette(&app, base_palette);

        selftest_step(ui, &app, selftest, cui_frame_count(ui));

        double t0 = now_ms();
        afe_ui_frame(ui, &app);
        perf_push(&app, now_ms() - t0);

        /* 窗口标题跟着当前目录走，只在变了的时候写 */
        afe_pane *p = afe_active(&app);
        char want[512];
        snprintf(want, sizeof want, "%s — AI 文件管理器", p->dir.path);
        if (strcmp(want, title)) {
            snprintf(title, sizeof title, "%s", want);
            cui_app_set_title(ca, title);
        }
        if (custom_palette) afe_theme_end_palette(&app, base_palette);
        else if (app.theme_pending) cui_end_frame(ui);
        if (app.theme_pending) afe_theme_apply(&app);
    }

    /* --shot 到了帧数上限要退了，可后台任务还没跑完、转储一直没打（机器特别忙的时候会这样）：
     * 临走前把现在的样子打出来，别让自测拿到空的 */
    if (selftest && getenv("AFE_DUMP_VIEW") && !getenv("AFE_DUMP_FRAME") && !app.dumped) {
        cui_color base_palette[CUI_TOKEN_COUNT];
        afe_theme_begin_palette(&app, base_palette);
        dump_view(&app, cui_frame_count(cui_app_ui(ca)));
    }

    afe_quicklook_release(&app);    /* 预览占着的贴图要在图形环境还在的时候放掉 */
    afe_thumbs_release(&app);       /* 缩略图缓存里的贴图一样 */
    cui_app_destroy(ca);
    afe_app_free(&app);
    return 0;
}
