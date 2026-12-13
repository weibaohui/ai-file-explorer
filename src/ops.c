/*
 * ops.c —— 文件操作
 *
 * 分两类：
 *   一瞬间就完的（新建、重命名、移到废纸篓、打开）直接在界面线程上调用，
 *   失败时把原因写进 err 交给界面提示。
 *   可能很慢的（拷贝、移动、删除）只能放进后台任务（jobs.c）里跑：分块检查取消、
 *   汇报进度；目标已存在时一律失败，绝不悄悄覆盖——要不要替换由调用方先问用户。
 *
 * 废纸篓只做同卷移动（rename）；跨卷移动到废纸篓会明确报错，不做半吊子的复制删除。
 * 跨卷的"移动"则是先完整拷贝过去、确认成功，再删源文件。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "ops.h"
#include "jobs.h"
#include "nav.h"

#if defined(__APPLE__)
#include <copyfile.h>
#include <sys/clonefile.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHUNK       (1u << 20)     /* 大文件每读写这么多检查一次取消 */
#define MAX_DEPTH   128            /* 目录递归的最深层数（再深就报错，不爆栈）*/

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

static bool name_ok(const char *name, char *err, size_t errcap) {
    if (!name || !*name) { snprintf(err, errcap, "名称不能为空"); return false; }
    if (strchr(name, '/')) { snprintf(err, errcap, "名称里不能有 /"); return false; }
    if (!strcmp(name, ".") || !strcmp(name, "..")) { snprintf(err, errcap, "名称无效"); return false; }
    if (strlen(name) > 255) { snprintf(err, errcap, "名称太长"); return false; }
    return true;
}

static bool is_dot_entry(const char *name) {
    return name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0));
}

bool afe_op_mkdir(const char *dir, const char *name, char *err, size_t errcap) {
    if (!name_ok(name, err, errcap)) return false;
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
    if (!name_ok(name, err, errcap)) return false;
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
    if (!name_ok(new_name, err, errcap)) return false;
    char parent[AFE_PATH_MAX], target[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) {
        snprintf(err, errcap, "无法重命名根目录");
        return false;
    }
    afe_path_join(target, sizeof target, parent, new_name);
    if (!strcmp(target, path)) return true;              /* 名字没变 */
    if (afe_op_exists(target)) { snprintf(err, errcap, "已存在同名项目"); return false; }
    if (rename(path, target) != 0) {
        snprintf(err, errcap, "重命名失败：%s", strerror(errno));
        return false;
    }
    return true;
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
#if defined(__APPLE__)
    if (renameatx_np(dirfd, from, dirfd, to, RENAME_EXCL) != 0) {
        if (errno == EEXIST) snprintf(err, errcap, "已经有同名的项目了");
        else snprintf(err, errcap, "重命名失败：%s", strerror(errno));
        return false;
    }
    return true;
#else
    /* 别的系统没有 RENAME_EXCL：退回到「查一遍再改名」，这条缝只能先留着 */
    if (fstatat(dirfd, to, &(struct stat){0}, AT_SYMLINK_NOFOLLOW) == 0) {
        snprintf(err, errcap, "已经有同名的项目了");
        return false;
    }
    if (renameat(dirfd, from, dirfd, to) != 0) {
        snprintf(err, errcap, "重命名失败：%s", strerror(errno));
        return false;
    }
    return true;
#endif
}

void afe_op_unique_name(const char *dir, const char *base, char *out, size_t cap) {
    char path[AFE_PATH_MAX], head[AFE_NAME_MAX], ext[64];
    /* base 和 out 经常是同一块缓冲（就地改名）：先把两半拆下来，再往 out 里写 */
    const char *dot = afe_name_ext(base);
    size_t stem = dot ? (size_t)(dot - base) : strlen(base);
    snprintf(ext, sizeof ext, "%s", dot ? dot : "");
    if (stem >= sizeof head) stem = sizeof head - 1;
    memcpy(head, base, stem);
    head[stem] = 0;

    snprintf(out, cap, "%s", base);
    afe_path_join(path, sizeof path, dir, out);
    if (!afe_op_exists(path)) return;

    /* 文件名把序号插在扩展名前面：报告 2.pdf（同访达）*/
    for (int n = 2; n < 100000; n++) {
        int w = dot ? snprintf(out, cap, "%s %d%s", head, n, ext) : snprintf(out, cap, "%s %d", head, n);
        if (w < 0 || (size_t)w >= cap) { snprintf(out, cap, "%s", base); return; }   /* 放不下就别改名了 */
        afe_path_join(path, sizeof path, dir, out);
        if (!afe_op_exists(path)) return;
    }
}

/* 同名预检和实际移动之间目标仍可能出现，不能让 rename 静默覆盖。 */
static int move_exclusive(const char *src, const char *dst) {
#if defined(__APPLE__)
    return renamex_np(src, dst, RENAME_EXCL);
#else
    /* 没有排他改名的系统尽量缩短检查与移动之间的间隔。 */
    if (afe_op_exists(dst)) { errno = EEXIST; return -1; }
    return rename(src, dst);
#endif
}

