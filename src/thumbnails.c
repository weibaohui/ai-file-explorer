/*
 * thumbnails.c —— 缩略图的解码和缓存
 *
 * 缩略图视图里，图片和 PDF 的第一页要画成小图。解码是慢活（一张几毫秒到几十毫秒，翻过一整屏
 * 照片就是几十张），全放到后台：界面线程只做两件便宜事——缓存里查、查不到就排队；后台一次只解
 * 一张（和快速预览一个道理：连着滚过一大屏照片时，排到后面的轮到它发现自己已经不在队列里了，
 * 白解的就不会堆起来）。解码好的贴图在界面线程上上传进缓存，按路径+修改时间+大小对号：
 * 文件改过就当没有，重新排。超过像素预算或数量上限时把最久没画上界面的放掉。
 *
 * 解码用系统自带的 ImageIO（跟快速预览同一套）：解码时就把最长边缩到 AFE_THUMB_PIXELS，
 * 五千万像素的照片也占不了多少内存。PDF 用 CoreGraphics 画第一页。这两个只在 macOS 上有，
 * 别的平台缩略图视图照常能用，只是图片先画种类图标（跟图标视图一样），不会有贴图换上来。
 *
 * 照片视图还要每张图的「像素宽高」（排瀑布用的比例）：后台再有一路只读文件头（不解码整张），
 * 结果写进页签自己的两个数组里（photo_w/photo_h），页签换过目录（load_gen 对不上）就扔掉。
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/media.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define AFE_THUMB_QUEUE_MAX 24     /* 排队解码的最多这么多个：可见的格子一屏也就二三十个 */
#define WAKE_STEP           (1.0f / 60.0f)   /* 解码链每一环隔多久续一次唤醒（一帧） */

/* 排队用的锁：同一时刻只让一个线程解码 */
static pthread_mutex_t g_gate = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ */
/* 解码（后台线程）                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    afe_app *a;
    char path[AFE_PATH_MAX];
    int64_t mtime;
    uint64_t size;
    uint8_t kind;                 /* 发起时目录条目上的种类：IMAGE 解图，PDF 解第一页 */
    afe_bitmap bitmap;
} afe_thumb_req;


/* 把解码好的贴图按宽高比缩进矩形正中（缩略图视图的方格、照片视图的瀑布格子共用） */
void afe_draw_thumb_pic(cui_ctx *ui, cui_rect r, void *user) {
    const afe_thumb_pic *d = user;
    if (!d->tex) return;
    float scale = AFE_MIN(r.w / (float)d->tw, r.h / (float)d->th);
    float w = (float)d->tw * scale, h = (float)d->th * scale;
    cui_rect rr = { r.x + (r.w - w) * 0.5f, r.y + (r.h - h) * 0.5f, w, h };
    cui_draw_image(ui, d->tex, rr, (cui_rect){ 0, 0, 1, 1 }, CUI_CORNERS(d->radius),
                   d->dim ? (cui_color){ 255, 255, 255, 115 } : (cui_color){ 255, 255, 255, 255 });
}

static void thumb_work(afe_job *j) {
    afe_thumb_req *r = j->user;
    if (afe_job_cancelled(j)) return;
    pthread_mutex_lock(&g_gate);
    if (!afe_job_cancelled(j)) {
        if (r->kind == AFE_KIND_PDF)
            afe_render_pdf(r->path, 1, AFE_THUMB_PIXELS, AFE_MEDIA_THUMBNAIL, &r->bitmap);
        else
            afe_decode_image(r->path, AFE_THUMB_PIXELS, AFE_MEDIA_THUMBNAIL, &r->bitmap);
    }
    pthread_mutex_unlock(&g_gate);
}

/* ------------------------------------------------------------------ */
/* 缓存（界面线程）                                                    */
/* ------------------------------------------------------------------ */

static afe_thumb *thumb_lookup(afe_app *a, const char *path, const afe_entry *e) {
    for (int i = 0; i < a->images.count; i++) {
        afe_thumb *t = &a->images.thumbs[i];
        /* tex == 0 是"解失败过的记号"：也在缓存里，免得每帧重排、白解一遍 */
        if (t->mtime == e->mtime && t->size == e->size && !strcmp(t->path, path)) return t;
    }
    return NULL;
}

static void thumb_remove(afe_app *a, int i) {
    afe_thumb *t = &a->images.thumbs[i];
    if (t->tex) {
        cui_image_destroy(a->ui, t->tex);
        a->images.bytes -= (size_t)t->w * t->h * 4;
    }
    *t = a->images.thumbs[--a->images.count];
}

