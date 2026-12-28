#ifndef AFE_OPS_H
#define AFE_OPS_H

#include "base.h"

/* ------------------------------------------------------------------ */
/* ops.c                                                               */
/* ------------------------------------------------------------------ */
/* 文件操作由后台任务调用。 */
struct stat;
bool afe_op_replace(const char *src, const char *dst, bool move, const struct stat *expected,
                    afe_job *j, char *err, size_t cap);
bool afe_op_mkdir(const char *dir, const char *name, char *err, size_t errcap);
bool afe_op_touch(const char *dir, const char *name, char *err, size_t errcap);   /* 新建空文件 */
bool afe_op_rename(const char *path, const char *new_name, char *err, size_t errcap);
/* 新建/改名共用的单层名字校验：不能为空、不能带 /，不能是 . 或 .. */
bool afe_op_name_ok(const char *name, char *err, size_t errcap);
bool afe_op_trash(const char *path, char *err, size_t errcap);
/* 在 dirfd（打开着的文件夹）里改名：目标已经有了就失败，绝不覆盖（给 AI 改名用，见 ops.c）*/
bool afe_op_rename_at(int dirfd, const char *from, const char *to, char *err, size_t errcap);
typedef enum {
    AFE_OP_OK = 0,
    AFE_OP_REFUSED = 1,
    AFE_OP_UNCERTAIN = 2,
} afe_op_result;
/* 按 expected 里的 dev/ino 打开并核对源，再做改后核验的排他改名。失败发生在动盘以前返回
 * REFUSED；改名已成功但目标身份对不上时不猜源或目标哪一方被替换、不自动回滚，返回
 * UNCERTAIN（err 留下源和目标名字，供人工恢复）。两个名字都是各自 dirfd 里的单层名字，
 * 不跟随符号链接。 */
afe_op_result afe_op_rename_verified_at(int fromdirfd, const char *from, int todirfd, const char *to,
                                        const struct stat *expected, char *err, size_t errcap);
/* 按 expected 里的 dev/ino 打开并核对目录、确认是空目录后收掉；收前先挪到临时名再次核对。
 * 临时名身份对不上时不回滚；删除失败后恢复原名失败时保留临时名。两种情况都返回 UNCERTAIN，
 * err 写明实际停留的位置并提示人工恢复。 */
afe_op_result afe_op_rmdir_verified_at(int dirfd, const char *name, const struct stat *expected,
                                       char *err, size_t errcap);
/* 按名字打开一个目录（不跟随替身），只拿来拿目录 fd 做 *at 操作；不要求读权限。 */
int afe_op_open_dir_at(int dirfd, const char *name);
/* 打开文件不在这里：见 openwith.c 的 afe_open_with（按设置里的打开方式挑应用）*/
bool afe_op_exists(const char *path);
bool afe_op_is_dir(const char *path);
bool afe_op_same_volume(const char *a, const char *b);   /* 之间 rename 能不能直接成功 */
/* 在 dir 里给 base 找一个不重名的名字：base 2、base 3 …（文件名把序号插在扩展名前）。
 * 找到了返回 true；试满了还没空名字、或者放不下时返回 false（out 里是原名，或截断/空）*/
bool afe_op_unique_name(const char *dir, const char *base, char *out, size_t cap);
/* 同 afe_op_unique_name，另外把 reserved 认作已占用的名字（批量复制时本趟已经排好的目标名）。 */
typedef bool (*afe_name_reserved_fn)(void *ctx, const char *name);
bool afe_op_unique_name_ex(const char *dir, const char *base, afe_name_reserved_fn reserved, void *ctx,
                           char *out, size_t cap);

/* 下面这些可能很慢，只能放在后台任务（jobs.c）里跑；分块检查取消并汇报进度。
 * 目标已存在时一律失败，绝不悄悄覆盖——要不要替换由调用方决定 */
bool afe_op_measure(const char *path, afe_job *j, uint64_t *bytes, int *items, char *err, size_t errcap);  /* 递归统计，给进度条用；路径过长等出错返回 false */
bool afe_op_copy(const char *src, const char *dst, afe_job *j, char *err, size_t errcap);
bool afe_op_move(const char *src, const char *dst, afe_job *j, char *err, size_t errcap);  /* 同卷 rename，跨卷 拷贝+删除 */
bool afe_op_delete(const char *path, afe_job *j, char *err, size_t errcap);      /* 整棵树删掉，不进废纸篓 */

#endif /* AFE_OPS_H */
