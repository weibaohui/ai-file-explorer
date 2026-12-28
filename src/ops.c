/*
 * ops.c —— 文件操作
 *
 * 文件读写在工作线程执行，进度和取消通过任务传递。
 *
 * 废纸篓做同卷移动（rename）：主目录卷用 ~/.Trash，别的卷用卷根下的 .Trashes/<uid>。
 * 卷内废纸篓建不出来时明确报错，不做半吊子的复制删除。
 * 跨卷的"移动"则是先完整拷贝过去、确认成功，再删源文件。
 */
/* Linux 的 O_PATH 由 _GNU_SOURCE 暴露；必须在第一个系统头文件之前定义。 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ops.h"
#include "jobs.h"
#include "diagnostics.h"
#include "monotonic.h"
#include "nav.h"

#if defined(__APPLE__)
#include <copyfile.h>
#include <sys/clonefile.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/mount.h>
#if defined(__linux__)
#include <sys/syscall.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#endif
#include <unistd.h>

#if defined(__linux__) && !defined(O_PATH)
#error "Linux build must expose O_PATH for permission-independent identity checks"
#endif

#define CHUNK       (1u << 20)     /* 大文件每读写这么多检查一次取消 */
#define MAX_DEPTH   128            /* 目录递归的最深层数（再深就报错，不爆栈）*/

static bool op_one_name(const char *s) {
    return s && *s && strcmp(s, ".") && strcmp(s, "..") && !strchr(s, '/');
}

/* 打开一个目录项只为核对身份，不读内容：macOS 目录用 O_SEARCH、文件用 O_EVTONLY（不会卡在
 * FIFO 上）；Linux 用 O_PATH，不要求读权限。 */
static int open_identity_at(int dirfd, const char *name, bool want_dir) {
    int flags = O_CLOEXEC | O_NOFOLLOW;
#if defined(__APPLE__)
    flags |= want_dir ? O_SEARCH : O_EVTONLY;
#elif defined(O_PATH)
    flags |= O_PATH;
#else
    flags |= O_RDONLY | O_NONBLOCK;
#endif
    if (want_dir) {
#ifdef O_DIRECTORY
        flags |= O_DIRECTORY;
#endif
    }
    return openat(dirfd, name, flags);
}

int afe_op_open_dir_at(int dirfd, const char *name) {
    if (!op_one_name(name)) { errno = EINVAL; return -1; }
    return open_identity_at(dirfd, name, true);
}

static bool rename_missing_primitive(int e) {
#ifdef EOPNOTSUPP
    return e == ENOSYS || e == EINVAL || e == EOPNOTSUPP;
#else
    return e == ENOSYS || e == EINVAL;
#endif
}

/* 自测注入：在调用排他改名原语之前，模拟另一个进程占住目标名。
 * 若实现退回可覆盖的普通 rename，目标会被覆盖，测试会失败。 */
static void selftest_race_target(int tofd, const char *to) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *want = getenv("AFE_TEST_OPS_RACE_TARGET");
    if (!want || strcmp(want, to)) return;
    int fd = openat(tofd, to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) {
        static const char text[] = "target-created-by-racer\n";
        if (write(fd, text, sizeof text - 1) < 0) {}
        close(fd);
    }
}

static bool selftest_no_excl_primitive(void) {
    if (!getenv("AFE_SELFTEST") || !getenv("AFE_TEST_OPS_NO_RENAME_EXCL")) return false;
    errno = ENOSYS;
    return true;
}

static int rename_excl_at(int fromfd, const char *from, int tofd, const char *to) {
#if defined(__APPLE__)
    selftest_race_target(tofd, to);
    if (selftest_no_excl_primitive()) return -1;
    return renameatx_np(fromfd, from, tofd, to, RENAME_EXCL);
#elif defined(__linux__) && defined(SYS_renameat2)
    selftest_race_target(tofd, to);
    if (selftest_no_excl_primitive()) return -1;
    return (int)syscall(SYS_renameat2, fromfd, from, tofd, to, RENAME_NOREPLACE);
#else
    (void)fromfd; (void)from; (void)tofd; (void)to;
    errno = ENOSYS;
    return -1;
#endif
}

/* 自测注入：在核对以后把目录项换掉，验证后面的核验会收手且不把换进来的项当原项处理。 */
static void selftest_swap_entry(int dirfd, const char *name, const char *env, bool want_dir) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *want = getenv(env);
    if (!want || strcmp(want, name)) return;
    char aside[320];
    if (snprintf(aside, sizeof aside, ".afe-swap-%s", name) >= (int)sizeof aside) return;
    if (rename_excl_at(dirfd, name, dirfd, aside) != 0) return;
    if (want_dir) {
        (void)mkdirat(dirfd, name, 0700);
    } else {
        int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) {
            static const char text[] = "impostor\n";
            if (write(fd, text, sizeof text - 1) < 0) {}
            close(fd);
        }
    }
}

/* 自测注入：在排他改名成功后把目标换掉，模拟另一个进程移走原项并放进新项。 */
static void selftest_swap_target(int todirfd, const char *to) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *want = getenv("AFE_TEST_OPS_SWAP_TARGET");
    if (!want || strcmp(want, to)) return;
    char aside[320];
    if (snprintf(aside, sizeof aside, ".afe-swap-%s", to) >= (int)sizeof aside) return;
    if (rename_excl_at(todirfd, to, todirfd, aside) != 0) return;
    int fd = openat(todirfd, to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) {
        static const char text[] = "impostor\n";
        if (write(fd, text, sizeof text - 1) < 0) {}
        close(fd);
    }
}

