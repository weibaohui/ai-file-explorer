/*
 * thumbnails.c —— 缩略图的解码和缓存
 *
 * 缩略图视图里，图片和 PDF 的第一页要画成小图。解码是慢活（一张几毫秒到几十毫秒，翻过一整屏
 * 照片就是几十张），全放到后台：界面线程只做两件便宜事——缓存里查、查不到就排队；后台一次只解
 * 最多两张（接电源时两个，电池或取不到电源时一个；低 QoS、磁盘限流，翻过一大屏时队列有上限，
 * 排到后面发现前面已经清队的会直接收手）。解码前先查应用缓存目录里的磁盘缩略图，命中就直接
 * 拿来用；没命中才解码，解码成功再原子写回磁盘。内存缓存仍按路径+修改时间+大小对号，保留
 * 400 项/96 MiB 的 LRU 预算，文件改过就当没有重新排。
 *
 * 解码用系统自带的 ImageIO（跟快速预览同一套）：解码时就把最长边缩到 AFE_THUMB_PIXELS，
 * 五千万像素的照片也占不了多少内存，输出尺寸/像素预算另有硬上限。PDF 用 CoreGraphics 画第一页。
 * 这两个只在 macOS 上有，
 * 别的平台缩略图视图照常能用，只是图片先画种类图标（跟图标视图一样），不会有贴图换上来。
 *
 * 照片视图还要每张图的「像素宽高」（排瀑布用的比例）：后台再有一路只读文件头（不解码整张），
 * 结果写进页签自己的两个数组里（photo_w/photo_h），页签换过目录（load_gen 对不上）就扔掉。
 */
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "monotonic.h"
#include "platform/media.h"
#include "platform/native.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

#define AFE_THUMB_QUEUE_MAX 24     /* 排队解码的最多这么多个：可见的格子一屏也就二三十个 */
#define WAKE_STEP           (1.0f / 60.0f)   /* 解码链每一环隔多久续一次唤醒（一帧） */

typedef struct {
#if defined(__APPLE__)
    qos_class_t qos;
    int rel;
    bool qos_changed;
    int io_policy;
#else
    int unused;
#endif
} thumb_prio_save;

/* 缩略图是背景活：即使开两个 worker 也用低 QoS 和限流磁盘 I/O，别和前台操作抢资源。
 * 共用 jobs.c 的工作线程，所以结束时恢复线程原来的优先级。 */
static void thumb_prio_begin(thumb_prio_save *s) {
    memset(s, 0, sizeof *s);
#if defined(__APPLE__)
    qos_class_t cur = QOS_CLASS_UNSPECIFIED;
    int rel = 0;
    if (pthread_get_qos_class_np(pthread_self(), &cur, &rel) == 0 &&
        (cur == QOS_CLASS_UNSPECIFIED || cur > QOS_CLASS_UTILITY)) {
        s->qos = cur;
        s->rel = rel;
        if (pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0) == 0) s->qos_changed = true;
    }
    s->io_policy = getiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD);
    if (s->io_policy >= 0 && s->io_policy != IOPOL_THROTTLE)
        (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
#endif
}

static void thumb_prio_end(thumb_prio_save *s) {
#if defined(__APPLE__)
    if (s->io_policy >= 0) (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, s->io_policy);
    if (s->qos_changed) {
        qos_class_t q = s->qos == QOS_CLASS_UNSPECIFIED ? QOS_CLASS_DEFAULT : s->qos;
        (void)pthread_set_qos_class_self_np(q, s->rel);
    }
#else
    (void)s;
#endif
}

