#ifndef AFE_CATALOG_NAMES_H
#define AFE_CATALOG_NAMES_H

#include "base.h"

typedef struct {
    char *storage;
    const char **names;
    int count;
    bool partial;
} afe_catalog_names;

typedef enum { AFE_CATALOG_FILES, AFE_CATALOG_DIRS } afe_catalog_type;

/* 借用目录描述符。只收直接子项，跳过隐藏项和链接，按原始字节排序。
 * 达到上限、读取失败或取消时 partial 为真，已收集的完整名称仍可用。 */
afe_catalog_names afe_catalog_collect(int fd, afe_catalog_type type,
                                      bool (*accept)(const char *), const afe_job *job);
void afe_catalog_free(afe_catalog_names *list);

#endif