/* 自测注入：目录已移到临时名、身份复核通过后，模拟并发写入并占住原名。 */
static void selftest_rmdir_fail_restore(int dirfd, const char *tmp, const char *name) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *want = getenv("AFE_TEST_OPS_RMDIR_FAIL_RESTORE");
    if (!want || strcmp(want, name)) return;
    char path[AFE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/extra", tmp) >= (int)sizeof path) return;
    int fd = openat(dirfd, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
    if (mkdirat(dirfd, name, 0700) != 0 && errno != EEXIST) {}
}

/* 自测注入：目录已移到临时名、身份复核通过后，模拟另一个进程移走真实目录并在临时名放非空替身。 */
static void selftest_rmdir_swap_temp(int dirfd, const char *tmp, const char *name) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *want = getenv("AFE_TEST_OPS_RMDIR_SWAP_TEMP");
    if (!want || strcmp(want, name)) return;
    char aside[320];
    if (snprintf(aside, sizeof aside, ".afe-swap-%s", tmp) >= (int)sizeof aside) return;
    if (rename_excl_at(dirfd, tmp, dirfd, aside) != 0) return;
    if (mkdirat(dirfd, tmp, 0700) != 0) return;
    char path[AFE_PATH_MAX];
    if (snprintf(path, sizeof path, "%s/extra", tmp) >= (int)sizeof path) return;
    int fd = openat(dirfd, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
}

bool afe_op_exists(const char *path) {
    struct stat st;
    return path && *path && lstat(path, &st) == 0;
}

bool afe_op_is_dir(const char *path) {
    struct stat st;
    return path && *path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool afe_op_same_volume(const char *a, const char *b) {
    struct stat sa, sb;
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev;
}

bool afe_op_name_ok(const char *name, char *err, size_t errcap) {
    if (!name || !*name) { snprintf(err, errcap, "名称不能为空"); return false; }
    if (strchr(name, '/')) { snprintf(err, errcap, "名称里不能有 /"); return false; }
    if (!strcmp(name, ".") || !strcmp(name, "..")) { snprintf(err, errcap, "名称无效"); return false; }
    if (strlen(name) > 255) { snprintf(err, errcap, "名称太长"); return false; }
    return true;
}

bool afe_op_mkdir(const char *dir, const char *name, char *err, size_t errcap) {
    if (!afe_op_name_ok(name, err, errcap)) return false;
    char path[AFE_PATH_MAX];
    afe_path_join(path, sizeof path, dir, name);
    if (afe_op_exists(path)) { snprintf(err, errcap, "已存在同名项目"); return false; }
    if (mkdir(path, 0755) != 0) {
        snprintf(err, errcap, "创建失败：%s", strerror(errno));
        return false;
    }
    return true;
}

bool afe_op_touch(const char *dir, const char *name, char *err, size_t errcap) {
    if (!afe_op_name_ok(name, err, errcap)) return false;
    char path[AFE_PATH_MAX];
    afe_path_join(path, sizeof path, dir, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (errno == EEXIST) snprintf(err, errcap, "已存在同名项目");
        else snprintf(err, errcap, "创建失败：%s", strerror(errno));
        return false;
    }
    close(fd);
    return true;
}

bool afe_op_rename(const char *path, const char *new_name, char *err, size_t errcap) {
    if (!afe_op_name_ok(new_name, err, errcap)) return false;
    char parent[AFE_PATH_MAX], target[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) {
        snprintf(err, errcap, "无法重命名根目录");
        return false;
    }
    afe_path_join(target, sizeof target, parent, new_name);
    if (!strcmp(target, path)) return true;              /* 名字没变 */
    int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) { snprintf(err, errcap, "无法打开文件夹：%s", strerror(errno)); return false; }
    bool ok = afe_op_rename_at(fd, afe_path_last(path), new_name, err, errcap);
    close(fd);
    return ok;
}

/* 在 dirfd（已经打开的文件夹）里把 from 改名成 to：to 已经有了就失败，绝不盖掉别人的东西。
 * 两个名字都是这个文件夹里的，不带斜杠。给 AI 改名用：它改的是后台想出来、用户点过头的名字，
 * 「先查一遍在不在、再 rename」中间有一条缝，这中间冒出来的同名文件会被 rename 悄悄盖掉；
 * RENAME_EXCL 让内核自己来判，没有这条缝（只差大小写的改名照常成功，不存在的目标才建）。
 * 返回 false 时 err 里是原因 */
bool afe_op_rename_at(int dirfd, const char *from, const char *to, char *err, size_t errcap) {
    if (!from || !*from || !to || !*to || strchr(from, '/') || strchr(to, '/') ||
        !strcmp(to, ".") || !strcmp(to, "..")) {
        snprintf(err, errcap, "名字无效");
        return false;
    }
    if (strlen(to) > 255) { snprintf(err, errcap, "名称太长"); return false; }
    if (rename_excl_at(dirfd, from, dirfd, to) != 0) {
        int e = errno;
        if (e == EEXIST) snprintf(err, errcap, "已经有同名的项目了");
        else if (e == ENAMETOOLONG) snprintf(err, errcap, "名称太长");
        else if (rename_missing_primitive(e)) snprintf(err, errcap, "不支持不覆盖的改名（%s）", strerror(e));
        else snprintf(err, errcap, "重命名失败：%s", strerror(e));
        return false;
    }
    return true;
}

afe_op_result afe_op_rename_verified_at(int fromdirfd, const char *from, int todirfd, const char *to,
                                        const struct stat *expected, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
#define SAY(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); } while (0)
    if (!expected || !op_one_name(from) || !op_one_name(to)) { SAY("名字无效"); return AFE_OP_REFUSED; }
    int sfd = open_identity_at(fromdirfd, from, S_ISDIR(expected->st_mode));
    struct stat seen;
    if (sfd >= 0) {
        int fr = fstat(sfd, &seen);
        int ferr = errno;
        close(sfd);
        if (fr != 0) { SAY("打不开要改名的项目（%s）", strerror(ferr)); return AFE_OP_REFUSED; }
    } else {
        int oerr = errno;
#if defined(__APPLE__)
        /* macOS 没有 O_PATH：读/执行权限都没有的文件用 fstatat 按不跟随替身核对。
         * 改前还会再核对一次，改后按 expected 的 inode 复核，对不上不会当成功。 */
        if (oerr == EACCES || oerr == EPERM) {
            if (fstatat(fromdirfd, from, &seen, AT_SYMLINK_NOFOLLOW) != 0) {
                SAY("打不开要改名的项目（%s）", strerror(errno));
                return AFE_OP_REFUSED;
            }
            if (S_ISLNK(seen.st_mode)) { SAY("要改名的项目是替身"); return AFE_OP_REFUSED; }
            oerr = 0;
        }
#endif
        if (oerr != 0) { SAY("打不开要改名的项目（%s）", strerror(oerr)); return AFE_OP_REFUSED; }
    }
    if (seen.st_dev != expected->st_dev || seen.st_ino != expected->st_ino ||
        (seen.st_mode & S_IFMT) != (expected->st_mode & S_IFMT)) {
        SAY("它已经不是核对过的那一项");
        return AFE_OP_REFUSED;
    }
    struct stat at;
    if (fstatat(fromdirfd, from, &at, AT_SYMLINK_NOFOLLOW) != 0 ||
        at.st_dev != seen.st_dev || at.st_ino != seen.st_ino) {
        SAY("核对以后源位置又变了");
        return AFE_OP_REFUSED;
    }
    selftest_swap_entry(fromdirfd, from, "AFE_TEST_OPS_SWAP_SOURCE", S_ISDIR(seen.st_mode));
    if (rename_excl_at(fromdirfd, from, todirfd, to) != 0) {
        int e = errno;
        if (e == EEXIST) SAY("已经有同名的项目了");
        else if (e == ENAMETOOLONG) SAY("名称太长");
        else if (rename_missing_primitive(e)) SAY("不支持不覆盖的改名（%s）", strerror(e));
        else SAY("重命名失败：%s", strerror(e));
        return AFE_OP_REFUSED;
    }
    selftest_swap_target(todirfd, to);
    struct stat moved;
    if (fstatat(todirfd, to, &moved, AT_SYMLINK_NOFOLLOW) != 0 ||
        moved.st_dev != seen.st_dev || moved.st_ino != seen.st_ino) {
        SAY("源 %s → 目标 %s 身份不符，未回滚，需人工恢复", from, to);
        return AFE_OP_UNCERTAIN;
    }
    return AFE_OP_OK;
#undef SAY
}

/* 返回 1 空、0 非空、-1 打不开 */
static int dir_empty_fd(int fd) {
    DIR *d = fdopendir(fd);
    if (!d) { int e = errno; close(fd); errno = e; return -1; }
    int empty = 1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        empty = 0;
        break;
    }
    closedir(d);
    return empty;
}

