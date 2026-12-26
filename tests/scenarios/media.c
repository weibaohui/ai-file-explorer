#include "internal.h"

#include <limits.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>    /* 自测造一份样本 PDF 用 */
#endif

#define THUMB_ALBUM_MAX_SIDE 2048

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

/* 专辑夹具：供缩略图并发/队列/容量场景使用，只造在沙盒里。 */
static void selftest_make_album(const char *dir, int count, int side) {
    if (count < 1 || side < 1 || side > THUMB_ALBUM_MAX_SIDE) return;
    uint64_t stride = ((uint64_t)side * 3u + 3u) / 4u * 4u;
    uint64_t total64 = 54u + stride * (uint64_t)side;
    if (total64 > UINT32_MAX) return;
    uint32_t total = (uint32_t)total64;
    uint8_t *b = calloc(1, total);
    if (!b) return;
    b[0] = 'B';
    b[1] = 'M';
    memcpy(b + 2, &total, 4);
    b[10] = 54;
    uint32_t header = 40;
    memcpy(b + 14, &header, 4);
    int32_t w = side, h = side;
    memcpy(b + 18, &w, 4);
    memcpy(b + 22, &h, 4);
    uint16_t planes = 1, bits = 24;
    memcpy(b + 26, &planes, 2);
    memcpy(b + 28, &bits, 2);
    for (int n = 0; n < count; n++) {
        for (int row = 0; row < side; row++) {
            for (int x = 0; x < side; x++) {
                uint8_t *px = b + 54 + (size_t)row * stride + (size_t)x * 3;
                px[0] = (uint8_t)((x + n * 7) & 0xFF);
                px[1] = (uint8_t)((row + n * 11) & 0xFF);
                px[2] = (uint8_t)((x ^ row) & 0xFF);
            }
        }
        char path[AFE_PATH_MAX];
        snprintf(path, sizeof path, "%s/img%03d.bmp", dir, n);
        FILE *fp = fopen(path, "wb");
        if (fp) { fwrite(b, 1, total, fp); fclose(fp); }
    }
    free(b);
}

