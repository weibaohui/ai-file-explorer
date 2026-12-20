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

static double measure(afe_dir *dir, afe_sort_key key, bool desc, const char *query,
                      const afe_filter *filter) {
    double started = afe_now_ms();
    afe_dir_rebuild_view(dir, key, desc, query, false, filter);
    return afe_now_ms() - started;
}

int main(void) {
    static const int sizes[] = {1000, 2000, 4000, 8000, 16000};
    static const int repeats = 9;
    char root[] = "/tmp/afe-filter-bench.XXXXXX";
    if (!mkdtemp(root)) return 1;
    puts("entries,phase,median_ms,p95_ms,max_ms,min_ms");

    for (size_t size_index = 0; size_index < sizeof sizes / sizeof sizes[0]; size_index++) {
        int count = sizes[size_index];
        char size_text[16], path[4096];
        snprintf(size_text, sizeof size_text, "%d", count);
        snprintf(path, sizeof path, "%s/%s", root, size_text);
        if (mkdir(path, 0755) != 0) return 1;

        for (int i = 0; i < count; i++) {
            char item[4096];
            if (i % 8 == 0) snprintf(item, sizeof item, "%s/Dir D%d", path, i);
            else snprintf(item, sizeof item, "%s/File D%d.%s", path, i,
                          i % 16 == 1 ? "jpg" : "txt");
            FILE *fp = fopen(item, "w");
            if (!fp) return 1;
            fclose(fp);
        }

        afe_dir dir = {0};
        if (afe_dir_load(&dir, path, -1) != AFE_LOAD_OK || dir.count != count) return 1;
        double sort_ms[9], filter_ms[9], query_ms[9], query2_ms[9], query3_ms[9];
        for (int repeat = 0; repeat < repeats; repeat++) {
            afe_filter extension = {.type = AFE_TYPE_EXTENSION};
            snprintf(extension.extension, sizeof extension.extension, "jpg");
            sort_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, NULL, NULL);
            query_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, "D00", NULL);
            query2_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, "D000", NULL);
            query3_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, "D0000", NULL);
            filter_ms[repeat] = measure(&dir, AFE_SORT_NAME, false, NULL, &extension);
        }
        sample_print(size_text, "sort", sort_ms, repeats);
        sample_print(size_text, "query_d00", query_ms, repeats);
        sample_print(size_text, "query_d000_incremental", query2_ms, repeats);
        sample_print(size_text, "query_d0000_incremental", query3_ms, repeats);
        sample_print(size_text, "filter_jpg", filter_ms, repeats);
        afe_dir_free(&dir);
        snprintf(path, sizeof path, "%s/%s", root, size_text);
        for (int i = 0; i < count; i++) {
            char item[4096];
            if (i % 8 == 0) snprintf(item, sizeof item, "%s/Dir D%d", path, i);
            else snprintf(item, sizeof item, "%s/File D%d.%s", path, i,
                          i % 16 == 1 ? "jpg" : "txt");
            unlink(item);
        }
        rmdir(path);
    }
    rmdir(root);
    return 0;
}
