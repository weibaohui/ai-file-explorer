/*
 * quicklook.c —— 快速预览：选中一项按空格，弹出一个面板看它的大致内容（同访达）
 *
 * macOS 上用的是系统自带的快速预览面板（QLPreviewPanel，native_mac.m 接的）：窗口多大、
 * 边框多窄、放什么按钮都是系统定的，图片、PDF、视频、音频、Office 文稿这些它能认的全归它画，
 * 应用这边只递上「有哪些项目、现在看第几个」。文件区域的光标跟面板里翻到的那一项互相跟着走，
 * delete 键（移到废纸篓）、⌥⌘⌫（彻底删除）也照旧。面板关掉、换项目，这里的收尾照旧，
 * 只是从来不开后台任务。
 *
 * 别的平台上才走下面的自绘面板：能预览的：图片（解码成一张贴图，可以缩放拖动）、PDF（一页
 * 一页地渲染）、文本和源代码、文件夹（里面有什么）。别的类型先只给信息。
 *
 * 解码、渲染、读文件全都放在后台任务里（jobs.c）：界面线程只在一帧的开头接过结果，
 * 做的都是一次性的常数工作（上传一张贴图、接过几块内存）。面板一关就不留后台任务，
 * 空闲时照样零 CPU。
 *
 * 每换一个要预览的项目，代号（gen）就加一：比它旧的结果回来时直接扔掉，不会盖掉新的。
 * 解码一次只让一个线程做：快速按方向键翻过一串大图时，排在后面的任务轮到它时发现自己
 * 已经过期，直接退出，不会同时解码好几张大图把内存和 CPU 吃光。
 *
 * 解码用的是系统自带的 ImageIO（纯 C 接口）：JPEG、PNG、GIF、HEIC、WebP、TIFF 这些它都认，
 * 解码时顺手按最长边缩到 QL_MAX_PIXELS，几千万像素的照片也不会占一大块内存。
 * PDF 用 CoreGraphics 渲染。这两个只在 macOS 上有，别的平台上图片和 PDF 退回成信息卡。
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "ops.h"
#include "native.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#endif

#define QL_MAX_PIXELS    2560        /* 图片最长的一边最多解码到这么多像素 */
#define QL_PAGE_PIXELS   2000        /* PDF 的一页最长的一边渲染到这么多像素 */
#define QL_TEXT_MAX      (4u << 20)  /* 文本最多读这么多字节 */
#define QL_TEXT_LINES    300000      /* 文本最多列这么多行 */
#define QL_FOLDER_MAX    400         /* 文件夹里最多列这么多项 */

/* 排队用的锁：同一时刻只让一个线程解码 */
static pthread_mutex_t g_gate = PTHREAD_MUTEX_INITIALIZER;

/* ImageIO 认的图片格式里挑常见的。没列到的格式交给下面"看着像不像文本"去判断 */
static const char *const k_image_exts[] = {
    "png", "jpg", "jpeg", "jpe", "jpf", "gif", "bmp", "tif", "tiff", "heic", "heif", "webp", "avif",
    "ico", "icns", "psd", "psb", "dng", "cr2", "cr3", "nef", "arw", "rw2", "orf", "raf", "jp2", NULL,
};
/* 表格里其实是纯文本的几种；其余的（Numbers、Excel）读不出来，只给信息 */
static const char *const k_plain_sheets[] = {"csv", "tsv", NULL};
/* "文稿"里其实不是纯文本的几种 */
static const char *const k_rich_docs[] = {"rtf", "doc", "docx", "odt", "pages", NULL};

static bool ext_in(const char *ext, const char *const *list) {
    if (!ext || !*ext) return false;
    for (int i = 0; list[i]; i++) if (!strcasecmp(ext, list[i])) return true;
    return false;
}

/* ------------------------------------------------------------------ */
/* 一次预览的参数与结果                                                */
/* ------------------------------------------------------------------ */

typedef struct afe_ql_req {
    afe_app *a;
    uint64_t gen;
    char path[AFE_PATH_MAX];
    uint8_t kind;                   /* 发起时从目录条目上知道的种类 */
    int want_page;                  /* PDF：要第几页（1 起）。0 是头一回，读完总页数后渲染第一页 */

    int type;                       /* 结果：AFE_QL_IMAGE / PDF / TEXT / FOLDER / INFO / FAILED */
    uint8_t *pixels;                /* 图片，或 PDF 的一页：RGBA，每行 w * 4 字节，从上往下 */
    int w, h;
    int page, pages;                /* PDF：渲染的是第几页、一共几页 */
    char *text;  size_t text_size;  /* 文本的全部字节 */
    afe_ql_line *lines;  int line_count;  bool truncated;
    afe_dir dir;                    /* 文件夹的内容，已经排好序 */
} afe_ql_req;

static void req_free(afe_ql_req *r) {
    if (!r) return;
    free(r->pixels);
    free(r->text);
    free(r->lines);
    afe_dir_free(&r->dir);
    free(r);
}

/* ------------------------------------------------------------------ */
/* 解码（只在后台线程上跑）                                            */
/* ------------------------------------------------------------------ */

#if defined(__APPLE__)

/* 把一张 CGImage 画进一块 RGBA 内存（不预乘 alpha）。成功时 *out 是 malloc 出来的，
 * 用完要 free */
