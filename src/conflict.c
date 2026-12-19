#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "conflict.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

static struct timespec modified_time(const struct stat *st) {
#ifdef __APPLE__
    return st->st_mtimespec;
#else
    return st->st_mtim;
#endif
}

void afe_fp_of(const struct stat *st, afe_fp *fp) {
    fp->dev = st->st_dev;
    fp->ino = st->st_ino;
    fp->size = st->st_size;
    fp->modified = modified_time(st);
}

bool afe_fp_same(const afe_fp *a, const afe_fp *b) {
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
           a->modified.tv_sec == b->modified.tv_sec && a->modified.tv_nsec == b->modified.tv_nsec;
}

bool afe_fp_matches(const struct stat *st, const afe_fp *fp) {
    afe_fp now;
    afe_fp_of(st, &now);
    return afe_fp_same(&now, fp);
}

bool afe_fp_matches_item(const struct stat *st, const afe_fp *fp) {
    if (S_ISDIR(st->st_mode)) return st->st_dev == fp->dev && st->st_ino == fp->ino;
    return afe_fp_matches(st, fp);
}

static bool dir_writable(int dirfd) {
    return faccessat(dirfd, ".", W_OK, AT_EACCESS) == 0;
}

static afe_check fail(afe_check_kind kind, afe_check c) {
    c.kind = kind;
    return c;
}

static bool source_ok(const struct stat *st) {
    return S_ISREG(st->st_mode) || S_ISDIR(st->st_mode);
}

static afe_check check_source(int dirfd, const char *from, afe_check c, const afe_fp *approved) {
    if (fstatat(dirfd, from, &c.source, AT_SYMLINK_NOFOLLOW) != 0)
        return fail(errno == ENOENT ? AFE_CHECK_SOURCE_MISSING : AFE_CHECK_ERROR, c);
    if (S_ISLNK(c.source.st_mode)) return fail(AFE_CHECK_SOURCE_SYMLINK, c);
    if (!source_ok(&c.source)) return fail(AFE_CHECK_SOURCE_INVALID, c);
    if (approved && !afe_fp_matches_item(&c.source, approved)) return fail(AFE_CHECK_SOURCE_CHANGED, c);
    return c;
}

afe_check afe_conflict_check_at(int dirfd, const char *from, const char *to, const char *target_dir,
                                bool require_target_dir, bool require_same_volume,
                                const afe_fp *approved_source) {
    afe_check c = { .kind = AFE_CHECK_NONE };
    if (dirfd < 0 || !from || !*from || !to || !*to) return fail(AFE_CHECK_ERROR, c);

    c = check_source(dirfd, from, c, approved_source);
    if (c.kind != AFE_CHECK_NONE) return c;

    if (require_target_dir && target_dir && *target_dir) {
        if (fstatat(dirfd, target_dir, &c.target_dir, AT_SYMLINK_NOFOLLOW) != 0)
            return fail(errno == ENOENT ? AFE_CHECK_TARGET_DIR_MISSING : AFE_CHECK_ERROR, c);
        if (S_ISLNK(c.target_dir.st_mode)) return fail(AFE_CHECK_TARGET_DIR_SYMLINK, c);
        if (!S_ISDIR(c.target_dir.st_mode)) return fail(AFE_CHECK_TARGET_DIR_NOT_DIR, c);
        struct stat root;
        if (require_same_volume && (fstat(dirfd, &root) != 0 || c.target_dir.st_dev != root.st_dev))
            return fail(AFE_CHECK_CROSS_VOLUME, c);
        if (faccessat(dirfd, target_dir, W_OK, AT_EACCESS) != 0) return fail(AFE_CHECK_TARGET_UNWRITABLE, c);
    } else {
        if (fstat(dirfd, &c.target_dir) != 0) return fail(AFE_CHECK_ERROR, c);
        if (!dir_writable(dirfd)) return fail(AFE_CHECK_TARGET_UNWRITABLE, c);
    }
    if (fstatat(dirfd, to, &c.target, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return c;
        return fail(AFE_CHECK_ERROR, c);
    }
    c.replaceable = c.source.st_dev != c.target.st_dev || c.source.st_ino != c.target.st_ino;
    return fail(AFE_CHECK_TARGET_EXISTS, c);
}


const char *afe_check_text(afe_check_kind kind) {
    switch (kind) {
    case AFE_CHECK_NONE: return "";
    case AFE_CHECK_TARGET_EXISTS: return "已经有同名的项目了";
    case AFE_CHECK_TARGET_UNWRITABLE: return "目标文件夹不能写入";
    case AFE_CHECK_CROSS_VOLUME: return "目标文件夹在别的卷上";
    case AFE_CHECK_TARGET_DIR_SYMLINK: return "目标文件夹是替身";
    case AFE_CHECK_TARGET_DIR_NOT_DIR: return "目标文件夹不是文件夹";
    case AFE_CHECK_TARGET_DIR_MISSING: return "目标文件夹不存在";
    case AFE_CHECK_SOURCE_SYMLINK: return "替身不改名";
    case AFE_CHECK_SOURCE_INVALID: return "项目不是普通的文件或文件夹";
    case AFE_CHECK_SOURCE_MISSING: return "要改名的项目不在了";
    case AFE_CHECK_SOURCE_CHANGED: return "项目已经变过了";
    case AFE_CHECK_ERROR: return "无法检查目标";
    }
    return "无法检查目标";
}
