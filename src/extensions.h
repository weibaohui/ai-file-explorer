#ifndef AFE_EXTENSIONS_H
#define AFE_EXTENSIONS_H

#include "base.h"

/* 扩展目录：~/.FileExplorer/extensions/{theme,skills}（自测用 AFE_EXTENSIONS_DIR 指到沙盒）。
 * 扫描只读这里面的普通文件和目录；不跟随符号链接，不让路径跑出根目录。 */

bool afe_extensions_root(char *out, size_t cap);
bool afe_ext_theme_dir(char *out, size_t cap);
bool afe_ext_skills_dir(char *out, size_t cap);
bool afe_ext_ensure_dir(const char *path);
bool afe_ext_valid_id(const char *id, size_t max);
bool afe_ext_sanitize_native_id(const char *id, char *out, size_t cap);

/* 打开一个目录（目录本身可以是符号链接，但打开后不跟随里面的符号链接）。 */
bool afe_ext_open_dir(const char *path, int *fd);

/* 从已经打开的目录里按名称读一个普通文件：符号链接、非普通文件、超过 max_size 的都拒绝。
 * 文件比 out 大时最多读到 cap - 1 字节；返回时 *len 是实际读到的字节数。 */
bool afe_ext_read_at(int dirfd, const char *name, char *out, size_t cap, size_t *len, size_t max_size);

#endif /* AFE_EXTENSIONS_H */