static bool bitmap_from_image(CGImageRef img, uint8_t **out, int *w, int *h) {
    size_t iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
    if (!iw || !ih || iw > 16384 || ih > 16384) return false;
    size_t stride = iw * 4;
    uint8_t *buf = calloc(1, stride * ih);
    if (!buf) return false;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    /* 内存里一个像素四个字节，依次是 R G B A */
    CGContextRef ctx = CGBitmapContextCreate(buf, iw, ih, 8, stride, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(buf); return false; }
    CGContextSetRenderingIntent(ctx, kCGRenderingIntentPerceptual);
    CGContextDrawImage(ctx, CGRectMake(0, 0, iw, ih), img);
    CGContextRelease(ctx);
    /* CoreGraphics 给的是预乘过的 alpha（颜色已经乘过透明度）；贴图要的是普通的 */
    size_t n = iw * ih;
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = buf + i * 4;
        int a = p[3];
        if (!a || a == 255) continue;
        p[0] = (uint8_t)AFE_MIN(255, p[0] * 255 / a);
        p[1] = (uint8_t)AFE_MIN(255, p[1] * 255 / a);
        p[2] = (uint8_t)AFE_MIN(255, p[2] * 255 / a);
    }
    *out = buf;
    *w = (int)iw;
    *h = (int)ih;
    return true;
}

static CFURLRef url_of(const char *path) {
    CFStringRef s = CFStringCreateWithFileSystemRepresentation(NULL, path);
    if (!s) return NULL;
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, s, kCFURLPOSIXPathStyle, false);
    CFRelease(s);
    return url;
}

static bool decode_image(const char *path, afe_ql_req *r) {
    CFURLRef url = url_of(path);
    if (!url) return false;
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src) return false;

    /* 解码的时候就把最长边缩到 QL_MAX_PIXELS，顺带把手机照片的旋转方向摆正 */
    int32_t max_px = QL_MAX_PIXELS;
    CFNumberRef max_n = CFNumberCreate(NULL, kCFNumberIntType, &max_px);
    const void *keys[] = { kCGImageSourceThumbnailMaxPixelSize, kCGImageSourceCreateThumbnailFromImageAlways,
                           kCGImageSourceCreateThumbnailWithTransform, kCGImageSourceShouldCacheImmediately };
    const void *vals[] = { max_n, kCFBooleanTrue, kCFBooleanTrue, kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, vals, 4, &kCFCopyStringDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CGImageRef img = opts ? CGImageSourceCreateThumbnailAtIndex(src, 0, opts) : NULL;
    if (opts) CFRelease(opts);
    CFRelease(max_n);
    CFRelease(src);
    if (!img) return false;
    bool ok = bitmap_from_image(img, &r->pixels, &r->w, &r->h);
    CGImageRelease(img);
    return ok;
}

/* 渲染 PDF 的第 page_no 页（1 起）。总页数写进 r->pages */
static bool render_pdf_page(const char *path, int page_no, afe_ql_req *r) {
    CFURLRef url = url_of(path);
    if (!url) return false;
    CGPDFDocumentRef doc = CGPDFDocumentCreateWithURL(url);
    CFRelease(url);
    if (!doc) return false;
    int total = CGPDFDocumentGetNumberOfPages(doc);
    r->pages = total > 0 ? total : 1;
    if (page_no < 1) page_no = 1;
    if (page_no > total) page_no = total;
    CGPDFPageRef page = total > 0 ? CGPDFDocumentGetPage(doc, page_no) : NULL;
    bool ok = false;
    if (page) {
        CGRect box = CGPDFPageGetBoxRect(page, kCGPDFCropBox);
        if (CGRectIsEmpty(box)) box = CGPDFPageGetBoxRect(page, kCGPDFMediaBox);
        CGFloat wpt = box.size.width, hpt = box.size.height;
        if (wpt > 0 && hpt > 0) {
            int rot = CGPDFPageGetRotationAngle(page);     /* 0 / 90 / 180 / 270：这一页的内容转了几度 */
            bool sideways = rot == 90 || rot == 270;
            CGFloat out_w = sideways ? hpt : wpt, out_h = sideways ? wpt : hpt;
            CGFloat scale = QL_PAGE_PIXELS / AFE_MAX(out_w, out_h);
            if (scale > 6.0f) scale = 6.0f;                /* 很小的页面也不用放得太大 */
            size_t pw = (size_t)ceilf((float)out_w * scale), ph = (size_t)ceilf((float)out_h * scale);
            uint8_t *buf = calloc(1, pw * ph * 4);
            CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef ctx = buf && rgb ? CGBitmapContextCreate(buf, pw, ph, 8, pw * 4, rgb, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big) : NULL;
            if (rgb) CGColorSpaceRelease(rgb);
            if (ctx) {
                CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);         /* 纸是白的 */
                CGContextFillRect(ctx, CGRectMake(0, 0, pw, ph));
                CGContextSaveGState(ctx);
                CGContextScaleCTM(ctx, scale, scale);
                /* 位图上下文和 PDF 都是 y 朝上，不用翻转，只要把这一页的左下角挪到原点。
                 * 转了 90 度、270 度的页面：输出的宽高已经对调，内容再绕着转回来 */
                if (rot == 90)       { CGContextTranslateCTM(ctx, wpt, 0);      CGContextRotateCTM(ctx, M_PI_2);  }
                else if (rot == 180) { CGContextTranslateCTM(ctx, wpt, hpt);    CGContextRotateCTM(ctx, M_PI);    }
                else if (rot == 270) { CGContextTranslateCTM(ctx, 0, hpt);      CGContextRotateCTM(ctx, -M_PI_2); }
                CGContextTranslateCTM(ctx, -box.origin.x, -box.origin.y);
                CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
                CGContextDrawPDFPage(ctx, page);
                CGContextRestoreGState(ctx);
                CGContextRelease(ctx);
                r->pixels = buf;
                r->w = (int)pw;
                r->h = (int)ph;
                ok = true;
            } else {
                free(buf);
            }
        }
    }
    CGPDFDocumentRelease(doc);
    r->page = page_no;
    return ok;
}

