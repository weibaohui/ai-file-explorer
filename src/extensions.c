/*
 * extensions.c —— 扩展目录的路径、安全的文件读取和 Release 更新
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "extensions.h"
#include "settings.h"
#include "alloc.h"
#include "jobs.h"
#include "ai/ai.h"
#include "app.h"
#include "monotonic.h"

#include <errno.h>
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <dirent.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__linux__)
#include <sys/syscall.h>
#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#endif
#include <sys/time.h>
#include <time.h>
#include <yyjson.h>
#include <zlib.h>
#include <unistd.h>

#define AFE_EXT_JSON_MAX (256u << 10)
#define AFE_EXT_ZIP_MAX (32u << 20)
#define AFE_EXT_ENTRY_MAX (32u << 20)
#define AFE_EXT_TOTAL_MAX (96u << 20)
#define AFE_EXT_FILES_MAX 4096
#define AFE_EXT_DIRS_MAX 256
#define AFE_EXT_ARCHIVE_BLOCK (64u << 10)
#define AFE_EXT_LATEST_URL "https://api.github.com/repos/weibaohui/ai-file-explorer/releases/latest"
static const char *ext_latest_url(void) {
    const char *test = getenv("AFE_TEST_RELEASE_API");
    return test && *test ? test : AFE_EXT_LATEST_URL;
}

bool afe_extensions_root(char *out, size_t cap) {
    const char *env = getenv("AFE_EXTENSIONS_DIR");
    if (env && *env) return snprintf(out, cap, "%s", env) < (int)cap;
    afe_user_data_dir(out, cap);
    size_t n = strlen(out);
    if (!n || n + 12 >= cap) return false;
    strcpy(out + n, "/extensions");
    return true;
}

static bool ext_subdir(const char *name, char *out, size_t cap) {
    char root[AFE_PATH_MAX];
    if (!afe_extensions_root(root, sizeof root)) return false;
    return snprintf(out, cap, "%s/%s", root, name) < (int)cap;
}

bool afe_ext_theme_dir(char *out, size_t cap) { return ext_subdir("theme", out, cap); }
bool afe_ext_skills_dir(char *out, size_t cap) { return ext_subdir("skills", out, cap); }

bool afe_ext_ensure_dir(const char *path) {
    if (!path || !*path) return false;
    char buf[AFE_PATH_MAX];
    if (snprintf(buf, sizeof buf, "%s", path) >= (int)sizeof buf) return false;
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        (void)mkdir(buf, 0755);
        *p = '/';
    }
    (void)mkdir(buf, 0755);
    struct stat st;
    return stat(buf, &st) == 0 && S_ISDIR(st.st_mode);
}

bool afe_ext_valid_id(const char *id, size_t max) {
    if (!id || !*id || id[0] == '.' || strlen(id) >= max) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++)
        if (*p <= ' ' || *p == 127 || *p == '/' || *p == '\\' || *p == '=') return false;
    return true;
}

bool afe_ext_sanitize_native_id(const char *id, char *out, size_t cap) {
    if (!id || !out || cap < 2) return false;
    if (snprintf(out, cap, "%s", id) >= (int)cap) return false;
    char *start = out;
    while (*start && (unsigned char)*start <= ' ') start++;
    if (start != out) memmove(out, start, strlen(start) + 1);
    size_t n = strlen(out);
    while (n && (unsigned char)out[n - 1] <= ' ') out[--n] = 0;
    for (char *p = out; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 127 || *p == '/' || *p == '\\' || *p == '=') *p = '-';
    return afe_ext_valid_id(out, cap);
}

bool afe_ext_open_dir(const char *path, int *fd) {
    if (fd) *fd = -1;
    if (!path || !*path) return false;
    char resolved[AFE_PATH_MAX];
    if (!realpath(path, resolved)) return false;
    int open_fd = open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (open_fd < 0) return false;
    if (fd) *fd = open_fd;
    else close(open_fd);
    return true;
}

bool afe_ext_read_at(int dirfd, const char *name, char *out, size_t cap, size_t *len, size_t max_size) {
    if (len) *len = 0;
    if (dirfd < 0 || !name || !*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return false;
    if (!out || cap < 2) return false;
    /* O_NONBLOCK 只影响 FIFO 等特殊文件：打开后 fstat 确认是普通文件才读，
     * 避免超限目录里的 FIFO 把扫描卡住。 */
    int fd = openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size > (uint64_t)max_size) {
        close(fd);
        return false;
    }
    size_t want = (size_t)st.st_size;
    if (want > cap - 1) want = cap - 1;
    size_t used = 0;
    while (used < want) {
        ssize_t n = read(fd, out + used, want - used);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) break;
        used += (size_t)n;
    }
    close(fd);
    out[used] = 0;
    if (len) *len = used;
    return true;
}

/* ------------------------------------------------------------------ */
/* Release 更新：找资产 → 下载到临时文件 → 安全解压 → 原子替换            */
/* ------------------------------------------------------------------ */

struct afe_ext_update {
    afe_ext_update_state state;
    bool theme;
    bool released;
    bool phase_install;
    bool verified;
    bool had_old;
    bool meta_failed;
    afe_job *job;
    afe_app *app;
    double started_at;
    char error[256];
    char request[512];
    int status;
    char current[96];
    char target[96];
    char source[256];
    char asset[160];
    char asset_url[1024];
    char sha256[65];
    char digest_url[1024];
    char backup[AFE_PATH_MAX * 2];
    char backup_plan[AFE_PATH_MAX * 2];
};

bool afe_ext_update_is_theme(afe_ext_update *update) { return update && update->theme; }
bool afe_ext_update_running(afe_ext_update *update) { return update && update->state == AFE_EXT_UPDATE_RUNNING; }
bool afe_ext_update_awaiting_confirm(afe_ext_update *update) {
    return update && update->state == AFE_EXT_UPDATE_CONFIRM;
}
double afe_ext_update_started_at(afe_ext_update *update) { return update ? update->started_at : 0; }
afe_ext_update_state afe_ext_update_state_of(const afe_ext_update *update) {
    return update ? update->state : AFE_EXT_UPDATE_IDLE;
}
const char *afe_ext_update_error(afe_ext_update *update) {
    return update && update->state == AFE_EXT_UPDATE_FAILED ? update->error : "";
}
const char *afe_ext_update_current_version(afe_ext_update *update) {
    return update ? update->current : "";
}
const char *afe_ext_update_target_version(afe_ext_update *update) {
    return update ? update->target : "";
}
const char *afe_ext_update_source(afe_ext_update *update) {
    return update ? update->source : "";
}
const char *afe_ext_update_asset(afe_ext_update *update) {
    return update ? update->asset : "";
}
const char *afe_ext_update_sha256(afe_ext_update *update) {
    return update ? update->sha256 : "";
}
const char *afe_ext_update_backup(afe_ext_update *update) {
    return update ? update->backup : "";
}
bool afe_ext_update_verified(afe_ext_update *update) {
    return update && update->verified;
}