afe_op_result afe_op_rmdir_verified_at(int dirfd, const char *name, const struct stat *expected,
                                       char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
#define SAY(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); } while (0)
    if (!expected || !op_one_name(name)) { SAY("名字无效"); return AFE_OP_REFUSED; }
    int fd = openat(dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ELOOP || errno == ENOTDIR) SAY("目标已经不是文件夹了");
        else SAY("打不开文件夹（%s）", strerror(errno));
        return AFE_OP_REFUSED;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        SAY("打不开文件夹（%s）", strerror(e));
        return AFE_OP_REFUSED;
    }
    if (!S_ISDIR(st.st_mode) || st.st_dev != expected->st_dev || st.st_ino != expected->st_ino) {
        close(fd);
        SAY("它已经不是建出来的那一个，没有收掉");
        return AFE_OP_REFUSED;
    }
    int empty = dir_empty_fd(fd);
    if (empty < 0) {
        SAY("打不开文件夹（%s）", strerror(errno));
        return AFE_OP_REFUSED;
    }
    if (!empty) {
        SAY("文件夹不是空的，里面的东西先挪回去");
        return AFE_OP_REFUSED;
    }
    struct stat again;
    if (fstatat(dirfd, name, &again, AT_SYMLINK_NOFOLLOW) != 0 ||
        again.st_dev != st.st_dev || again.st_ino != st.st_ino) {
        SAY("核对以后目标文件夹被换掉了，没有收掉");
        return AFE_OP_REFUSED;
    }
    selftest_swap_entry(dirfd, name, "AFE_TEST_OPS_SWAP_DIR", true);
    static unsigned long long seq;
    unsigned long long base = __atomic_add_fetch(&seq, 1, __ATOMIC_RELAXED);
    char tmp[128];
    bool moved = false;
    int last_err = 0;
    for (int attempt = 0; attempt < 64; attempt++) {
        snprintf(tmp, sizeof tmp, ".afe-rm-%ld-%llu-%d", (long)getpid(), base, attempt);
        if (rename_excl_at(dirfd, name, dirfd, tmp) == 0) { moved = true; break; }
        last_err = errno;
        if (last_err != EEXIST) break;
    }
    if (!moved) {
        if (rename_missing_primitive(last_err)) SAY("不支持不覆盖的改名（%s）", strerror(last_err));
        else SAY("收不掉（%s）", strerror(last_err ? last_err : EEXIST));
        return AFE_OP_REFUSED;
    }
    struct stat moved_st;
    if (fstatat(dirfd, tmp, &moved_st, AT_SYMLINK_NOFOLLOW) != 0 ||
        moved_st.st_dev != st.st_dev || moved_st.st_ino != st.st_ino) {
        SAY("临时名 %s → 目标 %s 身份不符，未回滚，需人工恢复", tmp, name);
        return AFE_OP_UNCERTAIN;
    }
    selftest_rmdir_fail_restore(dirfd, tmp, name);
    selftest_rmdir_swap_temp(dirfd, tmp, name);
    if (unlinkat(dirfd, tmp, AT_REMOVEDIR) != 0) {
        int e = errno;
        struct stat cur;
        if (fstatat(dirfd, tmp, &cur, AT_SYMLINK_NOFOLLOW) != 0 ||
            cur.st_dev != st.st_dev || cur.st_ino != st.st_ino || !S_ISDIR(cur.st_mode)) {
            SAY("删除失败后临时名 %s 身份复核不符，未回滚到 %s，需人工恢复", tmp, name);
            return AFE_OP_UNCERTAIN;
        }
        if (rename_excl_at(dirfd, tmp, dirfd, name) == 0) {
            if (e == ENOTEMPTY) SAY("文件夹不是空的，里面的东西先挪回去");
            else SAY("收不掉（%s）", strerror(e));
            return AFE_OP_REFUSED;
        }
        int re = errno;
        SAY("目录停在 %s：收不掉（%s），恢复失败（%s），需人工恢复", tmp,
            e == ENOTEMPTY ? "目录非空" : strerror(e),
            re == EEXIST ? "原名被占" : strerror(re));
        return AFE_OP_UNCERTAIN;
    }
    return AFE_OP_OK;
