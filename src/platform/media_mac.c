#include "media.h"
#include "../base.h"
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <fcntl.h>

/* 把一张 CGImage 画进一块 RGBA 内存（不预乘 alpha）。成功时 *out 是 malloc 出来的，
 * 用完要 free */
static bool bitmap_from_image(CGImageRef img, int bound, afe_media_use use, uint8_t **out, int *w, int *h) {
    size_t iw = CGImageGetWidth(img), ih = CGImageGetHeight(img);
    if (!iw || !ih || iw > (size_t)bound || ih > (size_t)bound) return false;
    size_t stride = iw * 4;
    uint8_t *buf = calloc(1, stride * ih);
    if (!buf) return false;
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) { free(buf); return false; }
    /* 内存里一个像素四个字节，依次是 R G B A */
    CGContextRef ctx = CGBitmapContextCreate(buf, iw, ih, 8, stride, cs, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(cs);
    if (!ctx) { free(buf); return false; }
    if (use == AFE_MEDIA_PREVIEW) CGContextSetRenderingIntent(ctx, kCGRenderingIntentPerceptual);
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

bool afe_decode_image(const char *path, int limit, afe_media_use use, afe_bitmap *r) {
    CFURLRef url = url_of(path);
    if (!url) return false;
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src) return false;

    /* 解码的时候就把最长边缩到 limit，顺带把手机照片的旋转方向摆正 */
    int32_t max_px = limit;
    CFNumberRef max_n = CFNumberCreate(NULL, kCFNumberIntType, &max_px);
    if (!max_n) { CFRelease(src); return false; }
    const void *keys[] = { kCGImageSourceThumbnailMaxPixelSize, kCGImageSourceCreateThumbnailFromImageAlways,
                           kCGImageSourceCreateThumbnailWithTransform, kCGImageSourceShouldCacheImmediately };
    const void *vals[] = { max_n, kCFBooleanTrue, kCFBooleanTrue, kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, vals, 4, &kCFCopyStringDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CGImageRef img = opts ? CGImageSourceCreateThumbnailAtIndex(src, 0, opts) : NULL;
    if (opts) CFRelease(opts);
    CFRelease(max_n);
    CFRelease(src);
    if (!img) return false;
    bool ok = bitmap_from_image(img, use == AFE_MEDIA_PREVIEW ? 16384 : limit * 4, use, &r->pixels, &r->w, &r->h);
    CGImageRelease(img);
    return ok;
}

/* 渲染 PDF 的第 page_no 页（1 起）。总页数写进 r->pages */
bool afe_render_pdf(const char *path, int page_no, int limit, afe_media_use use, afe_bitmap *r) {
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
            CGFloat scale = limit / AFE_MAX(out_w, out_h);
            if (use == AFE_MEDIA_PREVIEW && scale > 6.0f) scale = 6.0f;                /* 很小的页面也不用放得太大 */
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
uint8_t *afe_utf16_to_utf8(const uint8_t *b, size_t n, size_t max_bytes, size_t *out_len) {
    CFStringRef s = CFStringCreateWithBytes(NULL, b, (CFIndex)n, kCFStringEncodingUnicode, true);
    if (!s) return NULL;
    CFIndex cap = CFStringGetMaximumSizeForEncoding(CFStringGetLength(s), kCFStringEncodingUTF8) + 1;
    char *u = cap > 0 && cap < (CFIndex)(max_bytes) ? malloc((size_t)cap) : NULL;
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

void afe_image_dimensions(const char *path, uint32_t *width, uint32_t *height) {
    CFURLRef url = url_of(path);
    if (!url) return;
    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src) return;
    CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, NULL);
    if (props) {
        CFNumberRef nw = CFDictionaryGetValue(props, kCGImagePropertyPixelWidth);
        CFNumberRef nh = CFDictionaryGetValue(props, kCGImagePropertyPixelHeight);
        int w = 0, h = 0;
        if (nw) CFNumberGetValue(nw, kCFNumberIntType, &w);
        if (nh) CFNumberGetValue(nh, kCFNumberIntType, &h);
        /* 手机照片带方向标记：横竖拍出来的宽高要对调，排出来才是看到的那个方向 */
        CFNumberRef orient = CFDictionaryGetValue(props, kCGImagePropertyOrientation);
        int o = 0;
        if (orient) CFNumberGetValue(orient, kCFNumberIntType, &o);
        if (o >= 5 && o <= 8) { int t = w; w = h; h = t; }
        if (w > 0 && h > 0) { *width = (uint32_t)w; *height = (uint32_t)h; }
        CFRelease(props);
    }
    CFRelease(src);
}