/* UTF-16 的文本（Windows 上存的常见）：转成 UTF-8 */
static uint8_t *utf16_to_utf8(uint8_t *b, size_t n, size_t *out_len) {
    CFStringRef s = CFStringCreateWithBytes(NULL, b, (CFIndex)n, kCFStringEncodingUnicode, true);
    if (!s) return NULL;
    CFIndex cap = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    char *u = cap > 0 && cap < (CFIndex)(2 * QL_TEXT_MAX) ? malloc((size_t)cap) : NULL;
    uint8_t *out = NULL;
    if (u && CFStringGetCString(s, u, cap, kCFStringEncodingUTF8)) {
        *out_len = strlen(u);
        out = (uint8_t *)u;
    } else {
        free(u);
    }
    CFRelease(s);
    return out;
}

#endif /* __APPLE__ */

/* ------------------------------------------------------------------ */
/* 文本                                                                */
/* ------------------------------------------------------------------ */

/* 把读进来的字节按行切开。开头 8 KB 里就有 0 字节的不是文本（是程序、图片那一类）*/
static bool text_split(afe_ql_req *r) {
    for (size_t i = 0; i < 8192 && i < r->text_size; i++)
        if (r->text[i] == 0) return false;
    size_t cap = r->text_size + 1;
    if (cap > QL_TEXT_LINES + 1) cap = QL_TEXT_LINES + 1;
    r->lines = malloc(cap * sizeof *r->lines);
    if (!r->lines) return false;
    int n = 0;
    size_t start = 0;
    for (size_t i = 0; i < r->text_size && n < QL_TEXT_LINES; i++) {
        if (r->text[i] != '\n') continue;
        size_t len = i - start;
        if (len && r->text[i - 1] == '\r') len--;        /* Windows 的行尾是 \r\n */
        r->lines[n].off = (int32_t)start;
        r->lines[n].len = (int32_t)len;
        n++;
        start = i + 1;
    }
    if (start < r->text_size && n < QL_TEXT_LINES) {     /* 最后一行没有换行符收尾 */
        size_t len = r->text_size - start;
        if (len && r->text[r->text_size - 1] == '\r') len--;
        r->lines[n].off = (int32_t)start;
        r->lines[n].len = (int32_t)len;
        n++;
    }
    r->line_count = n;
    /* 行数到了上限、后面还有内容：那些不显示了 */
    r->truncated = r->truncated || (n >= QL_TEXT_LINES && start < r->text_size);
    return true;
}

/* 读一个文本文件。返回 false：读不了，或者不是文本 */
static bool load_text(afe_ql_req *r, const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    uint8_t *buf = malloc(QL_TEXT_MAX);
    if (!buf) { fclose(fp); return false; }
    size_t n = fread(buf, 1, QL_TEXT_MAX, fp);
    bool more = n >= QL_TEXT_MAX && fgetc(fp) != EOF;    /* 文件比要读的那一段还长 */
    fclose(fp);
    r->truncated = more;

    if (n >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) {   /* UTF-8 的字节顺序标记 */
        memmove(buf, buf + 3, n - 3);
        n -= 3;
    }
#if defined(__APPLE__)
    if (n >= 2 && ((buf[0] == 0xFF && buf[1] == 0xFE) || (buf[0] == 0xFE && buf[1] == 0xFF))) {
        size_t out_len = 0;
        uint8_t *u = utf16_to_utf8(buf, n, &out_len);
        if (u) { free(buf); buf = u; n = out_len; }
    }
#endif
    r->text = (char *)buf;
    r->text_size = n;
    if (!text_split(r)) {
        free(r->text);
        r->text = NULL;
        return false;
    }
    return true;
}

/* 这一类文件读出来是不是文本。拿不准的（没见过的扩展名、没有扩展名）也算，
 * load_text 会先看开头有没有 0 字节 */
static bool maybe_text(uint8_t kind, const char *ext) {
    switch (kind) {
    case AFE_KIND_AUDIO: case AFE_KIND_VIDEO: case AFE_KIND_ARCHIVE: case AFE_KIND_SLIDE:
    case AFE_KIND_FONT: case AFE_KIND_APP: case AFE_KIND_PDF: case AFE_KIND_IMAGE:
        return false;
    case AFE_KIND_SHEET: return ext_in(ext, k_plain_sheets);
    case AFE_KIND_DOC:   return !ext_in(ext, k_rich_docs);
    default:             return true;
    }
}

#if !defined(__APPLE__)
/* 别的平台没有 ImageIO 和 CoreGraphics：图片和 PDF 退回成信息卡 */
static bool decode_image(const char *path, afe_ql_req *r) { (void)path; (void)r; return false; }
static bool render_pdf_page(const char *path, int page, afe_ql_req *r) { (void)path; (void)page; (void)r; return false; }
#endif

/* ------------------------------------------------------------------ */
/* 后台任务                                                            */
/* ------------------------------------------------------------------ */

/* 后台任务回来了（界面线程）：还是当前这个项目的结果就接过来，否则扔掉 */
static void ql_done(afe_job *j);

