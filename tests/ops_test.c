/* 只在测试目标替换系统调用。在一个临时目录中模拟跨卷及源清理失败。 */
#undef renamex_np
#undef unlink
#include "../src/ops.h"
#include "../src/nav.h"
#include "../src/jobs.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>
#include <pthread.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); abort(); } } while (0)

static const char *cross;
static bool deny_cleanup;

int afe_test_renamex(const char *src, const char *dst, unsigned flags) {
    if (cross && !strcmp(src, cross)) { errno = EXDEV; return -1; }
    return renamex_np(src, dst, flags);
}

int afe_test_unlink(const char *path) {
    if (deny_cleanup && cross && !strcmp(path, cross)) { errno = EACCES; return -1; }
    return unlink(path);
}

bool afe_job_cancelled(const afe_job *j) { return j && j->cancel; }
bool afe_job_pause_point(afe_job *j) { return !afe_job_cancelled(j); }
void afe_job_add(afe_job *j, uint64_t bytes, int items) {}

static void write_text(const char *path, const char *text) {
    FILE *fp = fopen(path, "w");
    CHECK(fp && fputs(text, fp) >= 0 && !fclose(fp));
}

static bool contains(const char *path, const char *text) {
    char value[32];
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    bool ok = fgets(value, sizeof value, fp) && !strcmp(value, text);
    fclose(fp);
    return ok;
}

static void *trash_one(void *arg) {
    char path[128], err[256] = "";
    snprintf(path, sizeof path, "trash-src/%ld/item.txt", (long)(intptr_t)arg);
    return (void *)(intptr_t)afe_op_trash(path, err, sizeof err);
}

