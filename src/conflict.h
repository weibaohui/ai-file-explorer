#ifndef AFE_CONFLICT_H
#define AFE_CONFLICT_H

#include "base.h"
#include <sys/stat.h>

/* 文件身份。文件夹仍然带上大小和修改时间，调用方按自己的规则放宽 */
typedef struct afe_fp {
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec modified;
} afe_fp;

typedef enum {
    AFE_CHECK_NONE = 0,
    AFE_CHECK_TARGET_EXISTS,
    AFE_CHECK_TARGET_UNWRITABLE,
    AFE_CHECK_CROSS_VOLUME,
    AFE_CHECK_TARGET_DIR_SYMLINK,
    AFE_CHECK_TARGET_DIR_NOT_DIR,
    AFE_CHECK_TARGET_DIR_MISSING,
    AFE_CHECK_SOURCE_SYMLINK,
    AFE_CHECK_SOURCE_INVALID,
    AFE_CHECK_SOURCE_MISSING,
    AFE_CHECK_SOURCE_CHANGED,
    AFE_CHECK_ERROR
} afe_check_kind;

typedef struct {
    afe_check_kind kind;
    bool replaceable;
    struct stat source, target, target_dir;
} afe_check;

void afe_fp_of(const struct stat *st, afe_fp *fp);
bool afe_fp_same(const afe_fp *a, const afe_fp *b);
bool afe_fp_matches(const struct stat *st, const afe_fp *fp);
/* 文件夹只看 dev/ino：改名/挪动不关心里面的内容有没有变 */
bool afe_fp_matches_item(const struct stat *st, const afe_fp *fp);
/* 不跟随最后一段；from/to 都是相对名字。target_dir 只在挪到别的子文件夹时检查 */
afe_check afe_conflict_check_at(int dirfd, const char *from, const char *to, const char *target_dir,
                                bool require_target_dir, bool require_same_volume,
                                const afe_fp *approved_source);
const char *afe_check_text(afe_check_kind kind);

#endif /* AFE_CONFLICT_H */