/* ------------------------------------------------------------------ */
/* 解码（后台线程）                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    afe_app *a;
    char path[AFE_PATH_MAX];
    int64_t mtime;
    uint64_t size;
    uint32_t mtime_nsec;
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
    if (!r || afe_job_cancelled(j)) return;
    thumb_prio_save prio;
    thumb_prio_begin(&prio);
    /* 自测用：把解码按住一会儿，让换目录/换页签时的取消有确定的时间窗。 */
    const char *hold = getenv("AFE_THUMB_TEST_HOLD_MS");
    if (hold && *hold) {
        int ms = atoi(hold);
        while (ms > 0 && !afe_job_cancelled(j)) {
            int chunk = ms < 10 ? ms : 10;
            struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)chunk * 1000000L };
            nanosleep(&ts, NULL);
            ms -= chunk;
        }
    }
    afe_thumb_cache_key key;
    afe_thumb_cache_make_key(&key, r->path, r->mtime, r->mtime_nsec, r->size, r->kind,
                             AFE_THUMB_PIXELS, AFE_THUMB_CACHE_FORMAT_RGBA8);
    bool disk_hit = !afe_job_cancelled(j) &&
                    afe_thumb_cache_load(&r->a->images.disk_cache, &key, &r->bitmap);
    if (!disk_hit && !afe_job_cancelled(j)) {
        const bool diag = afe_diagnostics();
        const double t0 = diag ? afe_now_ms() : 0;
        bool ok;
        if (r->kind == AFE_KIND_PDF)
            ok = afe_render_pdf(r->path, 1, AFE_THUMB_PIXELS, AFE_MEDIA_THUMBNAIL, &r->bitmap);
        else
            ok = afe_decode_image(r->path, AFE_THUMB_PIXELS, AFE_MEDIA_THUMBNAIL, &r->bitmap);
        if (diag && ok) afe_diag_thumb_decode(r->size, afe_now_ms() - t0);
        if (ok && r->bitmap.pixels)
            (void)afe_thumb_cache_store_cancellable(&r->a->images.disk_cache, &key,
                                                    r->bitmap.w, r->bitmap.h, r->bitmap.pixels,
                                                    &j->cancel);
    }
    thumb_prio_end(&prio);
}

/* ------------------------------------------------------------------ */
/* 缓存（界面线程）                                                    */
/* ------------------------------------------------------------------ */

static int thumb_setting_int(const afe_app *a, const char *key, int def, int lo, int hi) {
    const char *v = afe_settings_get(a, key);
    if (!v || !*v) return def;
    char *end = NULL;
    long n = strtol(v, &end, 10);
    if (end == v) return def;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end) return def;
    if (n < lo) n = lo;
    if (n > hi) n = hi;
    return (int)n;
}

void afe_thumbs_init(afe_app *a) {
    int mb = thumb_setting_int(a, "thumb_cache_mb", AFE_THUMB_CACHE_DEFAULT_MB, 0, AFE_THUMB_CACHE_MAX_MB);
    int days = thumb_setting_int(a, "thumb_cache_days", AFE_THUMB_CACHE_DEFAULT_DAYS, 0, AFE_THUMB_CACHE_MAX_DAYS);
    int entries = thumb_setting_int(a, "thumb_cache_entries", AFE_THUMB_CACHE_DEFAULT_ENTRIES,
                                    0, AFE_THUMB_CACHE_MAX_ENTRIES);
    char dir[AFE_PATH_MAX];
    if (!afe_thumb_cache_dir(dir, sizeof dir)) dir[0] = 0;
    afe_thumb_cache_init(&a->images.disk_cache, dir, (uint64_t)mb << 20, days, entries);
}

int afe_thumb_active(const afe_app *a) {
    int n = 0;
    for (int i = 0; i < AFE_THUMB_WORKERS; i++)
        if (a->images.thumb_jobs[i]) n++;
    return n;
}

bool afe_thumb_busy(const afe_app *a) {
    return a && (a->images.queued > 0 || afe_thumb_active(a) > 0);
}

static int thumb_worker_limit(void) {
    const char *v = getenv("AFE_THUMB_WORKERS");
    if (v && *v) {
        int n = atoi(v);
        if (n > 0) return n > AFE_THUMB_WORKERS ? AFE_THUMB_WORKERS : n;
    }
    const char *power = getenv("AFE_THUMB_POWER");
    bool on_power = power && *power ? power[0] == '1' : afe_native_on_power();
    return on_power ? AFE_THUMB_WORKERS : 1;
}

static unsigned thumb_hash(const char *s) {
    unsigned h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h & (AFE_THUMB_BUCKETS - 1);
}

