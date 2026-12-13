#ifndef AFE_MEDIA_H
#define AFE_MEDIA_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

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

#endif
