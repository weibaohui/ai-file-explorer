/* UI 线程排序/筛选/连续输入的单次耗时基准：1k/2k/4k/8k/16k。 */

#include "../src/fs.h"
#include "../src/monotonic.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

static int compare_double(const void *left, const void *right) {
    double a = *(const double *)left, b = *(const double *)right;
    return (a > b) - (a < b);
}

static double percentile(const double *values, int count, double fraction) {
    double position = (count - 1) * fraction;
    int low = (int)position;
    int high = low + 1 < count ? low + 1 : low;
    double weight = position - low;
    return values[low] * (1.0 - weight) + values[high] * weight;
}

static void sample_print(const char *size_text, const char *name, double *values, int count) {
    qsort(values, (size_t)count, sizeof *values, compare_double);
    printf("%s,%s,%.3f,%.3f,%.3f,%.3f\n", size_text, name, values[count / 2],
           percentile(values, count, 0.95), values[count - 1], values[0]);
}

static void item_path(char *out, size_t cap, const char *root, int index) {
    snprintf(out, cap, "%s/File D%07d.%s", root, index, index % 16 == 1 ? "jpg" : "txt");
}

static double measure(afe_dir *dir, afe_sort_key key, bool desc, const char *query,
                      const afe_filter *filter, int *result_count) {
    double started = afe_now_ms();
    afe_dir_rebuild_view(dir, key, desc, query, false, filter);
    *result_count = dir->view_count;
    return afe_now_ms() - started;
}

static int expect(int count, int limit) {
    return count < limit ? count : limit;
}

static int fail_result(const char *phase, int expected, int actual) {
    fprintf(stderr, "filter bench %s: expected %d entries, got %d\n", phase,
            expected, actual);
    return 0;
}

int main(void) {
    static const int sizes[] = {1000, 2000, 4000, 8000, 16000};
    static const int repeats = 9;
    int status = 1;
    int root_created = 0;
    int created_count = 0;
    char root[] = "/tmp/afe-filter-bench.XXXXXX";
    char path[4096] = "";
    char item[4096];
    afe_dir dir = {0};
    double sort_ms[9], filter_ms[9], query_ms[9], query2_ms[9], query3_ms[9];

    if (!mkdtemp(root)) goto done;
    root_created = 1;
    puts("entries,phase,median_ms,p95_ms,max_ms,min_ms");

    for (size_t size_index = 0; size_index < sizeof sizes / sizeof sizes[0]; size_index++) {
        int count = sizes[size_index];
        char size_text[16];
        created_count = 0;
        snprintf(size_text, sizeof size_text, "%d", count);
        snprintf(path, sizeof path, "%s/%s", root, size_text);
        if (mkdir(path, 0755) != 0) goto done;

        for (int i = 0; i < count; i++) {
            item_path(item, sizeof item, path, i);
            FILE *fp = fopen(item, "w");
            if (!fp || fputs("x\n", fp) == EOF || fclose(fp) != 0) goto done;
            created_count++;
        }

        if (afe_dir_load(&dir, path, -1) != AFE_LOAD_OK || dir.count != count) goto done;
        for (int repeat = 0; repeat < repeats; repeat++) {
            afe_filter extension = {.type = AFE_TYPE_EXTENSION};
            int result = 0;
            snprintf(extension.extension, sizeof extension.extension, "jpg");
            sort_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, NULL, NULL, &result);
            if (result != count && !fail_result("sort", count, result)) goto done;
            query_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, "D00", NULL, &result);
            if (result != count && !fail_result("D00", count, result)) goto done;
            query2_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, "D000", NULL, &result);
            if (result != expect(count, 10000) &&
                !fail_result("D000", expect(count, 10000), result)) goto done;
            query3_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, "D000000", NULL, &result);
            if (result != expect(count, 10) &&
                !fail_result("D000000", expect(count, 10), result)) goto done;
            filter_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, NULL, &extension, &result);
            if (result <= 0 && !fail_result("jpg filter", 1, result)) goto done;
        }

        sample_print(size_text, "sort", sort_ms, repeats);
        sample_print(size_text, "query_d00", query_ms, repeats);
        sample_print(size_text, "query_d000_incremental", query2_ms, repeats);
        sample_print(size_text, "query_d000000_incremental", query3_ms, repeats);
        sample_print(size_text, "filter_jpg", filter_ms, repeats);
        afe_dir_free(&dir);
        for (int i = 0; i < count; i++) {
            item_path(item, sizeof item, path, i);
            unlink(item);
        }
        rmdir(path);
    }
    path[0] = 0;
    status = 0;

done:
    afe_dir_free(&dir);
    if (root_created && path[0]) {
        for (int i = 0; i < created_count; i++) {
            item_path(item, sizeof item, path, i);
            unlink(item);
        }
        rmdir(path);
    }
    if (root_created) rmdir(root);
    return status;
}