static void ql_work(afe_job *j) {
    afe_ql_req *r = j->user;
    r->type = AFE_QL_INFO;
    struct stat st;
    if (stat(r->path, &st) != 0) { r->type = AFE_QL_FAILED; return; }

    const char *name = afe_path_last(r->path);
    if (S_ISDIR(st.st_mode)) {
        size_t n = strlen(name);
        if (n > 4 && !strcasecmp(name + n - 4, ".app")) return;    /* 应用程序包：只给信息 */
        /* 文件夹：把里面的项目读出来排好序。读不出来（没有权限、是替身但目标没了）就说失败 */
        r->type = AFE_QL_FAILED;
        if (!afe_job_cancelled(j) && afe_dir_load(&r->dir, r->path, -1.0) == AFE_LOAD_OK) {
            afe_dir_rebuild_view(&r->dir, AFE_SORT_NAME, false, "", true, NULL);
            r->type = AFE_QL_FOLDER;
        }
        if (r->type != AFE_QL_FOLDER) afe_dir_free(&r->dir);
        return;
    }
    if (!S_ISREG(st.st_mode)) return;

    const char *dot = afe_name_ext(name);
    const char *ext = dot ? dot + 1 : "";
    bool ok = false;
    if (!strcasecmp(ext, "pdf")) {
        if (!afe_job_cancelled(j)) {
            pthread_mutex_lock(&g_gate);
            ok = !afe_job_cancelled(j) && render_pdf_page(r->path, r->want_page > 0 ? r->want_page : 1, r);
            pthread_mutex_unlock(&g_gate);
        }
        r->type = ok ? AFE_QL_PDF : AFE_QL_FAILED;
    } else if (ext_in(ext, k_image_exts)) {
        if (!afe_job_cancelled(j)) {
            pthread_mutex_lock(&g_gate);
            ok = !afe_job_cancelled(j) && decode_image(r->path, r);
            pthread_mutex_unlock(&g_gate);
        }
        r->type = ok ? AFE_QL_IMAGE : AFE_QL_INFO;     /* 扩展名是图片、内容读不出来：只给信息 */
    } else if (maybe_text(r->kind, ext)) {
        if (load_text(r, r->path)) r->type = AFE_QL_TEXT;
    }
}

/* ------------------------------------------------------------------ */
/* 界面线程这边                                                        */
/* ------------------------------------------------------------------ */

static void release_content(afe_app *a) {
    afe_ql *q = &a->ql;
    if (q->tex) cui_image_destroy(a->ui, q->tex);
    q->tex = 0;
    for (int i = 0; i < AFE_QL_PAGES; i++)
        if (q->pages[i].tex) cui_image_destroy(a->ui, q->pages[i].tex);
    memset(q->pages, 0, sizeof q->pages);
    free(q->text);
    free(q->lines);
    q->text = NULL;
    q->lines = NULL;
    q->line_count = 0;
    afe_dir_free(&q->dir);
    memset(&q->dir, 0, sizeof q->dir);
    q->shown = 0;
    q->zoom = q->vzoom = 0;
}

/* 面板关了：后台任务叫停，占着的内存放掉。之后才回来的结果一律扔掉 */
static void ql_reset(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_job_cancel(q->job);
    q->job = NULL;
    q->gen++;
    release_content(a);
    q->mode = AFE_QL_CLOSED;
    q->loading = q->page_loading = false;
    q->resync = q->del_held = false;    /* 关了面板：等着换下一项的、按着的 delete 键，都不算了 */
}

static void make_base(afe_ql *q) {
    char sz[32], tm[32];
    afe_fmt_time(q->mtime, tm, sizeof tm);
    if (q->kind == AFE_KIND_FOLDER) snprintf(q->base, sizeof q->base, "%s · %s", afe_kind_label((afe_kind)q->kind), tm);
    else {
        afe_fmt_size(q->size, sz, sizeof sz);
        snprintf(q->base, sizeof q->base, "%s · %s · %s", afe_kind_label((afe_kind)q->kind), sz, tm);
    }
}

/* 换到另一个要预览的项目 */
static void ql_show(afe_app *a, const afe_pane *p, int item) {
    afe_ql *q = &a->ql;
    if (item < 0 || item >= p->dir.count) { afe_quicklook_close(a); return; }
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);

    afe_job_cancel(q->job);         /* 上一个项目的后台任务：别干了 */
    q->job = NULL;
    q->gen++;
    release_content(a);
    snprintf(q->name, sizeof q->name, "%s", name);
    afe_path_join(q->path, sizeof q->path, p->dir.path, name);
    q->kind = e->kind;
    q->size = e->size;
    q->mtime = e->mtime;
    q->page = q->want_page = q->pages_total = 0;
    q->extra[0] = 0;
    make_base(q);

    if (q->native) {
        /* 原生面板自己读文件、自己画：这里只按种类说一声面板里会是什么（转储和自测用），
         * 再叫面板跳到这一行。后台任务一张都不用开 */
        const char *dot = afe_name_ext(name);
        const char *ext = dot ? dot + 1 : "";
        if (q->kind == AFE_KIND_FOLDER)      q->mode = AFE_QL_FOLDER;
        else if (!strcasecmp(ext, "pdf"))    q->mode = AFE_QL_PDF;
        else if (ext_in(ext, k_image_exts))  q->mode = AFE_QL_IMAGE;
        else if (maybe_text(q->kind, ext))   q->mode = AFE_QL_TEXT;
        else                                 q->mode = AFE_QL_INFO;
        int row = item >= 0 ? afe_view_row_of_item(&p->dir, item) : -1;
        q->native_index = row;
        afe_native_ql_set_index(row);
        return;
    }

    q->mode = AFE_QL_LOADING;
    q->loading = true;

    afe_ql_req *r = calloc(1, sizeof *r);
    if (!r) { q->mode = AFE_QL_FAILED; q->loading = false; return; }
    r->a = a;
    r->gen = q->gen;
    snprintf(r->path, sizeof r->path, "%s", q->path);
    r->kind = e->kind;
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在预览 %s", name);
    q->job = afe_job_run(a, ql_work, ql_done, r, title);
    q->job->kind = AFE_JOB_QUICKLOOK;
}

