#ifndef AFE_FONTFILE_H
#define AFE_FONTFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 读字体文件的 face 0：是不是 TrueType（glyf）轮廓，以及 name 表里的 family 名字。
 * family 是 UTF-8（读不到就空串）；返回 false 表示文件不是可识别的 sfnt。 */
bool afe_fontfile_inspect(const char *path, char *family, size_t cap, bool *glyf);

/* face 0 的 cmap 里有没有这个 Unicode 码点。读不了或者没有都返回 false。 */
bool afe_fontfile_has_codepoint(const char *path, uint32_t codepoint);

#endif /* AFE_FONTFILE_H */