static void ext_set_error(char *error, size_t cap, const char *fmt, ...) {
    if (!error || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(error, cap, fmt, ap);
    va_end(ap);
}

static bool ext_hex_sha256(const char *text, size_t len, char out[65]) {
    if (len == 71 && !strncmp(text, "sha256:", 7)) {
        text += 7;
        len = 64;
    }
    if (len < 64) return false;
    for (size_t i = 0; i < 64; i++) {
        char c = text[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
        out[i] = (char)(c >= 'A' && c <= 'F' ? c - 'A' + 'a' : c);
    }
    out[64] = 0;
    return true;
}

static bool ext_url_ok(const char *url, size_t len) {
    return url && len > 8 && len < 1024 && !memchr(url, 0, len) &&
           (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7));
}

static bool ext_copy_json_str(yyjson_val *value, char *out, size_t cap) {
    if (!yyjson_is_str(value)) return false;
    size_t len = yyjson_get_len(value);
    const char *text = yyjson_get_str(value);
    if (!text || len >= cap || memchr(text, 0, len)) return false;
    memcpy(out, text, len);
    out[len] = 0;
    return true;
}

/* 只接受与 Release 标签完全匹配的那一个资产；同时找出 GitHub 的 digest 或同名 .sha256。 */
static bool ext_update_metadata(const char *body, size_t len, bool theme, struct afe_ext_update *r,
                                char *error, size_t error_cap) {
    const char *prefix = theme ? "FileExplorer-theme-" : "FileExplorer-skills-";
    char want[160];
    yyjson_doc *doc = yyjson_read(body, len, 0);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    bool ok = false;
    int matches = 0;
    if (!doc || !yyjson_is_obj(root)) {
        ext_set_error(error, error_cap, "Release 信息格式有误");
        goto done;
    }
    char tag[96];
    if (!ext_copy_json_str(yyjson_obj_get(root, "tag_name"), tag, sizeof tag) ||
        tag[0] != 'v' || strlen(tag) < 2 || strchr(tag, '/') || strchr(tag, '\\')) {
        ext_set_error(error, error_cap, "Release 缺少有效的版本号");
        goto done;
    }
    snprintf(r->target, sizeof r->target, "%s", tag);
    if (!ext_copy_json_str(yyjson_obj_get(root, "html_url"), r->source, sizeof r->source))
        snprintf(r->source, sizeof r->source, "github.com/weibaohui/ai-file-explorer");
    if (snprintf(want, sizeof want, "%s%s.zip", prefix, tag) >= (int)sizeof want) {
        ext_set_error(error, error_cap, "Release 资产名太长");
        goto done;
    }
    yyjson_val *assets = yyjson_obj_get(root, "assets");
    char sidecar[192] = "";
    if (yyjson_is_arr(assets)) {
        yyjson_val *item;
        yyjson_arr_iter iter;
        yyjson_arr_iter_init(assets, &iter);
        while ((item = yyjson_arr_iter_next(&iter))) {
            char name[256], href[1024], digest[96];
            if (!ext_copy_json_str(yyjson_obj_get(item, "name"), name, sizeof name) ||
                !ext_copy_json_str(yyjson_obj_get(item, "browser_download_url"), href, sizeof href))
                continue;
            if (!ext_url_ok(href, strlen(href))) continue;
            if (!strcmp(name, want)) {
                matches++;
                snprintf(r->asset, sizeof r->asset, "%s", name);
                snprintf(r->asset_url, sizeof r->asset_url, "%s", href);
                if (ext_copy_json_str(yyjson_obj_get(item, "digest"), digest, sizeof digest) &&
                    !ext_hex_sha256(digest, strlen(digest), r->sha256)) {
                    r->sha256[0] = 0;
                }
            } else if ((size_t)snprintf(sidecar, sizeof sidecar, "%s.sha256", want) < sizeof sidecar &&
                       !strcmp(name, sidecar)) {
                snprintf(r->digest_url, sizeof r->digest_url, "%s", href);
            }
        }
    }
    if (matches > 1) {
        ext_set_error(error, error_cap, "Release 里有多个%s资产", theme ? "主题" : "技能");
        goto done;
    }
    if (matches == 0) {
        ext_set_error(error, error_cap, "Release 里没有%s %s 的资产", theme ? "主题" : "技能", tag);
        goto done;
    }
    r->verified = r->sha256[0] || r->digest_url[0];
    ok = true;
done:
    if (doc) yyjson_doc_free(doc);
    return ok;
}

/* 校验压缩包里的路径：不许绝对路径、反斜杠、空段、. 和 ..；顶层必须是 first。
 * 通过时 out 是去掉顶层目录以后的部分（顶层目录本身返回空串）。 */
static bool archive_entry_relative(const char *raw, size_t len, const char *first,
                                   char *out, size_t cap) {
    if (!raw || !len || raw[0] == '/' || len >= AFE_PATH_MAX || !cap) return false;
    if (memchr(raw, 0, len)) return false;
    char tmp[AFE_PATH_MAX];
    memcpy(tmp, raw, len);
    tmp[len] = 0;
    if (tmp[len - 1] == '/') tmp[--len] = 0;
    if (!len) return false;
    size_t first_len = strlen(first);
    size_t start = 0;
    bool top = true;
    for (size_t i = 0; i <= len; i++) {
        if (i != len && tmp[i] != '/') {
            if (tmp[i] == '\\') return false;
            continue;
        }
        size_t seg = i - start;
        if (!seg || (seg == 1 && tmp[start] == '.') ||
            (seg == 2 && tmp[start] == '.' && tmp[start + 1] == '.')) return false;
        if (top) {
            if (seg != first_len || memcmp(tmp + start, first, seg) != 0) return false;
            top = false;
        }
        start = i + 1;
    }
    if (len == first_len) { out[0] = 0; return true; }
    const char *rest = tmp + first_len + 1;
    if (snprintf(out, cap, "%s", rest) >= (int)cap) return false;
    return true;
}

static bool remove_tree(const char *root) {
    struct stat st;
    if (lstat(root, &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return unlink(root) == 0;
    /* 待删目录可能是只读的；先补齐 owner rwx，才能进入并删除其中的子项。 */
    if ((st.st_mode & 0700) != 0700 && chmod(root, (st.st_mode & 07777) | 0700) != 0) return false;
    DIR *dp = opendir(root);
    if (!dp) return false;
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char path[AFE_PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", root, de->d_name) >= (int)sizeof path) { ok = false; break; }
        struct stat child;
        if (lstat(path, &child) != 0) { ok = false; break; }
        if (S_ISDIR(child.st_mode)) ok = remove_tree(path);
        else ok = unlink(path) == 0;
        if (!ok) break;
    }
    closedir(dp);
    return ok && rmdir(root) == 0;
}

static void remove_tmp_dir(const char *path) {
    if (path && *path) remove_tree(path);
}

typedef struct {
    unsigned char *in;
    unsigned char *out;
    z_stream stream;
    bool inflating;
    uint32_t expected_crc;
    uint32_t crc;
    uint64_t produced;
} ext_zip_entry;

static void zip_entry_free(ext_zip_entry *e) {
    if (e->inflating) {
        inflateEnd(&e->stream);
        e->inflating = false;
    }
    free(e->in);
    free(e->out);
    memset(e, 0, sizeof *e);
}

static bool zip_read_at(FILE *fp, long offset, void *buf, size_t n) {
    if (offset < 0 || fseek(fp, offset, SEEK_SET) != 0 || fread(buf, 1, n, fp) != n) return false;
    return true;
}

static uint16_t zip_u16(const unsigned char *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t zip_u32(const unsigned char *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                                                      ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t zip_u64(const unsigned char *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }

static bool zip_find_eocd(FILE *fp, long *eocd, uint16_t *entries) {
    static unsigned char tail[65557];
    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    if (size < 22) return false;
    size_t n = (size_t)(size < (long)sizeof tail ? size : (long)sizeof tail);
    if (!zip_read_at(fp, size - (long)n, tail, n)) return false;
    for (size_t i = n - 22 + 1; i-- > 0;) {
        if (memcmp(tail + i, "PK\005\006", 4) == 0) {
            size_t need = i + 22;
            if (need <= n) {
                *eocd = size - (long)n + (long)i;
                *entries = zip_u16(tail + i + 10);
                return true;
            }
        }
    }
    return false;
}

static void zip_apply_zip64(const unsigned char *extra, size_t extra_len,
                            uint64_t *uncompressed, uint64_t *compressed, uint64_t *offset) {
    size_t p = 0;
    while (p + 4 <= extra_len) {
        uint16_t id = zip_u16(extra + p), size = zip_u16(extra + p + 2);
        size_t body = p + 4, end = body + size;
        if (end > extra_len) break;
        if (id == 0x0001) {
            size_t q = body;
            if (*uncompressed == UINT32_MAX && q + 8 <= end) { *uncompressed = zip_u64(extra + q); q += 8; }
            if (*compressed == UINT32_MAX && q + 8 <= end) { *compressed = zip_u64(extra + q); q += 8; }
            if (*offset == UINT32_MAX && q + 8 <= end) { *offset = zip_u64(extra + q); }
            break;
        }
        p = end;
    }
}

/* 在 dest 底下按 rel 逐段建目录，碰到符号链接或普通文件就当重复路径拒绝。
 * include_last 为假时只建父目录。 */
static bool archive_mkdirs(const char *dest, const char *rel, bool include_last,
                           int *dirs, char *error, size_t error_cap) {
    char path[AFE_PATH_MAX * 2];
    size_t dlen = strlen(dest), rlen = strlen(rel);
    if (snprintf(path, sizeof path, "%s/%s", dest, rel) >= (int)sizeof path) {
        ext_set_error(error, error_cap, "压缩包路径太长");
        return false;
    }
    for (size_t i = dlen + 1; i <= dlen + rlen; i++) {
        bool at_end = i == dlen + rlen;
        if (!at_end && path[i] != '/') continue;
        if (at_end && !include_last) break;
        if (!at_end) path[i] = 0;
        struct stat st;
        if (lstat(path, &st) != 0) {
            if (mkdir(path, 0755) != 0 && errno != EEXIST) {
                ext_set_error(error, error_cap, "解压失败：%s", strerror(errno));
                return false;
            }
            if (++*dirs > AFE_EXT_DIRS_MAX) {
                ext_set_error(error, error_cap, "压缩包文件夹数量超过限制");
                return false;
            }
        } else if (!S_ISDIR(st.st_mode)) {
            ext_set_error(error, error_cap, "压缩包里有重复路径");
            return false;
        }
        if (at_end) break;
        path[i] = '/';
    }
    return true;
}

static bool zip_copy_data(FILE *fp, ext_zip_entry *e, const char *dest, const char *relative,
                          uint16_t method, uint64_t compressed, uint64_t uncompressed, long data_offset,
                          const volatile int *cancel, char *error, size_t error_cap) {
    uint64_t cap = AFE_MAX(uncompressed, compressed);
    if (cap > AFE_EXT_ENTRY_MAX) { ext_set_error(error, error_cap, "压缩包内容超过限制"); return false; }
    e->in = malloc((size_t)cap + 32);
    e->out = malloc(AFE_EXT_ARCHIVE_BLOCK);
    if (!e->in || !e->out) { ext_set_error(error, error_cap, "内存不足，无法更新扩展"); return false; }
    if (!zip_read_at(fp, data_offset, e->in, (size_t)compressed)) {
        ext_set_error(error, error_cap, "压缩包读取失败"); return false;
    }
    char path[AFE_PATH_MAX * 2];
    if (snprintf(path, sizeof path, "%s/%s", dest, relative) >= (int)sizeof path) {
        ext_set_error(error, error_cap, "压缩包路径太长"); return false;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) { ext_set_error(error, error_cap, "解压失败：%s", strerror(errno)); return false; }
    bool ok = true;
    if (method == 0) {
        if (compressed != uncompressed) { ext_set_error(error, error_cap, "压缩包元数据不一致"); ok = false; }
        else {
            e->expected_crc = crc32(0, e->in, (uInt)compressed);
            size_t done = 0;
            while (ok && done < compressed) {
                size_t n = (size_t)AFE_MIN((uint64_t)AFE_EXT_ARCHIVE_BLOCK, compressed - done);
                ssize_t w = write(fd, e->in + done, n);
                if (w < 0) {
                    if (errno == EINTR) continue;
                    ext_set_error(error, error_cap, "解压失败：写入出错");
                    ok = false;
                    break;
                }
                if (w == 0) { ext_set_error(error, error_cap, "解压失败：写入出错"); ok = false; break; }
                done += (size_t)w;
            }
            e->crc = e->expected_crc;
            e->produced = compressed;
        }
    } else if (method == 8) {
        if (inflateInit2(&e->stream, -MAX_WBITS) != Z_OK) {
            ext_set_error(error, error_cap, "内存不足，无法更新扩展"); ok = false;
        } else {
            e->inflating = true;
            e->stream.next_in = e->in;
            e->stream.avail_in = (uInt)compressed;
            e->expected_crc = crc32(0, Z_NULL, 0);
            while (ok) {
                if (cancel && __atomic_load_n(cancel, __ATOMIC_RELAXED)) {
                    ext_set_error(error, error_cap, "更新已取消"); ok = false; break;
                }
                e->stream.next_out = e->out;
                e->stream.avail_out = AFE_EXT_ARCHIVE_BLOCK;
                uInt before_in = e->stream.avail_in;
                int rc = inflate(&e->stream, Z_NO_FLUSH);
                size_t n = AFE_EXT_ARCHIVE_BLOCK - e->stream.avail_out;
                if (n) {
                    e->expected_crc = crc32(e->expected_crc, e->out, (uInt)n);
                    e->produced += n;
                    if (e->produced > uncompressed || e->produced > AFE_EXT_ENTRY_MAX) {
                        ext_set_error(error, error_cap, "压缩包内容超过限制"); ok = false; break;
                    }
                    size_t done = 0;
                    while (done < n) {
                        ssize_t w = write(fd, e->out + done, n - done);
                        if (w < 0 && errno == EINTR) continue;
                        if (w <= 0) { ext_set_error(error, error_cap, "解压失败：写入出错"); ok = false; break; }
                        done += (size_t)w;
                    }
                }
                if (!ok) break;
                if (rc == Z_STREAM_END) break;
                if (rc != Z_OK || (n == 0 && e->stream.avail_in == before_in)) {
                    ext_set_error(error, error_cap, "压缩包数据损坏"); ok = false; break;
                }
            }
            e->crc = e->expected_crc;
        }
    } else { ext_set_error(error, error_cap, "压缩包压缩方式不支持"); ok = false; }
    if (close(fd) != 0 && ok) { ext_set_error(error, error_cap, "解压失败：写入出错"); ok = false; }
    if (ok && (e->produced != uncompressed || e->crc != e->expected_crc)) {
        ext_set_error(error, error_cap, "压缩包校验失败"); ok = false;
    }
    if (!ok) unlink(path);
    return ok;
}

static bool archive_safe_extract(const char *zip, const char *first, const char *dest,
                                 const volatile int *cancel, char *error, size_t error_cap) {
    FILE *fp = fopen(zip, "rb");
    long eocd = -1;
    uint16_t entries = 0;
    bool ok = false;
    int files = 0, dirs = 0;
    uint64_t total = 0;
    ext_zip_entry entry = { 0 };
    if (!fp) { ext_set_error(error, error_cap, "无法读取下载内容：%s", strerror(errno)); goto done; }
    if (!zip_find_eocd(fp, &eocd, &entries) || !entries || entries > AFE_EXT_FILES_MAX + AFE_EXT_DIRS_MAX) {
        ext_set_error(error, error_cap, "下载内容不是有效的 zip 或项目太多"); goto done;
    }
    long cd_offset = -1;
    uint64_t cd_size = 0;
    {
        unsigned char fixed[22];
        if (!zip_read_at(fp, eocd, fixed, sizeof fixed)) { ext_set_error(error, error_cap, "压缩包读取失败"); goto done; }
        cd_offset = (long)zip_u32(fixed + 16);
        cd_size = zip_u32(fixed + 12);
        uint16_t disk = zip_u16(fixed + 4), cd_disk = zip_u16(fixed + 6), on_disk = zip_u16(fixed + 8);
        if (disk != 0 || cd_disk != 0 || on_disk != entries) {
            ext_set_error(error, error_cap, "不支持分卷压缩包"); goto done;
        }
        if (cd_offset < 0 || cd_offset > eocd || cd_size > (uint64_t)(eocd - cd_offset) ||
            (uint64_t)entries * 46u > cd_size ||
            cd_size > (uint64_t)AFE_EXT_FILES_MAX * 512u + 1024u) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
    }
    long cd_end = cd_offset + (long)cd_size;
    long pos = cd_offset;
    for (uint16_t i = 0; i < entries; i++) {
        unsigned char header[46], name[1024], extra[256], comment[256];
        if (pos < cd_offset || (uint64_t)pos + 46u > (uint64_t)cd_end ||
            !zip_read_at(fp, pos, header, sizeof header) || memcmp(header, "PK\001\002", 4) != 0) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        uint16_t made_by = zip_u16(header + 4);
        uint16_t method = zip_u16(header + 10);
        uint64_t compressed = zip_u32(header + 20), uncompressed = zip_u32(header + 24);
        uint16_t name_len = zip_u16(header + 28), extra_len = zip_u16(header + 30), comment_len = zip_u16(header + 32);
        uint64_t local_offset = zip_u32(header + 42);
        uint32_t ext_attr = zip_u32(header + 38);
        if (name_len > sizeof name || extra_len > sizeof extra || comment_len > sizeof comment ||
            (uint64_t)pos + 46u + name_len + extra_len + comment_len > (uint64_t)cd_end) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        if (!zip_read_at(fp, pos + 46, name, name_len) ||
            !zip_read_at(fp, pos + 46 + name_len, extra, extra_len) ||
            !zip_read_at(fp, pos + 46 + name_len + extra_len, comment, comment_len)) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        pos += 46 + name_len + extra_len + comment_len;
        zip_apply_zip64(extra, extra_len, &uncompressed, &compressed, &local_offset);
        bool raw_dir = name_len && name[name_len - 1] == '/';
        if ((made_by >> 8) == 3) {
            uint32_t type = (ext_attr >> 16) & 0170000u;
            if (type == 0120000u) { ext_set_error(error, error_cap, "压缩包里有符号链接"); goto done; }
            if (type != 0 && type != 0100000u && type != 0040000u) {
                ext_set_error(error, error_cap, "压缩包里有特殊文件"); goto done;
            }
            if ((type == 0040000u && !raw_dir) || (type == 0100000u && raw_dir)) {
                ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
            }
        }
        char relative[AFE_PATH_MAX];
        if (!archive_entry_relative((const char *)name, name_len, first, relative, sizeof relative) ||
            (!raw_dir && !relative[0])) {
            ext_set_error(error, error_cap, "压缩包路径不合法或顶层不是 %s", first); goto done;
        }
        if (raw_dir) {
            if (relative[0] && !archive_mkdirs(dest, relative, true, &dirs, error, error_cap)) goto done;
            continue;
        }
        if (uncompressed > AFE_EXT_ENTRY_MAX || total + uncompressed > AFE_EXT_TOTAL_MAX) {
            ext_set_error(error, error_cap, "压缩包内容超过限制"); goto done;
        }
        if (compressed > AFE_EXT_ENTRY_MAX) { ext_set_error(error, error_cap, "压缩包内容超过限制"); goto done; }
        unsigned char local[30], local_extra[256], local_name[1024];
        if (local_offset > (uint64_t)eocd || (uint64_t)eocd - local_offset < 30u ||
            !zip_read_at(fp, (long)local_offset, local, sizeof local) ||
            memcmp(local, "PK\003\004", 4) != 0) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        uint16_t local_name_len = zip_u16(local + 26), local_method = zip_u16(local + 8);
        uint16_t local_extra_len = zip_u16(local + 28);
        if (local_method != method || local_name_len != name_len || local_extra_len > sizeof local_extra ||
            (uint64_t)eocd - local_offset < (uint64_t)30 + local_name_len + local_extra_len) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        if (!zip_read_at(fp, local_offset + 30, local_name, local_name_len) ||
            memcmp(local_name, name, name_len) != 0 ||
            !zip_read_at(fp, local_offset + 30 + local_name_len, local_extra, local_extra_len)) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        uint64_t data_offset = local_offset + 30u + local_name_len + local_extra_len;
        if (data_offset > (uint64_t)eocd || compressed > (uint64_t)eocd - data_offset) {
            ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done;
        }
        uint32_t cd_crc = zip_u32(header + 16);
        if (!archive_mkdirs(dest, relative, false, &dirs, error, error_cap)) goto done;
        {
            char full[AFE_PATH_MAX * 2];
            struct stat existing;
            if (snprintf(full, sizeof full, "%s/%s", dest, relative) >= (int)sizeof full) {
                ext_set_error(error, error_cap, "压缩包路径太长"); goto done;
            }
            if (lstat(full, &existing) == 0) {
                ext_set_error(error, error_cap, "压缩包里有重复路径"); goto done;
            }
        }
        zip_entry_free(&entry);
        if (!zip_copy_data(fp, &entry, dest, relative, method, compressed, uncompressed,
                           (long)data_offset, cancel, error, error_cap)) goto done;
        if (entry.crc != cd_crc || entry.produced != uncompressed) {
            ext_set_error(error, error_cap, "压缩包校验失败"); goto done;
        }
        files++; total += uncompressed;
        if (files > AFE_EXT_FILES_MAX) { ext_set_error(error, error_cap, "压缩包文件数量超过限制"); goto done; }
        if (cancel && __atomic_load_n(cancel, __ATOMIC_RELAXED)) { ext_set_error(error, error_cap, "更新已取消"); goto done; }
    }
    if (pos != cd_end) { ext_set_error(error, error_cap, "压缩包元数据不合法"); goto done; }
    ok = files > 0;
    if (!ok) ext_set_error(error, error_cap, "压缩包里没有文件");
done:
    zip_entry_free(&entry);
    if (fp) fclose(fp);
    return ok;
}

static bool ext_paths_for(bool theme, char *root, size_t root_cap, char *dir, size_t dir_cap) {
    if (!afe_extensions_root(root, root_cap)) return false;
    return snprintf(dir, dir_cap, "%s/%s", root, theme ? "theme" : "skills") < (int)dir_cap;
}

static bool ext_meta_path(bool theme, char *out, size_t cap) {
    char root[AFE_PATH_MAX];
    if (!afe_extensions_root(root, sizeof root)) return false;
    return snprintf(out, cap, "%s/.%s.meta.json", root, theme ? "theme" : "skills") < (int)cap;
}

static void ext_meta_read_version(bool theme, char *out, size_t cap) {
    if (out && cap) out[0] = 0;
    char path[AFE_PATH_MAX];
    if (!ext_meta_path(theme, path, sizeof path)) return;
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    char body[8192];
    size_t n = fread(body, 1, sizeof body, fp);
    bool ok = !ferror(fp);
    fclose(fp);
    if (!ok) return;
    yyjson_doc *doc = yyjson_read(body, n, 0);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    if (doc && yyjson_is_obj(root))
        (void)ext_copy_json_str(yyjson_obj_get(root, "version"), out, cap);
    if (doc) yyjson_doc_free(doc);
}

static bool ext_meta_write(bool theme, const struct afe_ext_update *r) {
    char path[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    if (!ext_meta_path(theme, path, sizeof path) ||
        snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp)
        return false;
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *obj = doc ? yyjson_mut_obj(doc) : NULL;
    char *json = NULL;
    if (doc && obj) {
        yyjson_mut_doc_set_root(doc, obj);
        yyjson_mut_obj_add_str(doc, obj, "version", r->target);
        yyjson_mut_obj_add_str(doc, obj, "source", r->source);
        yyjson_mut_obj_add_str(doc, obj, "asset", r->asset);
        yyjson_mut_obj_add_str(doc, obj, "sha256", r->sha256);
        json = yyjson_mut_write(doc, 0, NULL);
    }
    if (doc) yyjson_mut_doc_free(doc);
    if (!json) return false;
    FILE *fp = fopen(tmp, "wb");
    bool ok = false;
    if (fp) {
        ok = fputs(json, fp) >= 0 && !ferror(fp);
        if (fclose(fp) != 0) ok = false;
    }
    free(json);
    if (!ok) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

static bool ext_sha256_file(const char *path, char out[65]) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned char buf[64 * 1024];
    bool ok = true;
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (n == 0) break;
        CC_SHA256_Update(&ctx, buf, (CC_LONG)n);
    }
    close(fd);
    if (!ok) return false;
    unsigned char md[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(md, &ctx);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) snprintf(out + i * 2, 3, "%02x", md[i]);
    out[64] = 0;
    return true;
}

/* 自测注入：模拟 macOS 15 的规则——同父目录重命名目录也要求源目录自身可写。 */
static bool ext_selftest_dir_rename_denied(const char *from) {
    const char *strict = getenv("AFE_TEST_EXT_STRICT_DIR_RENAME");
    if (!strict || !*strict) return false;
    struct stat st;
    if (lstat(from, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    if (st.st_mode & S_IWUSR) return false;
    errno = EACCES;
    return true;
}

static int ext_rename(const char *from, const char *to) {
    const char *fail = getenv("AFE_TEST_EXT_FAIL_RENAME");
    if (fail && *fail && strstr(from, fail)) {
        errno = EACCES;
        return -1;
    }
    if (ext_selftest_dir_rename_denied(from)) return -1;
    return rename(from, to);
}

static int ext_rename_excl(const char *from, const char *to) {
    if (ext_selftest_dir_rename_denied(from)) return -1;
#if defined(__APPLE__)
    return renamex_np(from, to, RENAME_EXCL);
#elif defined(__linux__) && defined(SYS_renameat2)
    return (int)syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE);
#else
    (void)from;
    (void)to;
    errno = ENOSYS;
    return -1;
#endif
}

static void ext_backup_path(const char *want, char *out, size_t cap) {
    snprintf(out, cap, "%s", want);
    struct stat st;
    if (lstat(out, &st) != 0) return;
    for (int i = 1; i < 1000; i++) {
        if (snprintf(out, cap, "%s-%d", want, i) >= (int)cap) break;
        if (lstat(out, &st) != 0) return;
    }
    snprintf(out, cap, "%s", want);
}

static bool ext_copy_tree(const char *src, const char *dst, int depth);

static struct dirent *ext_selftest_readdir(DIR *dp, const char *src) {
    const char *fail = getenv("AFE_TEST_EXT_READDIR_FAIL");
    if (fail && *fail && strstr(src, fail)) {
        errno = EIO;
        return NULL;
    }
    return readdir(dp);
}

static bool ext_copy_dir_children(const char *src, const char *dst, int depth) {
    DIR *dp = opendir(src);
    if (!dp) return false;
    bool ok = true;
    for (;;) {
        errno = 0;
        struct dirent *de = ext_selftest_readdir(dp, src);
        if (!de) {
            if (errno != 0) ok = false;
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char from[AFE_PATH_MAX * 2], to[AFE_PATH_MAX * 2];
        if (snprintf(from, sizeof from, "%s/%s", src, de->d_name) >= (int)sizeof from ||
            snprintf(to, sizeof to, "%s/%s", dst, de->d_name) >= (int)sizeof to ||
            !ext_copy_tree(from, to, depth + 1)) {
            ok = false;
            break;
        }
    }
    closedir(dp);
    return ok;
}

/* 回滚改名失败时的兜底：把旧目录按原样复制回原位，至少让扩展还能用。 */
static bool ext_copy_tree(const char *src, const char *dst, int depth) {
    if (depth > 64) return false;
    struct stat st;
    if (lstat(src, &st) != 0) return false;
    if (S_ISLNK(st.st_mode)) {
        char target[AFE_PATH_MAX];
        ssize_t n = readlink(src, target, sizeof target - 1);
        if (n < 0 || n >= (ssize_t)sizeof target) return false;
        target[n] = 0;
        return symlink(target, dst) == 0;
    }
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(dst, 0700) != 0) return false;
        if (!ext_copy_dir_children(src, dst, depth)) return false;
        return chmod(dst, st.st_mode & 07777) == 0;
    }
    if (!S_ISREG(st.st_mode)) return false;
    int in = open(src, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) return false;
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 0777);
    if (out < 0) {
        close(in);
        return false;
    }
    char buf[64 * 1024];
    bool ok = true;
    for (;;) {
        ssize_t n = read(in, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        if (n == 0) break;
        size_t done = 0;
        while (done < (size_t)n) {
            ssize_t w = write(out, buf + done, (size_t)n - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) {
                ok = false;
                break;
            }
            done += (size_t)w;
        }
        if (!ok) break;
    }
    if (close(out) != 0) ok = false;
    close(in);
    return ok;
}

typedef enum {
    EXT_RESTORE_FAILED = 0,
    EXT_RESTORE_OK,
    EXT_RESTORE_PERM_FAILED,
} ext_restore_result;

/* 回滚复制：先独占创建本次自己的临时目录，复制完整后再排他放回目标位置。
 * 失败只清理本次创建的临时目录，不删除预先存在的同名路径，也不覆盖并发出现的目录。 */
static ext_restore_result ext_restore_copy(const char *backup, const char *dir, int *perm_error) {
    if (perm_error) *perm_error = 0;
    struct stat st;
    if (lstat(backup, &st) != 0 || !S_ISDIR(st.st_mode)) return EXT_RESTORE_FAILED;
    char restore[AFE_PATH_MAX * 2 + 64];
    int rn = snprintf(restore, sizeof restore, "%s.restore-%ld-XXXXXX", backup, (long)getpid());
    if (rn <= 0 || rn >= (int)sizeof restore) return EXT_RESTORE_FAILED;
    if (!mkdtemp(restore)) return EXT_RESTORE_FAILED;
    bool ok = ext_copy_dir_children(backup, restore, 0);
    int fd = -1;
    if (ok) {
        fd = open(restore, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) ok = false;
    }
    if (ok && ext_rename_excl(restore, dir) != 0) ok = false;
    if (!ok) {
        /* 清理前确保本次临时目录的 owner 读写执行权限，避免只读目录删不干净。 */
        if (fd >= 0) {
            (void)fchmod(fd, 0700);
            close(fd);
        } else {
            (void)chmod(restore, 0700);
        }
        remove_tmp_dir(restore);
        return EXT_RESTORE_FAILED;
    }
    /* 排他落位时保持 mkdtemp 的 0700，macOS 15 重命名只读源目录会 EACCES；
     * 落位后通过已打开的目录 fd 恢复备份原权限，不跟随路径竞态。 */
    ext_restore_result result = EXT_RESTORE_OK;
    int saved_perm_error = 0;
    const char *fail_perm = getenv("AFE_TEST_EXT_FAIL_RESTORE_PERM");
    if (fail_perm && *fail_perm) {
        saved_perm_error = EPERM;
        result = EXT_RESTORE_PERM_FAILED;
    } else if (fchmod(fd, st.st_mode & 07777) != 0) {
        saved_perm_error = errno;
        result = EXT_RESTORE_PERM_FAILED;
    }
    close(fd);
    if (perm_error) *perm_error = saved_perm_error;
    return result;
}

/* 自测注入：在 lstat 确认目标不存在之后、落位之前，模拟外部进程创建目标目录。 */
static void ext_selftest_restore_race(const char *dir) {
    const char *want = getenv("AFE_TEST_EXT_RESTORE_RACE");
    if (!want || strcmp(want, "dir")) return;
    (void)mkdir(dir, 0755);
}

/* 自测注入：给刚留下的备份目录改权限，用来复现只读备份根的恢复路径。 */
static void ext_selftest_backup_mode(const char *backup) {
    const char *mode = getenv("AFE_TEST_EXT_BACKUP_MODE");
    if (!mode || !*mode) return;
    char *end = NULL;
    long value = strtol(mode, &end, 8);
    if (end && end != mode && *end == 0 && value >= 0 && value <= 07777)
        (void)chmod(backup, (mode_t)value);
}

static void ext_prune_backups(const char *root, const char *name, const char *keep) {
    DIR *dp = opendir(root);
    if (!dp) return;
    char prefix[64];
    snprintf(prefix, sizeof prefix, ".%s.old-", name);
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strncmp(de->d_name, prefix, strlen(prefix)) != 0) continue;
        char path[AFE_PATH_MAX * 2];
        if (snprintf(path, sizeof path, "%s/%s", root, de->d_name) >= (int)sizeof path) continue;
        if (keep && !strcmp(path, keep)) continue;
        remove_tmp_dir(path);
    }
    closedir(dp);
}

static bool ext_install_zip(const char *zip, bool theme, const char *backup_path,
                            const volatile int *cancel, char *backup, size_t backup_cap,
                            char *error, size_t error_cap) {
    if (error && error_cap) error[0] = 0;
    if (backup && backup_cap) backup[0] = 0;
    if (!zip || !*zip) { ext_set_error(error, error_cap, "下载内容为空"); return false; }
    char root[AFE_PATH_MAX], dir[AFE_PATH_MAX], target[AFE_PATH_MAX * 2], backup_buf[AFE_PATH_MAX * 2];
    if (!ext_paths_for(theme, root, sizeof root, dir, sizeof dir)) {
        ext_set_error(error, error_cap, "扩展目录路径无效");
        return false;
    }
    if (!afe_ext_ensure_dir(root)) {
        ext_set_error(error, error_cap, "无法创建扩展目录：%s", strerror(errno));
        return false;
    }
    struct stat link_st;
    if (lstat(dir, &link_st) == 0 && S_ISLNK(link_st.st_mode)) {
        ext_set_error(error, error_cap, "扩展目录是符号链接，无法自动更新");
        return false;
    }
    const char *name = theme ? "theme" : "skills";
    char stamp[48];
    struct timeval now;
    gettimeofday(&now, NULL);
    snprintf(stamp, sizeof stamp, "%lld-%ld", (long long)now.tv_sec, (long)getpid());
    if (snprintf(target, sizeof target, "%s/.%s.new-%s", root, name, stamp) >= (int)sizeof target ||
        snprintf(backup_buf, sizeof backup_buf, "%s/.%s.old-%s", root, name, stamp) >= (int)sizeof backup_buf) {
        ext_set_error(error, error_cap, "扩展目录路径太长");
        return false;
    }
    const char *test_backup = getenv("AFE_TEST_EXT_BACKUP");
    if (test_backup && *test_backup)
        snprintf(backup_buf, sizeof backup_buf, "%s", test_backup);
    else if (backup_path && *backup_path)
        snprintf(backup_buf, sizeof backup_buf, "%s", backup_path);
    char wanted_backup[AFE_PATH_MAX * 2];
    snprintf(wanted_backup, sizeof wanted_backup, "%s", backup_buf);
    ext_backup_path(wanted_backup, backup_buf, sizeof backup_buf);
    remove_tmp_dir(target);
    if (mkdir(target, 0755) != 0) {
        ext_set_error(error, error_cap, "无法创建临时目录：%s", strerror(errno));
        return false;
    }
    bool ok = false;
    if (!archive_safe_extract(zip, name, target, cancel, error, error_cap)) goto cleanup;
    struct stat st;
    bool had_old = lstat(dir, &st) == 0;
    if (had_old) {
        bool swapped = false;
        if (!getenv("AFE_TEST_EXT_NO_SWAP")) {
#if defined(__APPLE__)
            if (renamex_np(target, dir, RENAME_SWAP) == 0) {
                swapped = true;
                /* target 现在装着旧目录；没能挪成备份也仍然可用，路径照实报出来。 */
                if (ext_rename(target, backup_buf) != 0) snprintf(backup_buf, sizeof backup_buf, "%s", target);
                ext_selftest_backup_mode(backup_buf);
            } else if (errno != ENOTSUP && errno != EINVAL && errno != EXDEV) {
                ext_set_error(error, error_cap, "替换扩展目录失败：%s", strerror(errno));
                goto cleanup;
            }
#endif
        }
        if (!swapped) {
            if (ext_rename(dir, backup_buf) != 0) {
                ext_set_error(error, error_cap, "替换扩展目录失败：%s", strerror(errno));
                goto cleanup;
            }
            ext_selftest_backup_mode(backup_buf);
            if (ext_rename(target, dir) != 0) {
                int saved = errno;
                bool restored = false, copied = false;
                ext_restore_result copy_result = EXT_RESTORE_FAILED;
                int perm_error = 0;
                if (!getenv("AFE_TEST_EXT_FAIL_ROLLBACK") && ext_rename(backup_buf, dir) == 0) {
                    restored = true;
                } else if (lstat(dir, &st) != 0) {
                    ext_selftest_restore_race(dir);
                    copy_result = ext_restore_copy(backup_buf, dir, &perm_error);
                    if (copy_result != EXT_RESTORE_FAILED) {
                        restored = true;
                        copied = true;
                    }
                }
                if (!restored) {
                    if (backup && backup_cap) snprintf(backup, backup_cap, "%s", backup_buf);
                    ext_set_error(error, error_cap, "替换扩展目录失败，回滚失败：%s", strerror(saved));
                } else if (copied && copy_result == EXT_RESTORE_PERM_FAILED) {
                    if (backup && backup_cap) snprintf(backup, backup_cap, "%s", backup_buf);
                    ext_set_error(error, error_cap,
                                  "替换扩展目录失败，改名回滚失败，内容已恢复，但权限恢复失败：%s（替换错误：%s）",
                                  strerror(perm_error), strerror(saved));
                } else if (copied) {
                    if (backup && backup_cap) snprintf(backup, backup_cap, "%s", backup_buf);
                    ext_set_error(error, error_cap,
                                  "替换扩展目录失败，改名回滚失败，已从备份复制恢复旧版本：%s",
                                  strerror(saved));
                } else {
                    ext_set_error(error, error_cap, "替换扩展目录失败：%s", strerror(saved));
                }
                goto cleanup;
            }
        }
    } else if (ext_rename(target, dir) != 0) {
        ext_set_error(error, error_cap, "替换扩展目录失败：%s", strerror(errno));
        goto cleanup;
    }
    if (had_old) {
        if (backup && backup_cap) snprintf(backup, backup_cap, "%s", backup_buf);
        ext_prune_backups(root, name, backup_buf);
    }
    ok = true;
cleanup:
    if (!ok) remove_tmp_dir(target);
    return ok;
}

bool afe_ext_install_zip(const char *zip, bool theme, char *error, size_t error_cap) {
    return ext_install_zip(zip, theme, NULL, NULL, NULL, 0, error, error_cap);
}

bool afe_ext_install_zip_ex(const char *zip, bool theme, char *backup, size_t backup_cap,
                            char *error, size_t error_cap) {
    return ext_install_zip(zip, theme, NULL, NULL, backup, backup_cap, error, error_cap);
}

static bool ext_update_paths(struct afe_ext_update *r, char *root, size_t root_cap,
                             char *dir, size_t dir_cap, char *zip, size_t zip_cap) {
    if (!ext_paths_for(r->theme, root, root_cap, dir, dir_cap) || !afe_ext_ensure_dir(root)) return false;
    const char *name = r->theme ? "theme" : "skills";
    struct timeval now;
    gettimeofday(&now, NULL);
    if (snprintf(zip, zip_cap, "%s/.update-%s-%lld-%ld.zip", root, name,
                 (long long)now.tv_sec, (long)getpid()) >= (int)zip_cap)
        return false;
    r->backup[0] = 0;
    if (snprintf(r->backup_plan, sizeof r->backup_plan, "%s/.%s.old-%lld-%ld", root, name,
                 (long long)now.tv_sec, (long)getpid()) >= (int)sizeof r->backup_plan)
        return false;
    struct stat st;
    r->had_old = lstat(dir, &st) == 0;
    if (!r->had_old) r->backup_plan[0] = 0;
    return true;
}

static bool ext_update_read_digest(struct afe_ext_update *r, afe_job *j) {
    if (r->sha256[0]) return true;
    if (!r->digest_url[0]) return false;
    char body[4096];
    size_t len = 0;
    int status = 0;
    if (!afe_ext_http_latest(r->digest_url, &j->cancel, body, sizeof body, &len,
                             r->error, sizeof r->error, &status)) {
        if (!r->error[0]) ext_set_error(r->error, sizeof r->error, "下载 SHA-256 失败：HTTP %d", status);
        return false;
    }
    if (status != 200) {
        ext_set_error(r->error, sizeof r->error, "下载 SHA-256 失败：HTTP %d", status);
        return false;
    }
    if (!ext_hex_sha256(body, len, r->sha256)) {
        ext_set_error(r->error, sizeof r->error, "Release 的 SHA-256 格式有误");
        return false;
    }
    return true;
}

static bool ext_update_check_once(afe_job *j, struct afe_ext_update *r) {
    if (afe_job_cancelled(j)) { ext_set_error(r->error, sizeof r->error, "更新已取消"); return false; }
    char body[AFE_EXT_JSON_MAX + 1];
    size_t len = 0;
    r->status = 0;
    if (!afe_ext_http_latest(r->request, &j->cancel, body, sizeof body, &len,
                             r->error, sizeof r->error, &r->status)) {
        if (r->status == 404) ext_set_error(r->error, sizeof r->error, "还没有可用的扩展 Release");
        else if (r->status) ext_set_error(r->error, sizeof r->error, "查询 Release 失败：HTTP %d", r->status);
        else if (!r->error[0]) ext_set_error(r->error, sizeof r->error, "查询 Release 失败");
        return false;
    }
    if (r->status != 200) {
        ext_set_error(r->error, sizeof r->error, "查询 Release 失败：HTTP %d", r->status);
        return false;
    }
    if (!ext_update_metadata(body, len, r->theme, r, r->error, sizeof r->error)) return false;
    char root[AFE_PATH_MAX], dir[AFE_PATH_MAX], zip[AFE_PATH_MAX];
    if (!ext_update_paths(r, root, sizeof root, dir, sizeof dir, zip, sizeof zip)) {
        ext_set_error(r->error, sizeof r->error, "扩展目录路径无效");
        return false;
    }
    if (r->had_old) {
        ext_meta_read_version(r->theme, r->current, sizeof r->current);
        if (!r->current[0]) snprintf(r->current, sizeof r->current, "%s", "未记录");
    } else {
        snprintf(r->current, sizeof r->current, "%s", "未安装");
    }
    if (!ext_update_read_digest(r, j) && r->error[0]) return false;
    r->verified = r->sha256[0] != 0;
    return true;
}

static bool ext_update_install_once(afe_job *j, struct afe_ext_update *r) {
    if (afe_job_cancelled(j)) { ext_set_error(r->error, sizeof r->error, "更新已取消"); return false; }
    char root[AFE_PATH_MAX], dir[AFE_PATH_MAX], zip[AFE_PATH_MAX];
    if (!ext_paths_for(r->theme, root, sizeof root, dir, sizeof dir) || !afe_ext_ensure_dir(root) ||
        snprintf(zip, sizeof zip, "%s/.update-%s-%lld-%ld.zip", root, r->theme ? "theme" : "skills",
                 (long long)time(NULL), (long)getpid()) >= (int)sizeof zip) {
        ext_set_error(r->error, sizeof r->error, "扩展目录路径无效");
        return false;
    }
    unlink(zip);
    bool ok = false;
    if (!afe_ext_http_download(r->asset_url, &j->cancel, zip, AFE_EXT_ZIP_MAX, r->error, sizeof r->error))
        goto cleanup;
    if (afe_job_cancelled(j)) { ext_set_error(r->error, sizeof r->error, "更新已取消"); goto cleanup; }
    char got[65];
    if (!ext_sha256_file(zip, got)) {
        ext_set_error(r->error, sizeof r->error, "无法计算下载内容的 SHA-256");
        goto cleanup;
    }
    if (!r->sha256[0] || strcmp(got, r->sha256) != 0) {
        ext_set_error(r->error, sizeof r->error, "SHA-256 校验失败，未替换扩展");
        goto cleanup;
    }
    char backup[AFE_PATH_MAX * 2];
    ok = ext_install_zip(zip, r->theme, r->backup_plan, &j->cancel, backup, sizeof backup,
                         r->error, sizeof r->error);
    snprintf(r->backup, sizeof r->backup, "%s", backup);
    if (ok) {
        if (!ext_meta_write(r->theme, r)) {
            r->meta_failed = true;
            snprintf(r->current, sizeof r->current, "%s", "未记录");
        } else {
            snprintf(r->current, sizeof r->current, "%s", r->target);
        }
    }
cleanup:
    unlink(zip);
    return ok;
}

static void ext_update_work(afe_job *j) {
    struct afe_ext_update *r = j->user;
    bool ok = r->phase_install ? ext_update_install_once(j, r) : ext_update_check_once(j, r);
    if (!ok) afe_job_fail(j);
}

static void ext_update_done(afe_job *j) {
    struct afe_ext_update *r = j->user;
    r->job = NULL;
    if (r->released) {
        free(r);
        return;
    }
    afe_app *a = r->app;
    bool success = !afe_job_cancelled(j) && !afe_job_failed(j);
    if (success && !r->phase_install) {
        r->state = AFE_EXT_UPDATE_CONFIRM;
        if (a->ui) cui_request_redraw(a->ui);
        if (a->ui) cui_request_wakeup(a->ui, 0.001f);
        return;
    }
    r->state = success ? AFE_EXT_UPDATE_SUCCESS : AFE_EXT_UPDATE_FAILED;
    if (!r->error[0] && !success) snprintf(r->error, sizeof r->error, "%s", "更新已取消");
    if (success) {
        if (r->theme) afe_theme_refresh(a, true);
        else afe_skills_refresh(a, true);
        char msg[128];
        snprintf(msg, sizeof msg, "%s%s%s", r->theme ? "主题已更新" : "技能已更新",
                 r->backup[0] ? "，旧版本已备份" : "",
                 r->meta_failed ? "（版本记录未保存）" : "");
        afe_note(a, msg, CUI_TONE_SUCCESS);
    } else {
        afe_note(a, r->error[0] ? r->error : "扩展更新失败", CUI_TONE_DANGER);
    }
    if (a->ui) cui_request_redraw(a->ui);
    if (a->ui) cui_request_wakeup(a->ui, 0.001f);
}

static void ext_update_start(afe_app *a, bool theme) {
    if (!a) return;
    if (a->ext_update && afe_ext_update_running(a->ext_update)) return;
    if (a->ext_update) afe_ext_update_release(&a->ext_update);
    struct afe_ext_update *r = calloc(1, sizeof *r);
    if (!r) { afe_note(a, "内存不足，无法更新扩展", CUI_TONE_DANGER); return; }
    r->app = a;
    r->theme = theme;
    r->phase_install = false;
    r->state = AFE_EXT_UPDATE_RUNNING;
    r->started_at = afe_now_ms();
    snprintf(r->request, sizeof r->request, "%s", ext_latest_url());
    a->ext_update = r;
    r->job = afe_job_run(a, AFE_JOB_SCAN, ext_update_work, ext_update_done, r, theme ? "更新主题" : "更新技能");
    if (!r->job) {
        free(r);
        a->ext_update = NULL;
        afe_note(a, "无法启动扩展更新", CUI_TONE_DANGER);
    }
}

void afe_ext_update_theme(afe_app *a) { ext_update_start(a, true); }
void afe_ext_update_skills(afe_app *a) { ext_update_start(a, false); }
void afe_ext_update_confirm(afe_app *a) {
    if (!a || !a->ext_update || a->ext_update->state != AFE_EXT_UPDATE_CONFIRM) return;
    struct afe_ext_update *r = a->ext_update;
    if (!r->verified) {
        ext_set_error(r->error, sizeof r->error, "无法验证下载完整性，已取消更新");
        r->state = AFE_EXT_UPDATE_FAILED;
        if (a->ui) cui_request_redraw(a->ui);
        return;
    }
    r->phase_install = true;
    r->state = AFE_EXT_UPDATE_RUNNING;
    r->started_at = afe_now_ms();
    r->job = afe_job_run(a, AFE_JOB_SCAN, ext_update_work, ext_update_done, r,
                         r->theme ? "更新主题" : "更新技能");
    if (!r->job) {
        ext_set_error(r->error, sizeof r->error, "无法启动扩展更新");
        r->state = AFE_EXT_UPDATE_FAILED;
        afe_note(a, r->error, CUI_TONE_DANGER);
    }
    if (a->ui) cui_request_redraw(a->ui);
}
void afe_ext_update_cancel(afe_app *a) {
    if (!a || !a->ext_update || a->ext_update->state != AFE_EXT_UPDATE_CONFIRM) return;
    afe_ext_update_release(&a->ext_update);
    if (a->ui) cui_request_redraw(a->ui);
}
void afe_ext_update_release(afe_ext_update **update) {
    if (!update || !*update) return;
    afe_ext_update *r = *update;
    *update = NULL;
    if (r->job) {
        r->released = true;
        afe_job_detach(&r->job);
        return;
    }
    free(r);
}
