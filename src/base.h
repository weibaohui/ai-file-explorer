#ifndef AFE_BASE_H
#define AFE_BASE_H

#include "fs.h"

#define AFE_NAME_MAX      512
#define AFE_UTF8_NAME_CAP 1024  /* APFS 目录项的 UTF-8 名称，含结尾零。 */
#define AFE_MIN(a, b) ((a) < (b) ? (a) : (b))
#define AFE_MAX(a, b) ((a) > (b) ? (a) : (b))

typedef struct afe_app afe_app;
typedef struct afe_job afe_job;

#endif /* AFE_BASE_H */