void afe_quicklook_toggle(afe_app *a) {
    afe_ql *q = &a->ql;
    if (q->open) { afe_quicklook_close(a); return; }
    afe_pane *p = afe_active(a);
    int item = p->sel.cursor;
    if (item < 0 || item >= p->dir.count) { afe_note(a, "先选中一个项目", CUI_TONE_WARNING); return; }
    q->native = afe_native_ql_supported();
    q->open = true;
    q->tab = a->browser.active;
    ql_show(a, p, item);
    if (q->native) afe_native_ql_open();      /* 面板亮出来（第一次会创建它，窗口多大归系统管）*/
}

void afe_quicklook_close(afe_app *a) {
    a->ql.open = false;
    if (a->ql.native) afe_native_ql_close();  /* 藏起来：下一次空格再亮出来 */
    ql_reset(a);
}

void afe_quicklook_release(afe_app *a) {
    a->ql.open = false;
    if (a->ql.native) afe_native_ql_close();
    ql_reset(a);
}

/* 预览开着的那一页标签还在吗（换过页、关过页就不在了）。面板里列的是这一页的目录，
 * 页不在了面板就没有内容可给，tick 会顺着把它收起来 */
static afe_pane *ql_native_pane(afe_app *a) {
    afe_ql *q = &a->ql;
    if (q->tab < 0 || q->tab >= a->browser.count) return NULL;
    afe_pane *p = &a->browser.tabs[q->tab];
    /* 页签数组在关页时会往前挪，光看下标可能指到别的页：再对一对路径，不匹配就当不在了。
     * q->path 是目录路径拼上名字：普通目录中间隔着 '/'；根目录 "/" 自己带着尾斜杠，后面直接跟名字 */
    size_t n = strlen(p->dir.path);
    if (!n || strncmp(p->dir.path, q->path, n) != 0) return NULL;
    if (p->dir.path[n - 1] == '/') return q->path[n] ? p : NULL;
    return (q->path[n] == '/' && q->path[n + 1]) ? p : NULL;
}

/* 原生面板这边没人管的事，每帧在这里看一眼（afe_handle_shortcuts 每帧都会走到）：
 *   面板被它自己的键收掉了（空格、Esc、左上角的 ×）——应用这边收尾；
 *   面板里按了方向键——光标跟着挪，文件区域滚到看得见的地方。
 * 面板显示第几行和 q->native_index 不一样才算"面板那边动了"：ql_show 同步过去时两边本来就该相等 */
static void ql_native_tick(afe_app *a) {
    afe_ql *q = &a->ql;
    if (!afe_native_ql_visible()) { afe_quicklook_close(a); return; }
    afe_pane *p = ql_native_pane(a);
    if (!p) { afe_quicklook_close(a); return; }          /* 那一页没了（被关掉、位置挪了）：面板一起收 */
    int idx = afe_native_ql_index();
    if (idx < 0 || idx == q->native_index) return;
    if (idx >= p->dir.view_count) { afe_native_ql_set_index(q->native_index); return; }   /* 目录正在重读：按住原来的不动 */
    q->native_index = idx;
    int cur = p->sel.cursor >= 0 ? afe_view_row_of_item(&p->dir, p->sel.cursor) : -1;
    if (idx != cur) afe_move_cursor(a, idx - cur, false);
    ql_show(a, p, p->sel.cursor);            /* 光标已经在那一行也要刷新正在看的项目：后台搬完文件会把光标
                                              * 挪到别处，面板切过去的项和 q->name 对不上，delete 就会删错 */
}

/* 原生面板递过来的按键（native_mac.m 的 handleEvent，面板不认的才递过来）。
 * delete 键的"按住不松只删一项"和面板开着时按键都归它，跟 afe_quicklook_keys 里同一个道理 */
void afe_quicklook_native_key(afe_app *a, int key, bool down, int mods) {
    afe_ql *q = &a->ql;
    if (!q->open) return;
    if (a->dialogs.ql_delete) {                  /* 彻底删除的确认框开着：按键归对话框——Esc 取消、回车确认删除，面板先别动 */
        if (down && key == AFE_QLKEY_ESCAPE) a->dialogs.ql_delete = false;
        else if (down && key == AFE_QLKEY_RETURN) afe_quicklook_delete_confirm(a);
        return;
    }
    if (key != AFE_QLKEY_BACKSPACE && key != AFE_QLKEY_DELETE) {
        if (down) afe_quicklook_close(a);    /* 空格、Esc：面板自己不认才递过来，收到就关 */
        return;
    }
    if (!down) { q->del_held = false; return; }
    if (q->del_held) return;
    q->del_held = true;
    ql_native_tick(a);                       /* 删除前先把面板里刚换过的项目同步进来：按键可能赶在每帧的 tick 前面 */
    if ((mods & (CUI_MOD_PRIMARY | CUI_MOD_ALT)) == (CUI_MOD_PRIMARY | CUI_MOD_ALT)) {
        afe_quicklook_delete(a);             /* ⌥⌘⌫：彻底删除，先弹确认框（面板先留着——确认框点过「删除」还
                                              * 要靠它接着预览挨着的那一项，关了删除就无从谈起）*/
    } else {
        afe_quicklook_trash(a);              /* delete、⌘⌫、del：移到废纸篓，接着预览挨着的那一项 */
    }
}

/* 数据源：面板要的就是预览那一页标签的目录列表，按现在的排序一行一项 */
int afe_ql_native_count(afe_app *a) {
    if (!a->ql.open) return 0;
    afe_pane *p = ql_native_pane(a);
    return p && p->dir.view_count > 0 ? p->dir.view_count : 0;
}

bool afe_ql_native_path(afe_app *a, int row, char *out, size_t cap) {
    afe_pane *p = ql_native_pane(a);
    if (!p || row < 0 || row >= p->dir.view_count) return false;
    int item = p->dir.view[row];
    afe_path_join(out, cap, p->dir.path, afe_entry_name(&p->dir, item));
    return true;
}

