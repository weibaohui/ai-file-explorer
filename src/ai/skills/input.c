#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE                       /* O_NOFOLLOW（替身不跟进）不在 POSIX 那一档里 */
#endif

#include "input.h"
#include "../../fs.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SKILL_CONTENT_MAX (256u << 10)   /* 发给模型的正文最多这么多字节 */
#define SKILL_IMAGE_MAX  (8u << 20)      /* 发给模型的图片最多这么多字节（base64 之后约 1.33 倍）*/
/* 把扩展名规范成小写、去掉开头可能有的点 */
void afe_skill_norm_ext(char *out, size_t cap, const char *ext) {
    while (*ext == '.') ext++;
    size_t n = 0;
    for (; *ext && n + 1 < cap; ext++) out[n++] = (char)tolower((unsigned char)*ext);
    out[n] = 0;
}

/* 选中的那个文件的扩展名（小写、不带点；没有就是空串）*/
void afe_skill_item_ext(char *out, size_t cap, const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) { out[0] = 0; return; }
    afe_skill_norm_ext(out, cap, dot);
}

/* 读整个文件（有界）。返回 false 分两种：
 *   *binary = true：看着像二进制（有 NUL，或换行回车制表之外的控制字符不止一个）——按设计
 *                   只发元数据，不算错误（指南：未支持格式仅使用元数据并告知用户）；
 *   *binary = false：真的读不了（打不开、不是常规文件、太大）——err 里写明原因，调用方终止。 */
bool afe_skill_read_text(const char *path, char **out, size_t *out_n, bool *binary, char *err, size_t errcap) {
    *out = NULL; *out_n = 0; *binary = false;
    if (err && errcap) err[0] = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { snprintf(err, errcap, "打不开这个文件（%s）", strerror(errno)); return false; }
    struct stat st;
    if (fstat(fd, &st) != 0) { snprintf(err, errcap, "看不了这个文件（%s）", strerror(errno)); close(fd); return false; }
    if (!S_ISREG(st.st_mode)) { snprintf(err, errcap, "它不是常规文件"); close(fd); return false; }
    if (st.st_size > (off_t)SKILL_CONTENT_MAX) {
        snprintf(err, errcap, "文件超过 %u KB，这一版转换不了", (unsigned)(SKILL_CONTENT_MAX >> 10));
        close(fd); return false;
    }
    size_t cap = (size_t)st.st_size > 0 ? (size_t)st.st_size : 1;
    char *buf = malloc(cap + 1);
    if (!buf) { snprintf(err, errcap, "内存不够，读不了这个文件"); close(fd); return false; }
    size_t n = 0;
    for (;;) {
        if (n >= cap) break;
        ssize_t k = pread(fd, buf + n, cap - n, (off_t)n);
        if (k < 0) {
            if (errno == EINTR) continue;
            snprintf(err, errcap, "读到一半出错了（%s），发不出去", strerror(errno));
            free(buf); close(fd); return false;
        }
        if (k == 0) break;                                  /* 到结尾了 */
        n += (size_t)k;
    }
    close(fd);
    /* 比刚才看到的长度短：文件在读的时候被截短了。半篇正文当整篇发出去，模型照着它翻译、总结，
     * 用户拿到的就是缺了尾巴的东西还不知道——不如明说 */
    if (n < (size_t)st.st_size) {
        free(buf);
        snprintf(err, errcap, "文件在读的时候变短了，没有发出去；再试一次");
        return false;
    }
    if (n == 0) { free(buf); *binary = true; return false; }          /* 空文件：只有元数据可用 */
    if (memchr(buf, 0, n)) { free(buf); *binary = true; return false; }
    int ctrl = 0;
    size_t check = n < 4096 ? n : 4096;               /* 和内容提取一个口径：看开头像不像文本 */
    for (size_t i = 0; i < check; i++)
        if ((unsigned char)buf[i] < 0x20 && buf[i] != '\n' && buf[i] != '\r' && buf[i] != '\t') ctrl++;
    if (ctrl > 1) { free(buf); *binary = true; return false; }
    buf[n] = 0;
    *out = buf; *out_n = n;
    return true;
}

/* ------------------------------------------------------------------ */
/* 图片这一路：整个文件编成 base64 附在请求里（input=image 的技能）       */
/* ------------------------------------------------------------------ */

/* 认得的图片扩展名和它们的 MIME（data URL 用）。扩展名已经是小写、不带点的 */
const char *afe_skill_image_mime(const char *ext) {
    if (!strcmp(ext, "png")) return "image/png";
    if (!strcmp(ext, "jpg") || !strcmp(ext, "jpeg")) return "image/jpeg";
    if (!strcmp(ext, "gif")) return "image/gif";
    if (!strcmp(ext, "webp")) return "image/webp";
    if (!strcmp(ext, "bmp")) return "image/bmp";
    return NULL;
}

