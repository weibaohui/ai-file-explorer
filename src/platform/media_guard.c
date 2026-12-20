#include "media.h"

#include <limits.h>
#include <math.h>
#include <stdint.h>

bool afe_media_bitmap_size(size_t w, size_t h, size_t *bytes) {
    if (!w || !h || w > AFE_MEDIA_MAX_SIDE || h > AFE_MEDIA_MAX_SIDE) return false;
    if (w > AFE_MEDIA_MAX_PIXELS || h > AFE_MEDIA_MAX_PIXELS) return false;
    if (w > AFE_MEDIA_MAX_PIXELS / h) return false;
    size_t pixels = w * h;
    if (pixels > AFE_MEDIA_MAX_BYTES / 4) return false;
    if (w > SIZE_MAX / 4) return false;
    size_t stride = w * 4;
    if (h > SIZE_MAX / stride) return false;
    if (bytes) *bytes = stride * h;
    return true;
}

bool afe_media_pdf_output_size(int limit, double page_w, double page_h, bool sideways,
                               bool preview_scale_cap, int *out_w, int *out_h, double *out_scale) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_scale) *out_scale = 0.0;
    if (limit <= 0 || limit > (int)AFE_MEDIA_MAX_SIDE) return false;
    if (!isfinite(page_w) || !isfinite(page_h) || page_w <= 0.0 || page_h <= 0.0 ||
        page_w > AFE_MEDIA_PDF_MAX_POINTS || page_h > AFE_MEDIA_PDF_MAX_POINTS)
        return false;
    double w = sideways ? page_h : page_w;
    double h = sideways ? page_w : page_h;
    double longest = w > h ? w : h;
    double scale = (double)limit / longest;
    if (!isfinite(scale) || scale <= 0.0) return false;
    if (preview_scale_cap && scale > 6.0) scale = 6.0;
    double dw = w * scale, dh = h * scale;
    if (!isfinite(dw) || !isfinite(dh) || dw <= 0.0 || dh <= 0.0) return false;
    if (dw > (double)limit + 0.5 || dh > (double)limit + 0.5) return false;
    int pw = (int)ceil(dw), ph = (int)ceil(dh);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > limit) pw = limit;
    if (ph > limit) ph = limit;
    if (!afe_media_bitmap_size((size_t)pw, (size_t)ph, NULL)) return false;
    if (out_w) *out_w = pw;
    if (out_h) *out_h = ph;
    if (out_scale) *out_scale = scale;
    return true;
}
