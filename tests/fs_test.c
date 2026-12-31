#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

/* 无窗口测试。构造固定的目录快照，日期按本地时间解释。 */
#include "../src/fs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static char tmp[] = "/tmp/afe-fs-test.XXXXXX";
static char saved_cwd[AFE_PATH_MAX];
static bool fixture_created;
static bool saved_cwd_valid;
static bool fail_root_rmdir_once;
static enum cleanup_case {
    TEST_CLEANUP_NONE,
    TEST_CLEANUP_SETUP,
    TEST_CLEANUP_ASSERT,
    TEST_CLEANUP_CLEANUP,
} cleanup_test_mode;

static int remove_tree(const char *path) {
    if (!afe_remove_tree(path)) return -1;
    return 0;
}

int afe_test_rmdir(const char *path) {
#ifdef rmdir
#undef rmdir
#endif
    extern int rmdir(const char *);
    if (fail_root_rmdir_once && !strcmp(path, tmp)) {
        fail_root_rmdir_once = false;
        errno = EIO;
        return -1;
    }
    return rmdir(path);
}

#ifndef rmdir
#define rmdir afe_test_rmdir
#endif

static int mark_cleanup_case(void) {
    printf("cleanup-test-reached:%d\n", cleanup_test_mode);
    return fflush(stdout);
}

static int cleanup_fixture(void) {
    if (!fixture_created) return 0;
    if (saved_cwd_valid && chdir(saved_cwd) != 0) return -1;
    if (remove_tree(tmp) != 0) return -1;
    fixture_created = false;
    return 0;
}

static void cleanup_fixture_at_exit(void) {
    if (cleanup_fixture() != 0)
        fprintf(stderr, "temporary fixture cleanup failed: %s: %s\n", tmp, strerror(errno));
}

static uint32_t stat_nsec(const struct stat *st) {
#if defined(__APPLE__)
    return (uint32_t)st->st_mtimespec.tv_nsec;
#else
    return (uint32_t)st->st_mtim.tv_nsec;
#endif
}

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

static bool view_matches(const afe_dir *a, const afe_dir *b) {
    if (a->view_count != b->view_count) return false;
    for (int i = 0; i < a->view_count; i++)
        if (strcmp(afe_entry_name(a, a->view[i]), afe_entry_name(b, b->view[i]))) return false;
    return true;
}

static bool view_matches_rebuild(afe_dir *d, afe_sort_key key, bool desc, const char *query,
                                 bool show_hidden, const afe_filter *filter) {
    int n = d->view_count;
    int *view = malloc((size_t)(n > 0 ? n : 1) * sizeof *view);
    int *row = malloc((size_t)(d->count > 0 ? d->count : 1) * sizeof *row);
    if (!view || !row) { free(view); free(row); return false; }
    if (n > 0) memcpy(view, d->view, (size_t)n * sizeof *view);
    if (d->count > 0) memcpy(row, d->row_of, (size_t)d->count * sizeof *row);
    d->cache_valid = false;
    afe_dir_rebuild_view(d, key, desc, query, show_hidden, filter);
    bool ok = d->view_count == n;
    if (ok && n > 0) ok = !memcmp(view, d->view, (size_t)n * sizeof *view);
    if (ok && d->count > 0) ok = !memcmp(row, d->row_of, (size_t)d->count * sizeof *row);
    free(view);
    free(row);
    return ok;
}

static void fake_child_stat(afe_child_stat *cs, bool exists, mode_t mode, uint64_t size,
                            int64_t mtime) {
    memset(cs, 0, sizeof *cs);
    cs->exists = exists;
    if (exists) {
        cs->st.st_mode = mode;
        cs->st.st_size = (off_t)size;
        cs->st.st_mtime = (time_t)mtime;
    } else {
        cs->err = ENOENT;
    }
}

static uint64_t fingerprint_mix(uint64_t h, const void *data, size_t n) {
    const unsigned char *p = data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t dir_fingerprint(const afe_dir *d) {
    uint64_t h = 1469598103934665603ull;
    h = fingerprint_mix(h, &d->count, sizeof d->count);
    h = fingerprint_mix(h, &d->n_dirs, sizeof d->n_dirs);
    h = fingerprint_mix(h, &d->n_files, sizeof d->n_files);
    h = fingerprint_mix(h, &d->n_links, sizeof d->n_links);
    h = fingerprint_mix(h, &d->view_count, sizeof d->view_count);
    h = fingerprint_mix(h, &d->view_revision, sizeof d->view_revision);
    for (int i = 0; i < d->count; i++) {
        const afe_entry *e = &d->items[i];
        h = fingerprint_mix(h, afe_entry_name(d, i), strlen(afe_entry_name(d, i)));
        h = fingerprint_mix(h, &e->size, sizeof e->size);
        h = fingerprint_mix(h, &e->mode, sizeof e->mode);
        h = fingerprint_mix(h, &e->mtime, sizeof e->mtime);
        h = fingerprint_mix(h, &e->kind, sizeof e->kind);
        bool flags[3] = {e->is_dir, e->is_link, e->is_hidden};
        h = fingerprint_mix(h, flags, sizeof flags);
    }
    for (int r = 0; r < d->view_count; r++)
        h = fingerprint_mix(h, &d->view[r], sizeof d->view[r]);
    for (int i = 0; i < d->count; i++)
        h = fingerprint_mix(h, &d->row_of[i], sizeof d->row_of[i]);
    return h;
}

static bool view_index_consistent(const afe_dir *d) {
    if (d->view_count != d->count) return false;
    for (int i = 0; i < d->count; i++) {
        int row = d->row_of[i];
        if (row < 0 || row >= d->view_count || d->view[row] != i) return false;
    }
    for (int r = 0; r < d->view_count; r++)
        if (d->view[r] < 0 || d->view[r] >= d->count || d->row_of[d->view[r]] != r) return false;
    return true;
}

static int check_cleanup_case(char *executable, char *mode, enum cleanup_case expected_mode) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        close(fds[1]);
        char *args[] = {executable, mode, NULL};
        execvp(executable, args);
        _exit(127);
    }
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
    }
    CHECK(pid >= 0);
    close(fds[1]);
    char path[AFE_PATH_MAX + 1];
    size_t used = 0;
    bool read_failed = false;
    while (used < sizeof path - 1) {
        ssize_t count = read(fds[0], path + used, sizeof path - 1 - used);
        if (count > 0) {
            used += (size_t)count;
            continue;
        }
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) read_failed = true;
        break;
    }
    int status;
    bool read_overflow = used == sizeof path - 1;
    while (read_overflow) {
        char discard[128];
        ssize_t count = read(fds[0], discard, sizeof discard);
        if (count > 0) continue;
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) read_failed = true;
        break;
    }
    close(fds[0]);
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    CHECK(!read_failed && waited == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 1);
    CHECK(used > 1 && !read_overflow);
    path[used] = 0;
    char *stage = memchr(path, '\n', used);
    char expected[64];
    snprintf(expected, sizeof expected, "\ncleanup-test-reached:%d\n", expected_mode);
    CHECK(stage && !strcmp(stage, expected));
    *stage = 0;
    struct stat st;
    errno = 0;
    CHECK(lstat(path, &st) != 0 && errno == ENOENT);
    return 0;
}

