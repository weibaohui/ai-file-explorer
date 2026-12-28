#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../src/extensions.h"
#include "../src/catalog_names.h"
#include <fcntl.h>
#include "../src/jobs.h"
#include <cui/cui.h>
#include <zlib.h>

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool afe_ext_http_latest(const char *url, const volatile int *cancel, char *json, size_t cap,
                         size_t *len, char *error, size_t error_cap, int *status) {
    (void)url; (void)cancel; (void)json; (void)cap; (void)len;
    (void)error; (void)error_cap;
    if (len) *len = 0;
    if (status) *status = 0;
    return false;
}
bool afe_ext_http_download(const char *url, const volatile int *cancel, const char *path,
                           size_t max_bytes, char *error, size_t error_cap) {
    (void)url; (void)cancel; (void)path; (void)max_bytes; (void)error; (void)error_cap;
    return false;
}
bool afe_job_cancelled(const afe_job *j) { return j && j->cancel; }
void afe_job_detach(afe_job **slot) { (void)slot; }
void afe_job_fail(afe_job *j) { (void)j; }
bool afe_job_failed(const afe_job *j) { (void)j; return false; }
afe_job *afe_job_run(afe_app *a, afe_job_kind kind, afe_job_work work, afe_job_done done, void *user,
                     const char *title) { (void)a; (void)kind; (void)work; (void)done; (void)user; (void)title; return NULL; }
void afe_note(afe_app *a, const char *msg, cui_tone tone) { (void)a; (void)msg; (void)tone; }
void afe_skills_refresh(afe_app *a, bool manual) { (void)a; (void)manual; }
void afe_theme_refresh(afe_app *a, bool manual) { (void)a; (void)manual; }
void cui_request_redraw(cui_ctx *ui) { (void)ui; }
void cui_request_wakeup(cui_ctx *ui, float seconds) { (void)ui; (void)seconds; }

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

/* ------------------------------------------------------------------ */
/* 最小的 zip 写入器：够造出安装测试要的正常包和坏包                    */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char *p;
    size_t n, cap;
} bytes;

static void put_raw(bytes *b, const void *data, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n) cap *= 2;
        unsigned char *next = realloc(b->p, cap);
        if (!next) exit(2);
        b->p = next;
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, data, n);
    b->n += n;
}

static void put16(bytes *b, uint16_t v) {
    unsigned char x[2] = { (unsigned char)(v & 0xff), (unsigned char)(v >> 8) };
    put_raw(b, x, sizeof x);
}

static void put32(bytes *b, uint32_t v) {
    unsigned char x[4] = { (unsigned char)(v & 0xff), (unsigned char)((v >> 8) & 0xff),
                           (unsigned char)((v >> 16) & 0xff), (unsigned char)(v >> 24) };
    put_raw(b, x, sizeof x);
}

typedef struct {
    const char *name;
    const void *data;
    size_t len;
    int method;          /* 0：存储；8：deflate */
    uint64_t usize;      /* 0 表示就用 len；也可以故意写大来试超限 */
    uint32_t mode;       /* Unix 权限位；0 表示按文件/文件夹给默认值 */
    int precompressed;   /* method 8 时 data 已经是压缩流（用来造坏数据） */
    uint16_t made_by;    /* 0 表示 0x031e（Unix）*/
} zent;

static unsigned char *deflate_raw(const void *data, size_t len, size_t *out_len) {
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return NULL;
    size_t cap = (size_t)deflateBound(&zs, (uLong)len) + 64;
    unsigned char *out = malloc(cap);
    if (!out) { deflateEnd(&zs); return NULL; }
    zs.next_in = (unsigned char *)data;
    zs.avail_in = (uInt)len;
    zs.next_out = out;
    zs.avail_out = (uInt)cap;
    int rc = deflate(&zs, Z_FINISH);
    *out_len = zs.total_out;
    deflateEnd(&zs);
    if (rc != Z_STREAM_END) { free(out); return NULL; }
    return out;
}

