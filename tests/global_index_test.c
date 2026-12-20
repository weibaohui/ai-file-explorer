#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include "../src/global_index.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static bool touch(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    close(fd);
    return true;
}

static int find_name(const afe_index_result *r, int n, const char *name) {
    int hit = 0;
    for (int i = 0; i < n; i++) if (!strcmp(r[i].name, name)) hit++;
    return hit;
}

static int run_search(const afe_index_db *db, const char *q, afe_index_result *out, int max) {
    return afe_index_search(db, q, out, max);
}

int main(void) {
    char tmp[] = "/tmp/afe-index-test.XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char root[AFE_PATH_MAX], file[AFE_PATH_MAX], saved[AFE_PATH_MAX];
    CHECK(realpath(tmp, root) != NULL);
    snprintf(file, sizeof file, "%s/root.idx", root);
    snprintf(saved, sizeof saved, "%s/root-copy.idx", root);

    char p[AFE_PATH_MAX];
    snprintf(p, sizeof p, "%s/alpha.txt", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/Beta.MD", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/sub", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/sub/deep.txt", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/keepme", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/keepme/keep.txt", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/skipme", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/skipme/skip.txt", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/.Trash", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/.Trash/trash.txt", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/linkname", root);
    CHECK(symlink("alpha.txt", p) == 0);
    snprintf(p, sizeof p, "%s/subloop", root);
    CHECK(symlink(".", p) == 0);
    snprintf(p, sizeof p, "%s/denied", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/denied/secret.txt", root);
    CHECK(touch(p));

    bool can_deny = geteuid() != 0;
    if (can_deny) {
        snprintf(p, sizeof p, "%s/denied", root);
        CHECK(chmod(p, 0000) == 0);
    }

    afe_index_db *db = afe_index_new(root);
    CHECK(db != NULL);
    afe_index_status st = afe_index_build(db, NULL);
    CHECK(st == AFE_INDEX_OK);
    CHECK(afe_index_entry_count(db) >= 6);
    CHECK(afe_index_incomplete(db) == can_deny);

    afe_index_result out[512];
    int n = run_search(db, "beta", out, 512);
    CHECK(find_name(out, n, "Beta.MD") == 1);
    n = run_search(db, "DEEP", out, 512);
    CHECK(find_name(out, n, "deep.txt") == 1);
    CHECK(!strcmp(out[0].name, "deep.txt"));
    CHECK(strstr(out[0].path, "/sub/deep.txt") != NULL);
    n = run_search(db, "link", out, 512);
    CHECK(find_name(out, n, "linkname") == 1);
    CHECK(!out[0].is_dir);
    n = run_search(db, "trash", out, 512);
    CHECK(find_name(out, n, "trash.txt") == 0);
    n = run_search(db, "secret", out, 512);
    CHECK(find_name(out, n, "secret.txt") == (can_deny ? 0 : 1));

    CHECK(afe_index_save(db, file, false) == AFE_INDEX_OK);
    afe_index_meta meta;
    CHECK(afe_index_read_meta(file, &meta) == AFE_INDEX_OK);
    CHECK(meta.present && !meta.corrupt);
    CHECK(!strcmp(meta.root, root));
    CHECK(meta.entries >= 6);

    /* 事件丢失时只改头里的不完整标记，不必等一次完整重写。 */
    CHECK(afe_index_mark_file_incomplete(file, true) == AFE_INDEX_OK);
    CHECK(afe_index_read_meta(file, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);
    CHECK(afe_index_mark_file_incomplete(file, false) == AFE_INDEX_OK);
    CHECK(afe_index_read_meta(file, &meta) == AFE_INDEX_OK);
    CHECK(!meta.incomplete);

    /* 用户排除目录：绝对路径前缀在遍历时生效。 */
    char skip[AFE_PATH_MAX];
    snprintf(skip, sizeof skip, "%s/skipme", root);
    const char *excludes[] = { skip };
    afe_index_opts xopts = { .excludes = excludes, .exclude_count = 1 };
    afe_index_db *exdb = afe_index_new(root);
    CHECK(exdb != NULL);
    CHECK(afe_index_build(exdb, &xopts) == AFE_INDEX_OK);
    n = run_search(exdb, "skip.txt", out, 512);
    CHECK(find_name(out, n, "skip.txt") == 0);
    n = run_search(exdb, "keep.txt", out, 512);
    CHECK(find_name(out, n, "keep.txt") == 1);
    afe_index_free(exdb);

    afe_index_db *loaded = afe_index_new(root);
    CHECK(loaded != NULL);
    CHECK(afe_index_load(loaded, file, &meta) == AFE_INDEX_OK);
    CHECK(afe_index_entry_count(loaded) == afe_index_entry_count(db));
    n = run_search(loaded, "deep", out, 512);
    CHECK(find_name(out, n, "deep.txt") == 1);
    bool changed = false;
    CHECK(afe_index_root_available(loaded, &changed) && !changed);

    /* 重复路径：同一目录刷新两次后，旧名字不能复活，新名字只能出现一次。 */
    snprintf(p, sizeof p, "%s/sub/deep.txt", root);
    char p2[AFE_PATH_MAX];
    snprintf(p2, sizeof p2, "%s/sub/deep2.txt", root);
    CHECK(rename(p, p2) == 0);
    const char *dirs[] = { "sub" };
    bool subtree[] = { false };
    CHECK(afe_index_refresh(db, dirs, subtree, 1, NULL) == AFE_INDEX_OK);
    CHECK(afe_index_refresh(db, dirs, subtree, 1, NULL) == AFE_INDEX_OK);
    n = run_search(db, "deep.txt", out, 512);
    CHECK(find_name(out, n, "deep.txt") == 0);
    n = run_search(db, "deep2", out, 512);
    CHECK(find_name(out, n, "deep2.txt") == 1);
    CHECK(afe_index_save(db, file, true) == AFE_INDEX_OK);
    afe_index_status reload_status = afe_index_load(loaded, file, &meta);
    if (reload_status != AFE_INDEX_OK) fprintf(stderr, "reload after append: %d\n", (int)reload_status);
    CHECK(reload_status == AFE_INDEX_OK);
    n = run_search(loaded, "deep.txt", out, 512);
    CHECK(find_name(out, n, "deep.txt") == 0);
    n = run_search(loaded, "deep2", out, 512);
    CHECK(find_name(out, n, "deep2.txt") == 1);

    /* 事件丢失/权限变化标记不完整会写进头里。 */
    afe_index_set_incomplete(loaded, true);
    CHECK(afe_index_save(loaded, file, false) == AFE_INDEX_OK);
    CHECK(afe_index_read_meta(file, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);

    /* 损坏：改中间一条记录里的字节，校验失败必须报损坏，而不是当成尾部截断。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    FILE *fp = fopen(saved, "r+b");
    CHECK(fp != NULL);
    CHECK(fseek(fp, 72 + (long)strlen(root) + 16, SEEK_SET) == 0);
    CHECK(fputc(0x7f, fp) != EOF);
    CHECK(fclose(fp) == 0);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_ERR_CORRUPT);

    /* 尾部残缺：保留前面的记录，标记不完整。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    struct stat tst;
    CHECK(stat(saved, &tst) == 0);
    CHECK(truncate(saved, tst.st_size - 5) == 0);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);

    /* 取消：一个目录都不发布。 */
    volatile int cancel = 1;
    afe_index_opts opts = { .cancel = &cancel };
    bool changed2 = false;
    CHECK(afe_index_build(loaded, &opts) == AFE_INDEX_ERR_CANCELLED);
    (void)afe_index_root_available(loaded, &changed2);

    /* 根级子树删除：空 rel 必须匹配所有后代。 */
    afe_index_db *rmdb = afe_index_new(root);
    CHECK(rmdb != NULL);
    CHECK(afe_index_build(rmdb, NULL) == AFE_INDEX_OK);
    n = run_search(rmdb, "deep2", out, 512);
    CHECK(find_name(out, n, "deep2.txt") == 1);
    afe_index_remove_subtree(rmdb, "");
    CHECK(afe_index_entry_count(rmdb) == 0);
    n = run_search(rmdb, "deep2", out, 512);
    CHECK(find_name(out, n, "deep2.txt") == 0);
    CHECK(afe_index_save(rmdb, saved, false) == AFE_INDEX_OK);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    n = run_search(loaded, "deep2", out, 512);
    CHECK(find_name(out, n, "deep2.txt") == 0);
    afe_index_free(rmdb);

    /* 已有索引后权限被拒：重建和子树刷新都要保留旧名字并标不完整。 */
    if (can_deny) {
        afe_index_db *permdb = afe_index_new(root);
        CHECK(permdb != NULL);
        CHECK(afe_index_build(permdb, NULL) == AFE_INDEX_OK);
        snprintf(p, sizeof p, "%s/sub", root);
        CHECK(chmod(p, 0000) == 0);
        CHECK(afe_index_build(permdb, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(permdb));
        n = run_search(permdb, "deep2", out, 512);
        CHECK(find_name(out, n, "deep2.txt") == 1);
        CHECK(afe_index_save(permdb, saved, false) == AFE_INDEX_OK);

        afe_index_db *reloaded = afe_index_new(root);
        CHECK(reloaded != NULL);
        CHECK(afe_index_load(reloaded, saved, &meta) == AFE_INDEX_OK);
        bool sub[] = { true };
        const char *subdir[] = { "sub" };
        CHECK(afe_index_refresh(reloaded, subdir, sub, 1, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(reloaded));
        n = run_search(reloaded, "deep2", out, 512);
        CHECK(find_name(out, n, "deep2.txt") == 1);
        afe_index_free(reloaded);
        CHECK(chmod(p, 0755) == 0);
        afe_index_free(permdb);
    }

    /* 根 /：排除和内部目录比较不能拼出 //。 */
    const char *saved_home = getenv("HOME");
    char home_copy[AFE_PATH_MAX];
    snprintf(home_copy, sizeof home_copy, "%s", saved_home ? saved_home : "");
    CHECK(setenv("HOME", "/Users/afe-probe", 1) == 0);
    afe_index_db *slashdb = afe_index_new("/");
    CHECK(slashdb != NULL);
    CHECK(afe_index_excluded(slashdb, "Users/afe-probe/.FileExplorer/settings.conf", NULL));
    const char *root_excludes[] = { "/Users/afe-probe/Documents" };
    afe_index_opts root_opts = { .excludes = root_excludes, .exclude_count = 1 };
    CHECK(afe_index_excluded(slashdb, "Users/afe-probe/Documents/a.txt", &root_opts));
    CHECK(!afe_index_excluded(slashdb, "Users/afe-probe/Documents2/a.txt", &root_opts));
    CHECK(afe_index_excluded(slashdb, "System/Volumes/Data", NULL));
    afe_index_free(slashdb);
    if (saved_home) CHECK(setenv("HOME", home_copy, 1) == 0);
    else CHECK(unsetenv("HOME") == 0);

    /* 卷/根目录不在了。 */
    char away[AFE_PATH_MAX];
    snprintf(away, sizeof away, "%s.away", root);
    CHECK(rename(root, away) == 0);
    CHECK(!afe_index_root_available(loaded, &changed));
    CHECK(rename(away, root) == 0);

    if (can_deny) {
        snprintf(p, sizeof p, "%s/denied", root);
        (void)chmod(p, 0755);
    }
    afe_index_free(db);
    afe_index_free(loaded);
    char cmd[AFE_PATH_MAX + 32];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
    CHECK(system(cmd) == 0);
    return 0;
}
