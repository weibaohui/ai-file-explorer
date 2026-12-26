#include "photos.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

void afe_photos_reset(afe_pane *p) {
    if (!p->photos) return;
    free(p->photos->layout.starts);
    free(p->photos->sizes);
    free(p->photos);
    p->photos = NULL;
}

/* 追加时预留一段空间。分配失败就丢弃整份派生数据，下一帧可以重建。 */
bool afe_photos_prepare(afe_pane *p) {
    int n = p->dir.count;
    if (!p->photos) p->photos = calloc(1, sizeof *p->photos);
    afe_photos *s = p->photos;
    if (!s) return false;
    if (n > s->capacity) {
        int cap = n;
        if (s->capacity && n <= INT_MAX - n / 2) cap += n / 2;
        afe_photo_size *sizes = realloc(s->sizes, (size_t)cap * sizeof *sizes);
        if (!sizes) { afe_photos_reset(p); return false; }
        s->sizes = sizes;
        s->capacity = cap;
    }
    if (n > s->count)
        memset(s->sizes + s->count, 0, (size_t)(n - s->count) * sizeof *s->sizes);
    s->count = n;
    return true;
}

void afe_photos_set_size(afe_photos *s, int item, uint32_t w, uint32_t h) {
    if (item < 0 || item >= s->count) return;
    /* 未知比例默认 1。失败也记为已尝试，直到替换条目或重读目录。 */
    afe_photo_size old = s->sizes[item];
    if ((old.w && old.w != old.h) || (w && h && w != h)) s->layout.valid = false;
    s->sizes[item] = w && h ? (afe_photo_size){w, h} : (afe_photo_size){0, UINT32_MAX};
}

void afe_photos_patch(afe_pane *p, afe_patch_status status, int item) {
    afe_photos *s = p->photos;
    if (!s) return;
    s->layout.valid = false;
    if (status == AFE_PATCH_ADDED) {
        /* 目录补丁只向条目表末尾追加，排序只改变 view。 */
        if (item == s->count && item == p->dir.count - 1) afe_photos_prepare(p);
        else afe_photos_reset(p);
        return;
    }
    if (item < 0 || item >= s->count) { afe_photos_reset(p); return; }
    if (status == AFE_PATCH_REMOVED) {
        s->count--;
        memmove(s->sizes + item, s->sizes + item + 1, (size_t)(s->count - item) * sizeof *s->sizes);
        if (item < s->scan) s->scan--;
    } else if (status == AFE_PATCH_REPLACED) {
        s->sizes[item] = (afe_photo_size){0};
        if (item < s->scan) s->scan = item;
    }
}

float afe_photo_width(const afe_pane *p, int index, float height, float width) {
    int item = p->dir.view[index];
    float aspect = 0.8f;
    if (p->dir.items[item].kind == AFE_KIND_IMAGE) {
        aspect = 1;
        if (p->photos && item < p->photos->count) {
            afe_photo_size size = p->photos->sizes[item];
            if (size.w && size.h) aspect = (float)size.w / size.h;
        }
    }
    return AFE_MIN(aspect * height, width);
}

const afe_photo_layout *afe_photos_layout(afe_pane *p, float height, float width) {
    int n = p->dir.view_count;
    if (!p->photos || !n) return NULL;
    afe_photo_layout *l = &p->photos->layout;
    if (l->valid && l->revision == p->dir.view_revision && l->height == height &&
        l->width == width && l->starts[l->rows] == n) return l;

    if (n > l->capacity) {
        int *starts = realloc(l->starts, ((size_t)n + 1) * sizeof *starts);
        if (!starts) return NULL;
        l->starts = starts;
        l->capacity = n;
    }
    l->rows = 1;
    l->starts[0] = 0;
    float used = 0;
    for (int i = 0; i < n; i++) {
        float w = afe_photo_width(p, i, height, width);
        if (i && used + AFE_PHOTO_GAP + w > width) {
            l->starts[l->rows++] = i;
            used = 0;
        }
        if (used > 0) used += AFE_PHOTO_GAP;
        used += w;
    }
    l->starts[l->rows] = n;
    l->revision = p->dir.view_revision;
    l->width = width;
    l->height = height;
    l->valid = true;
    return l;
}

int afe_photo_row(const afe_photo_layout *layout, int index) {
    int lo = 0, hi = layout->rows;
    while (lo + 1 < hi) {
        int mid = lo + (hi - lo) / 2;
        if (layout->starts[mid] <= index) lo = mid;
        else hi = mid;
    }
    return lo;
}