static bool write_zip(const char *path, zent *entries, size_t n) {
    bytes out = { 0 };
    unsigned char **compressed = calloc(n ? n : 1, sizeof *compressed);
    size_t *clen = calloc(n ? n : 1, sizeof *clen);
    uint32_t *offsets = calloc(n ? n : 1, sizeof *offsets);
    if (!compressed || !clen || !offsets) exit(2);
    bool ok = false;
    for (size_t i = 0; i < n; i++) {
        zent *e = &entries[i];
        const void *payload = e->data;
        size_t plen = e->len;
        if (e->method == 8) {
            if (e->precompressed) {
                compressed[i] = malloc(e->len ? e->len : 1);
                if (!compressed[i]) goto done;
                if (e->len) memcpy(compressed[i], e->data, e->len);
                clen[i] = e->len;
            } else {
                compressed[i] = deflate_raw(e->data, e->len, &clen[i]);
                if (!compressed[i]) goto done;
            }
            payload = compressed[i];
            plen = clen[i];
        }
        uint32_t crc = (uint32_t)crc32(0, (const Bytef *)(e->data ? e->data : ""), (uInt)e->len);
        uint32_t usize = (uint32_t)(e->usize ? e->usize : e->len);
        uint32_t csize = (uint32_t)plen;
        int is_dir = e->name[0] && e->name[strlen(e->name) - 1] == '/';
        uint32_t mode = e->mode ? e->mode : (is_dir ? 0040755u : 0100644u);
        uint16_t made_by = e->made_by ? e->made_by : 0x031eu;
        offsets[i] = (uint32_t)out.n;
        put32(&out, 0x04034b50u);
        put16(&out, 20);
        put16(&out, 0);
        put16(&out, (uint16_t)e->method);
        put16(&out, 0);
        put16(&out, 0);
        put32(&out, crc);
        put32(&out, csize);
        put32(&out, usize);
        put16(&out, (uint16_t)strlen(e->name));
        put16(&out, 0);
        put_raw(&out, e->name, strlen(e->name));
        put_raw(&out, payload, plen);
    }
    long cd_offset = (long)out.n;
    for (size_t i = 0; i < n; i++) {
        zent *e = &entries[i];
        uint32_t crc = (uint32_t)crc32(0, (const Bytef *)(e->data ? e->data : ""), (uInt)e->len);
        uint32_t usize = (uint32_t)(e->usize ? e->usize : e->len);
        uint32_t csize = (uint32_t)(e->method == 8 ? clen[i] : e->len);
        int is_dir = e->name[0] && e->name[strlen(e->name) - 1] == '/';
        uint32_t mode = e->mode ? e->mode : (is_dir ? 0040755u : 0100644u);
        uint16_t made_by = e->made_by ? e->made_by : 0x031eu;
        put32(&out, 0x02014b50u);
        put16(&out, made_by);
        put16(&out, 20);
        put16(&out, 0);
        put16(&out, (uint16_t)e->method);
        put16(&out, 0);
        put16(&out, 0);
        put32(&out, crc);
        put32(&out, csize);
        put32(&out, usize);
        put16(&out, (uint16_t)strlen(e->name));
        put16(&out, 0);
        put16(&out, 0);
        put16(&out, 0);
        put16(&out, 0);
        put32(&out, (mode << 16) | (is_dir ? 0x10u : 0u));
        put32(&out, offsets[i]);
        put_raw(&out, e->name, strlen(e->name));
    }
    long cd_size = (long)out.n - cd_offset;
    put32(&out, 0x06054b50u);
    put16(&out, 0);
    put16(&out, 0);
    put16(&out, (uint16_t)n);
    put16(&out, (uint16_t)n);
    put32(&out, (uint32_t)cd_size);
    put32(&out, (uint32_t)cd_offset);
    put16(&out, 0);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        ok = fwrite(out.p, 1, out.n, fp) == out.n;
        if (fclose(fp) != 0) ok = false;
    }
done:
    for (size_t i = 0; i < n; i++) free(compressed[i]);
    free(compressed);
    free(clen);
    free(offsets);
    free(out.p);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 文件系统夹具                                                        */
/* ------------------------------------------------------------------ */

static char tmp_root[AFE_PATH_MAX];
static char ext_root[AFE_PATH_MAX];
static char zip_path[AFE_PATH_MAX];