bool selftest_media(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    const char *arg = paths->arg;
    const char *in = paths->in;
    bool in_src = paths->in_src;
    bool in_dst = paths->in_dst;
    if (!strncmp(what, "iconpack", 8)) {
        if (frame == 5) {
            if (strstr(what, "dark")) afe_theme_set(a, AFE_THEME_DARK);
            else if (strstr(what, "light")) afe_theme_set(a, AFE_THEME_LIGHT);
            if (!strcmp(what, "iconpackclick")) afe_settings_open_tab(a, AFE_SET_TAB_APPEARANCE);
            else if (strcmp(what, "iconpack")) afe_set_view(a, AFE_VIEW_GRID);
            if (!strcmp(what, "iconpacklimit")) afe_icons_refresh(a, true);
            a->test.dump_after = !strcmp(what, "iconpackclick") ? 260 : 260;
        }
        if (!strcmp(what, "iconpackclick")) selftest_click_rect(ui, a->test.icon_pack, frame, 130);
        return true;
    }
    /* 快速预览：选中一项按空格，弹的是系统自带的那一个面板（QLPreviewPanel）。样本文件由
     * selftest_make_media 造（只造在沙盒里）。面板的内容、缩放、翻页都归系统管，这里验的是
     * 应用这一头：开、关、换项目、删掉正在看的那一项 */
    if (!strcmp(what, "qlimg") || !strcmp(what, "qlpdf") || !strcmp(what, "qltext") || !strcmp(what, "qlfolder") ||
             !strcmp(what, "qlinfo") || !strcmp(what, "qlbad") || !strcmp(what, "qlnav") ||
             !strcmp(what, "qlclosefast") || !strcmp(what, "qlfast") || !strcmp(what, "qldelete") || !strcmp(what, "qldeletelast") ||
             !strcmp(what, "qldeletehold") || !strcmp(what, "qldeletecmd") || !strcmp(what, "qldeletealt") ||
             !strcmp(what, "qldeleteperm") || !strcmp(what, "qldeletefolder") ||
             !strcmp(what, "qldeletemulti") || !strcmp(what, "qldeletemoved") ||
             !strcmp(what, "qldeletetwice")) {
        bool delete_twice = !strcmp(what, "qldeletetwice");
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
        if (frame == 5) a->test.dump_after = 260;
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
        if (in_src && delete_twice) {
            if (frame == 100 || frame == 101) cui_input_key(ui, CUI_KEY_BACKSPACE, frame == 100, 0);
            if (frame == 102) afe_quicklook_trash(a);   /* 第一次还在后台收尾时再触发一次 */
        }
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
            selftest_click_rect(ui, a->test.del_btn, frame, 150);
        }
    } else if (!strncmp(what, "folderfilter", 12)) {
        if (frame == 5) a->test.dump_after = 170;
        selftest_click_rect(ui, a->title.filter, frame, 20);
        if (frame == 55 && a->filter.open && (!strcmp(what, "folderfilter") || !strcmp(what, "folderfilterreset"))) {
            a->filter.draft.type = AFE_TYPE_EXTENSION;
            snprintf(a->filter.draft.extension, sizeof a->filter.draft.extension, " .PDF ");
            a->filter.draft.size = AFE_SIZE_UNDER_1MB;
            a->filter.draft.date = AFE_DATE_TODAY;
            afe_set_query(a, "报告");
            if (afe_active(a)->dir.view_count > 0) afe_select_only(a, afe_active(a)->dir.view[0]);
        }
        if (!strcmp(what, "folderfiltertype")) {
            selftest_click_rect(ui, a->test.filter_type, frame, 55);
            if (a->test.filter_menu)
                selftest_click_rect(ui, a->test.filter_item[1], frame, 76);
        }
        if (!strcmp(what, "folderfilter"))
            selftest_click_rect(ui, a->test.filter_apply, frame, 110);
        if (!strcmp(what, "folderfilterreset")) {
            if (frame == 100) afe_set_filter(a, &(afe_filter){.type = AFE_TYPE_IMAGE});
            if (frame == 110) cui_input_key(ui, CUI_KEY_ESCAPE, true, 0);
            if (frame == 111) cui_input_key(ui, CUI_KEY_ESCAPE, false, 0);
            if (frame == 130 && in_src) { afe_set_query(a, ""); afe_go(a, arg, true); }
        }
    } else if (!strcmp(what, "folderview")) {
        if (frame == 5) a->test.dump_after = 160;
        selftest_click_rect(ui, a->test.view_mode[AFE_VIEW_GRID], frame, 30);
        if (frame == 60 && in_src) afe_go(a, arg, true);
        if (frame == 90 && in_dst) {
            a->test.key[0] = (int)afe_active(a)->view;
            afe_back(a);
        }
    } else if (!strcmp(what, "sidebartoggle")) {
        if (frame == 5) a->test.dump_after = 150;
        selftest_click_rect(ui, a->test.sidebar_toggle, frame, 25);
    } else if (!strcmp(what, "thumbsizeclick")) {
        if (frame == 5) a->test.dump_after = 160;
        selftest_click_rect(ui, a->test.view_mode[AFE_VIEW_THUMB], frame, 20);
        selftest_click_rect(ui, a->test.view_size, frame, 65);
        cui_rect right_half = a->test.view_slider;
        right_half.x += right_half.w * 0.5f;
        right_half.w *= 0.5f;
        selftest_click_rect(ui, right_half, frame, 110);
    } else if (!strcmp(what, "thumb") || !strcmp(what, "thumbzoom")) {
        /* 缩略图视图：selftest_make_media 造的图片在后台解成贴图，缓存里对上号；⌘3 或菜单换过来。
         * thumbzoom 再把大小改到 200（滑块拖动的效果，视图按它重新排格子） */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) afe_set_view(a, AFE_VIEW_THUMB);
        if (frame == 5) a->test.dump_after = 280;            /* 解码一次一张，等队列排完再打转储 */
        if (!strcmp(what, "thumbzoom") && frame == 10) a->images.thumb_size = 200.0f;
    } else if (!strcmp(what, "thumbcachecold") || !strcmp(what, "thumbcacheperm") ||
               !strcmp(what, "thumbcachecleanup")) {
        /* 磁盘缓存的冷启动 / 权限降级 / 容量清理：自带样本，场景结束等解码和写盘都停下 */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) {
            afe_set_query(a, "seq");
            afe_set_view(a, AFE_VIEW_THUMB);
        }
        if (frame == 5) a->test.dump_after = 320;
    } else if (!strcmp(what, "thumbcachewarm") || !strcmp(what, "thumbcacheprobe")) {
        /* 热启动 / 损坏和 mtime 变化的探针：不重造样本，文件和 mtime 必须保持原样 */
        if (frame == 6) afe_reload(a);
        if (frame == 8) {
            afe_set_query(a, "seq");
            afe_set_view(a, AFE_VIEW_THUMB);
        }
        if (frame == 5) a->test.dump_after = 320;
    } else if (!strcmp(what, "thumbfail")) {
        /* 只有坏图片和坏 PDF：解码失败不写磁盘缓存，内存里记失败记号避免每帧重排 */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) {
            afe_set_query(a, "broken");
            afe_set_view(a, AFE_VIEW_THUMB);
        }
        if (frame == 5) a->test.dump_after = 120;
    } else if (!strcmp(what, "thumbcancel")) {
        /* 换目录时取消：先起解码（AFE_THUMB_TEST_HOLD_MS 按住），第 14 帧换到 arg */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) {
            afe_set_query(a, "seq");
            afe_set_view(a, AFE_VIEW_THUMB);
        }
        if (frame == 14 && arg && *arg) afe_go(a, arg, true);
        if (frame == 5) a->test.dump_after = 120;
    } else if (!strcmp(what, "thumbworkers") || !strcmp(what, "thumbqueue") ||
               !strcmp(what, "thumbvisible") || !strcmp(what, "thumbcacheevict") ||
               !strcmp(what, "thumbscanvisible")) {
        /* 专辑目录只有图片：大格子验可见项和 worker 数，小格子验队列上限，256 方图验容量淘汰 */
        bool evict = !strcmp(what, "thumbcacheevict");
        int count = evict ? 10 : 60;
        if (!strcmp(what, "thumbscanvisible")) count = 200;
        int side = evict ? 256 : 64;
        const char *c = getenv("AFE_THUMB_ALBUM_COUNT");
        const char *s = getenv("AFE_THUMB_ALBUM_SIDE");
        if (c && atoi(c) > 0) count = atoi(c);
        if (s) {
            char *end = NULL;
            long n = strtol(s, &end, 10);
            if (end != s && (!end || !*end) && n > 0) side = n > INT_MAX ? INT_MAX : (int)n;
        }
        if (in_src && frame == 5) selftest_make_album(in, count, side);
        if (frame == 6) afe_reload(a);
        if (frame == 8) {
            a->images.thumb_size = evict || !strcmp(what, "thumbqueue") ? 64.0f : 256.0f;
            afe_set_view(a, AFE_VIEW_THUMB);
        }
        if (!strcmp(what, "thumbscanvisible") && frame == 10) {
            afe_thumb_queue_clear(a);
            afe_set_view(a, AFE_VIEW_LIST);
        }
        if (!strcmp(what, "thumbscanvisible") && frame >= 11 && afe_thumb_active(a) == 0) {
            afe_thumb_queue_clear(a);
            afe_pane *p = afe_active(a);
            int cols = p->grid_cols > 0 ? p->grid_cols : 1;
            int visible = p->vis_first >= 0 ? p->vis_first * cols : 0;
            int offscreen = p->dir.view_count - 1;
            if (visible >= 0 && visible < p->dir.view_count && offscreen > visible) {
                int off = p->dir.view[offscreen];
                int vis = p->dir.view[visible];
                char vis_path[AFE_PATH_MAX], off_path[AFE_PATH_MAX];
                snprintf(vis_path, sizeof vis_path, "%s/%s", p->dir.path,
                         afe_entry_name(&p->dir, vis));
                snprintf(off_path, sizeof off_path, "%s/%s", p->dir.path,
                         afe_entry_name(&p->dir, off));
                afe_set_view(a, AFE_VIEW_THUMB);
                (void)afe_thumb_find(a, &p->dir.items[vis], vis_path, NULL, NULL);
                (void)afe_thumb_find(a, &p->dir.items[off], off_path, NULL, NULL);
                afe_thumb_tick(a);
                afe_set_view(a, AFE_VIEW_LIST);
            }
        }
        if (frame == 5) a->test.dump_after = 160;
    } else if (!strcmp(what, "thumbalbumbad")) {
        if (in_src && frame == 5) selftest_make_album(in, 1, 65536);
        if (frame == 6) afe_reload(a);
        if (frame == 5) a->test.dump_after = 40;
    } else if (!strcmp(what, "photolong") || !strcmp(what, "photowide")) {
        if (frame == 5) {
            afe_set_view(a, AFE_VIEW_PHOTOS);
            afe_set_query(a, !strcmp(what, "photolong") ? "long.bmp" : "wide.bmp");
            a->test.dump_after = 180;
        }
    } else if (!strcmp(what, "photos") || !strcmp(what, "photosize")) {
        /* 照片视图：图片按原本的长宽比排成瀑布，尺寸后台扫头；photosize 把目标行高改到 300 */
        if (in_src && frame == 5) selftest_make_media(in);
        if (frame == 6) afe_reload(a);
        if (frame == 8) afe_set_view(a, AFE_VIEW_PHOTOS);
        if (frame == 5) a->test.dump_after = 280;
        if (!strcmp(what, "photosize") && frame == 10) a->images.photo_size = 300.0f;
    } else if (!strcmp(what, "openthumbimg") || !strcmp(what, "openphotoimg") ||
               !strcmp(what, "openphotoname")) {
        /* 双击带贴图的格子：解出贴图的格子画的是 canvas（交互控件），鼠标在图片上时
         * 它成了鼠标底下的控件，格子（卡片）就收不到点击——四个视图的双击行为要一样，
         * 只匹配 sample.bmp，避免 sample.pdf 先解码完成，两次点击落到不同格子。
         * openphotoname 点的是图片下方的文件名：它和图片属于同一条项目命中面。 */
        bool name_click = !strcmp(what, "openphotoname");
        if (in_src && frame == 5) { selftest_make_media(in); a->test.dump_after = 280; }
        if (frame == 6) afe_reload(a);
        if (frame == 8) {
            afe_set_view(a, !strcmp(what, "openthumbimg") ? AFE_VIEW_THUMB : AFE_VIEW_PHOTOS);
            afe_set_query(a, "sample.bmp");
        }
        /* 贴图解出来才点：没解出来时格子里画的是图标，双击走的还是卡片路径，就测不到画布收点击。
         * 点在图片画布上（比格子中心准）。等到哪一帧记下来，从那帧起连点两下；等要有上限——
         * 到 260 帧还没就绪就不点了，launches 和 dbg_imgready 的断言都会失败 */
        cui_rect img = !strcmp(what, "openthumbimg") ? a->test.thumb_img : a->test.photo_img;
        if (name_click)
            img = (cui_rect){ a->test.photo.x, a->test.photo.y + a->test.photo.h + 9,
                              a->test.photo.w, 1 };
        if (img.w > 0 && frame < 260 && a->test.img_click_at == 0) a->test.img_click_at = (int)frame;
        if (a->test.img_click_at > 0) {
            uint64_t at = (uint64_t)a->test.img_click_at;
            selftest_click_rect(ui, img, frame, at);
            selftest_click_rect(ui, img, frame, at + 3);
        }
    } else if (!strcmp(what, "voleject")) {
        /* 侧栏卷行上的「推出」：selftest.sh 先用 hdiutil 挂了一个小的盘镜像（/Volumes/afevol），
         * 侧栏的「位置」里就有它。点击前记下按钮数，和挂载测试卷时的卷数对照。
         * 推出放到后台做（卸载+弹出），完事位置列表重读、提示条报卷名；转储等后台任务收尾再打 */
        if (frame == 5) {
            a->test.eject_find = getenv("AFE_EJECT_VOL");
            a->test.dump_after = 220;
        }
        if (frame == 100) {
            a->test.eject_before_click = a->test.eject_n;
            cui_rect r = a->test.eject;
            if (r.w > 0) cui_input_mouse_move(ui, r.x + r.w * 0.5f, r.y + r.h * 0.5f);
        }
        if (frame == 101 || frame == 102) cui_input_mouse_button(ui, CUI_MOUSE_LEFT, frame == 101);
    } else return false;
    return true;
}