#undef SAY
}

bool afe_op_unique_name_ex(const char *dir, const char *base, afe_name_reserved_fn reserved, void *ctx,
                           char *out, size_t cap) {
    char path[AFE_PATH_MAX], original[AFE_PATH_MAX];
    /* base 和 out 经常是同一块缓冲（就地改名）：先留原名快照，再往 out 里写 */
    int original_len = snprintf(original, sizeof original, "%s", base);
    if (original_len < 0 || (size_t)original_len >= sizeof original) return false;
    base = original;
    const char *dot = afe_name_ext(base);
    size_t stem = dot ? (size_t)(dot - base) : strlen(base);

    int w0 = snprintf(out, cap, "%s", base);
    if (w0 < 0 || (size_t)w0 >= cap) { if (cap) out[0] = 0; return false; }
    if (!afe_path_join_checked(path, sizeof path, dir, out)) return false;
    if (!afe_op_exists(path) && (!reserved || !reserved(ctx, out))) return true;

    /* 文件名把序号插在扩展名前面：报告 2.pdf（同访达）*/
    for (int n = 2; n < 100000; n++) {
        int w = dot ? snprintf(out, cap, "%.*s %d%s", (int)stem, base, n, dot)
                    : snprintf(out, cap, "%.*s %d", (int)stem, base, n);
        if (w < 0 || (size_t)w >= cap) break;                /* 放不下就别改名了 */
        if (!afe_path_join_checked(path, sizeof path, dir, out)) break;
        if (!afe_op_exists(path) && (!reserved || !reserved(ctx, out))) return true;
    }
    snprintf(out, cap, "%s", base);
    return false;
}

bool afe_op_unique_name(const char *dir, const char *base, char *out, size_t cap) {
    return afe_op_unique_name_ex(dir, base, NULL, NULL, out, cap);
}

/* 同名预检和实际移动之间目标仍可能出现，不能让 rename 静默覆盖。
 * 自测注入：在调用排他移动原语之前，模拟另一个进程占住目标。 */
static void selftest_race_target_path(const char *dst) {
    if (!getenv("AFE_SELFTEST")) return;
    const char *want = getenv("AFE_TEST_OPS_RACE_TARGET_PATH");
    if (!want || strcmp(want, dst)) return;
    int fd = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) {
        static const char text[] = "target-created-by-racer\n";
        if (write(fd, text, sizeof text - 1) < 0) {}
        close(fd);
    }
}

static int move_exclusive(const char *src, const char *dst) {
#if defined(__APPLE__)
    selftest_race_target_path(dst);
    if (selftest_no_excl_primitive()) return -1;
    return renamex_np(src, dst, RENAME_EXCL);
#elif defined(__linux__) && defined(SYS_renameat2)
    selftest_race_target_path(dst);
    if (selftest_no_excl_primitive()) return -1;
    return (int)syscall(SYS_renameat2, AT_FDCWD, src, AT_FDCWD, dst, RENAME_NOREPLACE);
#else
    (void)src; (void)dst;
    errno = ENOSYS;
    return -1;
#endif
}