/* 面板亮出来、收起来时的缩放动画从哪儿起：这一项在文件区域里的矩形（窗口坐标）。
 * 量的是上一帧画出来的行（同 marquee.c 的 item_rect）；那项滚出了屏幕、还没画过，就没有 */
bool afe_ql_native_item_rect(afe_app *a, const char *name, cui_rect *out) {
    if (!a->ui || !name || !*name || !out) return false;
    afe_pane *p = ql_native_pane(a);
    if (!p) return false;
    for (int row = 0; row < p->dir.view_count; row++) {
        int item = p->dir.view[row];
        if (strcmp(afe_entry_name(&p->dir, item), name) != 0) continue;
        cui_push_id_int(a->ui, row);
        cui_rect r = cui_get_rect(a->ui, cui_make_id(a->ui, p->view == AFE_VIEW_LIST ? "row" : "cell"));
        cui_pop_id(a->ui);
        if (r.w <= 0 || r.h <= 0) return false;
        *out = r;
        return true;
    }
    return false;
}

/* 刚移到废纸篓的那一项：列表读完了（大目录是在后台读的），光标落在哪一项上就换成预览它，
 * 文件夹空了就收起来 */
static void ql_resync(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    if (!q->resync || p->loading) return;
    q->resync = false;
    if (q->native) afe_native_ql_reload();   /* 目录重读过了，行次变了：叫面板重问一遍再跳过去 */
    ql_show(a, p, p->sel.cursor);
}

/* delete 键：正在预览的这一项移到废纸篓。不弹确认框——只是挪进废纸篓，拿得回来。
 * 挪走的只有正在看的这一项，别的选中的项目不挪。
 * 删完重新读一遍目录，选中挨着的那一项（原来那一行上的下一项，删的是最后一项就是上一项），
 * 面板接着预览它——同面板里按方向键，选中的跟着预览走。同访达的快速预览 */
void afe_quicklook_trash(afe_app *a) {
    afe_ql *q = &a->ql;
    afe_pane *p = afe_active(a);
    if (!q->open || p->loading || q->resync || !q->name[0]) return;
    /* 挪走的是面板里正看着的这一项（q->name），不是光标所在的那一项。光标会被挪走：后台的拷贝、移动做完时
     * 重新读目录，把光标放到刚搬过来的项目上（transfer.c 的 transfer_done），面板里显示的还是原来这一项 */
    char full[AFE_PATH_MAX], one[256];
    afe_path_join(full, sizeof full, p->dir.path, q->name);
    if (!afe_op_trash(full, one, sizeof one)) { afe_note(a, one, CUI_TONE_DANGER); return; }

    /* 剪贴板里的项目可能刚被挪走了，别再留着（同 afe_trash_confirm）*/
    if (a->transfers.clip.valid && !strcmp(a->transfers.clip.dir, p->dir.path)) afe_clip_clear(a);
    char msg[AFE_NAME_MAX + 32];
    snprintf(msg, sizeof msg, "已移到废纸篓：%s", q->name);
    afe_note(a, msg, CUI_TONE_SUCCESS);

    /* 读完目录以后选中挨着的那一项。按名字找：它也跟着没了（这中间别的程序删的）就选中原来那一行上的 */
    afe_name_list keep;
    memset(&keep, 0, sizeof keep);
    int item = -1;
    for (int i = 0; i < p->dir.count && item < 0; i++)
        if (!strcmp(afe_entry_name(&p->dir, i), q->name)) item = i;
    int row = item >= 0 ? afe_view_row_of_item(&p->dir, item) : -1;
    if (row >= 0) {
        int next_row = row + 1 < p->dir.view_count ? row + 1 : row - 1;
        if (next_row >= 0) {
            const char *next = afe_entry_name(&p->dir, p->dir.view[next_row]);
            afe_names_add(&keep, next);
            if (keep.count) keep.cursor = strdup(next);
        }
        keep.last_row = row;
    }
    afe_pane_reload(a, p, a->browser.active, &keep);
    q->resync = true;
    ql_resync(a);
}

/* PDF：渲染好的一页放进缓存。一共只留几页，离现在这页最远的那页让位 */
static void page_cache_put(afe_app *a, int page, cui_texture tex, int w, int h) {
    afe_ql *q = &a->ql;
    int slot = -1;
    for (int i = 0; i < AFE_QL_PAGES; i++)
        if (!q->pages[i].tex || q->pages[i].page == page) { slot = i; break; }
    if (slot < 0) {
        int far = -1;
        for (int i = 0; i < AFE_QL_PAGES; i++) {
            if (q->pages[i].page == q->page) continue;      /* 正开着的这一页留着：翻回去还用得上 */
            int d = abs(q->pages[i].page - page);
            if (d > far) { far = d; slot = i; }
        }
        if (slot < 0) slot = 0;
    }
    if (q->pages[slot].tex) cui_image_destroy(a->ui, q->pages[slot].tex);
    q->pages[slot].tex = tex;
    q->pages[slot].w = w;
    q->pages[slot].h = h;
    q->pages[slot].page = page;
}

static void use_page(afe_ql *q, int i) {
    q->tex = q->pages[i].tex;
    q->tex_w = q->pages[i].w;
    q->tex_h = q->pages[i].h;
    q->page = q->pages[i].page;
}

