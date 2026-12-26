#include "photos.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

void afe_photos_reset(afe_pane *p) {
    if (!p->photos) return;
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

void afe_photos_patch(afe_pane *p, afe_patch_status status, int item) {
    afe_photos *s = p->photos;
    if (!s) return;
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