static bool trash_locked(const char *path, char *err, size_t errcap) {
    const char *override = getenv("AFE_TRASH_DIR");
    if (override && *override) {
        if (mkdir(override, 0700) != 0 && errno != EEXIST) {
            snprintf(err, errcap, "无法访问废纸篓：%s", strerror(errno));
            return false;
        }
        char name[AFE_PATH_MAX], target[AFE_PATH_MAX];
        if (!afe_op_unique_name(override, afe_path_last(path), name, sizeof name)) {
            snprintf(err, errcap, "找不到可用的新名字：%s", afe_path_last(path));
            return false;
        }
        afe_path_join(target, sizeof target, override, name);
        if (move_exclusive(path, target) != 0) {
            snprintf(err, errcap, "移到废纸篓失败：%s", strerror(errno));
            return false;
        }
        return true;
    }

    struct stat st, home_st, parent_st;
    if (lstat(path, &st) != 0) {
        snprintf(err, errcap, "找不到要移到废纸篓的项目：%s", strerror(errno));
        return false;
    }
    const char *home = getenv("HOME");
    if (!home || !*home) { snprintf(err, errcap, "找不到主目录"); return false; }
    if (stat(home, &home_st) != 0) {
        snprintf(err, errcap, "找不到主目录：%s", strerror(errno));
        return false;
    }

    char parent[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) snprintf(parent, sizeof parent, "/");
    if (stat(parent, &parent_st) != 0) {
        snprintf(err, errcap, "找不到项目所在目录：%s", strerror(errno));
        return false;
    }

    char trash[AFE_PATH_MAX];
    if (parent_st.st_dev == home_st.st_dev) {
        snprintf(trash, sizeof trash, "%s/.Trash", home);
    } else {
        struct statfs fs;
        if (statfs(parent, &fs) != 0) {
            snprintf(err, errcap, "无法定位所在卷：%s", strerror(errno));
            return false;
        }
        char root_trash[AFE_PATH_MAX];
        snprintf(root_trash, sizeof root_trash, "%s/.Trashes", fs.f_mntonname);
        if (mkdir(root_trash, 0700) != 0 && errno != EEXIST) {
            snprintf(err, errcap, "无法访问卷内废纸篓：%s", strerror(errno));
            return false;
        }
        snprintf(trash, sizeof trash, "%s/%u", root_trash, (unsigned)getuid());
    }
    if (mkdir(trash, 0700) != 0 && errno != EEXIST) {
        snprintf(err, errcap, "无法访问废纸篓：%s", strerror(errno));
        return false;
    }
    char name[AFE_PATH_MAX], target[AFE_PATH_MAX];
    if (!afe_op_unique_name(trash, afe_path_last(path), name, sizeof name)) {
        snprintf(err, errcap, "找不到可用的新名字：%s", afe_path_last(path));
        return false;
    }
    afe_path_join(target, sizeof target, trash, name);
    if (move_exclusive(path, target) != 0) {
        snprintf(err, errcap, "移到废纸篓失败：%s", strerror(errno));
        return false;
    }
    return true;
}

bool afe_op_trash(const char *path, char *err, size_t errcap) {
    static pthread_mutex_t trash_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&trash_lock);
    bool ok = trash_locked(path, err, errcap);
    pthread_mutex_unlock(&trash_lock);
    return ok;
}

/* 启动外部程序（打开文件、在访达中显示、在终端中打开）不在这里：它们走 terminal.c 的后台任务，
 * 要等子进程退出、收掉它，这里只放纯粹碰磁盘的操作 */

/* ------------------------------------------------------------------ */
/* 慢操作：只放在后台任务里跑                                          */
/*                                                                     */
/* 约定：返回 false 时 err 里写着原因，但只写第一个错（里层的消息比外层  */
/* 的具体）；调用方传进来一个空缓冲，收尾时把它原样拿去提示用户。        */
/* ------------------------------------------------------------------ */

static bool write_all(int fd, const char *buf, size_t n) {
    while (n) {
        ssize_t w = write(fd, buf, n);
        if (w < 0) { if (errno == EINTR) continue; return false; }
        buf += w;
        n -= (size_t)w;
    }
    return true;
}

/* 普通文件。先试克隆（同一块 APFS 卷上瞬间完成、不多占空间），不行再老老实实读写 */
static bool copy_regular(const char *src, const char *dst, const struct stat *st, afe_job *j, char *err, size_t errcap) {
#if defined(__APPLE__)
    if (clonefile(src, dst, 0) == 0) {
        afe_job_add(j, (uint64_t)st->st_size, 1);
        if (afe_diagnostics()) afe_diag_io_write((uint64_t)st->st_size, 0.0);
        return true;
    }
    /* 不在同一块卷上，或者文件系统不支持克隆：走下面的普通拷贝 */
#endif

    int in = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) {
        if (!err[0]) snprintf(err, errcap, "无法读取 %s：%s", src, strerror(errno));
        return false;
    }
    /* O_EXCL：目标已经在了就失败，绝不覆盖 */
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, (mode_t)(st->st_mode & 0777));
    if (out < 0) {
        if (!err[0]) snprintf(err, errcap, "无法创建 %s：%s", dst, strerror(errno));
        close(in);
        return false;
    }

    char *buf = malloc(CHUNK);
    bool ok = buf != NULL;
    if (!ok) snprintf(err, errcap, "内存不足，无法拷贝");
    while (ok) {
        if (!afe_job_pause_point(j)) { if (!err[0]) snprintf(err, errcap, "已取消"); ok = false; break; }
        ssize_t r = read(in, buf, CHUNK);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (!err[0]) snprintf(err, errcap, "无法读取 %s：%s", src, strerror(errno));
            ok = false;
            break;
        }
        if (r == 0) break;
        if (!write_all(out, buf, (size_t)r)) {
            if (!err[0]) snprintf(err, errcap, "无法写入 %s：%s", dst, strerror(errno));
            ok = false;
            break;
        }
        afe_job_add(j, (uint64_t)r, 0);
    }
    free(buf);
    struct stat written;
    if (ok && (fstat(out, &written) || written.st_size != st->st_size)) {
        snprintf(err, errcap, "复制期间文件大小发生变化");
        ok = false;
    }
    close(in);
    if (close(out) != 0 && ok) {
        if (!err[0]) snprintf(err, errcap, "无法写入 %s：%s", dst, strerror(errno));
        ok = false;
    }
    if (!ok) { unlink(dst); return false; }      /* 别留下一个看着完整、其实是半截的文件 */

    /* 数据写完再补元数据：权限、时间、扩展属性、ACL（尽力而为，缺了不算拷贝失败）*/
