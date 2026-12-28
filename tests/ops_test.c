/* 只在测试目标替换系统调用。在一个临时目录中模拟跨卷及源清理失败。 */
#undef renamex_np
#undef unlink
#include "../src/ops.h"
#include "../src/nav.h"
#include "../src/jobs.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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

static bool extract_temp_name(const char *err, char *out, size_t cap) {
    const char *p = strstr(err, ".afe-rm-");
    if (!p || cap < 8) return false;
    size_t n = 0;
    while (p[n]) {
        char c = p[n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '-' || c == '_'))
            break;
        n++;
    }
    if (!n || n >= cap) return false;
    memcpy(out, p, n);
    out[n] = 0;
    return true;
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

    /* 核对身份以后才动盘：身份不对、目标已存在、核对后被换掉，都不能动错东西 */
    CHECK(!mkdir("safe", 0700));
    int sfd = open("safe", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(sfd >= 0);
    write_text("safe/a", "original");
    struct stat sa, sb;
    CHECK(!lstat("safe/a", &sa));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "a", sfd, "b", &sa, err, sizeof err) == AFE_OP_OK);
    CHECK(!lstat("safe/b", &sb) && sb.st_ino == sa.st_ino && contains("safe/b", "original"));
    CHECK(access("safe/a", F_OK) != 0);
    write_text("safe/c", "c");
    struct stat sc;
    CHECK(!lstat("safe/c", &sc));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "c", sfd, "b", &sa, err, sizeof err) == AFE_OP_REFUSED);
    CHECK(err[0] != 0 && contains("safe/c", "c") && contains("safe/b", "original"));
    write_text("safe/d", "d");
    struct stat sd;
    CHECK(!lstat("safe/d", &sd));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "d", sfd, "b", &sd, err, sizeof err) == AFE_OP_REFUSED);
    CHECK(strstr(err, "同名") && contains("safe/d", "d") && contains("safe/b", "original"));
    CHECK(!symlink("a", "safe/link"));
    struct stat sl;
    CHECK(!lstat("safe/link", &sl));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "link", sfd, "link2", &sl, err, sizeof err) == AFE_OP_REFUSED);
    CHECK(access("safe/link", F_OK) != 0 && access("safe/link2", F_OK) != 0);
    /* 目标在改名调用前一瞬间被另一个进程占住：排他改名必须失败，不能覆盖目标内容 */
    write_text("safe/race-src", "new");
    struct stat st_race;
    CHECK(!lstat("safe/race-src", &st_race));
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_RACE_TARGET", "race-dst", 1));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "race-src", sfd, "race-dst", &st_race, err, sizeof err) == AFE_OP_REFUSED);
    unsetenv("AFE_TEST_OPS_RACE_TARGET");
    CHECK(strstr(err, "同名") && contains("safe/race-src", "new") &&
          contains("safe/race-dst", "target-created-by-racer\n"));
    write_text("safe/race2-src", "new2");
    CHECK(!setenv("AFE_TEST_OPS_RACE_TARGET", "race2-dst", 1));
    err[0] = 0;
    CHECK(!afe_op_rename_at(sfd, "race2-src", "race2-dst", err, sizeof err));
    unsetenv("AFE_TEST_OPS_RACE_TARGET");
    CHECK(strstr(err, "同名") && contains("safe/race2-src", "new2") &&
          contains("safe/race2-dst", "target-created-by-racer\n"));
    write_text("safe/move-src", "move-new");
    CHECK(!setenv("AFE_TEST_OPS_RACE_TARGET_PATH", "safe/move-dst", 1));
    err[0] = 0;
    CHECK(!afe_op_move("safe/move-src", "safe/move-dst", NULL, err, sizeof err));
    unsetenv("AFE_TEST_OPS_RACE_TARGET_PATH");
    unsetenv("AFE_SELFTEST");
    CHECK(contains("safe/move-src", "move-new") &&
          contains("safe/move-dst", "target-created-by-racer\n"));
    /* 平台缺少排他改名原语时必须拒绝，不能退回到会覆盖并发目标的普通 rename */
    write_text("safe/noexcl-src", "noexcl");
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_NO_RENAME_EXCL", "1", 1));
    err[0] = 0;
    CHECK(!afe_op_rename_at(sfd, "noexcl-src", "noexcl-dst", err, sizeof err));
    CHECK(strstr(err, "不支持不覆盖的改名") && contains("safe/noexcl-src", "noexcl") &&
          access("safe/noexcl-dst", F_OK) != 0);
    struct stat st_noexcl;
    CHECK(!lstat("safe/noexcl-src", &st_noexcl));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "noexcl-src", sfd, "noexcl-dst2", &st_noexcl, err, sizeof err) ==
          AFE_OP_REFUSED);
    CHECK(strstr(err, "不支持不覆盖的改名") && access("safe/noexcl-dst2", F_OK) != 0);
    write_text("safe/noexcl-move-src", "move");
    err[0] = 0;
    CHECK(!afe_op_move("safe/noexcl-move-src", "safe/noexcl-move-dst", NULL, err, sizeof err));
    CHECK(contains("safe/noexcl-move-src", "move") && access("safe/noexcl-move-dst", F_OK) != 0);
    CHECK(!mkdir("safe/noexcl-dir", 0700));
    struct stat st_noexcl_dir;
    CHECK(!lstat("safe/noexcl-dir", &st_noexcl_dir));
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "noexcl-dir", &st_noexcl_dir, err, sizeof err) == AFE_OP_REFUSED);
    CHECK(strstr(err, "不支持不覆盖的改名") && access("safe/noexcl-dir", F_OK) == 0);
    unsetenv("AFE_TEST_OPS_NO_RENAME_EXCL");
    unsetenv("AFE_SELFTEST");
    /* 没有读权限的文件也能按身份核对并改名（Linux 靠 O_PATH，不要求可读） */
    write_text("safe/noread", "secret");
    struct stat st_noread;
    CHECK(!lstat("safe/noread", &st_noread));
    CHECK(!chmod("safe/noread", 0000));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "noread", sfd, "noread2", &st_noread, err, sizeof err) == AFE_OP_OK);
    CHECK(!chmod("safe/noread2", 0600));
    CHECK(contains("safe/noread2", "secret"));
    /* APFS 允许 UTF-8 字节数超过 255 的现存名字：改短名、撤销改回长名都不能被固定字节上限拒绝 */
    char long_src[384] = "", long_path[512];
    size_t long_len = 0;
    for (int i = 0; i < 100; i++) { memcpy(long_src + long_len, "文", 3); long_len += 3; }
    memcpy(long_src + long_len, ".txt", 5);
    CHECK(strlen(long_src) == 304);
    snprintf(long_path, sizeof long_path, "safe/%s", long_src);
    write_text(long_path, "long");
    struct stat st_long;
    CHECK(!lstat(long_path, &st_long));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, long_src, sfd, "short.txt", &st_long, err, sizeof err) == AFE_OP_OK);
    CHECK(contains("safe/short.txt", "long"));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "short.txt", sfd, long_src, &st_long, err, sizeof err) == AFE_OP_OK);
    CHECK(contains(long_path, "long"));
    /* 核对以后源被换掉：已改名但身份不符，不盲目回滚，报出源和目标位置 */
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_SWAP_SOURCE", "d", 1));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "d", sfd, "e", &sd, err, sizeof err) == AFE_OP_UNCERTAIN);
    unsetenv("AFE_TEST_OPS_SWAP_SOURCE");
    unsetenv("AFE_SELFTEST");
    CHECK(strstr(err, "人工恢复") && strstr(err, "d") && strstr(err, "e"));
    CHECK(access("safe/d", F_OK) != 0 && contains("safe/e", "impostor\n") &&
          contains("safe/.afe-swap-d", "d"));
    /* 改名成功以后目标被换掉：不把换进来的项当原项回滚，目标原位留给人工恢复 */
    write_text("safe/t", "original");
    struct stat st_t;
    CHECK(!lstat("safe/t", &st_t));
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_SWAP_TARGET", "t2", 1));
    err[0] = 0;
    CHECK(afe_op_rename_verified_at(sfd, "t", sfd, "t2", &st_t, err, sizeof err) == AFE_OP_UNCERTAIN);
    unsetenv("AFE_TEST_OPS_SWAP_TARGET");
    unsetenv("AFE_SELFTEST");
    struct stat st_tmoved;
    CHECK(strstr(err, "人工恢复") && strstr(err, "t") && strstr(err, "t2"));
    CHECK(access("safe/t", F_OK) != 0 && contains("safe/t2", "impostor\n"));
    CHECK(!lstat("safe/.afe-swap-t2", &st_tmoved) && st_tmoved.st_ino == st_t.st_ino &&
          contains("safe/.afe-swap-t2", "original"));

    CHECK(!mkdir("safe/empty", 0700));
    struct stat st_empty;
    CHECK(!lstat("safe/empty", &st_empty));
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "empty", &st_empty, err, sizeof err) == AFE_OP_OK);
    CHECK(access("safe/empty", F_OK) != 0);
    CHECK(!mkdir("safe/full", 0700));
    struct stat st_full;
    CHECK(!lstat("safe/full", &st_full));
    write_text("safe/full/keep", "keep");
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "full", &st_full, err, sizeof err) == AFE_OP_REFUSED);
    CHECK(strstr(err, "不是空的") && contains("safe/full/keep", "keep"));
    CHECK(!mkdir("safe/swap", 0700));
    struct stat st_swap;
    CHECK(!lstat("safe/swap", &st_swap));
    CHECK(!rename("safe/swap", "safe/swap-old") && !mkdir("safe/swap", 0700));
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "swap", &st_swap, err, sizeof err) == AFE_OP_REFUSED);
    CHECK(strstr(err, "建出来的那一个") && access("safe/swap", F_OK) == 0 &&
          access("safe/swap-old", F_OK) == 0);
    /* 核对以后目录被换掉：临时名身份不符时不回滚换进来的目录，报出临时名 */
    struct stat st_swap2;
    CHECK(!lstat("safe/swap", &st_swap2));
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_SWAP_DIR", "swap", 1));
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "swap", &st_swap2, err, sizeof err) == AFE_OP_UNCERTAIN);
    unsetenv("AFE_TEST_OPS_SWAP_DIR");
    unsetenv("AFE_SELFTEST");
    char swap_tmp[128], swap_tmp_path[192];
    CHECK(extract_temp_name(err, swap_tmp, sizeof swap_tmp));
    snprintf(swap_tmp_path, sizeof swap_tmp_path, "safe/%s", swap_tmp);
    struct stat st_swapped, st_impostor;
    CHECK(strstr(err, "人工恢复") && access("safe/swap", F_OK) != 0);
    CHECK(!lstat("safe/.afe-swap-swap", &st_swapped) && st_swapped.st_ino == st_swap2.st_ino);
    CHECK(!lstat(swap_tmp_path, &st_impostor) && S_ISDIR(st_impostor.st_mode) &&
          st_impostor.st_ino != st_swap2.st_ino);
    /* 移到临时目录后删不掉、恢复原名也失败：保留删除和恢复两个原因，并报出临时名 */
    CHECK(!mkdir("safe/rmfail", 0700));
    struct stat st_rmfail;
    CHECK(!lstat("safe/rmfail", &st_rmfail));
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_RMDIR_FAIL_RESTORE", "rmfail", 1));
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "rmfail", &st_rmfail, err, sizeof err) == AFE_OP_UNCERTAIN);
    unsetenv("AFE_TEST_OPS_RMDIR_FAIL_RESTORE");
    unsetenv("AFE_SELFTEST");
    char rm_tmp[128], rm_tmp_path[192], rm_extra_path[256];
    CHECK(extract_temp_name(err, rm_tmp, sizeof rm_tmp));
    snprintf(rm_tmp_path, sizeof rm_tmp_path, "safe/%s", rm_tmp);
    snprintf(rm_extra_path, sizeof rm_extra_path, "safe/%s/extra", rm_tmp);
    struct stat st_rmnew, st_rmorig;
    CHECK(strstr(err, "目录非空") && strstr(err, "原名被占") && strstr(err, "人工恢复"));
    CHECK(!lstat("safe/rmfail", &st_rmnew) && st_rmnew.st_ino != st_rmfail.st_ino);
    CHECK(!lstat(rm_tmp_path, &st_rmorig) && st_rmorig.st_ino == st_rmfail.st_ino);
    CHECK(access(rm_extra_path, F_OK) == 0);
    /* 删除失败后、回滚以前临时名被掉包：不复核就会把替身移回原名，真实目录位置丢失 */
    CHECK(!mkdir("safe/rmswap", 0700));
    struct stat st_rmswap;
    CHECK(!lstat("safe/rmswap", &st_rmswap));
    CHECK(!setenv("AFE_SELFTEST", "1", 1));
    CHECK(!setenv("AFE_TEST_OPS_RMDIR_SWAP_TEMP", "rmswap", 1));
    err[0] = 0;
    CHECK(afe_op_rmdir_verified_at(sfd, "rmswap", &st_rmswap, err, sizeof err) == AFE_OP_UNCERTAIN);
    unsetenv("AFE_TEST_OPS_RMDIR_SWAP_TEMP");
    unsetenv("AFE_SELFTEST");
    char rms_tmp[128], rms_tmp_path[192], rms_aside_path[256], rms_extra_path[256];
    CHECK(extract_temp_name(err, rms_tmp, sizeof rms_tmp));
    snprintf(rms_tmp_path, sizeof rms_tmp_path, "safe/%s", rms_tmp);
    snprintf(rms_aside_path, sizeof rms_aside_path, "safe/.afe-swap-%s", rms_tmp);
    snprintf(rms_extra_path, sizeof rms_extra_path, "safe/%s/extra", rms_tmp);
    struct stat st_rms_orig, st_rms_imp;
    CHECK(strstr(err, rms_tmp) && strstr(err, "rmswap") && strstr(err, "人工恢复"));
    CHECK(access("safe/rmswap", F_OK) != 0);
    CHECK(!lstat(rms_aside_path, &st_rms_orig) && st_rms_orig.st_ino == st_rmswap.st_ino);
    CHECK(!lstat(rms_tmp_path, &st_rms_imp) && st_rms_imp.st_ino != st_rmswap.st_ino);
    CHECK(access(rms_extra_path, F_OK) == 0);
    CHECK(!symlink("swap", "safe/dirlink"));
    CHECK(afe_op_open_dir_at(sfd, "dirlink") < 0);
    CHECK(!mkdir("safe/live", 0700));
    int sdir = afe_op_open_dir_at(sfd, "live");
    CHECK(sdir >= 0);
    close(sdir);
    close(sfd);

    CHECK(!chdir("/") && afe_op_delete(dir, NULL, err, sizeof err));
    puts("ops: OK");
}
