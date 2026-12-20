#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/platform/media.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#else
#include <stdint.h>
#endif

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static int test_bitmap_size(void) {
    size_t bytes = 0;
    CHECK(afe_media_bitmap_size(512, 512, &bytes));
    CHECK(bytes == 512u * 512u * 4u);
    CHECK(afe_media_bitmap_size(4096, 2048, &bytes));
    CHECK(bytes == (size_t)AFE_MEDIA_MAX_BYTES);
    CHECK(afe_media_bitmap_size(1, 1, NULL));

    CHECK(!afe_media_bitmap_size(0, 10, &bytes));
    CHECK(!afe_media_bitmap_size(10, 0, &bytes));
    CHECK(!afe_media_bitmap_size(AFE_MEDIA_MAX_SIDE + 1, 1, &bytes));
    CHECK(!afe_media_bitmap_size(1, AFE_MEDIA_MAX_SIDE + 1, &bytes));
    CHECK(!afe_media_bitmap_size(4096, 2049, &bytes));
    CHECK(!afe_media_bitmap_size(5000, 5000, &bytes));
    CHECK(!afe_media_bitmap_size((size_t)-1, 1, &bytes));
    CHECK(!afe_media_bitmap_size(1, (size_t)-1, &bytes));
    return 0;
}

static int test_pdf_output_size(void) {
    int w = 0, h = 0;
    double scale = 0.0;
    CHECK(afe_media_pdf_output_size(512, 300.0, 200.0, false, false, &w, &h, &scale));
    CHECK(w == 512 && h == 342);
    CHECK(fabs(scale - 512.0 / 300.0) < 1e-9);

    CHECK(afe_media_pdf_output_size(512, 300.0, 200.0, true, false, &w, &h, &scale));
    CHECK(w == 342 && h == 512);

    CHECK(afe_media_pdf_output_size(2000, 100.0, 100.0, false, true, &w, &h, &scale));
    CHECK(w == 600 && h == 600 && fabs(scale - 6.0) < 1e-9);
    CHECK(afe_media_pdf_output_size(2000, 100.0, 100.0, false, false, &w, &h, &scale));
    CHECK(w == 2000 && h == 2000 && fabs(scale - 20.0) < 1e-9);

    CHECK(afe_media_pdf_output_size(512, 1000000.0, 1000000.0, false, false, &w, &h, &scale));
    CHECK(w == 512 && h == 512);
    CHECK(afe_media_pdf_output_size(512, 1000000.0, 1.0, false, false, &w, &h, &scale));
    CHECK(w == 512 && h == 1);

    CHECK(!afe_media_pdf_output_size(512, 1000000.1, 100.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(512, 100.0, 1000000.1, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(512, 0.0, 100.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(512, 100.0, 0.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(512, -1.0, 100.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(512, NAN, 100.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(512, 100.0, INFINITY, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(0, 100.0, 100.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size(-1, 100.0, 100.0, false, false, &w, &h, &scale));
    CHECK(!afe_media_pdf_output_size((int)AFE_MEDIA_MAX_SIDE + 1, 100.0, 100.0, false, false, &w, &h, &scale));
    CHECK(w == 0 && h == 0 && scale == 0.0);
    return 0;
}

#if defined(__APPLE__)
static void write_bmp(const char *path, int width, int height, int data_rows) {
    enum { HDR = 54 };
    int stride = (width * 3 + 3) / 4 * 4;
    uint32_t total = (uint32_t)HDR + (uint32_t)(stride * data_rows);
    uint8_t *buf = calloc(1, total);
    if (!buf) return;
    buf[0] = 'B';
    buf[1] = 'M';
    memcpy(buf + 2, &total, 4);
    buf[10] = HDR;
    uint32_t header = 40;
    memcpy(buf + 14, &header, 4);
    int32_t w = width, h = height;
    memcpy(buf + 18, &w, 4);
    memcpy(buf + 22, &h, 4);
    uint16_t planes = 1, bits = 24;
    memcpy(buf + 26, &planes, 2);
    memcpy(buf + 28, &bits, 2);
    for (int row = 0; row < data_rows && row < height; row++) {
        for (int x = 0; x < width; x++) {
            uint8_t *px = buf + HDR + (size_t)row * stride + x * 3;
            px[0] = (uint8_t)(x * 3);
            px[1] = (uint8_t)(row * 5);
            px[2] = (uint8_t)(x + row);
        }
    }
    FILE *fp = fopen(path, "wb");
    if (fp) {
        fwrite(buf, 1, total, fp);
        fclose(fp);
    }
    free(buf);
}

static void write_pdf(const char *path, double width, double height) {
    CFStringRef s = CFStringCreateWithFileSystemRepresentation(NULL, path);
    CFURLRef url = s ? CFURLCreateWithFileSystemPath(NULL, s, kCFURLPOSIXPathStyle, false) : NULL;
    if (s) CFRelease(s);
    if (!url) return;
    CGRect paper = CGRectMake(0, 0, width, height);
    CGContextRef pdf = CGPDFContextCreateWithURL(url, &paper, NULL);
    if (pdf) {
        CGPDFContextBeginPage(pdf, NULL);
        CGContextSetRGBFillColor(pdf, 1, 0, 0, 1);
        CGContextFillRect(pdf, CGRectMake(0, 0, width, height));
        CGPDFContextEndPage(pdf);
        CGPDFContextClose(pdf);
        CGContextRelease(pdf);
    }
    CFRelease(url);
}

static int check_zeroed(const afe_bitmap *b) {
    return b->pixels == NULL && b->w == 0 && b->h == 0;
}
#endif

static int test_real_decoders(const char *root) {
#if defined(__APPLE__)
    char path[4096];
    afe_bitmap bmp;

    snprintf(path, sizeof path, "%s/small.bmp", root);
    write_bmp(path, 64, 48, 48);
    CHECK(afe_decode_image(path, 512, AFE_MEDIA_THUMBNAIL, &bmp));
    CHECK(bmp.w == 64 && bmp.h == 48 && bmp.pixels != NULL);
    free(bmp.pixels);

    uint32_t dw = 0, dh = 0;
    afe_image_dimensions(path, &dw, &dh);
    CHECK(dw == 64 && dh == 48);

    snprintf(path, sizeof path, "%s/huge.bmp", root);
    write_bmp(path, 60000, 60000, 0);
    CHECK(!afe_decode_image(path, 512, AFE_MEDIA_THUMBNAIL, &bmp));
    CHECK(check_zeroed(&bmp));
    dw = dh = 0;
    afe_image_dimensions(path, &dw, &dh);
    CHECK(dw == 0 && dh == 0);

    snprintf(path, sizeof path, "%s/corrupt.png", root);
    FILE *fp = fopen(path, "wb");
    CHECK(fp != NULL);
    for (int i = 0; i < 128; i++) fputc((i * 37) & 0xFF, fp);
    fclose(fp);
    CHECK(!afe_decode_image(path, 512, AFE_MEDIA_THUMBNAIL, &bmp));
    CHECK(check_zeroed(&bmp));

    snprintf(path, sizeof path, "%s/normal.pdf", root);
    write_pdf(path, 300.0, 200.0);
    CHECK(afe_render_pdf(path, 1, 512, AFE_MEDIA_THUMBNAIL, &bmp));
    CHECK(bmp.w == 512 && bmp.h == 342 && bmp.pixels != NULL && bmp.pages == 1);
    free(bmp.pixels);

    snprintf(path, sizeof path, "%s/huge.pdf", root);
    write_pdf(path, 2000000.0, 2000000.0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size > 0);
    CHECK(!afe_render_pdf(path, 1, 512, AFE_MEDIA_THUMBNAIL, &bmp));
    CHECK(bmp.pages == 1);   /* 文档本身能打开；拒绝是因为页面框超过内存保护上限 */
    CHECK(check_zeroed(&bmp));

    snprintf(path, sizeof path, "%s/bad.pdf", root);
    fp = fopen(path, "wb");
    CHECK(fp != NULL);
    for (int i = 0; i < 256; i++) fputc((i * 19) & 0xFF, fp);
    fclose(fp);
    CHECK(!afe_render_pdf(path, 1, 512, AFE_MEDIA_THUMBNAIL, &bmp));
    CHECK(check_zeroed(&bmp));
#else
    (void)root;
#endif
    return 0;
}

int main(void) {
    char root[] = "/tmp/afe-media-guard-test.XXXXXX";
    if (!mkdtemp(root)) {
        fprintf(stderr, "mkdtemp failed: %s\n", strerror(errno));
        return 2;
    }
    int failed = 0;
    failed |= test_bitmap_size();
    failed |= test_pdf_output_size();
    failed |= test_real_decoders(root);
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    if (system(cmd) != 0) failed = 1;
    if (failed) {
        fprintf(stderr, "media guard tests failed\n");
        return 1;
    }
    printf("media guard tests: OK\n");
    return 0;
}