#if defined(__APPLE__)
    (void)copyfile(src, dst, NULL, COPYFILE_STAT | COPYFILE_XATTR | COPYFILE_ACL);
#else
    (void)chmod(dst, (mode_t)(st->st_mode & 0777));
#endif
    afe_job_add(j, 0, 1);
    return true;
}

/* 跨卷移动只清理实际复制过的条目，按子项先于父目录的顺序记录。 */
typedef struct copied_item {
    struct copied_item *next;
    struct stat original;
    char path[];
} copied_item;

typedef struct {
    copied_item *head, *tail;
} copy_log;

static bool copy_item(const char *src, const char *dst, afe_job *j, char *err, size_t errcap, int depth, copy_log *log);

static bool copy_tree(const char *src, const char *dst, afe_job *j, char *err, size_t errcap, int depth, copy_log *log) {
    if (depth > MAX_DEPTH) {
        if (!err[0]) snprintf(err, errcap, "目录层级太深：%s", src);
        return false;
    }
    if (mkdir(dst, 0755) != 0) {
        if (!err[0]) snprintf(err, errcap, "无法创建文件夹 %s：%s", dst, strerror(errno));
        return false;
    }
    DIR *dp = opendir(src);
    if (!dp) {
        if (!err[0]) snprintf(err, errcap, "无法读取 %s：%s", src, strerror(errno));
        (void)rmdir(dst);
        return false;
    }
    struct dirent *de;
    bool ok = true;
    char sub_src[AFE_PATH_MAX], sub_dst[AFE_PATH_MAX];
    while (ok) {
        errno = 0;
        de = readdir(dp);
        if (!de) {
            if (errno) { snprintf(err, errcap, "无法读取目录：%s", strerror(errno)); ok = false; }
            break;
        }
        if (afe_is_dot_name(de->d_name)) continue;
        if (!afe_job_pause_point(j)) { if (!err[0]) snprintf(err, errcap, "已取消"); ok = false; break; }
        if (strlen(src) + strlen(de->d_name) + 2 > sizeof sub_src ||
            strlen(dst) + strlen(de->d_name) + 2 > sizeof sub_dst) {
            snprintf(err, errcap, "子项路径过长"); ok = false; break;
        }
        afe_path_join(sub_src, sizeof sub_src, src, de->d_name);
        afe_path_join(sub_dst, sizeof sub_dst, dst, de->d_name);
        ok = copy_item(sub_src, sub_dst, j, err, errcap, depth + 1, log);
    }
    closedir(dp);
    if (!ok) return false;

    /* 文件夹自己的属性最后再拷：先拷的话会被后面往里写文件的动作改掉 */
#if defined(__APPLE__)
    (void)copyfile(src, dst, NULL, COPYFILE_STAT | COPYFILE_XATTR | COPYFILE_ACL);
#else
    { struct stat st; if (stat(src, &st) == 0) (void)chmod(dst, (mode_t)(st.st_mode & 07777)); }
#endif
    afe_job_add(j, 0, 1);
    return true;
}

static bool copy_item(const char *src, const char *dst, afe_job *j, char *err, size_t errcap, int depth, copy_log *log) {
    if (!afe_job_pause_point(j)) return false;
    struct stat st;
    if (lstat(src, &st) != 0) {
        if (!err[0]) snprintf(err, errcap, "无法读取 %s：%s", src, strerror(errno));
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        /* 替身照原样重建，不跟着它走（不然可能绕回自己，抄个没完）*/
        char target[AFE_PATH_MAX];
        ssize_t n = readlink(src, target, sizeof target - 1);
        if (n == (ssize_t)sizeof target - 1) { snprintf(err, errcap, "替身路径过长"); return false; }
        if (n >= 0) target[n] = 0;
        if (n < 0 || symlink(target, dst) != 0) {
            if (!err[0]) snprintf(err, errcap, "无法拷贝替身 %s：%s", src, strerror(errno));
            return false;
        }
        afe_job_add(j, 0, 1);
    } else if (S_ISDIR(st.st_mode)) {
        if (!copy_tree(src, dst, j, err, errcap, depth, log)) return false;
    } else if (S_ISREG(st.st_mode)) {
        if (!copy_regular(src, dst, &st, j, err, errcap)) return false;
    } else {
        snprintf(err, errcap, "不支持复制特殊文件：%s", src);
        return false;
    }
    if (log) {
        copied_item *item = malloc(sizeof *item + strlen(src) + 1);
        if (!item) { snprintf(err, errcap, "无法记录已复制的项目"); return false; }
        item->original = st;
        strcpy(item->path, src);
        item->next = NULL;
        if (log->tail) log->tail->next = item;
        else log->head = item;
        log->tail = item;
    }
    return true;
}

