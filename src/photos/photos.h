#ifndef AFE_PHOTOS_H
#define AFE_PHOTOS_H

#include "../nav.h"

/* 仅照片页按需创建，生命周期跟随目录快照。 */
typedef struct { uint32_t w, h; } afe_photo_size;
#define AFE_PHOTO_GAP 8.0f
#define AFE_PHOTO_CAPTION_H 18.0f

typedef struct {
    int *starts;                  /* 行首在 dir.view 的位置，末尾再存一个 view_count */
    int rows, capacity;
    float height, width;
    unsigned revision;
    bool valid;
} afe_photo_layout;

typedef struct afe_photos {
    afe_photo_layout layout;
    afe_photo_size *sizes;
    int count, capacity, scan;
    bool stopped;
} afe_photos;

const afe_photo_layout *afe_photos_layout(afe_pane *p, float height, float width);
int afe_photo_row(const afe_photo_layout *layout, int index);
float afe_photo_width(const afe_pane *p, int index, float height, float width);
bool afe_photos_prepare(afe_pane *p);
void afe_photos_set_size(afe_photos *s, int item, uint32_t w, uint32_t h);
void afe_photos_reset(afe_pane *p);
void afe_photos_patch(afe_pane *p, afe_patch_status status, int item);
void afe_photos_patch_batch(afe_pane *p, int old_count, const int *remap,
                            const afe_patch_plan *plans, int n);
void afe_photos_tick(afe_app *a);
void afe_photos_cancel(afe_app *a, const afe_pane *p);

#endif