static void rm_rf(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *dp = opendir(path);
        if (dp) {
            struct dirent *de;
            while ((de = readdir(dp))) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                char child[AFE_PATH_MAX * 2];
                if (snprintf(child, sizeof child, "%s/%s", path, de->d_name) < (int)sizeof child) rm_rf(child);
            }
            closedir(dp);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void write_text(const char *rel, const char *text) {
    char path[AFE_PATH_MAX * 2];
    snprintf(path, sizeof path, "%s/%s", ext_root, rel);
    FILE *fp = fopen(path, "wb");
    if (fp) { fputs(text, fp); fclose(fp); }
}

static bool exists(const char *rel) {
    char path[AFE_PATH_MAX * 2];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", ext_root, rel);
    return lstat(path, &st) == 0;
}

static bool content_is(const char *rel, const char *want) {
    char path[AFE_PATH_MAX * 2];
    snprintf(path, sizeof path, "%s/%s", ext_root, rel);
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = 0;
    return strcmp(buf, want) == 0;
}

static bool backup_content_is(const char *backup, const char *rel, const char *want) {
    char path[AFE_PATH_MAX * 2];
    snprintf(path, sizeof path, "%s/%s", backup, rel);
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, fp);
    fclose(fp);
    buf[n] = 0;
    return strcmp(buf, want) == 0;
}

static bool is_dir(const char *rel) {
    char path[AFE_PATH_MAX * 2];
    struct stat st;
    snprintf(path, sizeof path, "%s/%s", ext_root, rel);
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool no_tmp_left(void) {
    DIR *dp = opendir(ext_root);
    if (!dp) return false;
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (de->d_name[0] == '.') { ok = false; break; }
    }
    closedir(dp);
    return ok;
}

static bool only_backup_left(void) {
    DIR *dp = opendir(ext_root);
    if (!dp) return false;
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (de->d_name[0] != '.' ||
            strncmp(de->d_name, ".theme.old-", 11) == 0 || strncmp(de->d_name, ".skills.old-", 12) == 0)
            continue;
        ok = false;
        break;
    }
    closedir(dp);
    return ok;
}

static bool no_restore_left(void) {
    DIR *dp = opendir(ext_root);
    if (!dp) return false;
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(dp))) {
        if (strstr(de->d_name, ".restore-")) { ok = false; break; }
    }
    closedir(dp);
    return ok;
}

static int err_contains(const char *err, const char *want) {
    if (strstr(err, want)) return 1;
    fprintf(stderr, "unexpected error: %s\n", err[0] ? err : "(empty)");
    return 0;
}

static void reset_ext(void) {
    char path[AFE_PATH_MAX * 2];
    DIR *dp = opendir(ext_root);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp))) {
            if (strncmp(de->d_name, ".theme.old-", 11) != 0 &&
                strncmp(de->d_name, ".skills.old-", 12) != 0) continue;
            snprintf(path, sizeof path, "%s/%s", ext_root, de->d_name);
            rm_rf(path);
        }
        closedir(dp);
    }
    snprintf(path, sizeof path, "%s/theme", ext_root);
    rm_rf(path);
    snprintf(path, sizeof path, "%s/skills", ext_root);
    rm_rf(path);
    snprintf(path, sizeof path, "%s/theme", ext_root);
    mkdir(path, 0755);
    write_text("theme/keep.txt", "keep");
}

static void expect_reject(bool theme, const char *what, const char *want) {
    reset_ext();
    char err[256] = "";
    if (afe_ext_install_zip(zip_path, theme, err, sizeof err)) {
        fprintf(stderr, "%s: 不该被接受\n", what);
        exit(1);
    }
    if (!err[0] || !strstr(err, want)) {
        fprintf(stderr, "%s: 错误信息不对：%s\n", what, err);
        exit(1);
    }
    if (theme && !content_is("theme/keep.txt", "keep")) {
        fprintf(stderr, "%s: 原来的主题目录被动了\n", what);
        exit(1);
    }
    if (exists("theme/ok/one.json") || exists("theme/dup.txt") || exists("theme/bad.txt") ||
        exists("theme/link") || exists("theme/fifo") || exists("escape.txt")) {
        fprintf(stderr, "%s: 坏压缩包留下了文件\n", what);
        exit(1);
    }
    if (!no_tmp_left()) {
        fprintf(stderr, "%s: 留下了临时目录\n", what);
        exit(1);
    }
}

