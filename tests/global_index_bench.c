#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

/* 合成文件名索引基准：afe-index-bench [条目数] [已有根目录]
 * 不传根目录时在 /tmp 下造一棵扁平的合成树（每 1000 个文件一个目录）。 */
#include "../src/global_index.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void cleanup_incremental_fixture(const char *dir, int made) {
    if (!dir || !*dir) return;
    char file[AFE_PATH_MAX];
    for (int i = 0; i < made; i++) {
        if ((size_t)snprintf(file, sizeof file, "%s/inc-%07d.dat", dir, i) < sizeof file)
            (void)unlink(file);
    }
    (void)rmdir(dir);
}

static int make_tree(const char *root, int entries) {
    if (mkdir(root, 0755) != 0 && errno != EEXIST) return -1;
    int dirs = (entries + 999) / 1000;
    if (dirs < 1) dirs = 1;
    int made = 0;
    for (int d = 0; d < dirs && made < entries; d++) {
        char dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
        snprintf(dir, sizeof dir, "%s/d%05d", root, d);
        if (mkdir(dir, 0755) != 0 && errno != EEXIST) return -1;
        for (int i = 0; i < 1000 && made < entries; i++, made++) {
            snprintf(file, sizeof file, "%s/file-%07d.dat", dir, made);
            int fd = open(file, O_WRONLY | O_CREAT | O_EXCL, 0644);
            if (fd < 0) {
                if (errno == EEXIST) continue;
                return -1;
            }
            close(fd);
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    int entries = argc > 1 ? atoi(argv[1]) : 100000;
    if (entries < 1) entries = 100000;
    const char *given = argc > 2 ? argv[2] : NULL;
    char tmp[] = "/tmp/afe-index-bench.XXXXXX";
    char root[AFE_PATH_MAX];
    bool generated = false;
    if (given && *given) {
        snprintf(root, sizeof root, "%s", given);
    } else {
        if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
        snprintf(root, sizeof root, "%s", tmp);
        double t = now_ms();
        if (make_tree(root, entries) != 0) { perror("make_tree"); return 1; }
        fprintf(stderr, "fixture_ms=%.1f\n", now_ms() - t);
        generated = true;
    }

    char idxdir[] = "/tmp/afe-index-bench-idx.XXXXXX";
    if (!mkdtemp(idxdir)) { perror("mkdtemp index"); return 1; }
    char idx[AFE_PATH_MAX];
    snprintf(idx, sizeof idx, "%s/index.idx", idxdir);
    afe_index_db *db = afe_index_new(root);
    if (!db) return 1;
    double t0 = now_ms();
    afe_index_status st = afe_index_build(db, NULL);
    double build = now_ms() - t0;
    if (st != AFE_INDEX_OK) {
        fprintf(stderr, "build failed: %d\n", (int)st);
        afe_index_free(db);
        return 1;
    }
    t0 = now_ms();
    st = afe_index_save(db, idx, false);
    double save = now_ms() - t0;
    if (st != AFE_INDEX_OK) {
        fprintf(stderr, "save failed: %d\n", (int)st);
        afe_index_free(db);
        return 1;
    }
    struct stat ist;
    uint64_t index_bytes = stat(idx, &ist) == 0 ? (uint64_t)ist.st_size : 0;

    double tload = now_ms();
    afe_index_meta meta;
    afe_index_status ls = afe_index_load(db, idx, &meta);
    double load = now_ms() - tload;
    if (ls != AFE_INDEX_OK) {
        fprintf(stderr, "load failed: %d\n", (int)ls);
        afe_index_free(db);
        return 1;
    }

    enum { Q = 300, MAXR = 200 };
    static afe_index_result results[MAXR];
    char queries[Q][32];
    for (int i = 0; i < Q; i++) {
        int k = (int)((unsigned)(i * 2654435761u) % (unsigned)entries);
        snprintf(queries[i], sizeof queries[i], "file-%07d", k);
    }
    double *lat = calloc(Q, sizeof *lat);
    int hits = 0;
    t0 = now_ms();
    for (int i = 0; i < Q; i++) {
        double q0 = now_ms();
        hits += afe_index_search(db, queries[i], results, MAXR);
        lat[i] = now_ms() - q0;
    }
    double query_total = now_ms() - t0;
    qsort(lat, Q, sizeof *lat, cmp_double);

    /* 增量：在根内建唯一临时目录，排他创建 100 个文件；绝不碰已有根里的同名文件。 */
    char fixture[AFE_PATH_MAX], f[AFE_PATH_MAX];
    if ((size_t)snprintf(fixture, sizeof fixture, "%s/.afe-index-bench-inc.XXXXXX", root) >=
        sizeof fixture) {
        fprintf(stderr, "incremental fixture path too long\n");
        return 1;
    }
    if (!mkdtemp(fixture)) {
        fprintf(stderr, "incremental fixture mkdtemp: %s\n", strerror(errno));
        return 1;
    }
    double ti = now_ms();
    int made = 0;
    for (int i = 0; i < 100; i++) {
        snprintf(f, sizeof f, "%s/inc-%07d.dat", fixture, i);
        int fd = open(f, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd < 0) {
            fprintf(stderr, "incremental fixture: %s: %s\n", f, strerror(errno));
            cleanup_incremental_fixture(fixture, made);
            return 1;
        }
        close(fd);
        made++;
    }
    if (made != 100) {
        cleanup_incremental_fixture(fixture, made);
        return 1;
    }
    const char *rel = fixture + strlen(root);
    while (*rel == '/') rel++;
    const char *dirs[] = { rel };
    bool subtrees[] = { false };
    st = afe_index_refresh(db, dirs, subtrees, 1, NULL);
    double inc = now_ms() - ti;
    if (st != AFE_INDEX_OK) {
        fprintf(stderr, "incremental refresh failed: %d\n", (int)st);
        cleanup_incremental_fixture(fixture, made);
        return 1;
    }
    t0 = now_ms();
    st = afe_index_save(db, idx, true);
    double inc_save = now_ms() - t0;
    if (st != AFE_INDEX_OK) {
        fprintf(stderr, "incremental save failed: %d\n", (int)st);
        cleanup_incremental_fixture(fixture, made);
        return 1;
    }
    cleanup_incremental_fixture(fixture, made);

    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
#if defined(__APPLE__)
    uint64_t rss = (uint64_t)ru.ru_maxrss;
#else
    uint64_t rss = (uint64_t)ru.ru_maxrss * 1024ull;
#endif

    printf("INDEX_BENCH entries=%llu dirs=%llu build_ms=%.1f save_ms=%.1f load_ms=%.1f "
           "index_bytes=%llu query_p50_ms=%.3f query_p95_ms=%.3f query_max_ms=%.3f "
           "query_total_ms=%.1f hits=%d incremental_ms=%.1f incremental_save_ms=%.1f "
           "rss_bytes=%llu incremental=%d generated=%d\n",
           (unsigned long long)afe_index_entry_count(db),
           (unsigned long long)afe_index_dir_count(db), build, save, load,
           (unsigned long long)index_bytes, lat[Q / 2], lat[(int)(Q * 0.95)],
           lat[Q - 1], query_total, hits, inc, inc_save,
           (unsigned long long)rss, st == AFE_INDEX_OK ? 1 : 0, generated ? 1 : 0);
    free(lat);
    afe_index_free(db);
    unlink(idx);
    rmdir(idxdir);
    if (generated) {
        char cmd[AFE_PATH_MAX + 16];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", root);
        (void)system(cmd);
    }
    return 0;
}