static void thumb_put(afe_app *a, const afe_thumb_req *r, cui_texture tex, int w, int h) {
    for (int i = 0; i < a->images.count; i++) {
        if (!strcmp(a->images.thumbs[i].path, r->path)) { thumb_remove(a, i); break; }
    }
    size_t bytes = (size_t)w * h * 4;
    if (bytes > AFE_THUMB_BUDGET) { cui_image_destroy(a->ui, tex); return; }
    while (a->images.count >= AFE_THUMB_KEEP || a->images.bytes + bytes > AFE_THUMB_BUDGET) {
        int old = 0;
        for (int i = 1; i < a->images.count; i++)
            if (a->images.thumbs[i].used < a->images.thumbs[old].used) old = i;
        thumb_remove(a, old);
        a->images.evictions++;
    }
    afe_thumb *t = &a->images.thumbs[a->images.count++];
    a->images.bytes += bytes;
    snprintf(t->path, sizeof t->path, "%s", r->path);
    t->mtime = r->mtime;
    t->size = r->size;
    t->tex = tex;
    t->w = w;
    t->h = h;
    t->used = cui_time(a->ui);      /* 失败的记号也从现在起算冷却期：5 秒内不重试 */
}

cui_texture afe_thumb_find(afe_app *a, const afe_entry *e, const char *path, int *w, int *h) {
    if (w) *w = 0;
    if (h) *h = 0;
    /* 只有图片和 PDF 有缩略图；别的种类直接走种类图标，连队都不排 */
    if (e->kind != AFE_KIND_IMAGE && e->kind != AFE_KIND_PDF) return 0;
    afe_thumb *t = thumb_lookup(a, path, e);
    if (t) {
        double now = cui_time(a->ui);
        if (t->tex) {
            t->used = now;
            a->images.hits++;
            if (w) *w = t->w;
            if (h) *h = t->h;
            return t->tex;
        }
        /* 解失败过的：5 秒内不再试（文件改过会换一条缓存，不受影响） */
        if (now - t->used < 5.0) return 0;
    }
    a->images.misses++;
    /* 缓存里没有：排进解码队列（去重；队列满就顶掉最老的，反正要的格子下一帧还会再来要） */
    for (int i = 0; i < a->images.queued; i++)
        if (!strcmp(a->images.queue[i], path)) return 0;
    if (a->images.queued < AFE_THUMB_QUEUE_MAX) {
        snprintf(a->images.queue[a->images.queued++], AFE_PATH_MAX, "%s", path);
    } else {
        memmove(a->images.queue[0], a->images.queue[1], (size_t)(a->images.queued - 1) * AFE_PATH_MAX);
        snprintf(a->images.queue[a->images.queued - 1], AFE_PATH_MAX, "%s", path);
    }
    return 0;
}

/* ---- 照片视图的尺寸扫描：只读文件头，不解码整张 ---- */

typedef struct {
    afe_app *a;
    uint64_t uid;                 /* 目标页签：下标会变，按身份找 */
    uint64_t gen;                 /* 发起时页签的读取代号：页签换过目录结果就不要了 */
    int n;                        // 扫了多少个（快照按条目下标 1:1 对应）
    int64_t *mtime;               // 快照：文件改过没（改过的不写回）
    uint64_t *size;
    char (*path)[AFE_PATH_MAX];
    uint32_t *w, *h;              // 扫出来的宽高，0 是读不出
} afe_dim_req;

static void dim_work(afe_job *j) {
    afe_dim_req *r = j->user;
    for (int i = 0; i < r->n; i++) {
        if (afe_job_cancelled(j)) return;
        if (!r->path[i][0]) continue;
        afe_image_dimensions(r->path[i], &r->w[i], &r->h[i]);
    }
}

static void dim_done(afe_job *j) {
    afe_dim_req *r = j->user;
    afe_app *a = r->a;
    if (a->images.dim_job == j) a->images.dim_job = NULL;
    afe_pane *p = afe_pane_by_uid(a, r->uid);
    if (p && p->load_gen == r->gen && p->photo_w && p->photo_dims_n >= r->n) {
        for (int i = 0; i < r->n; i++) {
            if (!r->w[i]) continue;
            /* 文件在这中间被改过就不写：下回扫到最新的再说 */
            if (p->dir.items[i].mtime == r->mtime[i] && p->dir.items[i].size == r->size[i]) {
                p->photo_w[i] = r->w[i];
                p->photo_h[i] = r->h[i];
            }
        }
    }
    cui_request_wakeup(a->ui, WAKE_STEP);       /* 尺寸到账：约一帧让瀑布重排 */
    free(r->path);                              /* 一整块 calloc 的数组：整块放 */
    free(r->mtime);
    free(r->size);
    free(r->w);
    free(r->h);
    free(r);
}

/* 每帧调一次：页签里还有不知道尺寸的图片（photo_w == 0）就交给后台扫一遍。
 * 只在照片视图里干活：别的视图不扫尺寸也不续唤醒 */