int main(void) {
    char dir[] = "/tmp/afe-ops-XXXXXX", err[512] = "";
    CHECK(mkdtemp(dir) && !chdir(dir) && !setenv("HOME", dir, 1));
    CHECK(!mkdir("src", 0700) && !mkdir("dst", 0700));
    write_text("src/a", "new");
    write_text("dst/a", "old");
    write_text("src/b", "other");
    CHECK(!afe_op_rename("src/a", "b", err, sizeof err));
    CHECK(contains("src/b", "other") && contains("src/a", "new"));
    CHECK(afe_op_rename("src/b", "c", err, sizeof err) && contains("src/c", "other"));

    struct stat old;
    CHECK(!lstat("dst/a", &old));
    /* 废纸篓不可用时，交换后必须回滚，源和目标都要保留。 */
    write_text(".Trash", "blocked");
    CHECK(!afe_op_replace("src/a", "dst/a", false, &old, NULL, err, sizeof err));
    CHECK(contains("dst/a", "old") && contains("src/a", "new"));
    CHECK(!unlink(".Trash"));
    CHECK(!mkfifo("src/fifo", 0600));
    CHECK(!afe_op_replace("src/fifo", "dst/a", false, &old, NULL, err, sizeof err));
    CHECK(contains("dst/a", "old") && !unlink("src/fifo"));
    CHECK(!rename("dst/a", "dst/original"));
    write_text("dst/a", "late");
    CHECK(!afe_op_replace("src/a", "dst/a", false, &old, NULL, err, sizeof err));
    CHECK(contains("dst/a", "late"));
    CHECK(!lstat("dst/a", &old));
    CHECK(afe_op_replace("src/a", "dst/a", true, &old, NULL, err, sizeof err));
    CHECK(contains("dst/a", "new") && contains(".Trash/a", "late") && access("src/a", F_OK));

    /* 唯一名：长扩展名不被截断；路径放不下时明确失败 */
    char long_name[AFE_NAME_MAX], unique[AFE_NAME_MAX], expect[AFE_NAME_MAX];
    snprintf(long_name, sizeof long_name, "report.%s", "012345678901234567890123456789012345678901234567890123456789012345678901234567890");
    CHECK(strlen(long_name) < 200);
    write_text(long_name, "x");
    CHECK(afe_op_unique_name(".", long_name, unique, sizeof unique));
    snprintf(expect, sizeof expect, "report 2.%s", "012345678901234567890123456789012345678901234567890123456789012345678901234567890");
    CHECK(!strcmp(unique, expect));
    char huge[AFE_PATH_MAX];
    memset(huge, 'd', sizeof huge - 1);
    huge[sizeof huge - 1] = 0;
    CHECK(!afe_op_unique_name(huge, "a", unique, sizeof unique));
    CHECK(!strcmp(unique, "a"));
    char tiny[4];
    CHECK(!afe_op_unique_name(".", "abcdef", tiny, sizeof tiny));
    CHECK(tiny[0] == 0);
    char apfs_name[AFE_PATH_MAX], apfs_unique[AFE_PATH_MAX], apfs_expect[AFE_PATH_MAX];
    size_t used = snprintf(apfs_name, sizeof apfs_name, "a");
    for (int i = 0; i < 180; i++) { memcpy(apfs_name + used, "文", 3); used += 3; }
    (void)snprintf(apfs_name + used, sizeof apfs_name - used, ".txt");
    used += 4;
    CHECK(used == 545 && used < sizeof apfs_name);
    write_text(apfs_name, "x");
    CHECK(afe_op_unique_name(".", apfs_name, apfs_unique, sizeof apfs_unique));
    size_t want = snprintf(apfs_expect, sizeof apfs_expect, "a");
    for (int i = 0; i < 180; i++) { memcpy(apfs_expect + want, "文", 3); want += 3; }
    (void)snprintf(apfs_expect + want, sizeof apfs_expect - want, " 2.txt");
    want += 6;
    CHECK(want == 547 && !strcmp(apfs_unique, apfs_expect));
    memcpy(apfs_unique, apfs_name, used + 1);
    CHECK(afe_op_unique_name(".", apfs_unique, apfs_unique, sizeof apfs_unique));
    CHECK(!strcmp(apfs_unique, apfs_expect));
    char joined[8];
    CHECK(!afe_path_join_checked(joined, sizeof joined, "/tmp/abc", "def"));
    CHECK(afe_path_join_checked(joined, sizeof joined, "/tmp", "ab") && !strcmp(joined, "/tmp/ab"));
    /* 超过 256 段的路径不再被悄悄丢掉 */
    char many[AFE_PATH_MAX], norm[AFE_PATH_MAX];
    size_t segments = 0;
    for (int i = 0; i < 300 && segments + 2 < sizeof many; i++) { many[segments++] = '/'; many[segments++] = 'a'; }
    many[segments] = 0;
    afe_path_normalize(many, norm, sizeof norm);
    CHECK(strlen(norm) == segments);
    err[0] = 0;
    CHECK(!afe_op_measure("no-such-path-afe", NULL, &(uint64_t){0}, &(int){0}, err, sizeof err));
    CHECK(err[0] != 0);

    cross = "src/c";
    deny_cleanup = true;
    err[0] = 0;
    CHECK(!afe_op_move(cross, "dst/c", NULL, err, sizeof err));
    CHECK(strstr(err, "已复制") && contains("src/c", "other") && contains("dst/c", "other"));
    deny_cleanup = false;
    CHECK(afe_op_move(cross, "dst/d", NULL, err, sizeof err));
    CHECK(access("src/c", F_OK) && contains("dst/d", "other"));
    cross = NULL;
    DIR *dp = opendir("dst");
    CHECK(dp);
    struct dirent *de;
    while ((de = readdir(dp))) CHECK(strncmp(de->d_name, ".afe-", 5));
    closedir(dp);

    /* 同一批废纸篓：先选后提交要作为一个整体，避免两个项抢到同一个序号。 */
    CHECK(!mkdir("trash", 0700) && !mkdir("trash-src", 0700));
    CHECK(!setenv("AFE_TRASH_DIR", "trash", 1));
    write_text("trash/item.txt", "old");
    pthread_t trash_threads[8];
    for (long i = 0; i < 8; i++) {
        char subdir[32];
        snprintf(subdir, sizeof subdir, "trash-src/%ld", i);
        CHECK(!mkdir(subdir, 0700));
        char path[64];
        snprintf(path, sizeof path, "%s/item.txt", subdir);
        write_text(path, "new");
        CHECK(!pthread_create(&trash_threads[i], NULL, trash_one, (void *)(intptr_t)i));
    }
    for (size_t i = 0; i < 8; i++) {
        void *result = NULL;
        CHECK(!pthread_join(trash_threads[i], &result) && result == (void *)(intptr_t)true);
    }
    CHECK(!access("trash/item.txt", F_OK));
    for (int i = 2; i <= 9; i++) {
        char path[32];
        snprintf(path, sizeof path, "trash/item %d.txt", i);
        CHECK(!access(path, F_OK));
    }

    CHECK(!chdir("/") && afe_op_delete(dir, NULL, err, sizeof err));
    puts("ops: OK");
}