void afe_quicklook_page(afe_app *a, int page) {
    afe_ql *q = &a->ql;
    if (!q->open || q->mode != AFE_QL_PDF || q->pages_total <= 0) return;
    if (page < 1) page = 1;
    if (page > q->pages_total) page = q->pages_total;
    if (page == q->page) return;

    for (int i = 0; i < AFE_QL_PAGES; i++) {
        if (!q->pages[i].tex || q->pages[i].page != page) continue;
        afe_job_cancel(q->job);                 /* 已经在渲染的那一页不要了 */
        q->job = NULL;
        q->page_loading = false;
        /* 缩放不变，画面中心按比例挪过去 */
        float fx = q->tex_w > 0 ? q->cx / q->tex_w : 0.5f, fy = q->tex_h > 0 ? q->cy / q->tex_h : 0.5f;
        use_page(q, i);
        if (q->zoom > 0) { q->cx = fx * q->tex_w; q->cy = fy * q->tex_h; }
        else q->vzoom = 0;
        return;
    }
    if (q->page_loading && q->want_page == page) return;    /* 已经在渲染它了 */

    afe_ql_req *r = calloc(1, sizeof *r);
    if (!r) return;
    afe_job_cancel(q->job);
    snprintf(r->path, sizeof r->path, "%s", q->path);
    r->a = a;
    r->gen = q->gen;
    r->want_page = page;
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "正在渲染 %s 第 %d 页", q->name, page);
    q->job = afe_job_run(a, ql_work, ql_done, r, title);
    q->job->kind = AFE_JOB_QUICKLOOK;
    q->want_page = page;
    q->page_loading = true;
}

void afe_quicklook_zoom(afe_app *a, float factor) {
    afe_ql *q = &a->ql;
    if (q->mode != AFE_QL_IMAGE && q->mode != AFE_QL_PDF) return;
    if (factor <= 0) { q->zoom = 0; return; }              /* 整幅放下 */
    float z = (q->zoom > 0 ? q->zoom : q->fit) * factor;
    float lo = AFE_MIN(q->fit, 1.0f), hi = AFE_MAX(16.0f, q->fit * 4);
    q->zoom = AFE_MAX(lo, AFE_MIN(hi, z));
}

/* 自测用：抽查解码出来的像素。图片：左上角那个点的绿色分量（样本图的上半是带绿的，
 * 解倒了就会变成 0）。PDF：上面 5% 和下面 5% 里有没有红色（样本每页的顶上有一条红带），
 * 位 0 是上面有、位 1 是下面有。别的情形是 0 */
static int probe(const afe_app *a, const afe_ql_req *r, bool pdf) {
    if (!a->test.enabled || !r->pixels || r->w <= 0 || r->h <= 0) return 0;
    if (!pdf) return r->pixels[1];
    int top = 0, bottom = 0;
    int band = r->h / 20;
    for (int y = 0; y < band && (!top || !bottom); y++) {
        for (int x = 0; x < r->w; x++) {
            const uint8_t *pt = r->pixels + ((size_t)y * r->w + x) * 4;
            const uint8_t *pb = r->pixels + ((size_t)(r->h - 1 - y) * r->w + x) * 4;
            if (pt[0] > 200 && pt[1] < 80 && pt[2] < 80) top = 1;
            if (pb[0] > 200 && pb[1] < 80 && pb[2] < 80) bottom = 1;
            if (top && bottom) break;
        }
    }
    return top | (bottom << 1);
}

/* 后台任务回来了（界面线程）：还是当前这个项目的结果就接过来，否则扔掉 */
static void ql_done(afe_job *j) {
    afe_ql_req *r = j->user;
    afe_app *a = r->a;
    afe_ql *q = &a->ql;
    if (q->job == j) q->job = NULL;
    if (r->gen == q->gen && q->open) a->test.q = probe(a, r, r->type == AFE_QL_PDF);

    bool stale = !q->open || r->gen != q->gen || strcmp(r->path, q->path) != 0;
    if (!stale && r->want_page > 0) {
        /* 翻页的结果 */
        if (r->type == AFE_QL_PDF && r->page == q->want_page) {
            cui_texture tex = r->pixels ? cui_image_create(a->ui, r->w, r->h, r->pixels) : 0;
            if (tex) {
                /* 缩放不变，画面中心按比例挪到新的一页上 */
                float fx = q->tex_w > 0 ? q->cx / q->tex_w : 0.5f, fy = q->tex_h > 0 ? q->cy / q->tex_h : 0.5f;
                page_cache_put(a, r->page, tex, r->w, r->h);
                for (int i = 0; i < AFE_QL_PAGES; i++)
                    if (q->pages[i].tex == tex) use_page(q, i);
                if (q->zoom > 0) { q->cx = fx * q->tex_w; q->cy = fy * q->tex_h; }
                else q->vzoom = 0;
            }
        }
        q->page_loading = false;
    } else if (!stale) {
        q->loading = false;
        switch (r->type) {
        case AFE_QL_IMAGE:
            q->tex = cui_image_create(a->ui, r->w, r->h, r->pixels);
            if (!q->tex) { q->mode = AFE_QL_FAILED; break; }
            q->tex_w = r->w;
            q->tex_h = r->h;
            snprintf(q->extra, sizeof q->extra, "%d × %d", r->w, r->h);
            q->mode = AFE_QL_IMAGE;
            break;
        case AFE_QL_PDF:
            if (r->pixels) {
                cui_texture tex = cui_image_create(a->ui, r->w, r->h, r->pixels);
                if (tex) {
                    page_cache_put(a, r->page, tex, r->w, r->h);
                    for (int i = 0; i < AFE_QL_PAGES; i++)
                        if (q->pages[i].tex == tex) use_page(q, i);
                }
            }
            q->pages_total = r->pages;
            q->mode = q->tex ? AFE_QL_PDF : AFE_QL_FAILED;
            snprintf(q->extra, sizeof q->extra, "共 %d 页", q->pages_total);
            break;
        case AFE_QL_TEXT: {
            q->text = r->text;
            q->lines = r->lines;
            q->line_count = r->line_count;
            q->truncated = r->truncated;
            r->text = NULL;
            r->lines = NULL;
            snprintf(q->extra, sizeof q->extra, "%d 行%s", q->line_count, q->truncated ? "（文件太大，只读了开头一段）" : "");
            q->mode = AFE_QL_TEXT;
            break;
        }
        case AFE_QL_FOLDER:
            q->dir = r->dir;
            memset(&r->dir, 0, sizeof r->dir);     /* 内存从这里起归面板所有 */
            q->shown = q->dir.view_count < QL_FOLDER_MAX ? q->dir.view_count : QL_FOLDER_MAX;
            if (q->kind != AFE_KIND_FOLDER) { q->kind = AFE_KIND_FOLDER; make_base(q); }
            if (q->dir.n_dirs && q->dir.n_files)
                snprintf(q->extra, sizeof q->extra, "共 %d 项（%d 个文件夹，%d 个文件）", q->dir.count, q->dir.n_dirs, q->dir.n_files);
            else snprintf(q->extra, sizeof q->extra, "共 %d 项", q->dir.count);
            q->mode = AFE_QL_FOLDER;
            break;
        case AFE_QL_FAILED:
            q->extra[0] = 0;
            q->mode = AFE_QL_FAILED;
            break;
        default:
            q->extra[0] = 0;
            q->mode = AFE_QL_INFO;
            break;
        }
    }
    req_free(r);
    free(j);
}

