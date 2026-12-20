#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

/* 无窗口测试。构造固定的目录快照，日期按本地时间解释。 */
#include "../src/fs.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static bool touch(const char *path) {
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    bool ok = fputs("x\n", fp) >= 0 && fclose(fp) == 0;
    return ok;
}

static int entry_index(const afe_dir *d, const char *name) {
    for (int i = 0; i < d->count; ++i)
        if (!strcmp(afe_entry_name(d, i), name)) return i;
    return -1;
}

int main(void) {
    char saved_cwd[AFE_PATH_MAX];
    CHECK(getcwd(saved_cwd, sizeof saved_cwd));
    const char *old_home = getenv("HOME");
    char saved_home[AFE_PATH_MAX];
    if (old_home) snprintf(saved_home, sizeof saved_home, "%s", old_home);

    char tmp[] = "/tmp/afe-fs-test.XXXXXX";
    CHECK(mkdtemp(tmp) != NULL);
    char root[AFE_PATH_MAX];
    CHECK(realpath(tmp, root) != NULL);
    char home_dir[AFE_PATH_MAX], work_dir[AFE_PATH_MAX], project_dir[AFE_PATH_MAX];
    char a_dir[AFE_PATH_MAX], ab_dir[AFE_PATH_MAX], file_path[AFE_PATH_MAX];
    snprintf(home_dir, sizeof home_dir, "%s/home", root);
    snprintf(work_dir, sizeof work_dir, "%s/work", home_dir);
    snprintf(project_dir, sizeof project_dir, "%s/project", work_dir);
    snprintf(a_dir, sizeof a_dir, "%s/a", work_dir);
    snprintf(ab_dir, sizeof ab_dir, "%s/a/b", work_dir);
    CHECK(mkdir(home_dir, 0700) == 0);
    CHECK(mkdir(work_dir, 0700) == 0);
    CHECK(mkdir(project_dir, 0700) == 0);
    CHECK(mkdir(a_dir, 0700) == 0);
    CHECK(mkdir(ab_dir, 0700) == 0);
    snprintf(file_path, sizeof file_path, "%s/a.txt", project_dir);
    CHECK(touch(file_path));
    CHECK(setenv("HOME", home_dir, 1) == 0);
    CHECK(chdir(project_dir) == 0);

    afe_dir reload = {0};
    CHECK(afe_dir_load(&reload, ".", -1) == AFE_LOAD_OK);
    CHECK(afe_dir_load(&reload, reload.path, -1) == AFE_LOAD_OK);
    CHECK(!strcmp(reload.path, "."));
    volatile int stop = 1;
    CHECK(!afe_dir_rebuild_cancelable(&reload, AFE_SORT_NAME, false, NULL, true, NULL, &stop));
    CHECK(!reload.view_count);
    CHECK(!reload.cache_valid);
    CHECK(afe_dir_load_cancelable(&reload, ".", -1, &stop) == AFE_LOAD_CANCELLED);
    CHECK(!reload.loaded && !reload.items && !reload.count);
    stop = 0;
    CHECK(afe_dir_load_cancelable(&reload, ".", -1, &stop) == AFE_LOAD_OK);
    CHECK(afe_dir_rebuild_cancelable(&reload, AFE_SORT_NAME, false, NULL, true, NULL, &stop));
    CHECK(reload.count == reload.view_count);
    char cwd[AFE_PATH_MAX];
    CHECK(getcwd(cwd, sizeof cwd));
    CHECK(!strcmp(cwd, project_dir));
    CHECK(!strcmp(afe_entry_subdir(&reload, 0), "work/project"));
    CHECK(afe_entry_depth(&reload, 0) == 2);
    afe_dir absolute = {0};
    CHECK(afe_dir_load(&absolute, cwd, -1) == AFE_LOAD_OK);
    CHECK(absolute.count == reload.count);
    CHECK(!strcmp(afe_entry_subdir(&absolute, 0), afe_entry_subdir(&reload, 0)));
    CHECK(afe_entry_depth(&absolute, 0) == afe_entry_depth(&reload, 0));
    afe_dir_free(&absolute);

    char dotted[AFE_PATH_MAX];
    snprintf(dotted, sizeof dotted, "%s/home/work/a/b/../../project", root);
    afe_dir normalized_absolute = {0};
    CHECK(afe_dir_load(&normalized_absolute, dotted, -1) == AFE_LOAD_OK);
    CHECK(!strcmp(afe_entry_subdir(&normalized_absolute, 0), "work/project"));
    CHECK(afe_entry_depth(&normalized_absolute, 0) == 2);
    afe_dir_free(&normalized_absolute);

    char cross_root[AFE_PATH_MAX];
    size_t used = 0;
    for (int i = 0; i < 16; i++) {
        memcpy(cross_root + used, "../", 3);
        used += 3;
    }
    size_t cwd_len = strlen(cwd);
    CHECK(used + cwd_len < sizeof cross_root);
    memcpy(cross_root + used, cwd + 1, cwd_len);
    cross_root[used + cwd_len] = 0;
    afe_dir crossed = {0};
    CHECK(afe_dir_load(&crossed, cross_root, -1) == AFE_LOAD_OK);
    CHECK(crossed.count == reload.count);
    CHECK(!strcmp(afe_entry_subdir(&crossed, 0), afe_entry_subdir(&reload, 0)));
    CHECK(afe_entry_depth(&crossed, 0) == afe_entry_depth(&reload, 0));
    afe_dir_free(&crossed);

    const char *root_paths[] = {"/", "/.", "/.."};
    int root_count = -1;
    for (size_t i = 0; i < sizeof root_paths / sizeof root_paths[0]; i++) {
        afe_dir at_root = {0};
        CHECK(afe_dir_load(&at_root, root_paths[i], -1) == AFE_LOAD_OK);
        if (root_count < 0) root_count = at_root.count;
        CHECK(at_root.count == root_count);
        CHECK(!strcmp(afe_entry_subdir(&at_root, 0), "."));
        CHECK(afe_entry_depth(&at_root, 0) == 0);
        afe_dir_free(&at_root);
    }

    char home[AFE_PATH_MAX];
    snprintf(home, sizeof home, "%s/", project_dir);
    CHECK(setenv("HOME", home, 1) == 0);
    afe_dir athome = {0};
    CHECK(afe_dir_load(&athome, project_dir, -1) == AFE_LOAD_OK);
    CHECK(athome.count > 0);
    CHECK(!strcmp(afe_entry_subdir(&athome, 0), "."));
    CHECK(afe_entry_depth(&athome, 0) == 0);
    afe_dir_free(&athome);

    const char *fold_names[] = {"File 2.txt", "FILE 10.txt", "file 1.txt"};
    char fold_path[AFE_PATH_MAX];
    snprintf(fold_path, sizeof fold_path, "%s/fold", project_dir);
    CHECK(mkdir(fold_path, 0755) == 0);
    for (size_t i = 0; i < sizeof fold_names / sizeof fold_names[0]; ++i) {
        char fold_file[AFE_PATH_MAX];
        snprintf(fold_file, sizeof fold_file, "%s/%s", fold_path, fold_names[i]);
        CHECK(touch(fold_file));
    }
    afe_dir fold_dir = {0};
    CHECK(afe_dir_load(&fold_dir, fold_path, -1) == AFE_LOAD_OK);
    int file1 = entry_index(&fold_dir, "file 1.txt");
    int file10 = entry_index(&fold_dir, "FILE 10.txt");
    int file2 = entry_index(&fold_dir, "File 2.txt");
    CHECK(file1 >= 0 && file10 >= 0 && file2 >= 0 && file1 != file10 && file10 != file2);
    afe_dir_rebuild_view(&fold_dir, AFE_SORT_NAME, false, NULL, false, NULL);
    CHECK(fold_dir.view_count == 3);
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[0]), "file 1.txt"));
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[1]), "File 2.txt"));
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[2]), "FILE 10.txt"));
    unsigned view_revision = fold_dir.view_revision;
    afe_dir_rebuild_view(&fold_dir, AFE_SORT_NAME, false, "FILE", false, NULL);
    CHECK(fold_dir.view_count == 3 && fold_dir.view_revision == view_revision + 1);
    afe_dir_rebuild_view(&fold_dir, AFE_SORT_NAME, false, "FILE 1", false, NULL);
    CHECK(fold_dir.view_count == 2);
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[0]), "file 1.txt"));
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[1]), "FILE 10.txt"));
    CHECK(fold_dir.view_revision == view_revision + 2);
    afe_dir_rebuild_view(&fold_dir, AFE_SORT_NAME, false, "FILE 10", false, NULL);
    CHECK(fold_dir.view_count == 1);
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[0]), "FILE 10.txt"));
    CHECK(fold_dir.view_revision == view_revision + 3);
    afe_dir_rebuild_view(&fold_dir, AFE_SORT_NAME, false, "FILE 10.", false, NULL);
    CHECK(fold_dir.view_count == 1);
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[0]), "FILE 10.txt"));
    CHECK(afe_view_row_of_item(&fold_dir, file10) == 0);
    CHECK(afe_view_row_of_item(&fold_dir, file1) == -1);
    CHECK(fold_dir.view_revision == view_revision + 4);
    stop = 1;
    CHECK(!afe_dir_rebuild_cancelable(&fold_dir, AFE_SORT_NAME, false, "FILE 10.t",
                                      false, NULL, &stop));
    CHECK(fold_dir.view_count == 0 && fold_dir.view_revision == view_revision + 4);
    stop = 0;
    CHECK(afe_dir_rebuild_cancelable(&fold_dir, AFE_SORT_NAME, false, "FILE 10.t",
                                     false, NULL, &stop));
    CHECK(fold_dir.view_count == 1);
    CHECK(!strcmp(afe_entry_name(&fold_dir, fold_dir.view[0]), "FILE 10.txt"));
    CHECK(fold_dir.view_revision == view_revision + 5);
    afe_dir_free(&fold_dir);
    if (old_home) CHECK(setenv("HOME", saved_home, 1) == 0);
    else CHECK(unsetenv("HOME") == 0);
    CHECK(chdir(saved_cwd) == 0);

    afe_dir snapshot = {0};
    afe_dir_share_entries(&snapshot, &reload);
    CHECK(snapshot.items == reload.items && snapshot.names == reload.names &&
          snapshot.fold_names == reload.fold_names && !snapshot.view);
    afe_dir_free(&reload);
    afe_dir_rebuild_view(&snapshot, AFE_SORT_SIZE, true, NULL, true, NULL);
    CHECK(snapshot.view_count == snapshot.count && snapshot.count > 0);
    afe_dir_free(&snapshot);

    afe_dir patched = {0};
    CHECK(afe_dir_load(&patched, project_dir, -1) == AFE_LOAD_OK);
    CHECK(afe_dir_patch_child(&patched, "patch-missing", true, NULL) == AFE_PATCH_UNCHANGED);
    CHECK(afe_dir_patch_child(&patched, "patch-missing", false, NULL) == AFE_PATCH_FALLBACK);
    CHECK(afe_dir_patch_child(&patched, "bad/name", false, NULL) == AFE_PATCH_FALLBACK);
    snprintf(file_path, sizeof file_path, "%s/patch-new", project_dir);
    int fd = open(file_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "1234567890", 10) == 10);
    CHECK(close(fd) == 0);
    int item = -1;
    CHECK(afe_dir_patch_child(&patched, "patch-new", false, &item) == AFE_PATCH_ADDED);
    CHECK(item == entry_index(&patched, "patch-new") && item >= 0);
    CHECK(patched.items[item].size == 10 && (patched.items[item].mode & 07777) == 0600);
    CHECK(patched.items[item].subdir_len && patched.items[item].depth > 0);

    snprintf(file_path, sizeof file_path, "%s/patch-link", project_dir);
    CHECK(symlink("patch-new", file_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-link", false, &item) == AFE_PATCH_ADDED);
    item = entry_index(&patched, "patch-link");
    CHECK(item >= 0 && patched.items[item].is_link && !patched.items[item].is_dir);
    CHECK(patched.items[item].kind == AFE_KIND_LINK && patched.items[item].size == 10);

    char moved_path[AFE_PATH_MAX];
    snprintf(moved_path, sizeof moved_path, "%s/patch-renamed", project_dir);
    snprintf(file_path, sizeof file_path, "%s/patch-new", project_dir);
    CHECK(rename(file_path, moved_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-new", true, NULL) == AFE_PATCH_REMOVED);
    CHECK(entry_index(&patched, "patch-new") < 0);
    CHECK(afe_dir_patch_child(&patched, "patch-renamed", false, NULL) == AFE_PATCH_ADDED);
    CHECK(entry_index(&patched, "patch-renamed") >= 0);

    CHECK(chmod(moved_path, 0644) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-renamed", false, NULL) == AFE_PATCH_REPLACED);
    item = entry_index(&patched, "patch-renamed");
    CHECK(item >= 0 && (patched.items[item].mode & 07777) == 0644);
    CHECK(unlink(moved_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-renamed", true, NULL) == AFE_PATCH_REMOVED);
    snprintf(file_path, sizeof file_path, "%s/patch-link", project_dir);
    CHECK(unlink(file_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-link", true, NULL) == AFE_PATCH_REMOVED);
    afe_dir_free(&patched);

    /* 在实行夏令时的时区，这一天可能只有 23 小时。 */
    struct tm start = {.tm_year = 124, .tm_mon = 2, .tm_mday = 10, .tm_isdst = -1};
    struct tm next = {.tm_year = 124, .tm_mon = 2, .tm_mday = 11, .tm_isdst = -1};
    time_t first = mktime(&start), after = mktime(&next);
    const char *names[] = {"a.TXT", "b.txt", "c.txt", "d.txt", ".e.txt", "f.pdf", "sub"};
    afe_entry entries[] = {
        {.size = 10, .mtime = first}, {.size = 20, .mtime = after - 1},
        {.size = 15, .mtime = after}, {.size = 21, .mtime = first},
        {.size = 15, .mtime = first, .is_hidden = true},
        {.size = 15, .mtime = first}, {.is_dir = true}
    };
    char pool[256];
    afe_dir dir = {.items = entries, .names = pool, .count = sizeof entries / sizeof entries[0]};
    CHECK(dir.count == sizeof names / sizeof names[0]);
    for (int i = 0; i < dir.count; ++i) {
        afe_entry *e = &entries[i];
        e->kind = afe_kind_of(names[i], e->is_dir);
        e->name_off = dir.names_len;
        e->name_len = strlen(names[i]);
        dir.names_len += e->name_len + 1;
        CHECK(dir.names_len <= sizeof pool);
        memcpy(pool + e->name_off, names[i], e->name_len + 1);
    }
    const char *subdirs[] = {"z", "a", "a", "m", "z", "a", "z"};
    const uint16_t depths[] = {2, 1, 1, 3, 2, 1, 1};
    for (int i = 0; i < dir.count; ++i) {
        afe_entry *e = &entries[i];
        e->subdir_off = (uint32_t)dir.names_len;
        e->subdir_len = (uint32_t)strlen(subdirs[i]);
        e->depth = depths[i];
        dir.names_len += e->subdir_len + 1;
        CHECK(dir.names_len <= sizeof pool);
        memcpy(pool + e->subdir_off, subdirs[i], e->subdir_len + 1);
    }
    CHECK(!strcmp(afe_entry_subdir(&dir, 0), "z"));
    CHECK(afe_entry_depth(&dir, 3) == 3);

    afe_dir_rebuild_view(&dir, AFE_SORT_SIZE, true, NULL, false, NULL);
    CHECK(dir.view_count == 6 && dir.view[0] == 6 && dir.view[1] == 3);
    CHECK(afe_view_row_of_item(&dir, 4) == -1);
    afe_dir_rebuild_view(&dir, AFE_SORT_SUBDIR, false, NULL, true, NULL);
    CHECK(dir.view_count == 7);
    CHECK(dir.view[0] == 6);
    CHECK(dir.view[1] == 1 && dir.view[2] == 2 && dir.view[3] == 5);
    CHECK(dir.view[4] == 4 && dir.view[5] == 0 && dir.view[6] == 3);

    afe_filter f = {.type = AFE_TYPE_EXTENSION, .extension = "txt",
                    .date = AFE_DATE_CUSTOM, .start = {2024, 3, 10}, .end = {2024, 3, 10},
                    .size = AFE_SIZE_CUSTOM, .min_bytes = 10, .max_bytes = 20};
    afe_dir_rebuild_view(&dir, AFE_SORT_NAME, false, NULL, false, &f);
    CHECK(dir.view_count == 2 && dir.view[0] == 0 && dir.view[1] == 1);
    CHECK(dir.cache_valid && dir.cache_since != INT64_MIN && dir.cache_before != INT64_MAX);
    int64_t cached_since = dir.cache_since, cached_before = dir.cache_before;
    afe_filter wider = f;
    wider.end = (afe_date){2024, 3, 11};
    dir.cache_filter = wider;
    afe_dir_rebuild_view(&dir, AFE_SORT_NAME, false, "c.", false, &wider);
    CHECK(dir.view_count == 1 && dir.view[0] == 2);
    CHECK(dir.cache_before != cached_before);
    afe_dir_rebuild_view(&dir, AFE_SORT_NAME, false, "E.", true, &wider);
    CHECK(dir.view_count == 1 && dir.view[0] == 4);
    afe_dir_rebuild_view(&dir, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(dir.view_count == dir.count);
    CHECK(afe_view_row_of_item(&dir, 0) >= 0);
    CHECK(afe_view_row_of_item(&dir, dir.count) == -1);
    CHECK(afe_view_row_of_item(&dir, dir.view[0]) == 0);

    char cnt[32];
    afe_fmt_count(0, cnt, sizeof cnt); CHECK(!strcmp(cnt, "0"));
    afe_fmt_count(999, cnt, sizeof cnt); CHECK(!strcmp(cnt, "999"));
    afe_fmt_count(1000, cnt, sizeof cnt); CHECK(!strcmp(cnt, "1,000"));
    afe_fmt_count(123456789ull, cnt, sizeof cnt); CHECK(!strcmp(cnt, "123,456,789"));
    afe_fmt_count(123456789ull, cnt, 5); CHECK(!strcmp(cnt, "123,"));
    CHECK(afe_is_dot_name(".") && afe_is_dot_name(".."));
    CHECK(!afe_is_dot_name("...") && !afe_is_dot_name(".a") && !afe_is_dot_name("a"));
    free(dir.view);
    free(dir.view_tmp);
    free(dir.row_of);

    /* 十万项的后台排序能走完；取消标志一开始就置位时不发布半份视图。
     * 不靠线程和固定延时抢时序，后台任务的暂停/停止由 jobs_test 单独覆盖。 */
    enum { BIG = 200000 };
    afe_dir big = {0};
    big.items = calloc(BIG, sizeof *big.items);
    big.names = calloc((size_t)BIG * 9 + 16, 1);
    CHECK(big.items && big.names);
    big.count = big.cap = BIG;
    for (int i = 0; i < BIG; i++) {
        afe_entry *e = &big.items[i];
        e->name_off = (uint32_t)i * 9;
        e->name_len = 8;
        e->kind = AFE_KIND_FILE;
        e->size = (uint64_t)((i * 2654435761u) % 1000000);
        snprintf(big.names + e->name_off, 9, "f%06d", BIG - i);
        big.names_len += 9;
    }
    uint32_t subdir_off = (uint32_t)big.names_len;
    memcpy(big.names + subdir_off, "tmp/big", 8);
    big.names_len += 8;
    for (int i = 0; i < BIG; i++) {
        big.items[i].subdir_off = subdir_off;
        big.items[i].subdir_len = 7;
        big.items[i].depth = 2;
    }
    volatile int cancel = 0;
    CHECK(afe_dir_rebuild_cancelable(&big, AFE_SORT_SUBDIR, false, NULL, true, NULL, &cancel));
    CHECK(big.view_count == BIG);
    CHECK(big.cache_valid);
    CHECK(big.view[0] == BIG - 1 && big.view[BIG - 1] == 0);
    cancel = 1;
    CHECK(!afe_dir_rebuild_cancelable(&big, AFE_SORT_SIZE, false, NULL, true, NULL, &cancel));
    CHECK(!big.cache_valid);
    cancel = 0;
    CHECK(afe_dir_rebuild_cancelable(&big, AFE_SORT_SIZE, false, NULL, true, NULL, &cancel));
    CHECK(big.cache_valid && big.view_count == BIG);
    free(big.items);
    free(big.names);
    return 0;
}