/* base64 编码（RFC 4648，带 padding）。malloc 出来，调用方放掉；分不出来返回 NULL */
static char *skill_base64(const unsigned char *src, size_t n) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc(((n + 2) / 3) * 4 + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        bool one = i + 1 >= n, two = i + 2 >= n;         /* 收尾凑不齐三个字节：用 0 补、用 = 占 */
        unsigned v = (unsigned)src[i] << 16;
        if (!one) v |= (unsigned)src[i + 1] << 8;
        if (!two) v |= (unsigned)src[i + 2];
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = one ? '=' : tab[(v >> 6) & 63];
        out[o++] = two ? '=' : tab[v & 63];
    }
    out[o] = 0;
    return out;
}

/* 从已经打开的描述符读整个图片文件（有界），编成 base64，拼成 data URL。返回 false 时 err 里写明原因，
 * 不发请求。和 skill_read_text 一个口径：大小、类型先核对，读一半断了也明说。
 * 怎么打开、打开以后要不要先核对身份，由调用方管；描述符也由调用方关 */
bool afe_skill_read_image_fd(int fd, const char *ext, char **out, char *err, size_t errcap) {
    *out = NULL;
    const char *mime = afe_skill_image_mime(ext);
    if (!mime) { snprintf(err, errcap, "这个技能只认图片（png、jpg、gif、webp、bmp）"); return false; }
    struct stat st;
    if (fstat(fd, &st) != 0) { snprintf(err, errcap, "看不了这个文件（%s）", strerror(errno)); return false; }
    if (!S_ISREG(st.st_mode)) { snprintf(err, errcap, "它不是常规文件"); return false; }
    if (st.st_size == 0) { snprintf(err, errcap, "这个图片文件是空的"); return false; }
    if (st.st_size > (off_t)SKILL_IMAGE_MAX) {
        snprintf(err, errcap, "图片超过 %u MB，这一版识别不了", (unsigned)(SKILL_IMAGE_MAX >> 20));
        return false;
    }
    size_t n = (size_t)st.st_size;
    unsigned char *buf = malloc(n);
    if (!buf) { snprintf(err, errcap, "内存不够，读不了这张图片"); return false; }
    size_t got = 0;
    while (got < n) {
        ssize_t k = pread(fd, buf + got, n - got, (off_t)got);
        if (k <= 0) { snprintf(err, errcap, "图片读到一半断了，发不出去"); free(buf); return false; }
        got += (size_t)k;
    }
    char *b64 = skill_base64(buf, n);
    free(buf);
    if (!b64) { snprintf(err, errcap, "内存不够，图片编不了码"); return false; }
    size_t cap = strlen("data:") + strlen(mime) + strlen(";base64,") + strlen(b64) + 1;
    char *url = malloc(cap);
    if (!url) { free(b64); snprintf(err, errcap, "内存不够，图片拼不出附件"); return false; }
    snprintf(url, cap, "data:%s;base64,%s", mime, b64);   /* 少算一个字节都会把收尾的 = 截掉 */
    free(b64);
    *out = url;
    return true;
}

/* 按路径打开再读。先用非阻塞方式打开，再确认是普通文件，避免在检查前卡在管道上。
 * 要读的是「核对过身份的那一个文件」的话别用这个（打开和读是两回事情），自己打开、核对，再走上面那个 */
bool afe_skill_read_image(const char *path, const char *ext, char **out, char *err, size_t errcap) {
    *out = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) { snprintf(err, errcap, "打不开这个文件（%s）", strerror(errno)); return false; }
    bool ok = afe_skill_read_image_fd(fd, ext, out, err, errcap);
    close(fd);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 文件夹这一路：把一个文件夹列成清单文本（input=dirlisting 的技能）      */
/* ------------------------------------------------------------------ */

#define DIRLIST_MAX_ITEMS 500        /* 最多列这么多项，超出截断并注明 */
#define DIRLIST_MAX_BYTES (16u << 10) /* 清单文本最多这么多字节 */

typedef struct {
    char name[256];
    unsigned long long size;
    long long mtime;
    bool is_dir, is_link;
} dirlist_item;

static int dirlist_cmp(const void *a, const void *b) {
    return strcmp(((const dirlist_item *)a)->name, ((const dirlist_item *)b)->name);
}

/* 把一个文件夹列成给模型看的清单：每行「名字\t种类\t大小\t修改时间」，按名字排序。
 * 隐藏项不列；替身算一项（标成替身，不跟进它指向的地方）；文件夹不报大小。
 * 有界：最多 DIRLIST_MAX_ITEMS 项、DIRLIST_MAX_BYTES 字节，截断时在结尾注明。
 * 返回 false 时 err 里写明原因。文本 malloc 出来，调用方放掉 */