static int run_tests(char *executable) {
    CHECK(getcwd(saved_cwd, sizeof saved_cwd));
    saved_cwd_valid = true;
    const char *old_home = getenv("HOME");
    char saved_home[AFE_PATH_MAX];
    if (old_home) snprintf(saved_home, sizeof saved_home, "%s", old_home);

    CHECK(mkdtemp(tmp) != NULL);
    fixture_created = true;
    if (cleanup_test_mode != TEST_CLEANUP_NONE) {
        printf("%s\n", tmp);
        CHECK(fflush(stdout) == 0);
    }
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
    if (cleanup_test_mode == TEST_CLEANUP_SETUP) CHECK(mark_cleanup_case() == 0);
    CHECK(cleanup_test_mode != TEST_CLEANUP_SETUP && mkdir(work_dir, 0700) == 0);
    CHECK(mkdir(project_dir, 0700) == 0);
    CHECK(mkdir(a_dir, 0700) == 0);
    CHECK(mkdir(ab_dir, 0700) == 0);
    snprintf(file_path, sizeof file_path, "%s/a.txt", project_dir);
    CHECK(touch(file_path));
    CHECK(setenv("HOME", home_dir, 1) == 0);
    CHECK(chdir(project_dir) == 0);
    if (cleanup_test_mode == TEST_CLEANUP_ASSERT) CHECK(mark_cleanup_case() == 0);
    CHECK(cleanup_test_mode != TEST_CLEANUP_ASSERT);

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
    int links0 = patched.n_links;
    CHECK(afe_dir_patch_child(&patched, "patch-missing", true, NULL, NULL) == AFE_PATCH_UNCHANGED);
    CHECK(afe_dir_patch_child(&patched, "patch-missing", false, NULL, NULL) == AFE_PATCH_UNCHANGED);
    CHECK(afe_dir_patch_child(&patched, "bad/name", false, NULL, NULL) == AFE_PATCH_FALLBACK);
    snprintf(file_path, sizeof file_path, "%s/patch-new", project_dir);
    int fd = open(file_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, "1234567890", 10) == 10);
    CHECK(close(fd) == 0);
    struct timespec times[2] = {{1700000000, 0}, {1700000000, 100000000}};
    CHECK(utimensat(AT_FDCWD, file_path, times, 0) == 0);
    int item = -1;
    CHECK(afe_dir_patch_child(&patched, "patch-new", false, &item, NULL) == AFE_PATCH_ADDED);
    CHECK(item == entry_index(&patched, "patch-new") && item >= 0);
    CHECK(patched.items[item].size == 10 && (patched.items[item].mode & 07777) == 0600);
    CHECK(patched.items[item].mtime_nsec == 100000000);
    times[1].tv_nsec = 800000000;
    CHECK(utimensat(AT_FDCWD, file_path, times, 0) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-new", false, &item, NULL) == AFE_PATCH_REPLACED);
    CHECK(patched.items[item].mtime == 1700000000 && patched.items[item].mtime_nsec == 800000000);
    afe_dir fresh = {0};
    CHECK(afe_dir_load(&fresh, project_dir, -1) == AFE_LOAD_OK);
    int fresh_item = entry_index(&fresh, "patch-new");
    CHECK(fresh_item >= 0 && fresh.items[fresh_item].mtime_nsec == patched.items[item].mtime_nsec);
    afe_dir_free(&fresh);
    CHECK(patched.items[item].subdir_len && patched.items[item].depth > 0);

    snprintf(file_path, sizeof file_path, "%s/patch-link", project_dir);
    CHECK(symlink("patch-new", file_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-link", false, &item, NULL) == AFE_PATCH_ADDED);
    item = entry_index(&patched, "patch-link");
    CHECK(item >= 0 && patched.items[item].is_link && !patched.items[item].is_dir);
    CHECK(patched.items[item].kind == AFE_KIND_LINK && patched.items[item].size == 10);
    CHECK(patched.n_links == links0 + 1);

    char moved_path[AFE_PATH_MAX];
    snprintf(moved_path, sizeof moved_path, "%s/patch-renamed", project_dir);
    snprintf(file_path, sizeof file_path, "%s/patch-new", project_dir);
    CHECK(rename(file_path, moved_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-new", true, NULL, NULL) == AFE_PATCH_REMOVED);
    CHECK(entry_index(&patched, "patch-new") < 0);
    CHECK(afe_dir_patch_child(&patched, "patch-renamed", false, NULL, NULL) == AFE_PATCH_ADDED);
    CHECK(entry_index(&patched, "patch-renamed") >= 0);

    CHECK(chmod(moved_path, 0644) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-renamed", false, NULL, NULL) == AFE_PATCH_REPLACED);
    item = entry_index(&patched, "patch-renamed");
    CHECK(item >= 0 && (patched.items[item].mode & 07777) == 0644);
    CHECK(unlink(moved_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-renamed", true, NULL, NULL) == AFE_PATCH_REMOVED);
    snprintf(file_path, sizeof file_path, "%s/patch-link", project_dir);
    CHECK(unlink(file_path) == 0);
    CHECK(afe_dir_patch_child(&patched, "patch-link", true, NULL, NULL) == AFE_PATCH_REMOVED);
    CHECK(patched.n_links == links0);
    afe_dir_free(&patched);

    /* 直接子项补进条目表后，视图索引也要增量跟上，结果和整表重排一致。 */
    char view_path[AFE_PATH_MAX], view_file[AFE_PATH_MAX];
    snprintf(view_path, sizeof view_path, "%s/view", work_dir);
    CHECK(mkdir(view_path, 0700) == 0);
    const char *view_names[] = {"b.txt", "d.txt", "A.txt"};
    for (int i = 0; i < 3; i++) {
        snprintf(view_file, sizeof view_file, "%s/%s", view_path, view_names[i]);
        CHECK(touch(view_file));
    }
    afe_dir view_dir = {0};
    CHECK(afe_dir_load(&view_dir, view_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&view_dir, AFE_SORT_NAME, false, NULL, true, NULL);
    const char *want_view[] = {"A.txt", "b.txt", "d.txt"};
    CHECK(view_dir.view_count == 3);
    for (int i = 0; i < 3; i++) CHECK(!strcmp(afe_entry_name(&view_dir, view_dir.view[i]), want_view[i]));

    snprintf(view_file, sizeof view_file, "%s/c.txt", view_path);
    CHECK(touch(view_file));
    uint64_t old_size = 0;
    CHECK(afe_dir_patch_child(&view_dir, "c.txt", false, &item, &old_size) == AFE_PATCH_ADDED);
    afe_dir_view_patch(&view_dir, AFE_PATCH_ADDED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    const char *want_insert[] = {"A.txt", "b.txt", "c.txt", "d.txt"};
    CHECK(view_dir.view_count == 4);
    for (int i = 0; i < 4; i++) CHECK(!strcmp(afe_entry_name(&view_dir, view_dir.view[i]), want_insert[i]));

    char view_renamed[AFE_PATH_MAX];
    snprintf(view_file, sizeof view_file, "%s/d.txt", view_path);
    snprintf(view_renamed, sizeof view_renamed, "%s/e.txt", view_path);
    CHECK(rename(view_file, view_renamed) == 0);
    CHECK(afe_dir_patch_child(&view_dir, "d.txt", true, &item, &old_size) == AFE_PATCH_REMOVED);
    CHECK(old_size > 0);
    afe_dir_view_patch(&view_dir, AFE_PATCH_REMOVED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(afe_dir_patch_child(&view_dir, "e.txt", false, &item, &old_size) == AFE_PATCH_ADDED);
    afe_dir_view_patch(&view_dir, AFE_PATCH_ADDED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    const char *want_rename[] = {"A.txt", "b.txt", "c.txt", "e.txt"};
    CHECK(view_dir.view_count == 4);
    for (int i = 0; i < 4; i++) CHECK(!strcmp(afe_entry_name(&view_dir, view_dir.view[i]), want_rename[i]));

    snprintf(view_file, sizeof view_file, "%s/b.txt", view_path);
    CHECK(chmod(view_file, 0600) == 0);
    afe_dir_rebuild_view(&view_dir, AFE_SORT_SIZE, true, NULL, true, NULL);
    CHECK(afe_dir_patch_child(&view_dir, "b.txt", false, &item, &old_size) == AFE_PATCH_REPLACED);
    afe_dir_view_patch(&view_dir, AFE_PATCH_REPLACED, item, AFE_SORT_SIZE, true, NULL, true, NULL);
    int incremental_view[4], incremental_rows[4];
    memcpy(incremental_view, view_dir.view, (size_t)view_dir.view_count * sizeof *view_dir.view);
    memcpy(incremental_rows, view_dir.row_of, (size_t)view_dir.count * sizeof *view_dir.row_of);
    afe_dir_rebuild_view(&view_dir, AFE_SORT_SIZE, true, NULL, true, NULL);
    CHECK(view_dir.view_count == 4);
    CHECK(!memcmp(incremental_view, view_dir.view, (size_t)view_dir.view_count * sizeof *view_dir.view));
    CHECK(!memcmp(incremental_rows, view_dir.row_of, (size_t)view_dir.count * sizeof *view_dir.row_of));

    snprintf(view_file, sizeof view_file, "%s/A.txt", view_path);
    CHECK(unlink(view_file) == 0);
    CHECK(afe_dir_patch_child(&view_dir, "A.txt", true, &item, &old_size) == AFE_PATCH_REMOVED);
    afe_dir_view_patch(&view_dir, AFE_PATCH_REMOVED, item, AFE_SORT_SIZE, true, NULL, true, NULL);
    const char *want_removed[] = {"e.txt", "c.txt", "b.txt"};
    CHECK(view_dir.view_count == 3);
    for (int i = 0; i < 3; i++) CHECK(!strcmp(afe_entry_name(&view_dir, view_dir.view[i]), want_removed[i]));
    CHECK(entry_index(&view_dir, "A.txt") < 0);

    /* 修改后不再满足大小筛选：旧行被移除时版本也要涨。 */
    afe_filter small = {.size = AFE_SIZE_UNDER_1MB};
    afe_dir_rebuild_view(&view_dir, AFE_SORT_SIZE, true, NULL, true, &small);
    CHECK(view_dir.view_count == 3);
    unsigned rev = view_dir.view_revision;
    snprintf(view_file, sizeof view_file, "%s/b.txt", view_path);
    CHECK(truncate(view_file, 1000000) == 0);
    CHECK(afe_dir_patch_child(&view_dir, "b.txt", false, &item, &old_size) == AFE_PATCH_REPLACED);
    afe_dir_view_patch(&view_dir, AFE_PATCH_REPLACED, item, AFE_SORT_SIZE, true, NULL, true, &small);
    CHECK(view_dir.view_count == 2);
    CHECK(view_dir.view_revision != rev);
    CHECK(afe_view_row_of_item(&view_dir, item) < 0);

    /* 相对日期边界变了（例如跨过午夜）：不能拿新边界只补一个名字。 */
    afe_dir_rebuild_view(&view_dir, AFE_SORT_SIZE, true, NULL, true, NULL);
    view_dir.cache_since = 1;
    view_dir.cache_before = 2;
    snprintf(view_file, sizeof view_file, "%s/c.txt", view_path);
    CHECK(chmod(view_file, 0640) == 0);
    CHECK(afe_dir_patch_child(&view_dir, "c.txt", false, &item, &old_size) == AFE_PATCH_REPLACED);
    CHECK(!afe_dir_view_patch(&view_dir, AFE_PATCH_REPLACED, item, AFE_SORT_SIZE, true, NULL, true, NULL));
    CHECK(view_dir.view_count == 3);
    CHECK(view_dir.cache_since == 1 && view_dir.cache_before == 2);

    /* 条目表还被后台索引共享时不能原地改。 */
    afe_dir shared = {0};
    afe_dir_share_entries(&shared, &view_dir);
    CHECK(afe_dir_patch_child(&view_dir, "c.txt", false, NULL, NULL) == AFE_PATCH_FALLBACK);
    afe_dir_free(&shared);
    afe_dir_free(&view_dir);

    /* 目录权限读不了：没法核对直接子项，必须回退整目录。 */
    char perm_path[AFE_PATH_MAX];
    snprintf(perm_path, sizeof perm_path, "%s/perm", work_dir);
    CHECK(mkdir(perm_path, 0700) == 0);
    snprintf(view_file, sizeof view_file, "%s/inside.txt", perm_path);
    CHECK(touch(view_file));
    afe_dir perm_dir = {0};
    CHECK(afe_dir_load(&perm_dir, perm_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&perm_dir, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(chmod(perm_path, 0000) == 0);
    CHECK(afe_dir_patch_child(&perm_dir, "inside.txt", false, NULL, NULL) == AFE_PATCH_FALLBACK);
    CHECK(chmod(perm_path, 0700) == 0);
    afe_dir_free(&perm_dir);

    /* 条目多时监听补条目走名字索引；建索引、扩容、删除后的下标都对得上。 */
    char idx_path[AFE_PATH_MAX], idx_file[AFE_PATH_MAX];
    snprintf(idx_path, sizeof idx_path, "%s/indexed", work_dir);
    CHECK(mkdir(idx_path, 0700) == 0);
    for (int i = 0; i < 40; i++) {
        snprintf(idx_file, sizeof idx_file, "%s/f%02d", idx_path, i);
        CHECK(touch(idx_file));
    }
    afe_dir idx_dir = {0};
    CHECK(afe_dir_load(&idx_dir, idx_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&idx_dir, AFE_SORT_NAME, false, NULL, true, NULL);
    snprintf(idx_file, sizeof idx_file, "%s/f07", idx_path);
    CHECK(chmod(idx_file, 0600) == 0);
    CHECK(afe_dir_patch_child(&idx_dir, "f07", false, &item, &old_size) == AFE_PATCH_REPLACED);
    afe_dir_view_patch(&idx_dir, AFE_PATCH_REPLACED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK((idx_dir.items[item].mode & 07777) == 0600);
    for (int i = 0; i < 6; i++) {
        char idx_name[16];
        snprintf(idx_file, sizeof idx_file, "%s/g%02d", idx_path, i);
        snprintf(idx_name, sizeof idx_name, "g%02d", i);
        CHECK(touch(idx_file));
        CHECK(afe_dir_patch_child(&idx_dir, idx_name, false, &item, &old_size) == AFE_PATCH_ADDED);
        afe_dir_view_patch(&idx_dir, AFE_PATCH_ADDED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    }
    snprintf(idx_file, sizeof idx_file, "%s/f10", idx_path);
    CHECK(unlink(idx_file) == 0);
    CHECK(afe_dir_patch_child(&idx_dir, "f10", true, &item, &old_size) == AFE_PATCH_REMOVED);
    afe_dir_view_patch(&idx_dir, AFE_PATCH_REMOVED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(entry_index(&idx_dir, "f10") < 0);
    CHECK(entry_index(&idx_dir, "g05") >= 0 && idx_dir.count == 45);
    snprintf(idx_file, sizeof idx_file, "%s/f39", idx_path);
    CHECK(chmod(idx_file, 0640) == 0);
    CHECK(afe_dir_patch_child(&idx_dir, "f39", false, &item, &old_size) == AFE_PATCH_REPLACED);
    afe_dir_view_patch(&idx_dir, AFE_PATCH_REPLACED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK((idx_dir.items[item].mode & 07777) == 0640);
    /* 墓碑把空槽吃光时，找不存在的名字也要能收手（不能绕着探测圈转）。 */
    for (int i = 0; i < idx_dir.name_index_cap; i++) idx_dir.name_index[i] = -2;
    CHECK(afe_dir_patch_child(&idx_dir, "not-there", false, NULL, NULL) == AFE_PATCH_UNCHANGED);
    afe_dir_free(&idx_dir);

    /* 逐项插入撞到重建阈值：重建必须包含刚追加的新条目，后续查询能立刻找到它；
     * 删一批再加一批后名字索引也要保持完整，不靠“重建后补插”造成重复槽位。 */
    char ni_path[AFE_PATH_MAX], ni_file[AFE_PATH_MAX];
    snprintf(ni_path, sizeof ni_path, "%s/index-rebuild", work_dir);
    CHECK(mkdir(ni_path, 0700) == 0);
    for (int i = 0; i < 63; i++) {
        snprintf(ni_file, sizeof ni_file, "%s/e%02d", ni_path, i);
        CHECK(touch(ni_file));
    }
    afe_dir ni_dir = {0};
    CHECK(afe_dir_load(&ni_dir, ni_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&ni_dir, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(afe_dir_patch_apply_begin(&ni_dir));
    CHECK(ni_dir.name_index && ni_dir.name_index_cap == 128);
    snprintf(ni_file, sizeof ni_file, "%s/e63", ni_path);
    CHECK(touch(ni_file));
    CHECK(afe_dir_patch_child(&ni_dir, "e63", false, &item, &old_size) == AFE_PATCH_ADDED);
    CHECK(item == ni_dir.count - 1);
    CHECK(ni_dir.name_index_cap == 256);
    afe_child_stat ni_cs;
    afe_patch_plan ni_plan;
    fake_child_stat(&ni_cs, true, S_IFREG | 0644, 2, 1);
    CHECK(afe_dir_patch_plan_child(&ni_dir, "e63", &ni_cs, false, &ni_plan) == AFE_PATCH_REPLACED);
    CHECK(ni_plan.item == item);
    CHECK(afe_dir_patch_plan_child(&ni_dir, "missing-after-rebuild", &ni_cs, false, &ni_plan) ==
          AFE_PATCH_ADDED);
    CHECK(ni_plan.item == -1);
    for (int i = 0; i < 24; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "e%02d", i);
        snprintf(ni_file, sizeof ni_file, "%s/%s", ni_path, nm);
        CHECK(unlink(ni_file) == 0);
        afe_child_stat gone;
        fake_child_stat(&gone, false, 0, 0, 0);
        CHECK(afe_dir_patch_child_stat(&ni_dir, nm, &gone, true, &item, &old_size) ==
              AFE_PATCH_REMOVED);
    }
    for (int i = 0; i < 24; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "n%02d", i);
        CHECK(afe_dir_patch_child_stat(&ni_dir, nm, &ni_cs, false, &item, &old_size) ==
              AFE_PATCH_ADDED);
    }
    for (int i = 0; i < 24; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "n%02d", i);
        CHECK(afe_dir_patch_plan_child(&ni_dir, nm, &ni_cs, false, &ni_plan) == AFE_PATCH_REPLACED);
    }
    for (int i = 24; i < 64; i++) {
        char nm[16];
        if (i == 63) snprintf(nm, sizeof nm, "e63");
        else snprintf(nm, sizeof nm, "e%02d", i);
        CHECK(afe_dir_patch_plan_child(&ni_dir, nm, &ni_cs, false, &ni_plan) == AFE_PATCH_REPLACED);
    }
    for (int i = 0; i < 24; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "e%02d", i);
        CHECK(afe_dir_patch_plan_child(&ni_dir, nm, &ni_cs, false, &ni_plan) == AFE_PATCH_ADDED);
    }
    afe_dir_free(&ni_dir);

    /* 批量补丁把名字索引推过重建阈值：重建后每个条目只占一个槽，删除/替换/新增都能查到。 */
    char nb_path[AFE_PATH_MAX], nb_file[AFE_PATH_MAX];
    snprintf(nb_path, sizeof nb_path, "%s/index-batch-rebuild", work_dir);
    CHECK(mkdir(nb_path, 0700) == 0);
    for (int i = 0; i < 63; i++) {
        snprintf(nb_file, sizeof nb_file, "%s/e%02d", nb_path, i);
        CHECK(touch(nb_file));
    }
    afe_dir nb = {0};
    CHECK(afe_dir_load(&nb, nb_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&nb, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(afe_dir_patch_apply_begin(&nb));
    CHECK(nb.name_index && nb.name_index_cap == 128);
    enum { NB_REMOVE = 10, NB_REPLACE = 5, NB_ADD = 20,
           NB_N = NB_REMOVE + NB_REPLACE + NB_ADD, NB_AFTER = 63 - NB_REMOVE + NB_ADD };
    const char *nb_names[NB_N];
    char nb_buf[NB_N][16];
    afe_child_stat nb_stats[NB_N];
    afe_patch_plan nb_plans[NB_N];
    for (int i = 0; i < NB_N; i++) {
        nb_names[i] = nb_buf[i];
        afe_patch_status want;
        if (i < NB_REMOVE) {
            snprintf(nb_buf[i], sizeof nb_buf[i], "e%02d", i);
            fake_child_stat(&nb_stats[i], false, 0, 0, 0);
            want = AFE_PATCH_REMOVED;
        } else if (i < NB_REMOVE + NB_REPLACE) {
            snprintf(nb_buf[i], sizeof nb_buf[i], "e%02d", i);
            fake_child_stat(&nb_stats[i], true, S_IFREG | 0644, 100, 1700100000);
            want = AFE_PATCH_REPLACED;
        } else {
            snprintf(nb_buf[i], sizeof nb_buf[i], "k%02d", i - NB_REMOVE - NB_REPLACE);
            fake_child_stat(&nb_stats[i], true, S_IFREG | 0644, 100, 1700100000);
            want = AFE_PATCH_ADDED;
        }
        CHECK(afe_dir_patch_plan_child(&nb, nb_names[i], &nb_stats[i], i < NB_REMOVE,
                                       &nb_plans[i]) == want);
    }
    int nb_remap[63];
    CHECK(afe_dir_patch_apply_batch(&nb, nb_names, nb_stats, nb_plans, NB_N,
                                    AFE_SORT_NAME, false, NULL, true, NULL, nb_remap));
    CHECK(nb.count == NB_AFTER);
    CHECK(nb.name_index && nb.name_index_cap == 256 && nb.name_index_tombs == 0);
    int nb_seen[NB_AFTER];
    memset(nb_seen, 0, sizeof nb_seen);
    int nb_slots = 0;
    for (int s = 0; s < nb.name_index_cap; s++) {
        int v = nb.name_index[s];
        if (v < 0) continue;
        CHECK(v < nb.count && !nb_seen[v]);
        nb_seen[v] = 1;
        nb_slots++;
    }
    CHECK(nb_slots == nb.count);
    afe_child_stat nb_cs;
    fake_child_stat(&nb_cs, true, S_IFREG | 0644, 1, 1);
    afe_patch_plan nb_plan;
    for (int i = 0; i < NB_REMOVE; i++) {
        snprintf(nb_buf[i], sizeof nb_buf[i], "e%02d", i);
        CHECK(afe_dir_patch_plan_child(&nb, nb_buf[i], &nb_cs, false, &nb_plan) == AFE_PATCH_ADDED);
    }
    for (int i = NB_REMOVE; i < NB_REMOVE + NB_REPLACE; i++)
        CHECK(afe_dir_patch_plan_child(&nb, nb_buf[i], &nb_cs, false, &nb_plan) ==
              AFE_PATCH_REPLACED);
    for (int i = NB_REMOVE + NB_REPLACE; i < NB_N; i++)
        CHECK(afe_dir_patch_plan_child(&nb, nb_buf[i], &nb_cs, false, &nb_plan) ==
              AFE_PATCH_REPLACED);
    for (int i = NB_REMOVE + NB_REPLACE; i < 63; i++) {
        char nm[16];
        snprintf(nm, sizeof nm, "e%02d", i);
        CHECK(afe_dir_patch_plan_child(&nb, nm, &nb_cs, false, &nb_plan) == AFE_PATCH_REPLACED);
    }
    CHECK(view_matches_rebuild(&nb, AFE_SORT_NAME, false, NULL, true, NULL));
    afe_dir_free(&nb);

    /* 一批事件同时改名/新建：先按计划全部规划，再先补后删，删除按下标降序。 */
    char batch_path[AFE_PATH_MAX], batch_file[AFE_PATH_MAX];
    snprintf(batch_path, sizeof batch_path, "%s/batch", work_dir);
    CHECK(mkdir(batch_path, 0700) == 0);
    const char *batch_old[] = {"a.txt", "b.txt", "c.txt", "d.txt", "e.txt", "f.txt", "g.txt", "h.txt"};
    for (int i = 0; i < 8; i++) {
        snprintf(batch_file, sizeof batch_file, "%s/%s", batch_path, batch_old[i]);
        CHECK(touch(batch_file));
    }
    afe_dir batch_dir = {0};
    CHECK(afe_dir_load(&batch_dir, batch_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&batch_dir, AFE_SORT_NAME, false, NULL, true, NULL);

    const char *batch_add[] = {"br-c.txt", "br-e.txt", "br-g.txt", "br-n1.txt", "br-n2.txt"};
    for (int i = 0; i < 5; i++) {
        snprintf(batch_file, sizeof batch_file, "%s/%s", batch_path, batch_add[i]);
        CHECK(touch(batch_file));
    }
    for (int i = 0; i < 8; i++) {
        if (i != 2 && i != 4 && i != 6) continue;
        snprintf(batch_file, sizeof batch_file, "%s/%s", batch_path, batch_old[i]);
        CHECK(unlink(batch_file) == 0);
    }

    const char *batch_events[] = {
        "c.txt", "br-c.txt", "e.txt", "br-e.txt", "g.txt", "br-g.txt",
        "br-n1.txt", "br-n2.txt",
    };
    const bool batch_want_remove[] = {true, false, true, false, true, false, false, false};
    enum { BATCH_N = 8 };
    afe_patch_plan batch_plans[BATCH_N];
    afe_child_stat batch_stats[BATCH_N];
    for (int i = 0; i < BATCH_N; i++) {
        memset(&batch_stats[i], 0, sizeof batch_stats[i]);
        snprintf(batch_file, sizeof batch_file, "%s/%s", batch_path, batch_events[i]);
        if (!batch_want_remove[i]) {
            CHECK(stat(batch_file, &batch_stats[i].st) == 0);
            batch_stats[i].exists = true;
        } else {
            batch_stats[i].err = ENOENT;
        }
        CHECK(afe_dir_patch_plan_child(&batch_dir, batch_events[i], &batch_stats[i],
                                       batch_want_remove[i], &batch_plans[i]) != AFE_PATCH_FALLBACK);
    }
    int batch_order[BATCH_N], batch_on = 0;
    for (int i = 0; i < BATCH_N; i++)
        if (batch_plans[i].status != AFE_PATCH_REMOVED) batch_order[batch_on++] = i;
    for (int item = batch_dir.count - 1; item >= 0; item--)
        for (int i = 0; i < BATCH_N; i++)
            if (batch_plans[i].status == AFE_PATCH_REMOVED && batch_plans[i].item == item)
                batch_order[batch_on++] = i;
    CHECK(batch_on == BATCH_N);
    for (int oi = 0; oi < BATCH_N; oi++) {
        int i = batch_order[oi];
        afe_patch_status status = afe_dir_patch_apply_plan(&batch_dir, batch_events[i],
                                                           &batch_stats[i], &batch_plans[i]);
        CHECK(status == batch_plans[i].status);
        int apply_item = status == AFE_PATCH_ADDED ? batch_dir.count - 1 : batch_plans[i].item;
        afe_dir_view_patch(&batch_dir, status, apply_item, AFE_SORT_NAME, false, NULL, true, NULL);
        CHECK(view_index_consistent(&batch_dir));
    }

    afe_dir batch_fresh = {0};
    CHECK(afe_dir_load(&batch_fresh, batch_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&batch_fresh, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(batch_dir.count == batch_fresh.count);
    CHECK(view_matches(&batch_dir, &batch_fresh));
    afe_dir_free(&batch_fresh);

    /* 空目录也要能把第一条增量补进视图（重建空目录时 row_of 还没分配）。 */
    char empty_path[AFE_PATH_MAX];
    snprintf(empty_path, sizeof empty_path, "%s/empty", work_dir);
    CHECK(mkdir(empty_path, 0700) == 0);
    afe_dir empty_dir = {0};
    CHECK(afe_dir_load(&empty_dir, empty_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&empty_dir, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(empty_dir.view_count == 0);
    snprintf(batch_file, sizeof batch_file, "%s/first.txt", empty_path);
    CHECK(touch(batch_file));
    CHECK(afe_dir_patch_child(&empty_dir, "first.txt", false, &item, &old_size) == AFE_PATCH_ADDED);
    afe_dir_view_patch(&empty_dir, AFE_PATCH_ADDED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(empty_dir.view_count == 1);
    CHECK(afe_view_row_of_item(&empty_dir, item) == 0);
    CHECK(!strcmp(afe_entry_name(&empty_dir, empty_dir.view[0]), "first.txt"));
    CHECK(unlink(batch_file) == 0);
    CHECK(afe_dir_patch_child(&empty_dir, "first.txt", true, &item, &old_size) == AFE_PATCH_REMOVED);
    afe_dir_view_patch(&empty_dir, AFE_PATCH_REMOVED, item, AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(empty_dir.view_count == 0);
    afe_dir_free(&empty_dir);

    /* 规划结果和返回值必须一致：UNCHANGED 的 plan 不能被当成 FALLBACK 去应用。 */
    afe_patch_plan unchanged_plan;
    afe_child_stat missing_stat;
    memset(&missing_stat, 0, sizeof missing_stat);
    missing_stat.err = ENOENT;
    CHECK(afe_dir_patch_plan_child(&batch_dir, "never-there", &missing_stat, false,
                                   &unchanged_plan) == AFE_PATCH_UNCHANGED);
    CHECK(unchanged_plan.status == AFE_PATCH_UNCHANGED);

    /* 快照里有、现在 lstat 不到：即使事件没带删除标记也按删除处理。 */
    snprintf(batch_file, sizeof batch_file, "%s/br-n1.txt", batch_path);
    CHECK(unlink(batch_file) == 0);
    CHECK(afe_dir_patch_plan_child(&batch_dir, "br-n1.txt", &missing_stat, false,
                                   &unchanged_plan) == AFE_PATCH_REMOVED);
    CHECK(afe_dir_patch_apply_plan(&batch_dir, "br-n1.txt", &missing_stat,
                                   &unchanged_plan) == AFE_PATCH_REMOVED);
    afe_dir_view_patch(&batch_dir, AFE_PATCH_REMOVED, unchanged_plan.item,
                       AFE_SORT_NAME, false, NULL, true, NULL);
    CHECK(entry_index(&batch_dir, "br-n1.txt") < 0);
    CHECK(view_index_consistent(&batch_dir));
    afe_dir_free(&batch_dir);

    /* 批量 API：条目表、名字索引、视图索引一次改完，结果必须与整表重排一致。 */
    char b2_path[AFE_PATH_MAX], b2_file[AFE_PATH_MAX];
    snprintf(b2_path, sizeof b2_path, "%s/batch-api", work_dir);
    CHECK(mkdir(b2_path, 0700) == 0);
    enum { B2_BASE = 40 };
    for (int i = 0; i < B2_BASE; i++) {
        snprintf(b2_file, sizeof b2_file, "%s/f%02d", b2_path, i);
        CHECK(touch(b2_file));
    }
    afe_dir b2 = {0};
    CHECK(afe_dir_load(&b2, b2_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&b2, AFE_SORT_SIZE, true, NULL, true, NULL);
    CHECK(afe_dir_patch_apply_begin(&b2));
    CHECK(b2.name_index && b2.name_index_cap == 128);
    char b2_old[B2_BASE][16];
    for (int i = 0; i < B2_BASE; i++)
        snprintf(b2_old[i], sizeof b2_old[i], "%s", afe_entry_name(&b2, i));

    const char *b2_names[] = {
        "f03", "f17", "f31", "f00", "f20", "f39",
        "g00", "g01", "g02", "g03", "g04",
    };
    const afe_patch_status b2_want[] = {
        AFE_PATCH_REMOVED, AFE_PATCH_REMOVED, AFE_PATCH_REMOVED,
        AFE_PATCH_REPLACED, AFE_PATCH_REPLACED, AFE_PATCH_REPLACED,
        AFE_PATCH_ADDED, AFE_PATCH_ADDED, AFE_PATCH_ADDED, AFE_PATCH_ADDED, AFE_PATCH_ADDED,
    };
    enum { B2_N = 11 };
    afe_child_stat b2_stats[B2_N];
    afe_patch_plan b2_plans[B2_N];
    const uint64_t b2_rep_sizes[] = {5000, 6000, 7000};
    const int64_t b2_rep_mtimes[] = {1700005000, 1700006000, 1700007000};
    int b2_ri = 0, b2_ai = 0;
    for (int i = 0; i < B2_N; i++) {
        if (b2_want[i] == AFE_PATCH_REMOVED)
            fake_child_stat(&b2_stats[i], false, 0, 0, 0);
        else if (b2_want[i] == AFE_PATCH_REPLACED) {
            uint64_t size = b2_rep_sizes[b2_ri];
            int64_t mtime = b2_rep_mtimes[b2_ri];
            b2_ri++;
            fake_child_stat(&b2_stats[i], true, S_IFREG | 0600,
                            size, mtime);
        } else
            fake_child_stat(&b2_stats[i], true, S_IFREG | 0644, 8000 + (uint64_t)b2_ai++, 1700008000);
        CHECK(afe_dir_patch_plan_child(&b2, b2_names[i], &b2_stats[i], false, &b2_plans[i]) ==
              b2_want[i]);
    }
    enum { B2_CAP = 256 };
    int *b2_remap = malloc((size_t)B2_CAP * sizeof *b2_remap);
    CHECK(b2_remap);
    uint64_t b2_read0 = b2.read_bytes;
    CHECK(afe_dir_patch_apply_batch(&b2, b2_names, b2_stats, b2_plans, B2_N,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(b2.read_bytes == b2_read0 + 32);  /* 3 个替换 + 5 个新增，每个名字 4 字节 */

    enum { B2_WANT_COUNT = B2_BASE - 3 + 5 };
    char b2_expected[B2_WANT_COUNT][16];
    int b2_w = 0, b2_e = 0;
    for (int i = 0; i < B2_BASE; i++) {
        bool removed = !strcmp(b2_old[i], "f03") ||
                       !strcmp(b2_old[i], "f17") ||
                       !strcmp(b2_old[i], "f31");
        if (removed) {
            CHECK(b2_remap[i] == -1);
            continue;
        }
        CHECK(b2_remap[i] == b2_w);
        snprintf(b2_expected[b2_e++], sizeof b2_expected[0], "%s", b2_old[i]);
        b2_w++;
    }
    for (int i = 0; i < 5; i++)
        snprintf(b2_expected[b2_e++], sizeof b2_expected[0], "g%02d", i);
    CHECK(b2_e == B2_WANT_COUNT);
    CHECK(b2.count == B2_WANT_COUNT);
    CHECK(b2.n_files == B2_WANT_COUNT && b2.n_dirs == 0 && b2.n_links == 0);
    for (int i = 0; i < B2_WANT_COUNT; i++)
        CHECK(!strcmp(afe_entry_name(&b2, i), b2_expected[i]));
    const char *b2_rep_names[] = {"f00", "f20", "f39"};
    for (int i = 0; i < 3; i++) {
        int old = -1;
        for (int j = 0; j < B2_BASE; j++)
            if (!strcmp(b2_old[j], b2_rep_names[i])) old = j;
        CHECK(old >= 0);
        int at = b2_remap[old];
        CHECK(at >= 0 && at < b2.count);
        CHECK(b2.items[at].size == b2_rep_sizes[i]);
        CHECK((b2.items[at].mode & 07777) == 0600);
        CHECK(b2.items[at].mtime == b2_rep_mtimes[i]);
    }
    for (int i = 0; i < 5; i++) {
        int at = (B2_BASE - 3) + i;
        CHECK(b2.items[at].size == 8000u + (uint64_t)i);
        CHECK((b2.items[at].mode & 07777) == 0644);
    }
    CHECK(view_index_consistent(&b2));
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, NULL));
    afe_child_stat b2_cs;
    fake_child_stat(&b2_cs, true, S_IFREG | 0644, 1, 1);
    afe_patch_plan b2_plan;
    for (int i = 0; i < B2_WANT_COUNT; i++) {
        CHECK(afe_dir_patch_plan_child(&b2, b2_expected[i], &b2_cs, false, &b2_plan) ==
              AFE_PATCH_REPLACED);
        CHECK(b2_plan.item == i);
    }
    for (int i = 0; i < 3; i++) {
        const char *gone = i == 0 ? "f03" : i == 1 ? "f17" : "f31";
        CHECK(afe_dir_patch_plan_child(&b2, gone, &b2_cs, false, &b2_plan) == AFE_PATCH_ADDED);
        CHECK(b2_plan.item == -1);
    }

    /* 小批量且无删除走逐项视图补丁；可见新增要让 view_revision 涨。 */
    const char *b2_small[] = {"s00", "s01", "s02", "s03"};
    enum { B2_SMALL = 4 };
    afe_child_stat b2_small_stats[B2_SMALL];
    afe_patch_plan b2_small_plans[B2_SMALL];
    for (int i = 0; i < B2_SMALL; i++) {
        fake_child_stat(&b2_small_stats[i], true, S_IFREG | 0644, 100u + (uint64_t)i, 1700010000);
        CHECK(afe_dir_patch_plan_child(&b2, b2_small[i], &b2_small_stats[i], false,
                                       &b2_small_plans[i]) == AFE_PATCH_ADDED);
    }
    unsigned b2_rev = b2.view_revision;
    CHECK(afe_dir_patch_apply_batch(&b2, b2_small, b2_small_stats, b2_small_plans, B2_SMALL,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(b2.view_revision != b2_rev);
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, NULL));
    for (int i = 0; i < B2_SMALL; i++)
        CHECK(afe_dir_patch_plan_child(&b2, b2_small[i], &b2_cs, false, &b2_plan) ==
              AFE_PATCH_REPLACED);

    /* 净删除走归并路径：row_of 的失效尾部必须清掉，否则下次小批量新增会误删已有行。 */
    const char *b2_net_remove = "f00";
    afe_child_stat b2_remove_stat;
    afe_patch_plan b2_remove_plan;
    fake_child_stat(&b2_remove_stat, false, 0, 0, 0);
    CHECK(afe_dir_patch_plan_child(&b2, b2_net_remove, &b2_remove_stat, false,
                                   &b2_remove_plan) == AFE_PATCH_REMOVED);
    CHECK(afe_dir_patch_apply_batch(&b2, &b2_net_remove, &b2_remove_stat, &b2_remove_plan, 1,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    for (int k = b2.count; k < b2.row_of_cap; k++) CHECK(b2.row_of[k] == -1);
    CHECK(view_index_consistent(&b2));

    /* 顺序对应线上真实事件：先净删除、不重建，再对未重建的索引做小批量新增。
     * 新增会复用被删条目的下标并读取那里的旧 row_of；若净删除留下的尾槽不是 -1，
     * view_patch_item 会把别人的可见行当垃圾删掉。重建对照放在新增之后，
     * 免得 view_matches_rebuild 先把 row_of 清干净，掩盖这条路径。 */
    const char *b2_net_add = "net-add";
    afe_child_stat b2_net_add_stat;
    afe_patch_plan b2_net_add_plan;
    fake_child_stat(&b2_net_add_stat, true, S_IFREG | 0644, 1, 1700020000);
    CHECK(afe_dir_patch_plan_child(&b2, b2_net_add, &b2_net_add_stat, false,
                                   &b2_net_add_plan) == AFE_PATCH_ADDED);
    CHECK(afe_dir_patch_apply_batch(&b2, &b2_net_add, &b2_net_add_stat, &b2_net_add_plan, 1,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(b2.count == B2_WANT_COUNT + B2_SMALL && b2.view_count == b2.count);
    for (int k = b2.count; k < b2.row_of_cap; k++) CHECK(b2.row_of[k] == -1);
    CHECK(view_index_consistent(&b2));
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, NULL));

    const char *b2_mixed_names[] = {"mixed-add", "s00"};
    afe_child_stat b2_mixed_stats[2];
    afe_patch_plan b2_mixed_plans[2];
    fake_child_stat(&b2_mixed_stats[0], true, S_IFREG | 0644, 9000, 1700022000);
    fake_child_stat(&b2_mixed_stats[1], true, S_IFREG | 0644, 1, 1700023000);
    CHECK(afe_dir_patch_plan_child(&b2, b2_mixed_names[0], &b2_mixed_stats[0], false,
                                   &b2_mixed_plans[0]) == AFE_PATCH_ADDED);
    CHECK(afe_dir_patch_plan_child(&b2, b2_mixed_names[1], &b2_mixed_stats[1], false,
                                   &b2_mixed_plans[1]) == AFE_PATCH_REPLACED);
    CHECK(afe_dir_patch_apply_batch(&b2, b2_mixed_names, b2_mixed_stats, b2_mixed_plans, 2,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, NULL));

    /* 过滤视图：不可见的新增/删除不改视图版本，也不进视图；可见新增照常进。 */
    afe_filter b2_small_filter = {.size = AFE_SIZE_UNDER_1MB};
    afe_dir_rebuild_view(&b2, AFE_SORT_SIZE, true, NULL, true, &b2_small_filter);
    int b2_view_count = b2.view_count;
    b2_rev = b2.view_revision;
    const char *b2_big_name = "big.bin";
    afe_child_stat b2_big_stat;
    afe_patch_plan b2_big_plan;
    fake_child_stat(&b2_big_stat, true, S_IFREG | 0644, 2000000, 1700020000);
    CHECK(afe_dir_patch_plan_child(&b2, b2_big_name, &b2_big_stat, false, &b2_big_plan) ==
          AFE_PATCH_ADDED);
    CHECK(afe_dir_patch_apply_batch(&b2, &b2_big_name, &b2_big_stat, &b2_big_plan, 1,
                                    AFE_SORT_SIZE, true, NULL, true, &b2_small_filter, b2_remap));
    CHECK(b2.view_count == b2_view_count && b2.view_revision == b2_rev);
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, &b2_small_filter));
    b2_rev = b2.view_revision;
    fake_child_stat(&b2_big_stat, false, 0, 0, 0);
    CHECK(afe_dir_patch_plan_child(&b2, b2_big_name, &b2_big_stat, true, &b2_big_plan) ==
          AFE_PATCH_REMOVED);
    CHECK(afe_dir_patch_apply_batch(&b2, &b2_big_name, &b2_big_stat, &b2_big_plan, 1,
                                    AFE_SORT_SIZE, true, NULL, true, &b2_small_filter, b2_remap));
    CHECK(b2.view_count == b2_view_count && b2.view_revision == b2_rev);
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, &b2_small_filter));
    b2_rev = b2.view_revision;
    const char *b2_tiny_name = "tiny.bin";
    afe_child_stat b2_tiny_stat;
    afe_patch_plan b2_tiny_plan;
    fake_child_stat(&b2_tiny_stat, true, S_IFREG | 0644, 10, 1700021000);
    CHECK(afe_dir_patch_plan_child(&b2, b2_tiny_name, &b2_tiny_stat, false, &b2_tiny_plan) ==
          AFE_PATCH_ADDED);
    CHECK(afe_dir_patch_apply_batch(&b2, &b2_tiny_name, &b2_tiny_stat, &b2_tiny_plan, 1,
                                    AFE_SORT_SIZE, true, NULL, true, &b2_small_filter, b2_remap));
    CHECK(b2.view_count == b2_view_count + 1 && b2.view_revision != b2_rev);
    CHECK(view_matches_rebuild(&b2, AFE_SORT_SIZE, true, NULL, true, &b2_small_filter));

    /* 等键平手：替换/新增项按既有降序名字比较归并，和整表重排一致。 */
    char tie_path[AFE_PATH_MAX], tie_file[AFE_PATH_MAX];
    snprintf(tie_path, sizeof tie_path, "%s/batch-ties", work_dir);
    CHECK(mkdir(tie_path, 0700) == 0);
    enum { TIE_BASE = 16 };
    for (int i = 0; i < TIE_BASE; i++) {
        snprintf(tie_file, sizeof tie_file, "%s/t%02d", tie_path, i);
        CHECK(touch(tie_file));
        CHECK(truncate(tie_file, 1000 + i) == 0);
    }
    afe_dir tie = {0};
    CHECK(afe_dir_load(&tie, tie_path, -1) == AFE_LOAD_OK);
    afe_dir_rebuild_view(&tie, AFE_SORT_SIZE, true, NULL, true, NULL);
    int tie_i2 = entry_index(&tie, "t02");
    int tie_i15 = entry_index(&tie, "t15");
    int tie_i10 = entry_index(&tie, "t10");
    CHECK(tie_i2 >= 0 && tie_i15 >= 0 && tie_i10 >= 0);
    uint64_t tie_size = tie.items[tie_i10].size;
    const char *tie_names[] = {"t02", "t15", "tie-new", "tie-new2"};
    enum { TIE_N = 4 };
    afe_child_stat tie_stats[TIE_N];
    afe_patch_plan tie_plans[TIE_N];
    fake_child_stat(&tie_stats[0], true, S_IFREG | 0644, tie_size, 1700030000);
    fake_child_stat(&tie_stats[1], true, S_IFREG | 0644, tie_size, 1700030000);
    for (int i = 2; i < TIE_N; i++) {
        fake_child_stat(&tie_stats[i], true, S_IFREG | 0644, tie_size, 1700030000);
        CHECK(afe_dir_patch_plan_child(&tie, tie_names[i], &tie_stats[i], false, &tie_plans[i]) ==
              AFE_PATCH_ADDED);
    }
    CHECK(afe_dir_patch_plan_child(&tie, tie_names[0], &tie_stats[0], false, &tie_plans[0]) ==
          AFE_PATCH_REPLACED);
    CHECK(afe_dir_patch_plan_child(&tie, tie_names[1], &tie_stats[1], false, &tie_plans[1]) ==
          AFE_PATCH_REPLACED);
    int tie_remap[TIE_BASE];
    CHECK(afe_dir_patch_apply_batch(&tie, tie_names, tie_stats, tie_plans, TIE_N,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, tie_remap));
    CHECK(view_matches_rebuild(&tie, AFE_SORT_SIZE, true, NULL, true, NULL));
    const char *tie_order[5] = {"tie-new2", "tie-new", "t15", "t10", "t02"};
    int tie_seen = 0;
    for (int r = 0; r < tie.view_count; r++) {
        int it = tie.view[r];
        if (tie.items[it].size != tie_size) continue;
        CHECK(tie_seen < 5 && !strcmp(afe_entry_name(&tie, it), tie_order[tie_seen]));
        tie_seen++;
    }
    CHECK(tie_seen == 5);
    afe_dir_free(&tie);

    /* 多个替换同时改排序键：所有替换项的键都提前改过，旧视图此时可能不再有序；
     * 逐项二分插入会排错结果，必须交给归并路径。 */
    char ord_path[AFE_PATH_MAX], ord_file[AFE_PATH_MAX];
    snprintf(ord_path, sizeof ord_path, "%s/batch-replaces", work_dir);
    CHECK(mkdir(ord_path, 0700) == 0);
    for (int i = 0; i < 3; i++) {
        snprintf(ord_file, sizeof ord_file, "%s/r%d", ord_path, i);
        CHECK(touch(ord_file));
    }
    afe_dir ord = {0};
    CHECK(afe_dir_load(&ord, ord_path, -1) == AFE_LOAD_OK);
    CHECK(ord.count == 3);
    /* 固定按下标铺大小：升序视图 [1,0,2]。改键后旧视图 [1(6),0(9),2(3)] 不再有序，
     * 逐项二分插入会得到 [2,0,1]，正确归并结果应是 [2,1,0]。 */
    ord.items[0].size = 9;
    ord.items[1].size = 0;
    ord.items[2].size = 11;
    afe_dir_rebuild_view(&ord, AFE_SORT_SIZE, false, NULL, true, NULL);
    CHECK(ord.view_count == 3 && ord.view[0] == 1 && ord.view[1] == 0 && ord.view[2] == 2);
    const char *ord_rep_names[2] = {afe_entry_name(&ord, 1), afe_entry_name(&ord, 2)};
    afe_child_stat ord_stats[2];
    afe_patch_plan ord_plans[2];
    fake_child_stat(&ord_stats[0], true, S_IFREG | 0644, 6, 1700035000);
    fake_child_stat(&ord_stats[1], true, S_IFREG | 0644, 3, 1700036000);
    CHECK(afe_dir_patch_plan_child(&ord, ord_rep_names[0], &ord_stats[0], false,
                                   &ord_plans[0]) == AFE_PATCH_REPLACED);
    CHECK(ord_plans[0].item == 1);
    CHECK(afe_dir_patch_plan_child(&ord, ord_rep_names[1], &ord_stats[1], false,
                                   &ord_plans[1]) == AFE_PATCH_REPLACED);
    CHECK(ord_plans[1].item == 2);
    int ord_remap[3] = {0, 1, 2};
    unsigned ord_rev = ord.view_revision;
    CHECK(afe_dir_patch_apply_batch(&ord, ord_rep_names, ord_stats, ord_plans, 2,
                                    AFE_SORT_SIZE, false, NULL, true, NULL, ord_remap));
    CHECK(ord.view_count == 3 && ord.view[0] == 2 && ord.view[1] == 1 && ord.view[2] == 0);
    CHECK(ord.view_revision != ord_rev);
    CHECK(view_matches_rebuild(&ord, AFE_SORT_SIZE, false, NULL, true, NULL));
    afe_dir_free(&ord);

    /* 删除+新增、多替换组合：remap、降序平手、过滤视图、row_of 尾部和 view_revision
     * 在拆分批量补丁辅助函数后仍与整表重排一致；checked 入口核对平行数组长度。 */
    {
        char cb_path[AFE_PATH_MAX], cb_file[AFE_PATH_MAX];
        snprintf(cb_path, sizeof cb_path, "%s/batch-combo", work_dir);
        CHECK(mkdir(cb_path, 0700) == 0);
        enum { CB_BASE = 12 };
        for (int i = 0; i < CB_BASE; i++) {
            snprintf(cb_file, sizeof cb_file, "%s/m%02d", cb_path, i);
            CHECK(touch(cb_file));
        }
        afe_dir cb = {0};
        CHECK(afe_dir_load(&cb, cb_path, -1) == AFE_LOAD_OK);
        CHECK(cb.count == CB_BASE);
        /* 所有条目同大小：降序时靠名字分先后，专门压排序平手。 */
        for (int i = 0; i < cb.count; i++) {
            cb.items[i].size = 100;
            cb.items[i].mtime = 1700050000;
        }
        afe_dir_rebuild_view(&cb, AFE_SORT_SIZE, true, NULL, true, NULL);
        CHECK(cb.view_count == CB_BASE);
        char cb_old[CB_BASE][16];
        for (int i = 0; i < CB_BASE; i++)
            snprintf(cb_old[i], sizeof cb_old[i], "%s", afe_entry_name(&cb, i));

        const char *cb_names[] = {"m02", "m07", "m00", "m05", "m11", "n01", "n05", "n09"};
        const afe_patch_status cb_want[] = {
            AFE_PATCH_REMOVED, AFE_PATCH_REMOVED,
            AFE_PATCH_REPLACED, AFE_PATCH_REPLACED, AFE_PATCH_REPLACED,
            AFE_PATCH_ADDED, AFE_PATCH_ADDED, AFE_PATCH_ADDED,
        };
        enum { CB_N = 8 };
        afe_child_stat cb_stats[CB_N];
        afe_patch_plan cb_plans[CB_N];
        for (int i = 0; i < CB_N; i++) {
            if (cb_want[i] == AFE_PATCH_REMOVED)
                fake_child_stat(&cb_stats[i], false, 0, 0, 0);
            else if (cb_want[i] == AFE_PATCH_REPLACED)
                fake_child_stat(&cb_stats[i], true, S_IFREG | 0600, 100, 1700051000);
            else
                fake_child_stat(&cb_stats[i], true, S_IFREG | 0644, 100, 1700050000);
            CHECK(afe_dir_patch_plan_child(&cb, cb_names[i], &cb_stats[i], false,
                                           &cb_plans[i]) == cb_want[i]);
            if (cb_want[i] == AFE_PATCH_REPLACED) {
                int old_at = entry_index(&cb, cb_names[i]);
                CHECK(old_at >= 0 && cb_plans[i].item == old_at);
            }
        }
        enum { CB_REMAP_CAP = CB_BASE + 8 };
        int cb_remap[CB_REMAP_CAP];
        unsigned cb_rev = cb.view_revision;
        CHECK(afe_dir_patch_apply_batch(&cb, cb_names, cb_stats, cb_plans, CB_N,
                                        AFE_SORT_SIZE, true, NULL, true, NULL, cb_remap));
        CHECK(cb.count == CB_BASE - 2 + 3);
        CHECK(cb.n_files == cb.count && cb.n_dirs == 0 && cb.n_links == 0);
        CHECK(cb.view_revision != cb_rev);
        for (int i = 0; i < CB_BASE; i++) {
            bool removed = !strcmp(cb_old[i], "m02") || !strcmp(cb_old[i], "m07");
            if (removed) {
                CHECK(cb_remap[i] == -1);
                CHECK(entry_index(&cb, cb_old[i]) < 0);
            } else {
                int at = cb_remap[i];
                CHECK(at >= 0 && at < cb.count);
                CHECK(!strcmp(afe_entry_name(&cb, at), cb_old[i]));
            }
        }
        for (int i = 0; i < 3; i++) {
            int at = (CB_BASE - 2) + i;
            CHECK(at < cb.count && !strcmp(afe_entry_name(&cb, at), cb_names[5 + i]));
        }
        const char *cb_rep_names[3] = {"m00", "m05", "m11"};
        for (int i = 0; i < 3; i++) {
            int at = entry_index(&cb, cb_rep_names[i]);
            CHECK(at >= 0);
            CHECK(cb.items[at].mtime == 1700051000);
            CHECK((cb.items[at].mode & 07777) == 0600);
        }
        CHECK(view_index_consistent(&cb));
        for (int k = cb.count; k < cb.row_of_cap; k++) CHECK(cb.row_of[k] == -1);
        CHECK(view_matches_rebuild(&cb, AFE_SORT_SIZE, true, NULL, true, NULL));
        CHECK(!strcmp(afe_entry_name(&cb, cb.view[0]), "n09"));
        CHECK(!strcmp(afe_entry_name(&cb, cb.view[1]), "n05"));
        CHECK(!strcmp(afe_entry_name(&cb, cb.view[2]), "n01"));
        CHECK(!strcmp(afe_entry_name(&cb, cb.view[cb.view_count - 1]), "m00"));

        /* checked 入口：三份平行数组长度不一致或为负时直接拒绝，目录状态不动。 */
        uint64_t cb_before = dir_fingerprint(&cb);
        int cb_m01 = entry_index(&cb, "m01");
        CHECK(cb_m01 >= 0);
        const char *cb_probe_name[1] = {"m01"};
        afe_child_stat cb_probe_stat;
        fake_child_stat(&cb_probe_stat, true, S_IFREG | 0600, 100, 1700051000);
        afe_patch_plan cb_probe_plan = {
            .status = AFE_PATCH_REPLACED, .item = cb_m01, .old_size = 100,
        };
        afe_patch_batch cb_batch = {
            .names = cb_probe_name, .names_len = 1,
            .stats = &cb_probe_stat, .stats_len = 1,
            .plans = &cb_probe_plan, .plans_len = 1,
        };
        cb_batch.stats_len = 0;
        cb_batch.plans_len = 0;
        CHECK(!afe_dir_patch_apply_batch_checked(&cb, &cb_batch, AFE_SORT_SIZE, true,
                                                 NULL, true, NULL, cb_remap));
        CHECK(dir_fingerprint(&cb) == cb_before);
        cb_batch.stats_len = 1;
        cb_batch.plans_len = 2;
        CHECK(!afe_dir_patch_apply_batch_checked(&cb, &cb_batch, AFE_SORT_SIZE, true,
                                                 NULL, true, NULL, cb_remap));
        CHECK(dir_fingerprint(&cb) == cb_before);
        cb_batch.plans_len = 0;
        CHECK(!afe_dir_patch_apply_batch_checked(&cb, &cb_batch, AFE_SORT_SIZE, true,
                                                 NULL, true, NULL, cb_remap));
        CHECK(dir_fingerprint(&cb) == cb_before);
        cb_batch.names_len = -1;
        cb_batch.stats_len = -1;
        cb_batch.plans_len = -1;
        CHECK(!afe_dir_patch_apply_batch_checked(&cb, &cb_batch, AFE_SORT_SIZE, true,
                                                 NULL, true, NULL, cb_remap));
        CHECK(dir_fingerprint(&cb) == cb_before);
        cb_batch.names_len = 0;
        cb_batch.stats_len = 0;
        cb_batch.plans_len = 0;
        CHECK(afe_dir_patch_apply_batch_checked(&cb, &cb_batch, AFE_SORT_SIZE, true,
                                                NULL, true, NULL, cb_remap));
        CHECK(dir_fingerprint(&cb) == cb_before);
        cb_batch.names_len = 1;
        cb_batch.stats_len = 1;
        cb_batch.plans_len = 1;
        CHECK(afe_dir_patch_apply_batch_checked(&cb, &cb_batch, AFE_SORT_SIZE, true,
                                                NULL, true, NULL, cb_remap));
        CHECK(cb.items[cb_m01].mtime == 1700051000);
        CHECK((cb.items[cb_m01].mode & 07777) == 0600);
        CHECK(cb_remap[cb_m01] == cb_m01);
        CHECK(view_index_consistent(&cb));
        CHECK(view_matches_rebuild(&cb, AFE_SORT_SIZE, true, NULL, true, NULL));

        /* 过滤视图里混合删除/新增/替换（含可见性变化），再单独做一批全不可见变化。 */
        const char *cb_big_add = "big00";
        afe_child_stat cb_big_stat;
        afe_patch_plan cb_big_plan;
        fake_child_stat(&cb_big_stat, true, S_IFREG | 0644, 2000000, 1700052000);
        CHECK(afe_dir_patch_plan_child(&cb, cb_big_add, &cb_big_stat, false,
                                       &cb_big_plan) == AFE_PATCH_ADDED);
        CHECK(afe_dir_patch_apply_batch(&cb, &cb_big_add, &cb_big_stat, &cb_big_plan, 1,
                                        AFE_SORT_SIZE, true, NULL, true, NULL, cb_remap));
        CHECK(view_matches_rebuild(&cb, AFE_SORT_SIZE, true, NULL, true, NULL));

        afe_filter cb_filter = {.size = AFE_SIZE_UNDER_1MB};
        afe_dir_rebuild_view(&cb, AFE_SORT_NAME, false, NULL, true, &cb_filter);
        int cb_view0 = cb.view_count;
        CHECK(cb_view0 == cb.count - 1);
        cb_rev = cb.view_revision;
        const char *cb_f_names[] = {"big00", "big01", "n05", "p01", "m03", "m04"};
        const afe_patch_status cb_f_want[] = {
            AFE_PATCH_REMOVED, AFE_PATCH_ADDED, AFE_PATCH_REMOVED, AFE_PATCH_ADDED,
            AFE_PATCH_REPLACED, AFE_PATCH_REPLACED,
        };
        enum { CB_FN = 6 };
        afe_child_stat cb_f_stats[CB_FN];
        afe_patch_plan cb_f_plans[CB_FN];
        for (int i = 0; i < CB_FN; i++) {
            if (cb_f_want[i] == AFE_PATCH_REMOVED)
                fake_child_stat(&cb_f_stats[i], false, 0, 0, 0);
            else if (!strcmp(cb_f_names[i], "big01") || !strcmp(cb_f_names[i], "m03"))
                fake_child_stat(&cb_f_stats[i], true, S_IFREG | 0644, 2000000, 1700053000);
            else
                fake_child_stat(&cb_f_stats[i], true, S_IFREG | 0644, 100, 1700053000);
            CHECK(afe_dir_patch_plan_child(&cb, cb_f_names[i], &cb_f_stats[i], false,
                                           &cb_f_plans[i]) == cb_f_want[i]);
        }
        CHECK(afe_dir_patch_apply_batch(&cb, cb_f_names, cb_f_stats, cb_f_plans, CB_FN,
                                        AFE_SORT_NAME, false, NULL, true, &cb_filter,
                                        cb_remap));
        CHECK(cb.view_revision != cb_rev);
        CHECK(cb.view_count == cb_view0 - 1);
        int cb_visible = 0;
        for (int i = 0; i < cb.count; i++) {
            int row = cb.row_of[i];
            if (cb.items[i].size < 1000000) {
                CHECK(row >= 0 && row < cb.view_count && cb.view[row] == i);
                cb_visible++;
            } else {
                CHECK(row == -1);
            }
        }
        CHECK(cb_visible == cb.view_count);
        for (int r = 0; r < cb.view_count; r++) CHECK(cb.row_of[cb.view[r]] == r);
        for (int k = cb.count; k < cb.row_of_cap; k++) CHECK(cb.row_of[k] == -1);
        CHECK(view_matches_rebuild(&cb, AFE_SORT_NAME, false, NULL, true, &cb_filter));

        cb_rev = cb.view_revision;
        cb_view0 = cb.view_count;
        const char *cb_i_names[2] = {"big01", "big02"};
        const afe_patch_status cb_i_want[2] = {AFE_PATCH_REMOVED, AFE_PATCH_ADDED};
        afe_child_stat cb_i_stats[2];
        afe_patch_plan cb_i_plans[2];
        fake_child_stat(&cb_i_stats[0], false, 0, 0, 0);
        fake_child_stat(&cb_i_stats[1], true, S_IFREG | 0644, 2000000, 1700054000);
        for (int i = 0; i < 2; i++) {
            CHECK(afe_dir_patch_plan_child(&cb, cb_i_names[i], &cb_i_stats[i], false,
                                           &cb_i_plans[i]) == cb_i_want[i]);
        }
        CHECK(afe_dir_patch_apply_batch(&cb, cb_i_names, cb_i_stats, cb_i_plans, 2,
                                        AFE_SORT_NAME, false, NULL, true, &cb_filter,
                                        cb_remap));
        CHECK(cb.view_count == cb_view0 && cb.view_revision == cb_rev);
        for (int k = cb.count; k < cb.row_of_cap; k++) CHECK(cb.row_of[k] == -1);
        CHECK(view_matches_rebuild(&cb, AFE_SORT_NAME, false, NULL, true, &cb_filter));
        afe_dir_free(&cb);
    }

    /* 失败必须原子：非法计划、相对日期跨午夜时条目表和视图都不动。
     * 从当前快照取名：前面的净删用例已经删掉 f00，旧名称数组可能指向不存在的名字。 */
    uint64_t b2_before = dir_fingerprint(&b2);
    const char *b2_existing_name = afe_entry_name(&b2, 0);
    CHECK(b2_existing_name && *b2_existing_name);
    afe_patch_plan b2_bad[2];
    afe_child_stat b2_gone_stat;
    fake_child_stat(&b2_gone_stat, false, 0, 0, 0);
    b2_bad[0] = (afe_patch_plan){.status = AFE_PATCH_REMOVED, .item = 0, .old_size = 0};
    b2_bad[1] = (afe_patch_plan){.status = AFE_PATCH_REMOVED, .item = 0, .old_size = 0};
    const char *b2_dup_names[2] = {b2_existing_name, b2_existing_name};
    CHECK(!afe_dir_patch_apply_batch(&b2, b2_dup_names, &b2_gone_stat, b2_bad, 2,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);

    afe_patch_plan b2_dup_add[2];
    afe_child_stat b2_add_stat;
    fake_child_stat(&b2_add_stat, true, S_IFREG | 0644, 1, 1);
    b2_dup_add[0] = (afe_patch_plan){.status = AFE_PATCH_ADDED, .item = -1, .old_size = 0};
    b2_dup_add[1] = b2_dup_add[0];
    const char *b2_dup_add_names[2] = {"dup-add", "dup-add"};
    CHECK(!afe_dir_patch_apply_batch(&b2, b2_dup_add_names, &b2_add_stat, b2_dup_add, 2,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);

    CHECK(!afe_dir_patch_apply_batch(&b2, &b2_existing_name, &b2_add_stat, &b2_dup_add[0], 1,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);

    const char *b2_wrong_name = "not-this-entry";
    afe_patch_plan b2_wrong = {.status = AFE_PATCH_REPLACED, .item = 0, .old_size = 0};
    CHECK(!afe_dir_patch_apply_batch(&b2, &b2_wrong_name, &b2_add_stat, &b2_wrong, 1,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);

    afe_patch_plan b2_fallback = {.status = AFE_PATCH_FALLBACK, .item = 0, .old_size = 0};
    CHECK(!afe_dir_patch_apply_batch(&b2, &b2_existing_name, &b2_add_stat, &b2_fallback, 1,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);

    afe_patch_plan b2_valid = {.status = AFE_PATCH_REPLACED, .item = 0, .old_size = 0};
    CHECK(!afe_dir_patch_apply_batch(&b2, &b2_existing_name, &b2_add_stat, &b2_valid, 1,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, NULL));
    CHECK(dir_fingerprint(&b2) == b2_before);
    CHECK(afe_dir_patch_apply_batch(&b2, &b2_existing_name, &b2_add_stat, &b2_valid, 0,
                                    AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);

    b2.cache_since = 1;
    b2.cache_before = 2;
    CHECK(!afe_dir_patch_apply_batch(&b2, &b2_existing_name, &b2_add_stat, &b2_valid, 1,
                                     AFE_SORT_SIZE, true, NULL, true, NULL, b2_remap));
    CHECK(dir_fingerprint(&b2) == b2_before);
    afe_dir_free(&b2);
    free(b2_remap);

    /* 空目录：批量新增第一项（row_of 还没有分配）、再批量删到空。 */
    char be_path[AFE_PATH_MAX];
    snprintf(be_path, sizeof be_path, "%s/batch-empty", work_dir);
    CHECK(mkdir(be_path, 0700) == 0);
    afe_dir be = {0};
    CHECK(afe_dir_load(&be, be_path, -1) == AFE_LOAD_OK);
    CHECK(be.count == 0);
    afe_dir_rebuild_view(&be, AFE_SORT_NAME, false, NULL, true, NULL);
    const char *be_first = "first.txt";
    afe_child_stat be_stat;
    afe_patch_plan be_plan;
    fake_child_stat(&be_stat, true, S_IFREG | 0644, 5, 1700040000);
    CHECK(afe_dir_patch_plan_child(&be, be_first, &be_stat, false, &be_plan) == AFE_PATCH_ADDED);
    int be_remap[1] = {0};
    CHECK(afe_dir_patch_apply_batch(&be, &be_first, &be_stat, &be_plan, 1,
                                    AFE_SORT_NAME, false, NULL, true, NULL, be_remap));
    CHECK(be.count == 1 && be.view_count == 1 && be.view[0] == 0 && be.row_of[0] == 0);
    fake_child_stat(&be_stat, false, 0, 0, 0);
    CHECK(afe_dir_patch_plan_child(&be, be_first, &be_stat, true, &be_plan) == AFE_PATCH_REMOVED);
    CHECK(afe_dir_patch_apply_batch(&be, &be_first, &be_stat, &be_plan, 1,
                                    AFE_SORT_NAME, false, NULL, true, NULL, be_remap));
    CHECK(be.count == 0 && be.view_count == 0);
    for (int k = be.count; k < be.row_of_cap; k++) CHECK(be.row_of[k] == -1);
    afe_dir_free(&be);

    /* 同名路径换了一个目录（新 inode）：旧快照不能继续往上补。 */
    char replace_path[AFE_PATH_MAX], replace_old[AFE_PATH_MAX];
    snprintf(replace_path, sizeof replace_path, "%s/replace", work_dir);
    snprintf(replace_old, sizeof replace_old, "%s/replace-old", work_dir);
    CHECK(mkdir(replace_path, 0700) == 0);
    snprintf(view_file, sizeof view_file, "%s/old.txt", replace_path);
    CHECK(touch(view_file));
    afe_dir replace_dir = {0};
    CHECK(afe_dir_load(&replace_dir, replace_path, -1) == AFE_LOAD_OK);
    CHECK(rename(replace_path, replace_old) == 0);
    CHECK(mkdir(replace_path, 0700) == 0);
    CHECK(afe_dir_patch_child(&replace_dir, "new.txt", false, NULL, NULL) == AFE_PATCH_FALLBACK);
    afe_dir_free(&replace_dir);

    /* 目录遍历的批量属性要同 lstat 一致（普通文件、隐藏、可执行、文件夹、替身和断链），
     * 点目录和点点目录不出现；读不了的目录和已经删掉的目录给出正确的 errno。 */
    {
        char bulk_path[AFE_PATH_MAX], bulk_file[AFE_PATH_MAX], bulk_regular[AFE_PATH_MAX], bulk_target[AFE_PATH_MAX];
        char bulk_link[AFE_PATH_MAX], bulk_locked[AFE_PATH_MAX], bulk_gone[AFE_PATH_MAX];
        snprintf(bulk_path, sizeof bulk_path, "%s/bulk", work_dir);
        CHECK(mkdir(bulk_path, 0755) == 0);
        snprintf(bulk_file, sizeof bulk_file, "%s/regular.bin", bulk_path);
        snprintf(bulk_regular, sizeof bulk_regular, "%s", bulk_file);
        CHECK(touch(bulk_file));
        CHECK(truncate(bulk_file, 1234) == 0);
        CHECK(chmod(bulk_file, 0644) == 0);
        snprintf(bulk_file, sizeof bulk_file, "%s/.hidden", bulk_path);
        CHECK(touch(bulk_file));
        snprintf(bulk_file, sizeof bulk_file, "%s/run.sh", bulk_path);
        CHECK(touch(bulk_file));
        CHECK(chmod(bulk_file, 0755) == 0);
        snprintf(bulk_file, sizeof bulk_file, "%s/file with space.txt", bulk_path);
        CHECK(touch(bulk_file));
        snprintf(bulk_file, sizeof bulk_file, "%s/dir", bulk_path);
        CHECK(mkdir(bulk_file, 0755) == 0);
        snprintf(bulk_target, sizeof bulk_target, "%s/target.bin", bulk_path);
        CHECK(touch(bulk_target));
        CHECK(truncate(bulk_target, 777) == 0);
        CHECK(chmod(bulk_target, 0640) == 0);
        snprintf(bulk_link, sizeof bulk_link, "%s/link-file", bulk_path);
        CHECK(symlink("target.bin", bulk_link) == 0);
        snprintf(bulk_link, sizeof bulk_link, "%s/link-dir", bulk_path);
        CHECK(symlink("dir", bulk_link) == 0);
        snprintf(bulk_link, sizeof bulk_link, "%s/dangling", bulk_path);
        CHECK(symlink("missing-target", bulk_link) == 0);

        afe_dir_iter *it = afe_dir_iter_open(bulk_path);
        CHECK(it);
        int iter_entries = 0, iter_bulk = 0;
        for (;;) {
            afe_dirent_meta meta;
            afe_iter_status st = afe_dir_iter_next(it, &meta);
            if (st == AFE_ITER_END) break;
            CHECK(st == AFE_ITER_ENTRY);
            CHECK(meta.name && meta.name_len == strlen(meta.name));
            CHECK(!afe_is_dot_name(meta.name));
            iter_entries++;
            char full[AFE_PATH_MAX];
            snprintf(full, sizeof full, "%s/%s", bulk_path, meta.name);
            struct stat st_l;
            CHECK(lstat(full, &st_l) == 0);
            if (meta.from_bulk && meta.valid) {
                iter_bulk++;
                CHECK(meta.err == 0);
                CHECK(meta.mode == (uint16_t)st_l.st_mode);
                CHECK(meta.mtime_sec == (int64_t)st_l.st_mtime);
                CHECK(meta.mtime_nsec == stat_nsec(&st_l));
                if (meta.has_size) CHECK(meta.size == (uint64_t)st_l.st_size);
                if (meta.has_alloc) CHECK(meta.alloc == (uint64_t)st_l.st_blocks * 512);
                if (meta.has_nlink && !S_ISDIR(st_l.st_mode))
                    CHECK(meta.nlink == (uint32_t)st_l.st_nlink);
                if (meta.has_identity) {
                    CHECK(meta.dev == (uint64_t)st_l.st_dev);
                    CHECK(meta.ino == (uint64_t)st_l.st_ino);
                }
            }
        }
        CHECK(iter_entries == 9);
#if defined(__APPLE__)
        CHECK(iter_bulk == iter_entries);
#endif
        CHECK(!afe_dir_iter_error(it));
        afe_dir_iter_close(it);

        afe_dir bulk = {0};
        CHECK(afe_dir_load(&bulk, bulk_path, -1) == AFE_LOAD_OK);
        CHECK(bulk.count == 9 && !bulk.truncated);
        CHECK(bulk.n_dirs == 2 && bulk.n_files == 7 && bulk.n_links == 3);
        int item_regular = entry_index(&bulk, "regular.bin");
        int item_hidden = entry_index(&bulk, ".hidden");
        int item_exec = entry_index(&bulk, "run.sh");
        int item_space = entry_index(&bulk, "file with space.txt");
        int item_dir = entry_index(&bulk, "dir");
        int item_target = entry_index(&bulk, "target.bin");
        int item_link_file = entry_index(&bulk, "link-file");
        int item_link_dir = entry_index(&bulk, "link-dir");
        int item_dangling = entry_index(&bulk, "dangling");
        CHECK(item_regular >= 0 && item_hidden >= 0 && item_exec >= 0 && item_space >= 0);
        CHECK(item_dir >= 0 && item_target >= 0 && item_link_file >= 0);
        CHECK(item_link_dir >= 0 && item_dangling >= 0);
        struct stat st_regular;
        CHECK(lstat(bulk_regular, &st_regular) == 0);
        CHECK(!bulk.items[item_regular].is_dir && !bulk.items[item_regular].is_link);
        CHECK(bulk.items[item_regular].size == 1234);
        CHECK((bulk.items[item_regular].mode & 07777) == 0644);
        CHECK(bulk.items[item_regular].mtime == (int64_t)st_regular.st_mtime);
        CHECK(bulk.items[item_regular].mtime_nsec == stat_nsec(&st_regular));
        CHECK(!bulk.items[item_regular].is_hidden && !bulk.items[item_regular].is_exec);
        CHECK(bulk.items[item_hidden].is_hidden);
        CHECK(bulk.items[item_exec].is_exec && (bulk.items[item_exec].mode & 07777) == 0755);
        CHECK(bulk.items[item_space].size == 2);
        CHECK(bulk.items[item_dir].is_dir && !bulk.items[item_dir].is_link);
        CHECK(bulk.items[item_dir].size == 0 && bulk.items[item_dir].kind == AFE_KIND_FOLDER);
        CHECK(bulk.items[item_target].size == 777);
        CHECK((bulk.items[item_target].mode & 07777) == 0640);
        CHECK(bulk.items[item_link_file].is_link && !bulk.items[item_link_file].is_dir);
        CHECK(bulk.items[item_link_file].size == 777);
        CHECK((bulk.items[item_link_file].mode & 07777) == 0640);
        CHECK(bulk.items[item_link_file].kind == AFE_KIND_LINK);
        CHECK(bulk.items[item_link_dir].is_link && bulk.items[item_link_dir].is_dir);
        CHECK(bulk.items[item_link_dir].size == 0 && bulk.items[item_link_dir].kind == AFE_KIND_FOLDER);
        CHECK(bulk.items[item_dangling].is_link && !bulk.items[item_dangling].is_dir);
        CHECK(bulk.items[item_dangling].size == 0 && bulk.items[item_dangling].mode == 0);
        CHECK(bulk.items[item_dangling].kind == AFE_KIND_LINK);
#if defined(__APPLE__)
        if (iter_bulk == iter_entries) CHECK(bulk.stat_calls == 3);
#else
        CHECK(bulk.stat_calls == 12);
#endif
        afe_dir_free(&bulk);

        snprintf(bulk_file, sizeof bulk_file, "%s/regular.bin", bulk_path);
        errno = 0;
        CHECK(!afe_dir_iter_open(bulk_file));
        CHECK(errno == ENOTDIR);

        snprintf(bulk_locked, sizeof bulk_locked, "%s/locked", bulk_path);
        CHECK(mkdir(bulk_locked, 0700) == 0);
        snprintf(bulk_file, sizeof bulk_file, "%s/inside.txt", bulk_locked);
        CHECK(touch(bulk_file));
        CHECK(chmod(bulk_locked, 0000) == 0);
        afe_dir locked = {0};
        errno = 0;
        CHECK(!afe_dir_iter_open(bulk_locked));
        CHECK(errno == EACCES);
        CHECK(afe_dir_load(&locked, bulk_locked, -1) == AFE_LOAD_ERROR);
        CHECK(locked.loaded && locked.err == EACCES);
        CHECK(chmod(bulk_locked, 0700) == 0);
        afe_dir_free(&locked);

        snprintf(bulk_gone, sizeof bulk_gone, "%s/gone", bulk_path);
        CHECK(mkdir(bulk_gone, 0700) == 0);
        CHECK(rmdir(bulk_gone) == 0);
        afe_dir gone = {0};
        errno = 0;
        CHECK(!afe_dir_iter_open(bulk_gone));
        CHECK(errno == ENOENT);
        CHECK(afe_dir_load(&gone, bulk_gone, -1) == AFE_LOAD_ERROR);
        CHECK(gone.loaded && gone.err == ENOENT);
        afe_dir_free(&gone);
    }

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
    if (cleanup_test_mode == TEST_CLEANUP_NONE) {
        CHECK(check_cleanup_case(executable, "--cleanup-setup-failure", TEST_CLEANUP_SETUP) == 0);
        CHECK(check_cleanup_case(executable, "--cleanup-assert-failure", TEST_CLEANUP_ASSERT) == 0);
        CHECK(check_cleanup_case(executable, "--cleanup-retry", TEST_CLEANUP_CLEANUP) == 0);
    }
    if (cleanup_test_mode == TEST_CLEANUP_CLEANUP) {
        fail_root_rmdir_once = true;
        CHECK(cleanup_fixture() != 0);
        CHECK(mark_cleanup_case() == 0);
        return 1;
    }
    CHECK(cleanup_fixture() == 0);
    struct stat st;
    errno = 0;
    CHECK(lstat(tmp, &st) != 0 && errno == ENOENT);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2) {
        if (!strcmp(argv[1], "--cleanup-setup-failure")) cleanup_test_mode = TEST_CLEANUP_SETUP;
        else if (!strcmp(argv[1], "--cleanup-assert-failure")) cleanup_test_mode = TEST_CLEANUP_ASSERT;
        else if (!strcmp(argv[1], "--cleanup-retry")) cleanup_test_mode = TEST_CLEANUP_CLEANUP;
        else return 2;
    } else if (argc != 1) {
        return 2;
    }
    CHECK(atexit(cleanup_fixture_at_exit) == 0);
    return run_tests(argv[0]);
}
