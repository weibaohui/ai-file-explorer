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
#include <signal.h>
#include <sys/resource.h>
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
    for (int i = 0; i < n; i++) if (!strcmp(afe_index_result_name(&r[i]), name)) hit++;
    return hit;
}

static int run_search(const afe_index_db *db, const char *q, afe_index_result *out, int max) {
    return afe_index_search(db, q, out, max);
}

static int test_merge(void) {
    static afe_index_result page[AFE_INDEX_RESULTS_MAX], next[AFE_INDEX_RESULTS_MAX];
    for (int i = 0; i < AFE_INDEX_RESULTS_MAX; i++) {
        snprintf(page[i].path, sizeof page[i].path, "/a/%d/xfoo", i);
        page[i].match = 2;
        snprintf(next[i].path, sizeof next[i].path, "/b/%d/foo", i);
        next[i].match = 0;
    }
    next[1] = page[0];
    CHECK(afe_index_merge_results(page, AFE_INDEX_RESULTS_MAX, next, 2) == AFE_INDEX_RESULTS_MAX);
    CHECK(!strcmp(page[0].path, "/b/0/foo") && !strcmp(page[1].path, "/a/0/xfoo"));
    CHECK(!strcmp(page[2].path, "/a/1/xfoo"));
    snprintf(next[1].path, sizeof next[1].path, "/b/1/foo");
    next[1].match = 0;
    CHECK(afe_index_merge_results(page, AFE_INDEX_RESULTS_MAX, next, AFE_INDEX_RESULTS_MAX) == AFE_INDEX_RESULTS_MAX);
    for (int i = 0; i < AFE_INDEX_RESULTS_MAX; i++) CHECK(!strcmp(page[i].path, next[i].path));
    return 0;
}

static void stop_after_dir(void *user, uint64_t dirs, uint64_t files, bool incomplete) {
    (void)files;
    (void)incomplete;
    if (dirs) __atomic_store_n((int *)user, 1, __ATOMIC_RELAXED);
}