void afe_dim_tick(afe_app *a) {
    if (afe_active(a)->view != AFE_VIEW_PHOTOS) return;
    if (a->images.dim_job) return;
    afe_pane *p = afe_active(a);
    if (!p->photo_w || p->loading || p->dir.count <= 0) return;
    int unknown = 0;
    for (int i = 0; i < p->dir.count; i++)
        if (p->dir.items[i].kind == AFE_KIND_IMAGE && !p->photo_w[i]) unknown++;
    if (!unknown) return;

    afe_dim_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->uid = p->uid;
    r->gen = p->load_gen;
    r->n = p->dir.count;
    r->path = calloc((size_t)r->n, sizeof *r->path);
    r->mtime = calloc((size_t)r->n, sizeof *r->mtime);
    r->size = calloc((size_t)r->n, sizeof *r->size);
    r->w = calloc((size_t)r->n, sizeof *r->w);
    r->h = calloc((size_t)r->n, sizeof *r->h);
    if (!r->path || !r->mtime || !r->size || !r->w || !r->h) {
        free(r->path); free(r->mtime); free(r->size); free(r->w); free(r->h); free(r);
        return;
    }
    for (int i = 0; i < r->n; i++) {
        r->mtime[i] = p->dir.items[i].mtime;
        r->size[i] = p->dir.items[i].size;
        if (p->dir.items[i].kind == AFE_KIND_IMAGE && !p->photo_w[i]) {
            char path[AFE_PATH_MAX];
            afe_path_join(path, sizeof path, p->dir.path, afe_entry_name(&p->dir, i));
            snprintf(r->path[i], AFE_PATH_MAX, "%s", path);
        }
    }
    char title[64];
    snprintf(title, sizeof title, "正在读取图片尺寸（%d 张）", unknown);
    a->images.dim_job = afe_job_run(a, AFE_JOB_QUICKLOOK, dim_work, dim_done, r, title);
    if (!a->images.dim_job) {
        free(r->path); free(r->mtime); free(r->size); free(r->w); free(r->h); free(r);
        return;
    }
    cui_request_wakeup(a->ui, WAKE_STEP);       /* 扫描期间界面照常出帧，扫完自动重排 */
}

void afe_thumb_queue_clear(afe_app *a) {
    a->images.queued = 0;
}

static void thumb_done(afe_job *j);           /* 解码完了在界面线程上接结果（定义在下面） */

/* 排队的头一个交给后台（一次一张）；缓存超了放掉最久没画上界面的。
 * 只在缩略图视图里干活：别的视图既不排队也不解码，也不为它们续唤醒 */
void afe_thumb_tick(afe_app *a) {
    if (afe_active(a)->view != AFE_VIEW_THUMB) return;
    if (!a->images.thumb_job && a->images.queued > 0) {
        afe_thumb_req *r = calloc(1, sizeof *r);
        if (r) {
            r->a = a;
            snprintf(r->path, sizeof r->path, "%s", a->images.queue[0]);
            memmove(a->images.queue[0], a->images.queue[1], (size_t)(a->images.queued - 1) * AFE_PATH_MAX);
            a->images.queued--;
            /* 修改时间和大小按现在的目录条目记：文件在这中间被改过，缓存就对不上号，下回重解 */
            const afe_pane *p = afe_active(a);
            for (int i = 0; i < p->dir.count; i++) {
                if (!strcmp(afe_entry_name(&p->dir, i), afe_path_last(r->path))) {
                    r->mtime = p->dir.items[i].mtime;
                    r->size = p->dir.items[i].size;
                    r->kind = p->dir.items[i].kind;
                    break;
                }
            }
            if (r->kind != AFE_KIND_IMAGE && r->kind != AFE_KIND_PDF) r->kind = AFE_KIND_IMAGE;
            a->images.thumb_job = afe_job_run(a, AFE_JOB_QUICKLOOK, thumb_work, thumb_done, r, "正在生成缩略图");
            if (!a->images.thumb_job) { free(r); return; }
            /* 链条的每一环都自己续上唤醒：解码完收结果、发下一张，界面不用人点也会一直动 */
            cui_request_wakeup(a->ui, WAKE_STEP);
        }
    }
}

/* 后台解完了（界面线程）：贴图上传进缓存；解失败的什么都没有，界面上照旧画种类图标 */
static void thumb_done(afe_job *j) {
    afe_thumb_req *r = j->user;
    afe_app *a = r->a;
    if (a->images.thumb_job == j) a->images.thumb_job = NULL;
    if (r->bitmap.pixels) {
        cui_texture tex = cui_image_create(a->ui, r->bitmap.w, r->bitmap.h, r->bitmap.pixels);
        if (tex) thumb_put(a, r, tex, r->bitmap.w, r->bitmap.h);
        free(r->bitmap.pixels);
    } else {
        thumb_put(a, r, 0, 0, 0);              /* 解不出来的也记一笔（tex == 0），5 秒内不重试 */
    }
    /* 队列里还有排着的：约一次唤醒接着解码——不然界面睡下去，没人点就再也不动了 */
    if (a->images.queued > 0) cui_request_wakeup(a->ui, WAKE_STEP);
    free(r);
}

void afe_thumbs_release(afe_app *a) {
    uint64_t total = a->images.hits + a->images.misses;
    if (afe_diagnostics() && total)
        fprintf(stderr, "afe thumbs hit=%.1f%% bytes=%zu evictions=%llu\n",
                100.0 * a->images.hits / total, a->images.bytes, (unsigned long long)a->images.evictions);
    while (a->images.count) thumb_remove(a, a->images.count - 1);
    a->images.queued = 0;
    a->images.thumb_job = NULL;
}