static int test_catalog_names(const char *root) {
    int fd = open(root, O_RDONLY | O_DIRECTORY);
    CHECK(fd >= 0);
    afe_catalog_names dirs = afe_catalog_collect(fd, AFE_CATALOG_DIRS, NULL, NULL);
    CHECK(!dirs.count && !dirs.partial);
    afe_catalog_free(&dirs);
    CHECK(mkdirat(fd, ".hidden", 0700) == 0);
    CHECK(symlinkat(".hidden", fd, "link") == 0);
    for (int i = 100; i >= 0; i--) {
        char name[32];
        snprintf(name, sizeof name, "folder-%03d", i);
        CHECK(mkdirat(fd, name, 0700) == 0);
    }
#ifdef __APPLE__
    char long_name[600] = "z";
    for (int i = 0; i < 170; i++) strcat(long_name, "文");
    CHECK(mkdirat(fd, long_name, 0700) == 0);
    strcat(long_name, "文");
    CHECK(mkdirat(fd, long_name, 0700) == 0);
#endif
    dirs = afe_catalog_collect(fd, AFE_CATALOG_DIRS, NULL, NULL);
    CHECK(!dirs.partial && dirs.count >= 101);
    CHECK(!strcmp(dirs.names[0], "folder-000") && !strcmp(dirs.names[100], "folder-100"));
#ifdef __APPLE__
    CHECK(dirs.count == 103 && strlen(dirs.names[101]) == 511);
    CHECK(!strcmp(dirs.names[102], long_name));
#else
    CHECK(dirs.count == 101);
#endif
    for (int i = 0; i < dirs.count; i++) CHECK(unlinkat(fd, dirs.names[i], AT_REMOVEDIR) == 0);
    afe_catalog_free(&dirs);
    afe_job cancelled = { .cancel = true };
    dirs = afe_catalog_collect(fd, AFE_CATALOG_DIRS, NULL, &cancelled);
    CHECK(dirs.partial && !dirs.count);
    afe_catalog_free(&dirs);
    CHECK(unlinkat(fd, "link", 0) == 0 && unlinkat(fd, ".hidden", AT_REMOVEDIR) == 0);
    close(fd);
    return 0;
}

