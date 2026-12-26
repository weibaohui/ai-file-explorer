#ifndef AFE_THUMBNAILS_H
#define AFE_THUMBNAILS_H

#include "base.h"
#include "thumb_cache.h"
#include <cui/cui.h>

/* 照片视图（view_photos.c）：图片按原本的长宽比排成一行行贴满宽度的「瀑布」，行高可调。
 * 布局要知道每张图的像素宽高（后台扫出来，没扫到的先当正方形，到了再重排） */
#define AFE_PHOTO_MIN      96.0f    /* 目标行高最小多大（pt） */
#define AFE_PHOTO_MAX      400.0f
#define AFE_PHOTO_DEFAULT  180.0f
#define AFE_PHOTO_SLOT_PAD 8.0f     /* 行槽 = 目标行高 + 这条缝：纵缝和横缝一样宽，四周留空同值 */
#define AFE_PHOTO_GAP      8.0f     /* 照片之间留的缝（分行时算进行高里），对齐访达画廊缩略图间距 */

/* 缩略图（thumbnails.c、view_thumb.c）：图片和 PDF 的第一页解码成贴图，格子大小可调 */
#define AFE_THUMB_MIN     64.0f     /* 格子最小多大（边长，pt） */
#define AFE_THUMB_MAX     256.0f    /* 最大多大 */
#define AFE_THUMB_DEFAULT 112.0f
#define AFE_THUMB_PIXELS  512       /* 解码时最长边缩到这么多（256pt 的格子 × 2 倍屏正好） */
#define AFE_THUMB_BUDGET (96u << 20)  /* RGBA 像素预算 */
#define AFE_THUMB_KEEP    400       /* 缓存里最多留多少张，放不下的把最久没用的放掉 */
#define AFE_THUMB_WORKERS 2         /* 最多两个 worker；电池/取不到电源时退到一个 */
typedef struct afe_thumb {
    char path[AFE_PATH_MAX];
    int64_t mtime;                /* 和目录条目对得上（文件改过就重解码） */
    uint64_t size;
    uint32_t mtime_nsec;
    cui_texture tex;              /* 解码好的贴图；0 还没有 */
    int w, h;
    double used;                  /* 上次画到界面上的时间：LRU 放人 */
    int hash_next;                /* 同一个哈希桶里下一张的槽位 + 1，0 表示没有 */
} afe_thumb;

typedef struct {
    char path[AFE_PATH_MAX];
    int64_t mtime;
    uint64_t size;
    uint32_t mtime_nsec;
    uint8_t kind;
} afe_thumb_input;

#define AFE_THUMB_BUCKETS 1024    /* 路径哈希的桶数（缓存条数上限 400 的四倍多，冲突很短）*/

typedef struct {
    afe_thumb thumbs[AFE_THUMB_KEEP]; /* 缩略图缓存：按路径+修改时间对上号就用，不重新解码 */
    int buckets[AFE_THUMB_BUCKETS];   /* 路径哈希桶：存槽位 + 1，0 是空；哈希查找代替线性扫描 */
    int count;
    size_t bytes;
    uint64_t hits, misses, evictions;
    afe_thumb_input queue[24];   /* 等着解码的路径：可见的格子每帧来要，没有就排队 */
    int queued;
    afe_job *thumb_jobs[AFE_THUMB_WORKERS]; /* 正在解码的槽位：最多两个，NULL 空着 */
    afe_thumb_cache disk_cache;       /* 应用缓存目录里的 RGBA 缩略图（和内存缓存分开记账） */
    float thumb_size;                 /* 缩略图格子的边长（设置里的 thumb_size，64–256） */
    bool thumb_dirty;                 /* 滑块拖过了还没存盘：停下来那一帧存 */
    float photo_size;                 /* 照片视图的目标行高（设置里的 photo_size，96–400） */
    bool photo_dirty;                 /* 同上：滑块停下来才存盘 */
    afe_job *dim_job;                 /* 正在扫图片尺寸的后台任务，NULL 没有 */
} afe_images_state;

/* 启动时按设置和 AFE_THUMB_CACHE_DIR 准备好磁盘缓存（第一次用时才扫目录）。 */
void afe_thumbs_init(afe_app *a);
/* 缩略图：缓存里找这一项的贴图，找到把宽高也带回去；没有就排进解码队列，先拿 0 用（界面上
 * 先画种类图标，解码好下一帧自己换上来）。mtime/size 对不上（文件改过）就当没有，重新排 */
cui_texture afe_thumb_find(afe_app *a, const afe_entry *e, const char *path, int *w, int *h);
/* 把解码好的贴图按宽高比画进矩形（缩略图视图和照片视图共用）；dim 是剪走/隐藏时的变淡 */
typedef struct { cui_texture tex; int tw, th; bool dim; float radius; } afe_thumb_pic;
void afe_draw_thumb_pic(cui_ctx *ui, cui_rect r, void *user);
/* 每帧调一次：把排着的交给后台解码（最多两个）、缓存超了放掉最久没用的 */
void afe_thumb_tick(afe_app *a);
/* 换了文件夹：排着的清掉，正在解的叫停并丢弃结果（要的格子自己会再来要） */
void afe_thumb_queue_clear(afe_app *a);
/* 还有没有缩略图在解码/排队（自测、基准用） */
bool afe_thumb_busy(const afe_app *a);
/* 正在解码的 worker 数（0–AFE_THUMB_WORKERS，自测用） */
int afe_thumb_active(const afe_app *a);
/* 退出前、图形环境还在的时候调：把缓存里的贴图放掉 */
void afe_thumbs_release(afe_app *a);
/* 照片视图每帧调一次：把还不知道尺寸的图片交给后台扫头（读 EXIF/文件头，不解码整张图） */
void afe_dim_tick(afe_app *a);

#endif /* AFE_THUMBNAILS_H */