static void thumb_unlink(afe_app *a, int slot) {
    afe_thumb *t = &a->images.thumbs[slot];
    int *link = &a->images.buckets[thumb_hash(t->path)];
    while (*link) {
        int idx = *link - 1;
        if (idx == slot) { *link = t->hash_next; t->hash_next = 0; return; }
        link = &a->images.thumbs[idx].hash_next;
    }
}

static void thumb_link(afe_app *a, int slot) {
    afe_thumb *t = &a->images.thumbs[slot];
    unsigned b = thumb_hash(t->path);
    t->hash_next = a->images.buckets[b];
    a->images.buckets[b] = slot + 1;
}

static int thumb_slot_of(const afe_app *a, const char *path) {
    for (int link = a->images.buckets[thumb_hash(path)]; link; link = a->images.thumbs[link - 1].hash_next)
        if (!strcmp(a->images.thumbs[link - 1].path, path)) return link - 1;
    return -1;
}

static afe_thumb *thumb_lookup(afe_app *a, const char *path, const afe_entry *e) {
    for (int link = a->images.buckets[thumb_hash(path)]; link; link = a->images.thumbs[link - 1].hash_next) {
        afe_thumb *t = &a->images.thumbs[link - 1];
        /* tex == 0 是"解失败过的记号"：也在缓存里，免得每帧重排、白解一遍 */
        if (t->mtime == e->mtime && t->mtime_nsec == e->mtime_nsec &&
            t->size == e->size && !strcmp(t->path, path)) return t;
    }
    return NULL;
}

static void thumb_remove(afe_app *a, int i) {
    afe_thumb *t = &a->images.thumbs[i];
    if (t->tex) {
        cui_image_destroy(a->ui, t->tex);
        a->images.bytes -= (size_t)t->w * t->h * 4;
    }
    thumb_unlink(a, i);
    int last = --a->images.count;
    if (i != last) {
        thumb_unlink(a, last);
        a->images.thumbs[i] = a->images.thumbs[last];
        thumb_link(a, i);
    }
}

static void thumb_put(afe_app *a, const afe_thumb_req *r, cui_texture tex, int w, int h) {
    int same = thumb_slot_of(a, r->path);
    if (same >= 0) thumb_remove(a, same);
    size_t bytes = (size_t)w * h * 4;
    if (bytes > AFE_THUMB_BUDGET) { cui_image_destroy(a->ui, tex); return; }
    while (a->images.count >= AFE_THUMB_KEEP || a->images.bytes + bytes > AFE_THUMB_BUDGET) {
        int old = 0;
        for (int i = 1; i < a->images.count; i++)
            if (a->images.thumbs[i].used < a->images.thumbs[old].used) old = i;
        thumb_remove(a, old);
        a->images.evictions++;
    }
    int slot = a->images.count++;
    afe_thumb *t = &a->images.thumbs[slot];
    a->images.bytes += bytes;
    snprintf(t->path, sizeof t->path, "%s", r->path);
    t->mtime = r->mtime;
    t->mtime_nsec = r->mtime_nsec;
    t->size = r->size;
    t->tex = tex;
    t->w = w;
    t->h = h;
    t->used = cui_time(a->ui);      /* 失败的记号也从现在起算冷却期：5 秒内不重试 */
    t->hash_next = 0;
    thumb_link(a, slot);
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
    /* 排队时已经有完整条目，解码时不再遍历当前目录。 */
    for (int i = 0; i < AFE_THUMB_WORKERS; i++) {
        afe_job *j = a->images.thumb_jobs[i];
        if (!j || afe_job_cancelled(j)) continue;
        const afe_thumb_req *running = j->user;
        if (running && !strcmp(running->path, path)) return 0;
    }
    for (int i = 0; i < a->images.queued; i++)
        if (!strcmp(a->images.queue[i].path, path)) return 0;
    if (a->images.queued == AFE_THUMB_QUEUE_MAX) return 0;
    afe_thumb_input *in = &a->images.queue[a->images.queued++];
    snprintf(in->path, sizeof in->path, "%s", path);
    in->mtime = e->mtime;
    in->mtime_nsec = e->mtime_nsec;
    in->size = e->size;
    in->kind = e->kind;
    cui_request_wakeup(a->ui, WAKE_STEP);
    return 0;
}