int main(void) {
    char id[AFE_PATH_MAX];
    CHECK(afe_ext_sanitize_native_id(" native ", id, sizeof id) && !strcmp(id, "native"));
    CHECK(afe_ext_sanitize_native_id("blue  sky", id, sizeof id) && !strcmp(id, "blue--sky"));
    CHECK(afe_ext_sanitize_native_id("a/b\\c=d\ae", id, sizeof id) && !strcmp(id, "a-b-c-d-e"));
    CHECK(!afe_ext_sanitize_native_id(" \t ", id, sizeof id));
    CHECK(!afe_ext_sanitize_native_id("", id, sizeof id));

    strcpy(tmp_root, "/tmp/afe-theme-test.XXXXXX");
    CHECK(mkdtemp(tmp_root) != NULL);
    CHECK(test_catalog_names(tmp_root) == 0);
    snprintf(ext_root, sizeof ext_root, "%s/ext", tmp_root);
    snprintf(zip_path, sizeof zip_path, "%s/test.zip", tmp_root);
    CHECK(mkdir(ext_root, 0755) == 0);
    CHECK(setenv("AFE_EXTENSIONS_DIR", ext_root, 1) == 0);

    /* 正常主题包：顶层 theme/ 去掉后直接进扩展目录；存储和 deflate 两种条目都走一遍 */
    {
        zent entries[] = {
            { "theme/", NULL, 0, 0, 0, 0040755, 0, 0 },
            { "theme/ok/one.json", "{\"id\":\"one\"}", 12, 0, 0, 0100644, 0, 0 },
            { "theme/two.ghostty", "background = #102030\n", 21, 8, 0, 0100644, 0, 0 },
            { "theme/sub/implicit.txt", "implicit\n", 9, 0, 0, 0100644, 0, 0 },
            { "theme/empty/", NULL, 0, 0, 0, 0040755, 0, 0 },
        };
        reset_ext();
        CHECK(write_zip(zip_path, entries, sizeof entries / sizeof entries[0]));
        char err[256] = "";
        CHECK(afe_ext_install_zip(zip_path, true, err, sizeof err));
        CHECK(!err[0]);
        CHECK(content_is("theme/ok/one.json", "{\"id\":\"one\"}"));
        CHECK(content_is("theme/two.ghostty", "background = #102030\n"));
        CHECK(content_is("theme/sub/implicit.txt", "implicit\n"));
        CHECK(is_dir("theme/empty"));
        CHECK(!exists("theme/keep.txt"));
        CHECK(!exists("theme/theme"));
        CHECK(only_backup_left());
    }

    /* 正常技能包：顶层 skills/ 去掉后进技能扩展目录 */
    {
        static const char manifest[] = "{\"name\":\"智能重命名\"}";
        static const char skill_md[] = "改名说明。\n";
        zent entries[] = {
            { "skills/", NULL, 0, 0, 0, 0040755, 0, 0 },
            { "skills/智能重命名/manifest.json", manifest, sizeof manifest - 1, 0, 0, 0100644, 0, 0 },
            { "skills/智能重命名/SKILL.md", skill_md, sizeof skill_md - 1, 8, 0, 0100644, 0, 0 },
        };
        reset_ext();
        CHECK(write_zip(zip_path, entries, sizeof entries / sizeof entries[0]));
        char err[256] = "";
        CHECK(afe_ext_install_zip(zip_path, false, err, sizeof err));
        CHECK(content_is("skills/智能重命名/manifest.json", manifest));
        CHECK(content_is("skills/智能重命名/SKILL.md", skill_md));
        CHECK(!exists("skills/keep.txt"));
        CHECK(no_tmp_left());
    }

    /* 本地修改：更新成功时旧目录整个留成备份，用户改过的文件还在 */
    {
        reset_ext();
        zent v1[] = { { "theme/ok/one.json", "{\"id\":\"one\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, v1, 1));
        char err[256] = "";
        CHECK(afe_ext_install_zip(zip_path, true, err, sizeof err));
        write_text("theme/ok/one.json", "local-edit");
        zent v2[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, v2, 1));
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        CHECK(backup[0] != 0);
        CHECK(content_is("theme/new.json", "{\"id\":\"new\"}"));
        CHECK(backup_content_is(backup, "ok/one.json", "local-edit"));
        struct stat st;
        CHECK(lstat(backup, &st) == 0 && S_ISDIR(st.st_mode));
    }

    /* 回滚失败：先尝试用备份复制回原位，旧扩展仍可用，备份也没丢 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[256] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        CHECK(strstr(err, "回滚失败") != NULL);
        CHECK(backup[0] != 0);
        CHECK(content_is("theme/keep.txt", "keep"));
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
    }

    /* 回滚复制的临时目录由本次独占创建：已有同名 .restore-<pid> 路径不能被删掉 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        char fixed_backup[AFE_PATH_MAX * 2], sentinel[AFE_PATH_MAX * 2 + 32];
        snprintf(fixed_backup, sizeof fixed_backup, "%s/.theme.old-test", ext_root);
        snprintf(sentinel, sizeof sentinel, "%s.restore-%ld", fixed_backup, (long)getpid());
        CHECK(mkdir(sentinel, 0755) == 0);
        char file[AFE_PATH_MAX * 2 + 32];
        snprintf(file, sizeof file, "%s/keep.txt", sentinel);
        FILE *fp = fopen(file, "wb");
        CHECK(fp != NULL);
        fputs("sentinel", fp);
        CHECK(fclose(fp) == 0);
        CHECK(setenv("AFE_TEST_EXT_BACKUP", fixed_backup, 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_BACKUP");
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        CHECK(strstr(err, "已从备份复制恢复") != NULL);
        CHECK(strcmp(backup, fixed_backup) == 0);
        CHECK(content_is("theme/keep.txt", "keep"));
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        struct stat st;
        CHECK(lstat(sentinel, &st) == 0 && S_ISDIR(st.st_mode));
        CHECK(lstat(file, &st) == 0 && S_ISREG(st.st_mode));
    }

    /* 回滚复制落位用排他改名：并发出现的目标目录保留，不被旧版本覆盖 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_RESTORE_RACE", "dir", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        unsetenv("AFE_TEST_EXT_RESTORE_RACE");
        CHECK(strstr(err, "回滚失败") != NULL);
        CHECK(backup[0] != 0);
        CHECK(is_dir("theme"));
        CHECK(!exists("theme/keep.txt"));
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        CHECK(no_restore_left());
    }

    /* 遍历目录读到一半出错：不能把不完整副本当恢复成功 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_READDIR_FAIL", ".theme.old-", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        unsetenv("AFE_TEST_EXT_READDIR_FAIL");
        CHECK(strstr(err, "回滚失败") != NULL);
        CHECK(strstr(err, "已从备份复制恢复") == NULL);
        CHECK(backup[0] != 0);
        CHECK(!exists("theme"));
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        CHECK(no_restore_left());
    }

    /* 备份根是只读权限时，落位失败后先恢复临时目录 owner 权限再清理，不留残余 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_RESTORE_RACE", "dir", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_BACKUP_MODE", "0555", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        unsetenv("AFE_TEST_EXT_RESTORE_RACE");
        unsetenv("AFE_TEST_EXT_BACKUP_MODE");
        CHECK(err_contains(err, "回滚失败"));
        CHECK(backup[0] != 0);
        CHECK(no_restore_left());
        struct stat st;
        CHECK(stat(backup, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        CHECK(is_dir("theme"));
        CHECK(!exists("theme/keep.txt"));
        CHECK(chmod(backup, 0755) == 0);
    }

    /* 备份根 0555 时复制恢复成功：排他落位时临时目录保持 0700（模拟 macOS 15 规则），
     * 落位后恢复备份原权限；原备份权限和内容不变 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_BACKUP_MODE", "0555", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_STRICT_DIR_RENAME", "1", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        unsetenv("AFE_TEST_EXT_BACKUP_MODE");
        unsetenv("AFE_TEST_EXT_STRICT_DIR_RENAME");
        CHECK(err_contains(err, "已从备份复制恢复"));
        CHECK(backup[0] != 0);
        char theme_dir[AFE_PATH_MAX * 2];
        snprintf(theme_dir, sizeof theme_dir, "%s/theme", ext_root);
        struct stat st;
        CHECK(stat(theme_dir, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(stat(backup, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(content_is("theme/keep.txt", "keep"));
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        CHECK(chmod(theme_dir, 0755) == 0);
        CHECK(chmod(backup, 0755) == 0);
    }

    /* 恢复含非空 0555 子目录的备份：先以 0700 建目标目录、复制子项，再恢复源权限 */
    {
        reset_ext();
        char ro[AFE_PATH_MAX * 2];
        snprintf(ro, sizeof ro, "%s/theme/ro", ext_root);
        CHECK(mkdir(ro, 0755) == 0);
        write_text("theme/ro/keep.txt", "nested");
        CHECK(chmod(ro, 0555) == 0);
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        CHECK(err_contains(err, "已从备份复制恢复"));
        CHECK(backup[0] != 0);
        char theme_ro[AFE_PATH_MAX * 2 + 32], backup_ro[AFE_PATH_MAX * 2 + 32];
        snprintf(theme_ro, sizeof theme_ro, "%s/theme/ro", ext_root);
        snprintf(backup_ro, sizeof backup_ro, "%s/ro", backup);
        struct stat st;
        CHECK(stat(theme_ro, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(content_is("theme/ro/keep.txt", "nested"));
        CHECK(stat(backup_ro, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(backup_content_is(backup, "ro/keep.txt", "nested"));
        CHECK(chmod(theme_ro, 0755) == 0);
        CHECK(chmod(backup_ro, 0755) == 0);
    }

    /* 含非空 0555 子目录时落位失败：清理必须能进入只读子目录且不留残余 */
    {
        reset_ext();
        char ro[AFE_PATH_MAX * 2];
        snprintf(ro, sizeof ro, "%s/theme/ro", ext_root);
        CHECK(mkdir(ro, 0755) == 0);
        write_text("theme/ro/keep.txt", "nested");
        CHECK(chmod(ro, 0555) == 0);
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_RESTORE_RACE", "dir", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        unsetenv("AFE_TEST_EXT_RESTORE_RACE");
        CHECK(err_contains(err, "回滚失败"));
        CHECK(backup[0] != 0);
        CHECK(no_restore_left());
        CHECK(is_dir("theme"));
        CHECK(!exists("theme/ro/keep.txt"));
        char backup_ro[AFE_PATH_MAX * 2 + 32];
        snprintf(backup_ro, sizeof backup_ro, "%s/ro", backup);
        struct stat st;
        CHECK(stat(backup_ro, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(backup_content_is(backup, "ro/keep.txt", "nested"));
        CHECK(chmod(backup_ro, 0755) == 0);
    }

    /* 落位后发现权限恢复失败：内容已恢复，单独报告权限恢复失败并保留备份与副本 */
    {
        reset_ext();
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[512] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_ROLLBACK", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_BACKUP_MODE", "0555", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RESTORE_PERM", "1", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        unsetenv("AFE_TEST_EXT_FAIL_ROLLBACK");
        unsetenv("AFE_TEST_EXT_BACKUP_MODE");
        unsetenv("AFE_TEST_EXT_FAIL_RESTORE_PERM");
        CHECK(err_contains(err, "内容已恢复"));
        CHECK(err_contains(err, "权限恢复失败"));
        CHECK(strstr(err, "Operation not permitted") != NULL);
        CHECK(backup[0] != 0);
        char theme_dir[AFE_PATH_MAX * 2];
        snprintf(theme_dir, sizeof theme_dir, "%s/theme", ext_root);
        struct stat st;
        CHECK(stat(theme_dir, &st) == 0 && (st.st_mode & 07777) == 0700);
        CHECK(content_is("theme/keep.txt", "keep"));
        CHECK(stat(backup, &st) == 0 && (st.st_mode & 07777) == 0555);
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        CHECK(chmod(theme_dir, 0755) == 0);
        CHECK(chmod(backup, 0755) == 0);
    }

    /* 失败重试不动已经保留的备份；成功后才清理旧的 */
    {
        reset_ext();
        char old_backup[AFE_PATH_MAX * 2], old_file[AFE_PATH_MAX * 2];
        snprintf(old_backup, sizeof old_backup, "%s/.theme.old-precious", ext_root);
        snprintf(old_file, sizeof old_file, "%s/old.txt", old_backup);
        CHECK(mkdir(old_backup, 0755) == 0);
        FILE *fp = fopen(old_file, "wb");
        CHECK(fp != NULL);
        fputs("old", fp);
        CHECK(fclose(fp) == 0);
        zent e[] = { { "theme/new.json", "{\"id\":\"new\"}", 12, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[256] = "";
        char backup[AFE_PATH_MAX * 2] = "";
        CHECK(setenv("AFE_TEST_EXT_NO_SWAP", "1", 1) == 0);
        CHECK(setenv("AFE_TEST_EXT_FAIL_RENAME", ".theme.new-", 1) == 0);
        CHECK(!afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        unsetenv("AFE_TEST_EXT_NO_SWAP");
        unsetenv("AFE_TEST_EXT_FAIL_RENAME");
        CHECK(access(old_file, F_OK) == 0);
        CHECK(content_is("theme/keep.txt", "keep"));

        CHECK(afe_ext_install_zip_ex(zip_path, true, backup, sizeof backup, err, sizeof err));
        CHECK(access(old_backup, F_OK) != 0);
        CHECK(backup[0] != 0);
        CHECK(backup_content_is(backup, "keep.txt", "keep"));
        CHECK(content_is("theme/new.json", "{\"id\":\"new\"}"));
    }

    /* 路径穿越、绝对路径、反斜杠、顶层不对 */
    {
        zent e[] = { { "theme/../escape.txt", "x", 1, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "上层目录穿越", "路径不合法");
    }
    {
        zent e[] = { { "theme/sub/../../escape.txt", "x", 1, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "嵌套目录穿越", "路径不合法");
    }
    {
        zent e[] = { { "/theme/abs.txt", "x", 1, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "绝对路径", "路径不合法");
    }
    {
        zent e[] = { { "theme\\evil.txt", "x", 1, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "反斜杠路径", "路径不合法");
    }
    {
        zent e[] = { { "skills/ok.txt", "x", 1, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "顶层目录不对", "顶层不是 theme");
    }
    {
        zent e[] = { { "theme", "x", 1, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "文件占了顶层目录名", "路径不合法");
    }

    /* 重复路径、文件与目录冲突 */
    {
        zent e[] = {
            { "theme/dup.txt", "a", 1, 0, 0, 0100644, 0, 0 },
            { "theme/dup.txt", "b", 1, 0, 0, 0100644, 0, 0 },
        };
        CHECK(write_zip(zip_path, e, 2));
        expect_reject(true, "重复路径", "重复路径");
    }
    {
        zent e[] = {
            { "theme/conflict", "file", 4, 0, 0, 0100644, 0, 0 },
            { "theme/conflict/child.txt", "x", 1, 0, 0, 0100644, 0, 0 },
        };
        CHECK(write_zip(zip_path, e, 2));
        expect_reject(true, "文件与目录冲突", "重复路径");
    }

    /* 符号链接、特殊文件、伪造的超大尺寸 */
    {
        zent e[] = { { "theme/link", "/etc/passwd", 11, 0, 0, 0120777, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "符号链接条目", "符号链接");
    }
    {
        zent e[] = { { "theme/fifo", "", 0, 0, 0, 0010644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "特殊文件条目", "特殊文件");
    }
    {
        zent e[] = { { "theme/ok/one.json", "x", 1, 0, 33u << 20, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "声明尺寸超限", "超过限制");
    }

    /* 压缩数据损坏、只有空目录 */
    {
        zent e[] = { { "theme/bad.txt", "not deflate", 11, 8, 64, 0100644, 1, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "压缩数据损坏", "损坏");
    }
    {
        zent e[] = { { "theme/", NULL, 0, 0, 0, 0040755, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        expect_reject(true, "只有空目录", "没有文件");
    }

    /* 文件数量超过上限 */
    {
        enum { MANY = 4097 };
        static zent many[MANY];
        static char names[MANY][32];
        for (int i = 0; i < MANY; i++) {
            snprintf(names[i], sizeof names[i], "theme/f%05d.txt", i);
            many[i] = (zent){ names[i], "x", 1, 0, 0, 0100644, 0, 0 };
        }
        CHECK(write_zip(zip_path, many, MANY));
        expect_reject(true, "文件数量超限", "数量超过限制");
    }

    /* 扩展目录本身是符号链接：拒绝更新，也不碰链接指向的目录 */
    {
        reset_ext();
        char outside[AFE_PATH_MAX * 2], link[AFE_PATH_MAX * 2], sentinel[AFE_PATH_MAX * 2];
        snprintf(outside, sizeof outside, "%s/outside-theme", ext_root);
        snprintf(link, sizeof link, "%s/theme", ext_root);
        snprintf(sentinel, sizeof sentinel, "%s/keep.txt", outside);
        rm_rf(link);
        CHECK(mkdir(outside, 0755) == 0);
        FILE *fp = fopen(sentinel, "wb");
        CHECK(fp != NULL);
        fputs("keep", fp);
        CHECK(fclose(fp) == 0);
        CHECK(symlink(outside, link) == 0);
        zent e[] = { { "theme/ok/one.json", "{}", 2, 0, 0, 0100644, 0, 0 } };
        CHECK(write_zip(zip_path, e, 1));
        char err[256] = "";
        CHECK(!afe_ext_install_zip(zip_path, true, err, sizeof err));
        CHECK(strstr(err, "符号链接") != NULL);
        struct stat st;
        CHECK(lstat(link, &st) == 0 && S_ISLNK(st.st_mode));
        CHECK(lstat(sentinel, &st) == 0 && S_ISREG(st.st_mode));
        CHECK(!exists("theme/ok/one.json"));
        rm_rf(link);
    }

    rm_rf(tmp_root);
    return 0;
}
