/* 不支持本地解码的平台沿用文件图标与预览失败提示。 */
#include "media.h"

bool afe_decode_image(const char *path, int limit, afe_media_use use, afe_bitmap *out) {
    (void)path; (void)limit; (void)use;
    if (out) {
        out->pixels = NULL;
        out->w = out->h = out->page = out->pages = 0;
    }
    return false;
}
bool afe_render_pdf(const char *path, int page, int limit, afe_media_use use, afe_bitmap *out) {
    (void)path; (void)page; (void)limit; (void)use;
    if (out) {
        out->pixels = NULL;
        out->w = out->h = out->page = out->pages = 0;
    }
    return false;
}
void afe_image_dimensions(const char *path, uint32_t *width, uint32_t *height) {}
uint8_t *afe_utf16_to_utf8(const uint8_t *bytes, size_t n, size_t max_bytes, size_t *out_len) { return NULL; }