static bool same_item(const char *path, const struct stat *before) {
    struct stat now;
    if (lstat(path, &now) || now.st_dev != before->st_dev || now.st_ino != before->st_ino) return false;
    if (S_ISDIR(before->st_mode)) return true;
    if (now.st_size != before->st_size || now.st_mtime != before->st_mtime) return false;
#ifdef __APPLE__
    return now.st_mtimespec.tv_nsec == before->st_mtimespec.tv_nsec;
#else
    return now.st_mtim.tv_nsec == before->st_mtim.tv_nsec;
#endif
}

static bool remove_copied(copy_log *log, afe_job *j, char *err, size_t cap) {
    for (copied_item *i = log->head; i; i = i->next) {
        if (!afe_job_pause_point(j) || !same_item(i->path, &i->original)) {
            snprintf(err, cap, "已复制，取消或源项目变化，未完成源清理：%s", i->path);
            return false;
        }
        if ((S_ISDIR(i->original.st_mode) ? rmdir(i->path) : unlink(i->path)) != 0) {
            snprintf(err, cap, "已复制，源项目删除失败（%s）：%s", strerror(errno), i->path);
            return false;
        }
        afe_job_add(j, 0, 1);
    }
    return true;
}

/* 用原子交换保持目标一直存在。换出的旧文件进不了废纸篓时尝试回滚。 */
static bool exchange_target(const char *incoming, const char *dst, const struct stat *expected,
                            const struct stat *prepared, bool *cleanup, char *err, size_t cap) {
#ifdef __APPLE__
    if (!same_item(dst, expected) || !same_item(incoming, prepared) ||
        renamex_np(incoming, dst, RENAME_SWAP) != 0) {
        snprintf(err, cap, "目标已变化或无法安全交换，未替换");
        return false;
    }
    if (same_item(incoming, expected) && same_item(dst, prepared) && afe_op_trash(incoming, err, cap)) return true;
    *cleanup = same_item(dst, prepared) && renamex_np(incoming, dst, RENAME_SWAP) == 0 &&
               same_item(incoming, prepared);
    if (!*cleanup) snprintf(err, cap, "无法回滚，请检查备份：%s", incoming);
    else if (!err[0]) snprintf(err, cap, "目标发生变化，已回滚");
#else
    snprintf(err, cap, "当前平台不支持安全交换");
#endif
    return false;
}

/* 在目标卷的私有目录准备副本。提交前不触碰原目标，失败只清理本次暂存内容。 */
static bool publish_copy(const char *src, const char *dst, bool move, const struct stat *expected,
                         afe_job *j, char *err, size_t cap) {
    char parent[AFE_PATH_MAX], stage[AFE_PATH_MAX], temp[AFE_PATH_MAX];
    struct stat from;
    if (lstat(src, &from) || !afe_path_parent(dst, parent, sizeof parent)) {
        snprintf(err, cap, "无法读取源项目或目标目录"); return false;
    }
    if (S_ISDIR(from.st_mode)) {
        char root[AFE_PATH_MAX], dest[AFE_PATH_MAX];
        if (!realpath(src, root) || !realpath(parent, dest) || !strcmp(root, "/") ||
            (!strncmp(root, dest, strlen(root)) && (!dest[strlen(root)] || dest[strlen(root)] == '/'))) {
            snprintf(err, cap, "目标路径无效或位于源文件夹内"); return false;
        }
    }
    if ((size_t)snprintf(stage, sizeof stage, "%s/.afe-XXXXXX", parent) >= sizeof stage ||
        (size_t)snprintf(temp, sizeof temp, "%s/%s", stage, afe_path_last(dst)) >= sizeof temp ||
        !mkdtemp(stage)) {
        snprintf(err, cap, "无法在目标目录准备临时副本"); return false;
    }
    afe_path_join(temp, sizeof temp, stage, afe_path_last(dst));
    copy_log log = {0};
    bool ok = copy_item(src, temp, j, err, cap, 0, move ? &log : NULL);
    bool cleanup = true;
    if (ok && (!afe_job_pause_point(j) || !same_item(src, &from))) {
        snprintf(err, cap, "已取消或源项目发生变化"); ok = false;
    }
    if (ok && expected) {
        struct stat prepared;
        if (lstat(temp, &prepared)) {
            snprintf(err, cap, "临时副本不可用"); ok = false;
        } else ok = exchange_target(temp, dst, expected, &prepared, &cleanup, err, cap);
    } else if (ok && move_exclusive(temp, dst)) {
        snprintf(err, cap, "无法提交副本：%s", strerror(errno)); ok = false;
    }
    if (!ok && cleanup) {
        char ignored[256] = "";
        if (!afe_op_delete(temp, NULL, ignored, sizeof ignored))
            snprintf(err, cap, "操作未完成，临时副本未能清理：%s", temp);
    }
    (void)rmdir(stage);
    if (ok && move) ok = remove_copied(&log, j, err, cap);
    while (log.head) {
        copied_item *next = log.head->next;
        free(log.head);
        log.head = next;
    }
    return ok;
}