bool afe_skill_read_dirlisting(const char *path, char **out, char *err, size_t errcap) {
    *out = NULL;
    if (err && errcap) err[0] = 0;
    /* 不跟进替身地打开：选中的文件夹在读以前要是被换成了替身，opendir 会跟着走进别的文件夹，
     * 那里的名字和属性就发给模型了。自己开（不跟替身、得是文件夹），再拿描述符转成 DIR */
    int dfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) { snprintf(err, errcap, "打不开这个文件夹（%s）", strerror(errno)); return false; }
    DIR *d = fdopendir(dfd);
    if (!d) { close(dfd); snprintf(err, errcap, "打不开这个文件夹（%s）", strerror(errno)); return false; }
    dirlist_item *items = malloc(sizeof(dirlist_item) * DIRLIST_MAX_ITEMS);
    if (!items) { closedir(d); snprintf(err, errcap, "内存不够，列不了这个文件夹"); return false; }
    int n = 0, total = 0, hidden = 0;
    bool rderr = false;
    struct dirent *de;
    while ((errno = 0, de = readdir(d)) != NULL) {   /* 每回都先清 errno：readdir 的「到头了」和「出错了」都返回 NULL */
        if (de->d_name[0] == '.') {                         /* 隐藏项不进清单；数一下有几个（. 和 .. 不算）*/
            if (de->d_name[1] && strcmp(de->d_name, "..")) hidden++;
            continue;
        }
        total++;
        if (n >= DIRLIST_MAX_ITEMS) continue;            /* 超出上限：只计数，列出来的照样往下收 */
        dirlist_item *it = &items[n];
        size_t nl = strlen(de->d_name);
        if (nl >= sizeof it->name) nl = sizeof it->name - 1;
        memcpy(it->name, de->d_name, nl);
        it->name[nl] = 0;
        struct stat st;
        /* 相对正在列的这个文件夹来查（裸文件名是相对进程的当前目录，不是它）；不跟进替身 */
        if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            it->is_link = it->is_dir = false; it->size = 0; it->mtime = 0;   /* 读不着：只报得出名字 */
        } else {
            it->is_link = S_ISLNK(st.st_mode);
            it->is_dir = S_ISDIR(st.st_mode);
            it->size = it->is_dir ? 0 : (unsigned long long)st.st_size;
            it->mtime = (long long)st.st_mtime;
        }
        n++;
    }
    if (errno != 0) rderr = true;                       /* 中途出的错：只列出来一半的清单不能当完整的发出去 */
    closedir(d);
    if (rderr) {
        free(items);
        snprintf(err, errcap, "列不了这个文件夹（%s）", strerror(errno));
        return false;
    }
    qsort(items, (size_t)n, sizeof(dirlist_item), dirlist_cmp);

    size_t cap = DIRLIST_MAX_BYTES;
    char *buf = malloc(cap);
    if (!buf) { free(items); snprintf(err, errcap, "内存不够，列不了这个文件夹"); return false; }
    size_t o = 0;
    int shown = 0;
    for (int i = 0; i < n && o + 512 < cap; i++) {          /* 留着 512 字节：一行最多三百出头，连尾注一起够 */
        const dirlist_item *it = &items[i];
        char sz[24] = "—", when[32] = "—";
        if (!it->is_dir && !it->is_link && it->size) afe_fmt_size(it->size, sz, sizeof sz);   /* 文件夹和替身不报大小 */
        if (it->mtime > 0) {
            time_t tt = (time_t)it->mtime;
            struct tm tm;
            localtime_r(&tt, &tm);
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
        }
        const char *kind = it->is_link ? "替身" : afe_kind_label(afe_kind_of(it->name, it->is_dir));
        int w = snprintf(buf + o, cap - o, "%s\t%s\t%s\t%s\n", it->name, kind, sz, when);
        if (w < 0 || (size_t)w >= cap - o) break;           /* 这一行没有整个写上：到这儿为止，它算没列 */
        o += (size_t)w;
        shown++;
    }
    free(items);
    char tail[128] = "";
    if (shown < total) snprintf(tail, sizeof tail, "\n（还有 %d 项没有列进来）", total - shown);
    else if (shown == 0) snprintf(tail, sizeof tail, hidden ? "\n（里面只有隐藏项目）" : "\n（这是个空文件夹）");
    if (o + strlen(tail) + 1 > cap) o = cap - strlen(tail) - 1;   /* 上面留着地方，走不到这儿；兜个底 */
    memcpy(buf + o, tail, strlen(tail) + 1);
    *out = buf;
    return true;
}