/* 可见行优先，后台每次只带一批文件名和一份目录路径。 */
#define DIM_BATCH 128
typedef struct {
    int item;
    char name[AFE_NAME_MAX];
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
        afe_path_join(path, sizeof path, r->dir, e->name);
        afe_image_dimensions(path, &e->w, &e->h);
    }
}

static void dim_done(afe_job *j) {
    afe_dim_req *r = j->user;
    afe_app *a = r->a;
    if (a->images.dim_job == j) a->images.dim_job = NULL;
    afe_pane *p = afe_pane_by_uid(a, r->uid);
    /* 用户从任务管理器停止的：记住这份快照不要再自动排下一批。换目录/换页签时的 detach
     * 也会取消任务，但那不是用户的意思（unwatched 已置位），不能记成停止。*/
    if (afe_job_cancelled(j) && !__atomic_load_n(&j->unwatched, __ATOMIC_RELAXED) &&
        p && p->load_gen == r->gen)
        p->photo_stopped = true;
    if (!afe_job_cancelled(j) && p && p->load_gen == r->gen && p->photo_w && p->photo_h) {
        for (int i = 0; i < r->count; i++) {
            dim_entry *e = &r->entries[i];
            p->photo_w[e->item] = e->w;
            /* 宽 0、高非零表示这份快照已尝试过，刷新目录后才重试。 */
            p->photo_h[e->item] = e->h ? e->h : UINT32_MAX;
        }
        p->photo_scan = r->next;
        cui_request_wakeup(a->ui, WAKE_STEP);
    }
    free(r);
}

static void dim_add(afe_dim_req *r, const afe_pane *p, int item) {
    if (p->dir.items[item].kind != AFE_KIND_IMAGE || p->photo_h[item]) return;
    for (int i = 0; i < r->count; i++) if (r->entries[i].item == item) return;
    dim_entry *e = &r->entries[r->count++];
    e->item = item;
    snprintf(e->name, sizeof e->name, "%s", afe_entry_name(&p->dir, item));
}

void afe_dim_tick(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (a->images.dim_job) {
        const afe_dim_req *r = a->images.dim_job->user;
        if (p->view == AFE_VIEW_PHOTOS && p->uid == r->uid && p->load_gen == r->gen) return;
        afe_job_detach(&a->images.dim_job);
    }
    if (p->view != AFE_VIEW_PHOTOS || p->loading || p->photo_stopped || !p->photo_w || !p->photo_h ||
        p->photo_scan >= p->dir.count) return;
    afe_dim_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->uid = p->uid;
    r->gen = p->load_gen;
    snprintf(r->dir, sizeof r->dir, "%s", p->dir.path);
    for (int i = p->vis_first; i >= 0 && i < p->vis_last && i < p->dir.view_count && r->count < DIM_BATCH; i++)
        dim_add(r, p, p->dir.view[i]);
    r->next = p->photo_scan;
    while (r->next < p->dir.count && r->count < DIM_BATCH) {
        dim_add(r, p, r->next);
        r->next++;
    }
    if (!r->count) { p->photo_scan = r->next; free(r); return; }
    a->images.dim_job = afe_job_run(a, AFE_JOB_SCAN, dim_work, dim_done, r, "正在读取图片尺寸");
    if (!a->images.dim_job) { free(r); return; }
}

void afe_thumb_queue_clear(afe_app *a) {
    a->images.queued = 0;
    for (int i = 0; i < AFE_THUMB_WORKERS; i++)
        if (a->images.thumb_jobs[i]) afe_job_cancel(a->images.thumb_jobs[i]);
}

static void thumb_done(afe_job *j);           /* 解码完了在界面线程上接结果（定义在下面） */

