/*
 * ai_extract.c —— 附给模型的「正文开头」
 *
 * 默认只发文件的名字、种类、大小、修改时间。用户在面板里勾了「附带文本文件的开头」才读正文，
 * 也只读这几种纯文本文档（txt、md、csv 这些）的开头 1 KB，别的一概不读：程序、图片、压缩包
 * 读了也没用，还要多花钱；隐藏文件（.env 这些）和名字看着就像密钥、证书的文件不读——
 * 里面常有秘密，模型起名字也用不着。读文件在后台线程上做，不跟着替身走到别处去。
 */
#include "text.h"
#include "../../nav.h"

#include <ctype.h>
#include <stdio.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define AI_TEXT_MAX (4u << 20)   /* 太大的文本不读：名字和前 1 KB 对它没什么用 */

static const char *const text_exts[] = { "txt", "md", "markdown", "csv", "tsv", "rst", "text", NULL };
/* 名字里带着这些词的，多半是密钥、证书、口令，不读 */
static const char *const secret_words[] = {
    "secret", "password", "passwd", "credential", "token", "id_rsa", "id_ed25519", "id_ecdsa",
    ".env", "private", "apikey", "api_key", "access_key", NULL
};

static void lower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

bool afe_ai_text_file(const char *name, uint64_t size) {
    if (!name || name[0] == '.' || size > AI_TEXT_MAX) return false;
    const char *dot = afe_name_ext(name);               /* 开头的那个点不算扩展名（.bashrc）*/
    if (!dot) return false;
    char ext[32];
    snprintf(ext, sizeof ext, "%s", dot + 1);
    lower(ext);
    bool ok = false;
    for (int i = 0; text_exts[i] && !ok; i++) ok = !strcmp(ext, text_exts[i]);
    if (!ok) return false;
    char low[AFE_NAME_MAX];
    snprintf(low, sizeof low, "%s", name);
    lower(low);
    for (int i = 0; secret_words[i]; i++)
        if (strstr(low, secret_words[i])) return false;
    return true;
}

/* s 开头有多长是一段完整的 UTF-8 */
static size_t utf8_prefix(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        size_t k = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (k == 0 || i + k > n) break;
        for (size_t j = 1; j < k; j++)
            if ((s[i + j] & 0xc0) != 0x80) return i;
        i += k;
    }
    return i;
}

void afe_ai_cut_utf8(char *s, size_t cap) {
    size_t n = strlen(s);
    if (n < cap) return;
    n = cap - 1;
    while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80) n--;   /* 退到最后一个字的开头 */
    s[n] = 0;
}

bool afe_ai_read_head(int dfd, const char *name, char *out, size_t cap) {
    if (!out || cap < 8) return false;
    out[0] = 0;
    int fd = openat(dfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);   /* 不跟着替身走 */
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > (off_t)AI_TEXT_MAX) { close(fd); return false; }
    unsigned char buf[AFE_AI_HEAD_MAX];
    ssize_t n = pread(fd, buf, sizeof buf, 0);
    close(fd);
    if (n <= 0) return false;

    /* 看着像二进制的就不要：有 NUL，或者换行、回车、制表以外的控制字符不止一个 */
    if (memchr(buf, 0, (size_t)n)) return false;
    int ctrl = 0;
    for (ssize_t i = 0; i < n; i++)
        if (buf[i] < 0x20 && buf[i] != '\n' && buf[i] != '\r' && buf[i] != '\t') ctrl++;
    if (ctrl > 1) return false;
    size_t len = utf8_prefix(buf, (size_t)n);
    if (!len) return false;
    if (len > cap - 1) { len = cap - 1; len = utf8_prefix(buf, len); }
    memcpy(out, buf, len);
    out[len] = 0;
    return true;
}
