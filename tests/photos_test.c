#include "../src/photos/photos.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static bool fail_resize;
#undef realloc
extern void *realloc(void *, size_t);
void *afe_test_resize(void *old, size_t bytes) {
    return fail_resize ? NULL : realloc(old, bytes);
}

int main(void) {
    static afe_pane pane;
    afe_pane *p = &pane;
    p->dir.count = 2;
    afe_photos_patch(p, AFE_PATCH_ADDED, 1);
    CHECK(!p->photos);
    fail_resize = true;
    CHECK(!afe_photos_prepare(p) && !p->photos);
    fail_resize = false;
    CHECK(afe_photos_prepare(p));
    p->photos->sizes[1] = (afe_photo_size){64, 48};
    p->photos->scan = 2;
    p->dir.count++;
    afe_photos_patch(p, AFE_PATCH_ADDED, 2);
    CHECK(p->photos->scan == 2 && !p->photos->sizes[2].h);
    p->dir.count--;
    afe_photos_patch(p, AFE_PATCH_REMOVED, 0);
    CHECK(p->photos->scan == 1 && p->photos->sizes[0].w == 64);
    afe_photos_patch(p, AFE_PATCH_REPLACED, 0);
    CHECK(!p->photos->scan && !p->photos->sizes[0].w);
    fail_resize = true;
    p->dir.count = p->photos->capacity + 1;
    CHECK(!afe_photos_prepare(p) && !p->photos);
    afe_photos_reset(p);
    puts("photos: OK");
    return 0;
}
