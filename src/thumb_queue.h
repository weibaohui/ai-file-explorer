#ifndef AFE_THUMB_QUEUE_H
#define AFE_THUMB_QUEUE_H

#include "fs.h"
#include <string.h>

#define AFE_THUMB_QUEUE_MAX 24

typedef struct {
    char path[AFE_PATH_MAX];
    int64_t mtime;
    uint64_t size;
    uint32_t mtime_nsec;
    uint8_t kind;
} afe_thumb_input;

typedef struct {
    afe_thumb_input slots[AFE_THUMB_QUEUE_MAX];
    int head, count;
} afe_thumb_queue;

/* 界面线程独占；入队后由调用方填充本次文件快照。 */
static inline afe_thumb_input *afe_thumb_enqueue(afe_thumb_queue *q, const char *path) {
    if (q->count == AFE_THUMB_QUEUE_MAX) return NULL;
    int tail = q->head;
    for (int i = 0; i < q->count; i++) {
        if (!strcmp(q->slots[tail].path, path)) return NULL;
        tail = (tail + 1) % AFE_THUMB_QUEUE_MAX;
    }
    size_t len = strlen(path);
    if (!len || len >= sizeof q->slots[tail].path) return NULL;
    memcpy(q->slots[tail].path, path, len + 1);
    q->count++;
    return &q->slots[tail];
}

static inline const afe_thumb_input *afe_thumb_front(const afe_thumb_queue *q) {
    return q->count ? &q->slots[q->head] : NULL;
}

static inline void afe_thumb_pop(afe_thumb_queue *q) {
    if (!q->count) return;
    q->head = (q->head + 1) % AFE_THUMB_QUEUE_MAX;
    q->count--;
}

#endif
