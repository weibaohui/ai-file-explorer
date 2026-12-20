#ifndef AFE_MEDIA_H
#define AFE_MEDIA_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#define AFE_MEDIA_MAX_SIDE           4096u
#define AFE_MEDIA_MAX_PIXELS         (8u * 1024u * 1024u)
#define AFE_MEDIA_MAX_BYTES          ((size_t)AFE_MEDIA_MAX_PIXELS * 4u)
#define AFE_MEDIA_MAX_SOURCE_SIDE    65535ull
#define AFE_MEDIA_MAX_SOURCE_PIXELS  268435456ull
#define AFE_MEDIA_PDF_MAX_POINTS     1000000.0

/* 工作线程只产出非预乘 RGBA。调用方负责释放 pixels，贴图留给界面线程。 */
typedef struct {
    uint8_t *pixels;
    int w, h;
    int page, pages;
} afe_bitmap;

typedef enum { AFE_MEDIA_THUMBNAIL, AFE_MEDIA_PREVIEW } afe_media_use;
bool afe_decode_image(const char *path, int limit, afe_media_use use, afe_bitmap *out);
bool afe_render_pdf(const char *path, int page, int limit, afe_media_use use, afe_bitmap *out);
void afe_image_dimensions(const char *path, uint32_t *width, uint32_t *height);
uint8_t *afe_utf16_to_utf8(const uint8_t *bytes, size_t n, size_t max_bytes, size_t *out_len);

/* 解码输出尺寸/内存预算：图片缩略图和 PDF 渲染都要过这一关，避免畸形尺寸撑爆内存。 */
bool afe_media_bitmap_size(size_t w, size_t h, size_t *bytes);
bool afe_media_pdf_output_size(int limit, double page_w, double page_h, bool sideways,
                               bool preview_scale_cap, int *out_w, int *out_h, double *out_scale);

#endif
