/*
 * extensions.c —— 扩展目录的路径和安全的文件读取
 */
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "extensions.h"
#include "settings.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool afe_extensions_root(char *out, size_t cap) {
    const char *env = getenv("AFE_EXTENSIONS_DIR");
    if (env && *env) return snprintf(out, cap, "%s", env) < (int)cap;
    afe_user_data_dir(out, cap);
    size_t n = strlen(out);
    if (!n || n + 12 >= cap) return false;
    strcpy(out + n, "/extensions");
    return true;
}

static bool ext_subdir(const char *name, char *out, size_t cap) {
    char root[AFE_PATH_MAX];
    if (!afe_extensions_root(root, sizeof root)) return false;
    return snprintf(out, cap, "%s/%s", root, name) < (int)cap;
}

bool afe_ext_theme_dir(char *out, size_t cap) { return ext_subdir("theme", out, cap); }
bool afe_ext_skills_dir(char *out, size_t cap) { return ext_subdir("skills", out, cap); }

bool afe_ext_ensure_dir(const char *path) {
    if (!path || !*path) return false;
    char buf[AFE_PATH_MAX];
    if (snprintf(buf, sizeof buf, "%s", path) >= (int)sizeof buf) return false;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        (void)mkdir(buf, 0755);
        *p = '/';
    }
    (void)mkdir(buf, 0755);
    struct stat st;
    return stat(buf, &st) == 0 && S_ISDIR(st.st_mode);
}

bool afe_ext_valid_id(const char *id, size_t max) {
    if (!id || !*id || id[0] == '.' || strlen(id) >= max) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++)
        if (*p <= ' ' || *p == 127 || *p == '/' || *p == '\\' || *p == '=') return false;
    return true;
}

bool afe_ext_sanitize_native_id(const char *id, char *out, size_t cap) {
    if (!id || !out || cap < 2) return false;
    if (snprintf(out, cap, "%s", id) >= (int)cap) return false;
    char *start = out;
    while (*start && (unsigned char)*start <= ' ') start++;
    if (start != out) memmove(out, start, strlen(start) + 1);
    size_t n = strlen(out);
    while (n && (unsigned char)out[n - 1] <= ' ') out[--n] = 0;
    for (char *p = out; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 127 || *p == '/' || *p == '\\' || *p == '=') *p = '-';
    return afe_ext_valid_id(out, cap);
}

bool afe_ext_open_dir(const char *path, int *fd) {
    if (fd) *fd = -1;
    if (!path || !*path) return false;
    char resolved[AFE_PATH_MAX];
    if (!realpath(path, resolved)) return false;
    int open_fd = open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (open_fd < 0) return false;
    if (fd) *fd = open_fd;
    else close(open_fd);
    return true;
}

bool afe_ext_read_at(int dirfd, const char *name, char *out, size_t cap, size_t *len, size_t max_size) {
    if (len) *len = 0;
    if (dirfd < 0 || !name || !*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return false;
    if (!out || cap < 2) return false;
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)max_size) {
        close(fd);
        return false;
    }
    size_t want = (size_t)st.st_size;
    if (want > cap - 1) want = cap - 1;
    size_t used = 0;
    while (used < want) {
        ssize_t n = read(fd, out + used, want - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    out[used] = 0;
    if (len) *len = used;
    return true;
}
