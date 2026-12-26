#include "../src/photos/photos.h"
#include <stdio.h>
#undef realloc
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static bool fail_resize;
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
    int view[] = {0, 1, 2, 3};
    afe_entry items[4] = {0};
    items[0].kind = AFE_KIND_IMAGE;
    p->dir.view = view;
    p->dir.items = items;
    p->dir.count = p->dir.view_count = 4;
    fail_resize = false;
    CHECK(afe_photos_prepare(p));
    fail_resize = true;
    CHECK(!afe_photos_layout(p, 100, 190));
    fail_resize = false;
    const afe_photo_layout *l = afe_photos_layout(p, 100, 190);
    CHECK(l && l->rows == 2 && l->starts[1] == 2 && l->starts[2] == 4);
    CHECK(afe_photo_row(l, 1) == 0 && afe_photo_row(l, 2) == 1);
    CHECK(afe_photos_layout(p, 200, 190)->rows == 4);
    CHECK(afe_photos_layout(p, 100, 380)->rows == 1);
    afe_photos_set_size(p->photos, 0, 0, 0);
    CHECK(l->valid && !p->photos->sizes[0].w && p->photos->sizes[0].h);
    afe_photos_set_size(p->photos, 0, 2048, 16);
    CHECK(!l->valid);
    CHECK(afe_photos_layout(p, 100, 380)->rows == 2);
    CHECK(afe_photo_width(p, 0, 100, 380) == 380);
    view[0] = 3;
    view[3] = 0;
    p->dir.view_revision++;
    CHECK(afe_photos_layout(p, 100, 380)->starts[1] == 3);
    afe_photos_patch(p, AFE_PATCH_REPLACED, 0);
    CHECK(afe_photos_layout(p, 100, 380)->rows == 1);
    afe_photos_reset(p);
    puts("photos: OK");
    return 0;
}