bool afe_op_trash(const char *path, char *err, size_t errcap) {
    const char *home = getenv("HOME");
    if (!home || !*home) { snprintf(err, errcap, "找不到主目录"); return false; }
    char trash[AFE_PATH_MAX];
    snprintf(trash, sizeof trash, "%s/.Trash", home);
    if (mkdir(trash, 0700) != 0 && errno != EEXIST) {
        snprintf(err, errcap, "无法访问废纸篓：%s", strerror(errno));
        return false;
    }
    char name[AFE_NAME_MAX], target[AFE_PATH_MAX];
    afe_op_unique_name(trash, afe_path_last(path), name, sizeof name);
    afe_path_join(target, sizeof target, trash, name);
    if (move_exclusive(path, target) != 0) {
        if (errno == EXDEV)
            snprintf(err, errcap, "跨卷移动到废纸篓暂不支持");
        else
            snprintf(err, errcap, "移到废纸篓失败：%s", strerror(errno));
        return false;
    }
    return true;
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
    while (ok) {
        if (afe_job_cancelled(j)) { if (!err[0]) snprintf(err, errcap, "已取消"); ok = false; break; }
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

bool afe_op_copy(const char *src, const char *dst, afe_job *j, char *err, size_t errcap);

static bool copy_tree(const char *src, const char *dst, afe_job *j, char *err, size_t errcap, int depth) {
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
    while (ok && (de = readdir(dp)) != NULL) {
        if (is_dot_entry(de->d_name)) continue;
        if (afe_job_cancelled(j)) { if (!err[0]) snprintf(err, errcap, "已取消"); ok = false; break; }
        afe_path_join(sub_src, sizeof sub_src, src, de->d_name);
        afe_path_join(sub_dst, sizeof sub_dst, dst, de->d_name);
        ok = afe_op_copy(sub_src, sub_dst, j, err, errcap);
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

bool afe_op_copy(const char *src, const char *dst, afe_job *j, char *err, size_t errcap) {
    struct stat st;
    if (lstat(src, &st) != 0) {
        if (!err[0]) snprintf(err, errcap, "无法读取 %s：%s", src, strerror(errno));
        return false;
    }
    if (S_ISLNK(st.st_mode)) {
        /* 替身照原样重建，不跟着它走（不然可能绕回自己，抄个没完）*/
        char target[AFE_PATH_MAX];
        ssize_t n = readlink(src, target, sizeof target - 1);
        if (n >= 0) target[n] = 0;
        if (n < 0 || symlink(target, dst) != 0) {
            if (!err[0]) snprintf(err, errcap, "无法拷贝替身 %s：%s", src, strerror(errno));
            return false;
        }
        afe_job_add(j, 0, 1);
        return true;
    }
    if (!S_ISDIR(st.st_mode)) {
        if (!S_ISREG(st.st_mode)) { afe_job_add(j, 0, 1); return true; }   /* 设备、套接字之类：跳过 */
        return copy_regular(src, dst, &st, j, err, errcap);
    }
    return copy_tree(src, dst, j, err, errcap, 0);
}

bool afe_op_move(const char *src, const char *dst, afe_job *j, char *err, size_t errcap) {
    if (move_exclusive(src, dst) == 0) { afe_job_add(j, 0, 1); return true; }
    if (errno != EXDEV) {
        if (!err[0]) snprintf(err, errcap, "无法移动 %s：%s", src, strerror(errno));
        return false;
    }
    /* 不在同一块卷上：先完整拷贝过去，确认成功再删源。源删不掉不算失败——目标那份是好的 */
    if (!afe_op_copy(src, dst, j, err, errcap)) return false;
    char ignored[512] = "";
    (void)afe_op_delete(src, j, ignored, sizeof ignored);
    return true;
}

static void measure_dir(const char *dir, afe_job *j, uint64_t *bytes, int *items, int depth) {
    (*items)++;                                    /* 文件夹自己也算一项 */
    if (depth > MAX_DEPTH) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    char sub[AFE_PATH_MAX];
    long seen = 0;
    while ((de = readdir(dp)) != NULL) {
        if (is_dot_entry(de->d_name)) continue;
        if ((++seen & 255) == 0 && afe_job_cancelled(j)) break;
        afe_path_join(sub, sizeof sub, dir, de->d_name);
        struct stat st;
        if (lstat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) measure_dir(sub, j, bytes, items, depth + 1);
        else { *bytes += (uint64_t)st.st_size; (*items)++; }
    }
    closedir(dp);
}

void afe_op_measure(const char *path, afe_job *j, uint64_t *bytes, int *items) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) { measure_dir(path, j, bytes, items, 0); return; }
    *bytes += (uint64_t)st.st_size;
    (*items)++;
}

static bool delete_tree(const char *path, afe_job *j, char *err, size_t errcap, int depth) {
    struct stat st;
    if (lstat(path, &st) != 0) return true;        /* 已经不在了，就当删掉了 */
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
        if (is_dot_entry(de->d_name)) continue;
        if (afe_job_cancelled(j)) { if (!err[0]) snprintf(err, errcap, "已取消"); ok = false; break; }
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
