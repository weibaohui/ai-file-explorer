#ifndef AFE_AI_TEXT_H
#define AFE_AI_TEXT_H

#include "../../base.h"

#define AFE_AI_HEAD_MAX    1024    /* 附带正文时每个文件最多读这么多字节 */

/* 这个文件适不适合把正文开头附上：只有几种纯文本文档，不是隐藏文件，也不太大 */
bool afe_ai_text_file(const char *name, uint64_t size);
/* 读文件的开头（最多 cap - 1 个字节）。不是完整的 UTF-8、或者看着像二进制返回 false */
bool afe_ai_read_head(int dfd, const char *name, char *out, size_t cap);
/* 把 s 截短到 cap - 1 个字节以内，不切断一个汉字（buf 至少有 cap 这么大）*/
void afe_ai_cut_utf8(char *s, size_t cap);

#endif
