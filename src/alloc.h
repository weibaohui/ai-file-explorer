/* 应用状态和后台请求共用的分配策略。 */
#ifndef AFE_ALLOC_H
#define AFE_ALLOC_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline void *xmalloc(size_t n) {
    void *p = malloc(n);
    if (!p && n) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    return p;
}

static inline char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

#endif
