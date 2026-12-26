#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1
#endif
#include "catalog_names.h"
#include "jobs.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CATALOG_LIMIT 65536
#define CATALOG_BYTES (32u << 20)

static int compare_names(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

afe_catalog_names afe_catalog_collect(int fd, afe_catalog_type type,
                                      bool (*accept)(const char *), const afe_job *job) {
    afe_catalog_names list = {0};
    int stream = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = stream >= 0 ? fdopendir(stream) : NULL;
    if (!dir) {
        if (stream >= 0) close(stream);
        list.partial = true;
        return list;
    }
    size_t used = 0, capacity = 0;
    for (;;) {
        if (job && afe_job_cancelled(job)) { list.partial = true; break; }
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) list.partial = true;
            break;
        }
        const char *name = entry->d_name;
        if (name[0] == '.' || (accept && !accept(name))) continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            list.partial = true;
            continue;
        }
        if (type == AFE_CATALOG_DIRS ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) continue;
        size_t size = strlen(name) + 1;
        if (list.count == CATALOG_LIMIT || size > CATALOG_BYTES - used) {
            list.partial = true;
            break;
        }
        if (used + size > capacity) {
            size_t next = capacity ? capacity * 2 : 1024;
            while (next < used + size) next *= 2;
            char *grown = realloc(list.storage, next);
            if (!grown) { list.partial = true; break; }
            list.storage = grown;
            capacity = next;
        }
        memcpy(list.storage + used, name, size);
        used += size;
        list.count++;
    }
    closedir(dir);
    if (!list.count) return list;

    /* 字符串池不再扩容后才生成指针，排序只移动指针。 */
    list.names = malloc((size_t)list.count * sizeof *list.names);
    if (!list.names) {
        free(list.storage);
        return (afe_catalog_names){ .partial = true };
    }
    const char *p = list.storage;
    for (int i = 0; i < list.count; i++) {
        list.names[i] = p;
        p += strlen(p) + 1;
    }
    qsort(list.names, (size_t)list.count, sizeof *list.names, compare_names);
    return list;
}

void afe_catalog_free(afe_catalog_names *list) {
    free(list->names);
    free(list->storage);
    *list = (afe_catalog_names){0};
}