void afe_quicklook_keys(cui_ctx *ui, afe_app *a) {
    afe_ql *q = &a->ql;
    if (!q->open) return;
    if (q->native) ql_native_tick(a);   /* 原生面板：先看它那边有没有动静（被它自己关掉了、里面按了方向键）*/
    if (!q->open) return;
    if (a->dialogs.ql_delete) return;   /* 彻底删除的确认框开着：按键都归对话框（Esc、回车 CUI 自己处理），面板先别动 */
    if (cui_key_pressed(ui, CUI_KEY_SPACE) || cui_key_pressed(ui, CUI_KEY_ESCAPE)) { afe_quicklook_close(a); return; }
    afe_pane *p = afe_active(a);
    ql_resync(a);
    if (!q->open) return;
    /* delete 键（⌫，外接键盘上的 del 也算）和 ⌘⌫：正在预览的这一项移到废纸篓；⌥⌘⌫：彻底删除，先弹确认框。
     * 按住不松只删这一项，松开再按才删下一项，免得按住了连着删 */
    bool del_down = cui_key_down(ui, CUI_KEY_BACKSPACE) || cui_key_down(ui, CUI_KEY_DELETE);
    if (!del_down) q->del_held = false;
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_BACKSPACE) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_ALT, CUI_KEY_DELETE)) {
        if (q->del_held) return;
        q->del_held = true;
        afe_quicklook_delete(a);
        return;
    }
    if (cui_shortcut(ui, 0, CUI_KEY_BACKSPACE) || cui_shortcut(ui, 0, CUI_KEY_DELETE) ||
        cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_BACKSPACE) || cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_DELETE)) {
        if (q->del_held) return;
        q->del_held = true;
        afe_quicklook_trash(a);
        return;
    }
    bool pdf = q->mode == AFE_QL_PDF && !q->native;    /* 原生面板：翻页归它自己，方向键在这里只换项目 */
    if (pdf) {
        /* PDF：上下方向键和翻页键翻页，左右方向键换项目 */
        if (cui_key_pressed(ui, CUI_KEY_UP) || cui_key_pressed(ui, CUI_KEY_PAGE_UP)) { afe_quicklook_page(a, q->page - 1); return; }
        if (cui_key_pressed(ui, CUI_KEY_DOWN) || cui_key_pressed(ui, CUI_KEY_PAGE_DOWN)) { afe_quicklook_page(a, q->page + 1); return; }
        if (cui_key_pressed(ui, CUI_KEY_HOME)) { afe_quicklook_page(a, 1); return; }
        if (cui_key_pressed(ui, CUI_KEY_END)) { afe_quicklook_page(a, q->pages_total); return; }
    }
    int delta = 0;
    if (cui_key_pressed(ui, CUI_KEY_LEFT) || cui_key_pressed(ui, CUI_KEY_UP)) delta = -1;
    else if (cui_key_pressed(ui, CUI_KEY_RIGHT) || cui_key_pressed(ui, CUI_KEY_DOWN)) delta = 1;
    else if (cui_key_pressed(ui, CUI_KEY_PAGE_UP)) delta = -(p->page_rows > 0 ? p->page_rows : 10);
    else if (cui_key_pressed(ui, CUI_KEY_PAGE_DOWN)) delta = p->page_rows > 0 ? p->page_rows : 10;
    else if (cui_key_pressed(ui, CUI_KEY_HOME)) delta = -1000000;
    else if (cui_key_pressed(ui, CUI_KEY_END)) delta = 1000000;
    if (delta) {
        int before = p->sel.cursor;
        afe_move_cursor(a, delta, false);
        if (p->sel.cursor != before) ql_show(a, p, p->sel.cursor);
        return;
    }
    if (q->native) return;                 /* + - 0 1 的缩放归原生面板自己管 */
    /* + - 0 1：放大、缩小、整幅放下、原始大小（图片和 PDF）*/
    if (cui_key_pressed(ui, CUI_KEY_EQUAL)) { afe_quicklook_zoom(a, 1.5f); return; }
    if (cui_key_pressed(ui, CUI_KEY_MINUS)) { afe_quicklook_zoom(a, 1.0f / 1.5f); return; }
    if (cui_key_pressed(ui, CUI_KEY_0)) { afe_quicklook_zoom(a, 0); return; }
    if (cui_key_pressed(ui, CUI_KEY_1)) { afe_quicklook_zoom(a, 1.0f / AFE_MAX(q->fit, 0.0001f)); return; }
}