bool afe_op_replace(const char *src, const char *dst, bool move, const struct stat *expected,
                    afe_job *j, char *err, size_t cap) {
    struct stat from;
    if (!expected || lstat(src, &from) || !afe_job_pause_point(j) ||
        (from.st_dev == expected->st_dev && from.st_ino == expected->st_ino)) {
        snprintf(err, cap, "无法替换：源项目无效、与目标相同或任务已取消");
        return false;
    }
    /* 不能把源项目的祖先（连同源本身）作为被替换的旧目录移到废纸篓。 */
    if (S_ISDIR(expected->st_mode)) {
        char folder[AFE_PATH_MAX], parent[AFE_PATH_MAX], resolved[AFE_PATH_MAX];
        if (!realpath(dst, folder) || !afe_path_parent(src, parent, sizeof parent) || !realpath(parent, resolved) ||
            (!strncmp(folder, resolved, strlen(folder)) &&
             (!resolved[strlen(folder)] || resolved[strlen(folder)] == '/'))) {
            snprintf(err, cap, "无法替换包含源项目的目录"); return false;
        }
    }
    if (move && from.st_dev == expected->st_dev) {
        bool cleanup = false;
        if (!exchange_target(src, dst, expected, &from, &cleanup, err, cap)) return false;
        afe_job_add(j, 0, 1);
        return true;
    }
    return publish_copy(src, dst, move, expected, j, err, cap);
}

bool afe_op_copy(const char *src, const char *dst, afe_job *j, char *err, size_t cap) {
    return publish_copy(src, dst, false, NULL, j, err, cap);
}

bool afe_op_move(const char *src, const char *dst, afe_job *j, char *err, size_t cap) {
    if (!afe_job_pause_point(j)) return false;
    if (move_exclusive(src, dst) == 0) { afe_job_add(j, 0, 1); return true; }
    if (errno != EXDEV) {
        snprintf(err, cap, "无法移动 %s：%s", src, strerror(errno));
        return false;
    }
    return publish_copy(src, dst, true, NULL, j, err, cap);
}

static bool measure_dir(const char *dir, afe_job *j, uint64_t *bytes, int *items, int depth,
                        char *err, size_t errcap) {
    (*items)++;                                    /* 文件夹自己也算一项 */
    if (depth > MAX_DEPTH) return true;
    DIR *dp = opendir(dir);
    if (!dp) return true;
    struct dirent *de;
    char sub[AFE_PATH_MAX];
    long seen = 0;
    bool ok = true;
    while ((de = readdir(dp)) != NULL) {
        if (afe_is_dot_name(de->d_name)) continue;
        if ((++seen & 255) == 0 && !afe_job_pause_point(j)) break;
        if (!afe_path_join_checked(sub, sizeof sub, dir, de->d_name)) {
            if (err && !err[0]) snprintf(err, errcap, "路径过长：%s", dir);
            ok = false;
            break;
        }
        struct stat st;
        if (lstat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (!measure_dir(sub, j, bytes, items, depth + 1, err, errcap)) { ok = false; break; }
        } else { *bytes += (uint64_t)st.st_size; (*items)++; }
    }
    closedir(dp);
    return ok;
}

bool afe_op_measure(const char *path, afe_job *j, uint64_t *bytes, int *items, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (err && errcap) snprintf(err, errcap, "无法读取 %s：%s", path, strerror(errno));
        return false;
    }
    if (S_ISDIR(st.st_mode)) return measure_dir(path, j, bytes, items, 0, err, errcap);
    *bytes += (uint64_t)st.st_size;
    (*items)++;
    return true;
}

static bool delete_tree(const char *path, afe_job *j, char *err, size_t errcap, int depth) {
    struct stat st;
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) return true;
        snprintf(err, errcap, "无法检查待删除项目：%s", strerror(errno));
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(path) != 0) {
            if (!err[0]) snprintf(err, errcap, "无法删除 %s：%s", path, strerror(errno));
            return false;
        }
        afe_job_add(j, 0, 1);
        return true;
    }
    if (rmdir(path) == 0) { afe_job_add(j, 0, 1); return true; }   /* 空文件夹：一步到位 */
    if (depth > MAX_DEPTH) {
        if (!err[0]) snprintf(err, errcap, "目录层级太深：%s", path);
        return false;
    }

    /* 非空文件夹：先清空再删。逐项用完整路径重入，每删一个检查一次取消 */
    DIR *dp = opendir(path);
    if (!dp) {
        if (!err[0]) snprintf(err, errcap, "无法读取 %s：%s", path, strerror(errno));
        return false;
    }
    bool ok = true;
    char sub[AFE_PATH_MAX];
    struct dirent *de;
    while (ok && (de = readdir(dp)) != NULL) {
        if (afe_is_dot_name(de->d_name)) continue;
        if (!afe_job_pause_point(j)) { if (!err[0]) snprintf(err, errcap, "已取消"); ok = false; break; }
        if (strlen(path) + strlen(de->d_name) + 2 > sizeof sub) {
            snprintf(err, errcap, "子项路径过长"); ok = false; break;
        }
        afe_path_join(sub, sizeof sub, path, de->d_name);
        ok = delete_tree(sub, j, err, errcap, depth + 1);
    }
    closedir(dp);
    if (!ok) return false;
    if (rmdir(path) != 0) {
        if (!err[0]) snprintf(err, errcap, "无法删除 %s：%s", path, strerror(errno));
        return false;
    }
    afe_job_add(j, 0, 1);
    return true;
}

bool afe_op_delete(const char *path, afe_job *j, char *err, size_t errcap) {
    return delete_tree(path, j, err, errcap, 0);
}
