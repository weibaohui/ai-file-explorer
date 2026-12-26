#ifndef AFE_THUMB_CACHE_H
#define AFE_THUMB_CACHE_H

#include "base.h"
#include "platform/media.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AFE_THUMB_CACHE_DEFAULT_MB       256
#define AFE_THUMB_CACHE_MAX_MB           4096
#define AFE_THUMB_CACHE_DEFAULT_DAYS     30
#define AFE_THUMB_CACHE_MAX_DAYS         3650
#define AFE_THUMB_CACHE_DEFAULT_ENTRIES  10000
#define AFE_THUMB_CACHE_MAX_ENTRIES      100000
#define AFE_THUMB_CACHE_FORMAT_RGBA8     1
#define AFE_THUMB_CACHE_MAX_DIM          2048

/* 磁盘缩略图缓存的键：文件路径、修改时间、大小、目标最长边和像素格式共同决定一项。
 * 路径只参与 128 位哈希，不原样写进缓存文件。 */
typedef struct {
    char path[AFE_PATH_MAX];
    int64_t mtime;
    uint64_t size;
    uint32_t mtime_nsec;
    uint8_t kind;
    int limit;
    uint32_t format;
} afe_thumb_cache_key;

typedef struct {
    uint64_t lookups, hits, misses, corrupt, io_errors;
    uint64_t writes, write_bytes, write_errors;
    uint64_t evictions, expired;
    uint64_t bytes, entries;
    uint64_t limit_bytes;
    int max_days;
    int max_entries;
    bool disabled;
} afe_thumb_cache_stats;

typedef struct {
    pthread_mutex_t mu;
    int lock_fd;
    char dir[AFE_PATH_MAX];
    uint64_t max_bytes;
    int max_days;
    int max_entries;
    uint32_t format;
    bool prepared;
    bool scanned;
    bool disabled;
    afe_thumb_cache_stats stats;
} afe_thumb_cache;

/* 应用缓存目录下的缩略图目录；AFE_THUMB_CACHE_DIR 可指到别处（自测、基准用） */
bool afe_thumb_cache_dir(char *out, size_t cap);
void afe_thumb_cache_init(afe_thumb_cache *cache, const char *dir, uint64_t max_bytes,
                          int max_days, int max_entries);
void afe_thumb_cache_destroy(afe_thumb_cache *cache);
void afe_thumb_cache_make_key(afe_thumb_cache_key *key, const char *path, int64_t mtime,
                              uint32_t mtime_nsec, uint64_t size, uint8_t kind, int limit, uint32_t format);

/* 命中时把 RGBA 像素 malloc 到 out，调用方负责 free(out->pixels)。
 * 不存在、损坏或读不了都返回 false；损坏的文件会尽量删掉，权限等问题只降级不抛错。 */
bool afe_thumb_cache_load(afe_thumb_cache *cache, const afe_thumb_cache_key *key, afe_bitmap *out);
/* 原子写入（同目录临时文件再改名）；写不了返回 false，不影响调用方继续使用内存贴图。 */
bool afe_thumb_cache_store(afe_thumb_cache *cache, const afe_thumb_cache_key *key,
                           int w, int h, const uint8_t *rgba);
/* 同上；cancel 在最终 rename 前读取，取消先发生时不发布临时结果。 */
bool afe_thumb_cache_store_cancellable(afe_thumb_cache *cache, const afe_thumb_cache_key *key,
                                       int w, int h, const uint8_t *rgba, const volatile int *cancel);
/* 清理过期项，并在超过容量或条数时从最久没用的开始淘汰。 */
void afe_thumb_cache_prune(afe_thumb_cache *cache);
void afe_thumb_cache_snapshot(afe_thumb_cache *cache, afe_thumb_cache_stats *out);

#endif /* AFE_THUMB_CACHE_H */
