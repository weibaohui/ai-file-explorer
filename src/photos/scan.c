#include "photos.h"
#include "../app.h"
#include "../platform/media.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 可见行优先，后台每次只带一批文件名和一份目录路径。 */
#define DIM_BATCH 128
typedef struct {
    int item;
    char name[AFE_UTF8_NAME_CAP];
    uint32_t w, h;
} dim_entry;

typedef struct {
    afe_app *a;
    uint64_t uid, gen;
    char dir[AFE_PATH_MAX];
    int count, next;
    dim_entry entries[DIM_BATCH];
} afe_dim_req;

static void dim_work(afe_job *j) {
    afe_dim_req *r = j->user;
    for (int i = 0; i < r->count && !afe_job_cancelled(j); i++) {
        dim_entry *e = &r->entries[i];
        char path[AFE_PATH_MAX];
        if (!e->name[0] || !afe_path_join_checked(path, sizeof path, r->dir, e->name)) continue;
        afe_image_dimensions(path, &e->w, &e->h);
    }
}

static void dim_done(afe_job *j) {
    afe_dim_req *r = j->user;
    afe_app *a = r->a;
    if (a->photo_scan_job != j) { free(r); return; }
    a->photo_scan_job = NULL;
    afe_pane *p = afe_pane_by_uid(a, r->uid);
    if (!p || p->load_gen != r->gen || !p->photos) { free(r); return; }
    afe_photos *s = p->photos;
    /* detach 已清空任务槽，只有用户手动停止才会走到这里。 */
    if (afe_job_cancelled(j)) s->stopped = true;
    else {
        for (int i = 0; i < r->count; i++) {
            dim_entry *e = &r->entries[i];
            /* 宽 0、高非零表示已尝试过，刷新目录后重试。 */
            if (e->w && e->h && e->w != e->h) s->layout.valid = false;
            s->sizes[e->item] = (afe_photo_size){e->w, e->h ? e->h : UINT32_MAX};
        }
        s->scan = r->next;
        cui_request_wakeup(a->ui, 1.0f / 60.0f);
    }
    free(r);
}

static void dim_add(afe_dim_req *r, const afe_pane *p, int item) {
    if (p->dir.items[item].kind != AFE_KIND_IMAGE || p->photos->sizes[item].h) return;
    for (int i = 0; i < r->count; i++) if (r->entries[i].item == item) return;
    dim_entry *e = &r->entries[r->count++];
    e->item = item;
    const char *name = afe_entry_name(&p->dir, item);
    size_t len = strlen(name);
    if (len < sizeof e->name) memcpy(e->name, name, len + 1);
}

void afe_photos_cancel(afe_app *a, const afe_pane *p) {
    if (!a->photo_scan_job) return;
    const afe_dim_req *r = a->photo_scan_job->user;
    if (r->uid == p->uid) afe_job_detach(&a->photo_scan_job);
}

void afe_photos_tick(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (a->photo_scan_job) {
        const afe_dim_req *r = a->photo_scan_job->user;
        if (p->view == AFE_VIEW_PHOTOS && p->uid == r->uid && p->load_gen == r->gen) return;
        afe_job_detach(&a->photo_scan_job);
    }
    if (p->view != AFE_VIEW_PHOTOS || p->loading || !p->dir.count ||
        !afe_photos_prepare(p) || p->photos->stopped || p->photos->scan >= p->dir.count) return;
    afe_dim_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->uid = p->uid;
    r->gen = p->load_gen;
    snprintf(r->dir, sizeof r->dir, "%s", p->dir.path);
    for (int i = p->vis_first; i >= 0 && i < p->vis_last && i < p->dir.view_count && r->count < DIM_BATCH; i++)
        dim_add(r, p, p->dir.view[i]);
    r->next = p->photos->scan;
    while (r->next < p->dir.count && r->count < DIM_BATCH) {
        dim_add(r, p, r->next);
        r->next++;
    }
    if (!r->count) { p->photos->scan = r->next; free(r); return; }
    a->photo_scan_job = afe_job_run(a, AFE_JOB_SCAN, dim_work, dim_done, r, "正在读取图片尺寸");
    if (!a->photo_scan_job) { free(r); return; }
}
