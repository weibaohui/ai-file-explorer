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

    /* 批量补丁：无删除时清掉替换项、追加项置零，扫描位置退到被替换项；容量按需扩。 */
    static afe_pane bp;
    afe_pane *b = &bp;
    b->dir.count = 4;
    CHECK(afe_photos_prepare(b));
    for (int i = 0; i < 4; i++)
        b->photos->sizes[i] = (afe_photo_size){(uint32_t)(10 * (i + 1)),
                                               (uint32_t)(20 * (i + 1))};
    b->photos->scan = 4;
    b->photos->layout.valid = true;
    const afe_patch_plan add_rep[3] = {
        {.status = AFE_PATCH_REPLACED, .item = 1, .old_size = 40},
        {.status = AFE_PATCH_ADDED, .item = -1},
        {.status = AFE_PATCH_ADDED, .item = -1},
    };
    int add_remap[4] = {0, 1, 2, 3};
    b->dir.count = 6;
    afe_photos_patch_batch(b, 4, add_remap, add_rep, 3);
    CHECK(!b->photos->layout.valid && b->photos->count == 6 && b->photos->scan == 1);
    CHECK(b->photos->sizes[0].w == 10 && b->photos->sizes[1].w == 0 &&
          b->photos->sizes[2].w == 30 && b->photos->sizes[3].w == 40);
    CHECK(b->photos->sizes[0].h == 20 && b->photos->sizes[1].h == 0 &&
          b->photos->sizes[2].h == 60 && b->photos->sizes[3].h == 80);
    CHECK(!b->photos->sizes[4].w && !b->photos->sizes[4].h &&
          !b->photos->sizes[5].w && !b->photos->sizes[5].h);

    /* 有删除时按 remap 压缩，替换项清零，扫描位置按存活旧下标重算。 */
    for (int i = 0; i < 6; i++)
        b->photos->sizes[i] = (afe_photo_size){(uint32_t)(i + 1), (uint32_t)(2 * (i + 1))};
    b->photos->scan = 4;
    b->photos->layout.valid = true;
    const afe_patch_plan compact[5] = {
        {.status = AFE_PATCH_REMOVED, .item = 1, .old_size = 2},
        {.status = AFE_PATCH_REMOVED, .item = 3, .old_size = 4},
        {.status = AFE_PATCH_REPLACED, .item = 4, .old_size = 5},
        {.status = AFE_PATCH_ADDED, .item = -1},
        {.status = AFE_PATCH_ADDED, .item = -1},
    };
    int compact_remap[6] = {0, -1, 1, -1, 2, 3};
    afe_photos_patch_batch(b, 6, compact_remap, compact, 5);
    CHECK(!b->photos->layout.valid && b->photos->count == 6 && b->photos->scan == 2);
    CHECK(b->photos->sizes[0].w == 1 && b->photos->sizes[1].w == 3 &&
          b->photos->sizes[2].w == 0 && b->photos->sizes[3].w == 6);
    CHECK(b->photos->sizes[0].h == 2 && b->photos->sizes[1].h == 6 &&
          b->photos->sizes[2].h == 0 && b->photos->sizes[3].h == 12);
    CHECK(!b->photos->sizes[4].w && !b->photos->sizes[4].h &&
          !b->photos->sizes[5].w && !b->photos->sizes[5].h);

    /* 删掉已扫描的首项后，存活旧项前移，扫描位置跟着减一。 */
    const afe_patch_plan drop_first = {.status = AFE_PATCH_REMOVED, .item = 0, .old_size = 1};
    int drop_remap[6] = {-1, 0, 1, 2, 3, 4};
    b->photos->scan = 2;
    b->dir.count = 5;
    afe_photos_patch_batch(b, 6, drop_remap, &drop_first, 1);
    CHECK(b->photos->count == 5 && b->photos->scan == 1);
    CHECK(b->photos->sizes[0].w == 3 && b->photos->sizes[1].w == 0);

    /* 旧计数对不上或扩容失败：丢掉派生数据，等下一帧重建。 */
    b->dir.count = 8;
    afe_photos_patch_batch(b, 6, drop_remap, &drop_first, 1);
    CHECK(!b->photos);
    b->dir.count = 2;
    CHECK(afe_photos_prepare(b));
    b->dir.count = 16;
    fail_resize = true;
    afe_photos_patch_batch(b, 2, add_remap, add_rep, 0);
    CHECK(!b->photos);
    fail_resize = false;
    afe_photos_patch_batch(b, 2, add_remap, add_rep, 0);
    CHECK(!b->photos);
    afe_photos_reset(b);
    puts("photos: OK");
    return 0;
}
