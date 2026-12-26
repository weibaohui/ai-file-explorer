#ifndef AFE_PHOTOS_H
#define AFE_PHOTOS_H

#include "../nav.h"

/* 仅照片页按需创建，生命周期跟随目录快照。 */
typedef struct { uint32_t w, h; } afe_photo_size;
typedef struct afe_photos {
    afe_photo_size *sizes;
    int count, capacity, scan;
    bool stopped;
} afe_photos;

bool afe_photos_prepare(afe_pane *p);
void afe_photos_reset(afe_pane *p);
void afe_photos_patch(afe_pane *p, afe_patch_status status, int item);
void afe_photos_tick(afe_app *a);
void afe_photos_cancel(afe_app *a, const afe_pane *p);

#endif