int main(void) {
    CHECK(test_merge() == 0);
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
    snprintf(p, sizeof p, "%s/foo", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/sub", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/sub/deep.txt", root);
    CHECK(touch(p));
    snprintf(p, sizeof p, "%s/sub/foo", root);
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
    snprintf(p, sizeof p, "%s/foobar.txt", root);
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
    CHECK(!strcmp(afe_index_result_name(&out[0]), "deep.txt"));
    CHECK(strstr(out[0].path, "/sub/deep.txt") != NULL);
    n = run_search(db, "link", out, 512);
    CHECK(find_name(out, n, "linkname") == 1);
    CHECK(!out[0].is_dir);
    n = run_search(db, "trash", out, 512);
    CHECK(find_name(out, n, "trash.txt") == 0);
    n = run_search(db, "secret", out, 512);
    CHECK(find_name(out, n, "secret.txt") == (can_deny ? 0 : 1));
    /* 查询 foo 时精确命中必须排在前缀命中前面，即使前缀名字先进入目录。 */
    memset(out, 0, sizeof out);
    snprintf(out[0].path, sizeof out[0].path, "stale");
    n = run_search(db, "foo", out, 1);
    CHECK(n == 1);
    CHECK(!strcmp(afe_index_result_name(&out[0]), "foo"));
    CHECK(out[0].match == 0);
    CHECK(strstr(out[0].path, "/foo") != NULL);
    n = run_search(db, "foo", out, 3);
    CHECK(n == 3);
    CHECK(!strcmp(afe_index_result_name(&out[0]), "foo") && out[0].match == 0);
    CHECK(!strcmp(afe_index_result_name(&out[1]), "foo") && out[1].match == 0 && strcmp(out[0].path, out[1].path) != 0);
    CHECK(!strcmp(afe_index_result_name(&out[2]), "foobar.txt") && out[2].match == 1);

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

#ifdef __APPLE__
    /* APFS 同前缀名字：扩展名也可能在第 512 字节之后。 */
    char long_root[] = "/tmp/afe-index-long.XXXXXX", long_name[600] = "a";
    CHECK(mkdtemp(long_root));
    for (int i = 0; i < 170; i++) strcat(long_name, "文");
    snprintf(p, sizeof p, "%s/%s", long_root, long_name);
    CHECK(touch(p));
    for (int i = 0; i < 10; i++) strcat(long_name, "文");
    strcat(long_name, ".txt");
    snprintf(p, sizeof p, "%s/%s", long_root, long_name);
    CHECK(touch(p));
    afe_index_db *long_db = afe_index_new(long_root);
    CHECK(long_db && afe_index_build(long_db, NULL) == AFE_INDEX_OK);
    CHECK(run_search(long_db, "a", out, 512) == 2);
    CHECK(afe_index_save(long_db, saved, false) == AFE_INDEX_OK);
    CHECK(afe_index_load(long_db, saved, &meta) == AFE_INDEX_OK);
    CHECK(run_search(long_db, ".TXT", out, 512) == 1);
    CHECK(!strcmp(afe_index_result_name(out), long_name));
    afe_index_free(long_db);
    CHECK(unlink(p) == 0);
    long_name[511] = 0;
    snprintf(p, sizeof p, "%s/%s", long_root, long_name);
    CHECK(unlink(p) == 0 && rmdir(long_root) == 0 && unlink(saved) == 0);
#endif

    /* 排除嵌套目录时，父记录里的目录名也必须同步去掉，否则搜索目录名还会命中已排除路径。 */
    char nest_root[] = "/tmp/afe-index-nest.XXXXXX";
    CHECK(mkdtemp(nest_root) != NULL);
    char np[AFE_PATH_MAX];
    snprintf(np, sizeof np, "%s/a", nest_root);
    CHECK(mkdir(np, 0755) == 0);
    snprintf(np, sizeof np, "%s/a/b", nest_root);
    CHECK(mkdir(np, 0755) == 0);
    snprintf(np, sizeof np, "%s/a/b/c.txt", nest_root);
    CHECK(touch(np));
    snprintf(np, sizeof np, "%s/a/keep", nest_root);
    CHECK(mkdir(np, 0755) == 0);
    snprintf(np, sizeof np, "%s/a/keep/show.txt", nest_root);
    CHECK(touch(np));
    afe_index_db *nest = afe_index_new(nest_root);
    CHECK(nest != NULL);
    CHECK(afe_index_build(nest, NULL) == AFE_INDEX_OK);
    n = run_search(nest, "b", out, 512);
    CHECK(find_name(out, n, "b") == 1);
    /* 两次浅刷新只替换父目录记录。追加后重载，未变的子目录不能一起消失。 */
    CHECK(afe_index_save(nest, saved, false) == AFE_INDEX_OK);
    const char *parent_only[] = { "a" };
    bool shallow[] = { false };
    for (int pass = 0; pass < 2; pass++)
        CHECK(afe_index_refresh(nest, parent_only, shallow, 1, NULL) == AFE_INDEX_OK);
    CHECK(afe_index_save(nest, saved, true) == AFE_INDEX_OK);
    CHECK(afe_index_load(nest, saved, &meta) == AFE_INDEX_OK && !meta.needs_rebuild);
    CHECK(run_search(nest, "c.txt", out, 512) == 1);
    /* 浅刷新不能把保留的后代从总预算中扣掉。 */
    afe_index_opts limited = { .max_entries = afe_index_entry_count(nest) };
    const char *twice[] = {"a", "a"};
    bool direct[] = {false, false};
    CHECK(afe_index_refresh(nest, twice, direct, 2, &limited) == AFE_INDEX_OK);
    CHECK(!afe_index_incomplete(nest));
    snprintf(np, sizeof np, "%s/a/added", nest_root);
    CHECK(touch(np));
    CHECK(afe_index_refresh(nest, parent_only, NULL, 1, &limited) == AFE_INDEX_OK);
    CHECK(afe_index_entry_count(nest) <= limited.max_entries && afe_index_incomplete(nest));
    CHECK(unlink(np) == 0);
    CHECK(afe_index_load(nest, saved, &meta) == AFE_INDEX_OK);
    CHECK(afe_index_remove_subtree(nest, "a/b"));
    /* 显式删除仍要写墓碑，重载不能复活，兄弟目录也不受影响。 */
    CHECK(afe_index_save(nest, saved, true) == AFE_INDEX_OK);
    CHECK(afe_index_load(nest, saved, &meta) == AFE_INDEX_OK && !meta.needs_rebuild);
    n = run_search(nest, "b", out, 512);
    CHECK(find_name(out, n, "b") == 0);
    n = run_search(nest, "c.txt", out, 512);
    CHECK(find_name(out, n, "c.txt") == 0);
    n = run_search(nest, "show.txt", out, 512);
    CHECK(find_name(out, n, "show.txt") == 1);
    char nest_ex[AFE_PATH_MAX];
    snprintf(nest_ex, sizeof nest_ex, "%s/a/b", nest_root);
    const char *nest_excludes[] = { nest_ex };
    afe_index_opts nopts = { .excludes = nest_excludes, .exclude_count = 1 };
    afe_index_db *nex = afe_index_new(nest_root);
    CHECK(nex != NULL);
    CHECK(afe_index_build(nex, &nopts) == AFE_INDEX_OK);
    n = run_search(nex, "b", out, 512);
    CHECK(find_name(out, n, "b") == 0);
    n = run_search(nex, "show.txt", out, 512);
    CHECK(find_name(out, n, "show.txt") == 1);
    afe_index_free(nex);
    afe_index_free(nest);
    snprintf(np, sizeof np, "rm -rf '%s'", nest_root);
    CHECK(system(np) == 0);

    /* max_depth=1 时只记录根的子项、不再递归；已知但没展开的目录名仍要能搜到。 */
    char depth_root[] = "/tmp/afe-index-depth.XXXXXX";
    CHECK(mkdtemp(depth_root) != NULL);
    snprintf(np, sizeof np, "%s/empty", depth_root);
    CHECK(mkdir(np, 0755) == 0);
    afe_index_db *depthdb = afe_index_new(depth_root);
    CHECK(depthdb != NULL);
    afe_index_opts dopts = { .max_depth = 1 };
    CHECK(afe_index_build(depthdb, &dopts) == AFE_INDEX_OK);
    n = run_search(depthdb, "empty", out, 512);
    CHECK(find_name(out, n, "empty") == 1);
    afe_index_free(depthdb);
    snprintf(np, sizeof np, "rm -rf '%s'", depth_root);
    CHECK(system(np) == 0);

    afe_index_db *loaded = afe_index_new(root);
    CHECK(loaded != NULL);
    CHECK(afe_index_load(loaded, file, &meta) == AFE_INDEX_OK);
    afe_index_db *other = afe_index_new("/another-root");
    CHECK(other && afe_index_load(other, file, &meta) == AFE_INDEX_ERR_CORRUPT);
    CHECK(meta.corrupt && !strcmp(afe_index_db_root(other), "/another-root"));
    afe_index_free(other);
    snprintf(p, sizeof p, "%s/missing.idx", root);
    CHECK(afe_index_load(loaded, p, &meta) == AFE_INDEX_ERR_MISSING);
    CHECK(!meta.present && afe_index_entry_count(loaded) == afe_index_entry_count(db));
    CHECK(afe_index_load(loaded, file, &meta) == AFE_INDEX_OK);
    CHECK(!meta.needs_rebuild && !meta.needs_rewrite);
    CHECK(afe_index_entry_count(loaded) == afe_index_entry_count(db));
    n = run_search(loaded, "deep", out, 512);
    CHECK(find_name(out, n, "deep.txt") == 1);
    bool changed = false;
    CHECK(afe_index_root_available(loaded, &changed) && !changed);

    /* 每条记录/每个文件都算预算：两个普通文件的目录设置上限 2 后不能全进索引。 */
    char budget_root[] = "/tmp/afe-index-budget.XXXXXX";
    CHECK(mkdtemp(budget_root) != NULL);
    char bp[AFE_PATH_MAX];
    for (int i = 0; i < 5; i++) {
        snprintf(bp, sizeof bp, "%s/f%d.txt", budget_root, i);
        CHECK(touch(bp));
    }
    afe_index_opts bopts = { .max_entries = 2 };
    afe_index_db *budget = afe_index_new(budget_root);
    CHECK(budget != NULL);
    afe_index_status bst = afe_index_build(budget, &bopts);
    if (bst != AFE_INDEX_OK) fprintf(stderr, "budget build: %d\n", (int)bst);
    CHECK(bst == AFE_INDEX_OK);
    CHECK(afe_index_entry_count(budget) <= 2);
    CHECK(afe_index_incomplete(budget));
    afe_index_free(budget);
    snprintf(bp, sizeof bp, "rm -rf '%s'", budget_root);
    CHECK(system(bp) == 0);

    /* 增量预算要把数据库里已经有的条目算进去，而不是每次从零重新数。 */
    char inc_root[] = "/tmp/afe-index-incbudget.XXXXXX";
    CHECK(mkdtemp(inc_root) != NULL);
    for (int i = 0; i < 4; i++) {
        snprintf(bp, sizeof bp, "%s/base%d.txt", inc_root, i);
        CHECK(touch(bp));
    }
    afe_index_opts iopts = { .max_entries = 4 };
    afe_index_db *incdb = afe_index_new(inc_root);
    CHECK(incdb != NULL);
    CHECK(afe_index_build(incdb, &iopts) == AFE_INDEX_OK);
    CHECK(afe_index_entry_count(incdb) == 4);
    for (int i = 0; i < 4; i++) {
        snprintf(bp, sizeof bp, "%s/new%d.txt", inc_root, i);
        CHECK(touch(bp));
    }
    const char *incdir[] = { "" };
    bool incsub[] = { false };
    CHECK(afe_index_refresh(incdb, incdir, incsub, 1, &iopts) == AFE_INDEX_OK);
    CHECK(afe_index_entry_count(incdb) <= 4);
    CHECK(afe_index_incomplete(incdb));
    afe_index_free(incdb);
    snprintf(bp, sizeof bp, "rm -rf '%s'", inc_root);
    CHECK(system(bp) == 0);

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
    /* 临时文件创建失败后，追加重试仍要包含所有待提交变更。 */
    snprintf(p, sizeof p, "%s/alpha.txt/fail.idx", root);
    CHECK(afe_index_save(db, p, false) == AFE_INDEX_ERR_IO);
    CHECK(afe_index_save(db, file, true) == AFE_INDEX_OK);
    afe_index_status reload_status = afe_index_load(loaded, file, &meta);
    if (reload_status != AFE_INDEX_OK) fprintf(stderr, "reload after append: %d\n", (int)reload_status);
    CHECK(reload_status == AFE_INDEX_OK);
    CHECK(!meta.needs_rebuild && !meta.needs_rewrite);
    n = run_search(loaded, "deep.txt", out, 512);
    CHECK(find_name(out, n, "deep.txt") == 0);
    n = run_search(loaded, "deep2", out, 512);
    CHECK(find_name(out, n, "deep2.txt") == 1);
    n = run_search(loaded, "keep", out, 512);
    CHECK(find_name(out, n, "keep.txt") == 1);

    /* 压缩后目录哈希仍指向正确的记录，后续追加可重载。 */
    for (int i = 0; i < 64; i++)
        CHECK(afe_index_refresh(loaded, dirs, subtree, 1, NULL) == AFE_INDEX_OK);
    CHECK(afe_index_save(loaded, file, false) == AFE_INDEX_OK);
    CHECK(afe_index_record_count(loaded) == afe_index_dir_count(loaded));
    CHECK(afe_index_refresh(loaded, dirs, subtree, 1, NULL) == AFE_INDEX_OK);
    CHECK(afe_index_save(loaded, file, true) == AFE_INDEX_OK);
    CHECK(afe_index_load(loaded, file, &meta) == AFE_INDEX_OK);
    CHECK(!meta.needs_rebuild && run_search(loaded, "deep2", out, 512) == 1);

    /* 事件丢失/权限变化标记不完整会写进头里。 */
    afe_index_set_incomplete(loaded, true);
    CHECK(afe_index_save(loaded, file, false) == AFE_INDEX_OK);
    CHECK(afe_index_read_meta(file, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);

    /* 首次保存零记录快照可以创建文件，之后即使没有记录也要核对基线。 */
    afe_index_db *empty = afe_index_new(root);
    CHECK(empty && afe_index_save(empty, saved, true) == AFE_INDEX_OK);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK && !meta.records);
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    CHECK(afe_index_save(empty, saved, true) == AFE_INDEX_ERR_IO);
    CHECK(afe_index_save(loaded, saved, true) == AFE_INDEX_ERR_IO);
    afe_index_free(empty);

    /* 只允许追加一个字节，同时禁止创建临时文件。恢复后原对象应能重试。 */
    if (can_deny) {
        struct stat before, after;
        struct rlimit limit;
        CHECK(!stat(saved, &before) && !getrlimit(RLIMIT_FSIZE, &limit));
        CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
        CHECK(afe_index_refresh(loaded, dirs, subtree, 1, NULL) == AFE_INDEX_OK);
        struct rlimit small = limit;
        small.rlim_cur = (rlim_t)before.st_size + 1;
        void (*prev)(int) = signal(SIGXFSZ, SIG_IGN);
        CHECK(prev != SIG_ERR && !chmod(root, 0500) && !setrlimit(RLIMIT_FSIZE, &small));
        afe_index_status partial = afe_index_save(loaded, saved, true);
        CHECK(!setrlimit(RLIMIT_FSIZE, &limit) && !chmod(root, 0700));
        CHECK(signal(SIGXFSZ, prev) != SIG_ERR);
        CHECK(partial == AFE_INDEX_ERR_IO && !stat(saved, &after));
        CHECK(after.st_size == before.st_size + 1);
        CHECK(afe_index_save(loaded, saved, true) == AFE_INDEX_OK);
        CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
        CHECK(!meta.needs_rebuild && !meta.needs_rewrite && run_search(loaded, "deep2", out, 512) == 1);
    }

    /* 即使新旧文件长度相同，原文件的追加水位也不能套用到替换后的文件。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    CHECK(afe_index_save(loaded, saved, true) == AFE_INDEX_ERR_IO);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    CHECK(truncate(saved, 0) == 0);
    CHECK(afe_index_save(loaded, saved, true) == AFE_INDEX_ERR_IO);
    struct stat untouched;
    CHECK(!stat(saved, &untouched) && untouched.st_size == 0);

    /* 未提交尾巴不参与校验，无论够不够一条记录头，都只需重写。 */
    for (int bytes = 1; bytes <= 18; bytes += 17) {
        CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
        FILE *extra = fopen(saved, "ab");
        CHECK(extra && fwrite("trailing-junk-here", 1, bytes, extra) == (size_t)bytes);
        CHECK(!fclose(extra));
        CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
        CHECK(meta.needs_rewrite && !meta.needs_rebuild && !meta.corrupt);
        CHECK(run_search(loaded, "deep2", out, 512) == 1);
        CHECK(afe_index_save(loaded, saved, true) == AFE_INDEX_OK);
        CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
        CHECK(!meta.needs_rebuild && !meta.needs_rewrite);
    }

    /* 损坏：改中间一条记录里的字节，校验失败必须报损坏，而不是当成尾部截断。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    FILE *fp = fopen(saved, "r+b");
    CHECK(fp != NULL);
    CHECK(fseek(fp, 72 + (long)strlen(root) + 16, SEEK_SET) == 0);
    int original = fgetc(fp);
    CHECK(original != EOF);
    CHECK(fseek(fp, 72 + (long)strlen(root) + 16, SEEK_SET) == 0);
    CHECK(fputc(original ^ 0x5a, fp) != EOF);
    CHECK(fclose(fp) == 0);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_ERR_CORRUPT);
    CHECK(meta.corrupt && run_search(loaded, "deep2", out, 512) == 1);

    /* 头部声明的记录多于实际记录（恰好在两条记录之间截断）也必须标不完整并要求重写。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    fp = fopen(saved, "rb");
    CHECK(fp != NULL);
    long record_at = 72 + (long)strlen(root);
    CHECK(fseek(fp, record_at + 4, SEEK_SET) == 0);
    uint8_t body_len_bytes[4];
    CHECK(fread(body_len_bytes, 1, sizeof body_len_bytes, fp) == sizeof body_len_bytes);
    CHECK(fclose(fp) == 0);
    long body_len = (long)body_len_bytes[0] | ((long)body_len_bytes[1] << 8) |
                    ((long)body_len_bytes[2] << 16) | ((long)body_len_bytes[3] << 24);
    CHECK(body_len > 0);
    CHECK(truncate(saved, record_at + 12 + body_len) == 0);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);
    CHECK(meta.needs_rebuild);
    CHECK(afe_index_incomplete(loaded));

    /* 只剩固定头也必须标不完整，不能当成空索引静默成功。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    CHECK(truncate(saved, 72 + (long)strlen(root)) == 0);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);
    CHECK(meta.needs_rebuild);
    CHECK(meta.records == 0);
    CHECK(afe_index_entry_count(loaded) == 0);

    /* 尾部残缺：保留前面的记录，标记不完整。 */
    CHECK(afe_index_save(db, saved, false) == AFE_INDEX_OK);
    struct stat tst;
    CHECK(stat(saved, &tst) == 0);
    CHECK(truncate(saved, tst.st_size - 5) == 0);
    CHECK(afe_index_load(loaded, saved, &meta) == AFE_INDEX_OK);
    CHECK(meta.incomplete);
    CHECK(meta.needs_rebuild);

    /* 提前取消和中途取消都不能替换已有的完整快照。 */
    CHECK(afe_index_load(loaded, file, &meta) == AFE_INDEX_OK);
    afe_index_set_times(loaded, 123, 456);
    volatile int cancel = 1;
    afe_index_opts opts = { .cancel = &cancel };
    bool changed2 = false;
    CHECK(afe_index_build(loaded, &opts) == AFE_INDEX_ERR_CANCELLED);
    CHECK(afe_index_entry_count(loaded) == meta.entries);
    cancel = 0;
    opts.progress = stop_after_dir;
    opts.progress_user = (void *)&cancel;
    CHECK(afe_index_build(loaded, &opts) == AFE_INDEX_ERR_CANCELLED);
    CHECK(afe_index_entry_count(loaded) == meta.entries);
    CHECK(afe_index_last_full_sec(loaded) == 123 && afe_index_last_update_sec(loaded) == 456);
    CHECK(afe_index_root_available(loaded, &changed2) && !changed2);
    CHECK(run_search(loaded, "deep2", out, 512) == 1);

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
        char pr_root[] = "/tmp/afe-index-permex.XXXXXX";
        CHECK(mkdtemp(pr_root) != NULL);
        char pp[AFE_PATH_MAX], pr_old[AFE_PATH_MAX], pr_new[AFE_PATH_MAX];
        snprintf(pp, sizeof pp, "%s/private", pr_root);
        CHECK(mkdir(pp, 0755) == 0);
        snprintf(pp, sizeof pp, "%s/private/secret", pr_root);
        CHECK(mkdir(pp, 0755) == 0);
        snprintf(pp, sizeof pp, "%s/private/secret/a.txt", pr_root);
        CHECK(touch(pp));
        snprintf(pp, sizeof pp, "%s/private/open", pr_root);
        CHECK(mkdir(pp, 0755) == 0);
        snprintf(pp, sizeof pp, "%s/private/open/keep.txt", pr_root);
        CHECK(touch(pp));
        snprintf(pr_old, sizeof pr_old, "%s-old.idx", pr_root);
        snprintf(pr_new, sizeof pr_new, "%s-new.idx", pr_root);
        afe_index_db *pr_seed = afe_index_new(pr_root);
        CHECK(pr_seed != NULL);
        CHECK(afe_index_build(pr_seed, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_save(pr_seed, pr_old, false) == AFE_INDEX_OK);
        afe_index_free(pr_seed);
        char pr_ex[AFE_PATH_MAX];
        snprintf(pr_ex, sizeof pr_ex, "%s/private/secret", pr_root);
        const char *pr_excludes[] = { pr_ex };
        afe_index_opts popts = { .excludes = pr_excludes, .exclude_count = 1 };
        snprintf(pp, sizeof pp, "%s/private", pr_root);
        CHECK(chmod(pp, 0000) == 0);

        afe_index_db *pr_build = afe_index_new(pr_root);
        CHECK(pr_build != NULL);
        CHECK(afe_index_load(pr_build, pr_old, &meta) == AFE_INDEX_OK);
        CHECK(afe_index_build(pr_build, &popts) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(pr_build));
        n = run_search(pr_build, "secret", out, 512);
        CHECK(find_name(out, n, "secret") == 0);
        n = run_search(pr_build, "a.txt", out, 512);
        CHECK(find_name(out, n, "a.txt") == 0);
        n = run_search(pr_build, "keep.txt", out, 512);
        CHECK(find_name(out, n, "keep.txt") == 1);
        CHECK(afe_index_save(pr_build, pr_new, false) == AFE_INDEX_OK);
        afe_index_free(pr_build);
        afe_index_db *pr_reload = afe_index_new(pr_root);
        CHECK(pr_reload != NULL);
        CHECK(afe_index_load(pr_reload, pr_new, &meta) == AFE_INDEX_OK);
        n = run_search(pr_reload, "secret", out, 512);
        CHECK(find_name(out, n, "secret") == 0);
        n = run_search(pr_reload, "keep.txt", out, 512);
        CHECK(find_name(out, n, "keep.txt") == 1);

        /* 子树刷新在权限拒绝时同样按当前排除规则恢复旧记录。 */
        afe_index_free(pr_reload);
        pr_reload = afe_index_new(pr_root);
        CHECK(pr_reload != NULL);
        CHECK(afe_index_load(pr_reload, pr_old, &meta) == AFE_INDEX_OK);
        const char *pr_dirs[] = { "private" };
        bool pr_sub[] = { true };
        CHECK(afe_index_refresh(pr_reload, pr_dirs, pr_sub, 1, &popts) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(pr_reload));
        n = run_search(pr_reload, "secret", out, 512);
        CHECK(find_name(out, n, "secret") == 0);
        n = run_search(pr_reload, "a.txt", out, 512);
        CHECK(find_name(out, n, "a.txt") == 0);
        n = run_search(pr_reload, "keep.txt", out, 512);
        CHECK(find_name(out, n, "keep.txt") == 1);
        afe_index_free(pr_reload);
        CHECK(chmod(pp, 0755) == 0);
        snprintf(pp, sizeof pp, "rm -rf '%s' '%s' '%s'", pr_root, pr_old, pr_new);
        CHECK(system(pp) == 0);

        /* 恢复旧子树也要计入 max_entries：放不下就不恢复整棵，不能先超限再记账。 */
        char bg_root[] = "/tmp/afe-index-budget.XXXXXX";
        CHECK(mkdtemp(bg_root) != NULL);
        char bp[AFE_PATH_MAX], bfile[AFE_PATH_MAX];
        snprintf(bp, sizeof bp, "%s/locked", bg_root);
        CHECK(mkdir(bp, 0755) == 0);
        snprintf(bp, sizeof bp, "%s/locked/a.txt", bg_root);
        CHECK(touch(bp));
        snprintf(bp, sizeof bp, "%s/locked/b.txt", bg_root);
        CHECK(touch(bp));
        snprintf(bp, sizeof bp, "%s/open.txt", bg_root);
        CHECK(touch(bp));
        snprintf(bfile, sizeof bfile, "%s/budget.idx", bg_root);
        afe_index_db *bg_seed = afe_index_new(bg_root);
        CHECK(bg_seed != NULL);
        CHECK(afe_index_build(bg_seed, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_save(bg_seed, bfile, false) == AFE_INDEX_OK);
        afe_index_free(bg_seed);
        snprintf(bp, sizeof bp, "%s/locked", bg_root);
        CHECK(chmod(bp, 0000) == 0);

        afe_index_db *bg_low = afe_index_new(bg_root);
        CHECK(bg_low != NULL);
        CHECK(afe_index_load(bg_low, bfile, &meta) == AFE_INDEX_OK);
        afe_index_opts bg3 = { .max_entries = 2 };
        CHECK(afe_index_build(bg_low, &bg3) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(bg_low));
        CHECK(afe_index_entry_count(bg_low) <= 2);
        n = run_search(bg_low, "a.txt", out, 512);
        CHECK(find_name(out, n, "a.txt") == 0);
        afe_index_free(bg_low);

        afe_index_db *bg_fit = afe_index_new(bg_root);
        CHECK(bg_fit != NULL);
        CHECK(afe_index_load(bg_fit, bfile, &meta) == AFE_INDEX_OK);
        afe_index_opts bg4 = { .max_entries = 3 };
        CHECK(afe_index_build(bg_fit, &bg4) == AFE_INDEX_OK);
        CHECK(afe_index_entry_count(bg_fit) <= 3);
        n = run_search(bg_fit, "a.txt", out, 512);
        CHECK(find_name(out, n, "a.txt") == 1);
        afe_index_free(bg_fit);
        CHECK(chmod(bp, 0755) == 0);
        snprintf(bp, sizeof bp, "rm -rf '%s' '%s'", bg_root, bfile);
        CHECK(system(bp) == 0);

        /* 恢复旧子树失败（NOMEM）必须把错误传给调用者，不能把半恢复结果当成功保存。 */
        char nr_root[] = "/tmp/afe-index-restorefail.XXXXXX";
        CHECK(mkdtemp(nr_root) != NULL);
        char nrp[AFE_PATH_MAX], nrf[AFE_PATH_MAX];
        snprintf(nrp, sizeof nrp, "%s/locked", nr_root);
        CHECK(mkdir(nrp, 0755) == 0);
        snprintf(nrp, sizeof nrp, "%s/locked/old.txt", nr_root);
        CHECK(touch(nrp));
        snprintf(nrp, sizeof nrp, "%s/open", nr_root);
        CHECK(mkdir(nrp, 0755) == 0);
        snprintf(nrp, sizeof nrp, "%s/open/ok.txt", nr_root);
        CHECK(touch(nrp));
        snprintf(nrf, sizeof nrf, "%s/fail.idx", nr_root);
        afe_index_db *nr_seed = afe_index_new(nr_root);
        CHECK(nr_seed != NULL);
        CHECK(afe_index_build(nr_seed, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_save(nr_seed, nrf, false) == AFE_INDEX_OK);
        afe_index_free(nr_seed);
        snprintf(nrp, sizeof nrp, "%s/locked", nr_root);
        CHECK(chmod(nrp, 0000) == 0);
        afe_index_db *nr_build = afe_index_new(nr_root);
        CHECK(nr_build != NULL);
        CHECK(afe_index_load(nr_build, nrf, &meta) == AFE_INDEX_OK);
        CHECK(setenv("AFE_INDEX_TEST_FAIL_RESTORE_REL", "locked", 1) == 0);
        CHECK(afe_index_build(nr_build, NULL) == AFE_INDEX_ERR_NOMEM);
        CHECK(unsetenv("AFE_INDEX_TEST_FAIL_RESTORE_REL") == 0);
        afe_index_free(nr_build);
        afe_index_db *nr_check = afe_index_new(nr_root);
        CHECK(nr_check != NULL);
        CHECK(afe_index_load(nr_check, nrf, &meta) == AFE_INDEX_OK);
        n = run_search(nr_check, "old.txt", out, 512);
        CHECK(find_name(out, n, "old.txt") == 1);
        afe_index_free(nr_check);
        afe_index_db *nr_refresh = afe_index_new(nr_root);
        CHECK(nr_refresh != NULL);
        CHECK(afe_index_load(nr_refresh, nrf, &meta) == AFE_INDEX_OK);
        const char *nr_dirs[] = { "locked" };
        bool nr_sub[] = { true };
        CHECK(setenv("AFE_INDEX_TEST_FAIL_RESTORE_REL", "locked", 1) == 0);
        CHECK(afe_index_refresh(nr_refresh, nr_dirs, nr_sub, 1, NULL) == AFE_INDEX_ERR_NOMEM);
        CHECK(unsetenv("AFE_INDEX_TEST_FAIL_RESTORE_REL") == 0);
        afe_index_free(nr_refresh);
        CHECK(chmod(nrp, 0755) == 0);
        snprintf(nrp, sizeof nrp, "rm -rf '%s'", nr_root);
        CHECK(system(nrp) == 0);

        afe_index_db *permdb = afe_index_new(root);
        CHECK(permdb != NULL);
        CHECK(afe_index_build(permdb, NULL) == AFE_INDEX_OK);
        snprintf(p, sizeof p, "%s/sub", root);
        CHECK(chmod(p, 0000) == 0);
        afe_index_set_times(permdb, 12345, 12345);
        CHECK(afe_index_build(permdb, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(permdb));
        CHECK(afe_index_last_full_sec(permdb) == 12345);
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

    if (can_deny) {
        char protect_root[] = "/tmp/afe-index-protect.XXXXXX";
        CHECK(mkdtemp(protect_root) != NULL);
        char pp[AFE_PATH_MAX];
        snprintf(pp, sizeof pp, "%s/a.txt", protect_root);
        CHECK(touch(pp));
        snprintf(pp, sizeof pp, "%s/sub", protect_root);
        CHECK(mkdir(pp, 0755) == 0);
        snprintf(pp, sizeof pp, "%s/sub/b.txt", protect_root);
        CHECK(touch(pp));
        afe_index_db *protect = afe_index_new(protect_root);
        CHECK(protect != NULL);
        CHECK(afe_index_build(protect, NULL) == AFE_INDEX_OK);
        CHECK(chmod(protect_root, 0000) == 0);
        const char *rootdir[] = { "" };
        bool root_sub[] = { false };
        CHECK(afe_index_refresh(protect, rootdir, root_sub, 1, NULL) == AFE_INDEX_OK);
        CHECK(afe_index_incomplete(protect));
        n = run_search(protect, "b.txt", out, 512);
        CHECK(find_name(out, n, "b.txt") == 1);
        CHECK(chmod(protect_root, 0755) == 0);
        afe_index_free(protect);
        snprintf(pp, sizeof pp, "rm -rf '%s'", protect_root);
        CHECK(system(pp) == 0);
    }

    /* 刷新目录被换成指向根外的符号链接：不读链接目标，且旧名字由上次索引兜底。 */
    char outside[] = "/tmp/afe-index-outside.XXXXXX";
    CHECK(mkdtemp(outside) != NULL);
    char op[AFE_PATH_MAX];
    snprintf(op, sizeof op, "%s/leak.txt", outside);
    CHECK(touch(op));
    snprintf(p, sizeof p, "%s/swapdir", root);
    CHECK(mkdir(p, 0755) == 0);
    snprintf(p, sizeof p, "%s/swapdir/old.txt", root);
    CHECK(touch(p));
    afe_index_db *symdb = afe_index_new(root);
    CHECK(symdb != NULL);
    CHECK(afe_index_build(symdb, NULL) == AFE_INDEX_OK);
    snprintf(p, sizeof p, "%s/swapdir", root);
    char moved[AFE_PATH_MAX];
    snprintf(moved, sizeof moved, "%s/swapdir.real", root);
    CHECK(rename(p, moved) == 0);
    CHECK(symlink(outside, p) == 0);
    const char *swap[] = { "swapdir" };
    bool swap_sub[] = { true };
    CHECK(afe_index_refresh(symdb, swap, swap_sub, 1, NULL) == AFE_INDEX_OK);
    CHECK(afe_index_incomplete(symdb));
    n = run_search(symdb, "leak", out, 512);
    CHECK(find_name(out, n, "leak.txt") == 0);
    n = run_search(symdb, "old.txt", out, 512);
    if (n == 0) fprintf(stderr, "symlink refresh lost old.txt (entries=%llu dirs=%llu)\n",
                        (unsigned long long)afe_index_entry_count(symdb),
                        (unsigned long long)afe_index_dir_count(symdb));
    CHECK(find_name(out, n, "old.txt") == 1);
    afe_index_free(symdb);
    snprintf(op, sizeof op, "rm -rf '%s'", outside);
    CHECK(system(op) == 0);

    /* 授权根本身被换成链接：不再把它当成同一个根，也不跟到链接目标重建。 */
    char link_root[] = "/tmp/afe-index-rootlink.XXXXXX";
    CHECK(mkdtemp(link_root) != NULL);
    char lp[AFE_PATH_MAX];
    snprintf(lp, sizeof lp, "%s/inside.txt", link_root);
    CHECK(touch(lp));
    afe_index_db *linkdb = afe_index_new(link_root);
    CHECK(linkdb != NULL);
    CHECK(afe_index_build(linkdb, NULL) == AFE_INDEX_OK);
    char real_root[AFE_PATH_MAX];
    snprintf(real_root, sizeof real_root, "%s.real", link_root);
    CHECK(rename(link_root, real_root) == 0);
    CHECK(symlink(real_root, link_root) == 0);
    bool link_changed = false;
    CHECK(!afe_index_root_available(linkdb, &link_changed));
    CHECK(link_changed);
    CHECK(afe_index_build(linkdb, NULL) == AFE_INDEX_ERR_DENIED);
    n = run_search(linkdb, "inside.txt", out, 512);
    CHECK(find_name(out, n, "inside.txt") == 1);
    afe_index_free(linkdb);
    snprintf(lp, sizeof lp, "rm -rf '%s' '%s'", link_root, real_root);
    CHECK(system(lp) == 0);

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