/* 队列里的路径现在还在可见范围里吗？滚动把一屏翻过去以后，排在后面的旧项不再解码。 */
static bool thumb_path_visible(afe_app *a, const char *path) {
    const afe_pane *p = afe_active(a);
    if (p->loading || !path || !*path) return false;
    int lo = 0, hi = 0;
    if (p->view == AFE_VIEW_THUMB) {
        int cols = p->grid_cols > 0 ? p->grid_cols : 1;
        lo = p->vis_first > 0 ? p->vis_first * cols : 0;
        hi = p->vis_last > 0 ? p->vis_last * cols : 0;
    } else if (p->view == AFE_VIEW_PHOTOS) {
        lo = p->vis_first > 0 ? p->vis_first : 0;
        hi = p->vis_last;
    } else {
        return false;
    }
    if (hi > p->dir.view_count) hi = p->dir.view_count;
    if (lo < 0) lo = 0;
    const char *dir = p->dir.path;
    size_t dlen = strlen(dir);
    bool root = dlen == 1 && dir[0] == '/';
    if (strncmp(path, dir, dlen) != 0) return false;
    if (!root && path[dlen] != '/') return false;
    const char *name = root ? path + 1 : path + dlen + 1;
    for (int r = lo; r < hi; r++)
        if (!strcmp(afe_entry_name(&p->dir, p->dir.view[r]), name)) return true;
    return false;
}

/* 排队的头几个交给后台（接电两个、电池一个）；缓存超了放掉最久没画上界面的。
 * 缩略图和照片视图共用队列，其他视图不续唤醒。 */
void afe_thumb_tick(afe_app *a) {
    afe_view_mode view = afe_active(a)->view;
    if (view != AFE_VIEW_THUMB && view != AFE_VIEW_PHOTOS) return;
    int limit = thumb_worker_limit();
    for (int slot = 0; slot < AFE_THUMB_WORKERS; slot++) {
        if (a->images.thumb_jobs[slot]) continue;
        if (afe_thumb_active(a) >= limit) break;
        while (a->images.queued > 0 && !thumb_path_visible(a, a->images.queue[0].path)) {
            const afe_thumb_input *in = &a->images.queue[0];
            memmove(a->images.queue, a->images.queue + 1, (size_t)--a->images.queued * sizeof *in);
        }
        if (a->images.queued == 0) break;
        afe_thumb_req *r = calloc(1, sizeof *r);
        if (!r) return;
        r->a = a;
        const afe_thumb_input *in = &a->images.queue[0];
        snprintf(r->path, sizeof r->path, "%s", in->path);
        r->mtime = in->mtime;
        r->mtime_nsec = in->mtime_nsec;
        r->size = in->size;
        r->kind = in->kind;
        memmove(a->images.queue, a->images.queue + 1, (size_t)--a->images.queued * sizeof *in);
        afe_job *j = afe_job_run(a, AFE_JOB_QUICKLOOK, thumb_work, thumb_done, r, "正在生成缩略图");
        if (!j) { free(r); return; }
        a->images.thumb_jobs[slot] = j;
    }
}

/* 后台解完了（界面线程）：贴图上传进缓存；解失败的什么都没有，界面上照旧画种类图标 */
static void thumb_done(afe_job *j) {
    afe_thumb_req *r = j->user;
    afe_app *a = r->a;
    for (int i = 0; i < AFE_THUMB_WORKERS; i++)
        if (a->images.thumb_jobs[i] == j) a->images.thumb_jobs[i] = NULL;
    if (afe_job_cancelled(j)) {
        free(r->bitmap.pixels);
        if (a->images.queued > 0) cui_request_wakeup(a->ui, WAKE_STEP);
        free(r);
        return;
    }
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
    afe_thumb_cache_stats disk;
    afe_thumb_cache_snapshot(&a->images.disk_cache, &disk);
    if (afe_diagnostics()) {
        afe_diag_thumbs(a->images.hits, a->images.misses, a->images.bytes, a->images.evictions);
        afe_diag_thumb_cache(&disk);
        if (total)
            fprintf(stderr, "afe thumbs hit=%.1f%% bytes=%zu evictions=%llu\n",
                    100.0 * a->images.hits / total, a->images.bytes,
                    (unsigned long long)a->images.evictions);
    }
    afe_thumb_queue_clear(a);
    memset(a->images.thumb_jobs, 0, sizeof a->images.thumb_jobs);
    while (a->images.count) thumb_remove(a, a->images.count - 1);
    a->images.queued = 0;
}
