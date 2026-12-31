#if defined(__APPLE__)
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#elif !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

/* 大批量直接子项补丁的界面线程成本基准：逐项应用（旧路径）对比批量应用。
 * 只测纯内存快照（条目录入、排序、视图/照片数组更新），不碰磁盘和监听，
 * 避免机器负载影响；每组重复多次后报中位数。
 * 用法：afe-patch-bench [重复次数]       手动全量（10k/50k/100k 项，1000/4096 项批次）
 *       afe-patch-bench --ci [重复次数]  CI 小规模（1000 项、500 项批次，默认 1 次） */
#include "../src/fs.h"
#include "../src/monotonic.h"
#include "../src/photos/photos.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { OP_ADD, OP_REMOVE, OP_REPLACE, OP_MIXED } op_kind;

static int cmp_double(const void *left, const void *right) {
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

static void print_row(const char *group, const char *op, const char *mode, int entries, int batch,
                      double *values, int count) {
    qsort(values, (size_t)count, sizeof *values, cmp_double);
    printf("%s,%s,%d,%d,%s,%.3f,%.3f,%.3f,%.3f\n", group, op, entries, batch, mode,
           percentile(values, count, 0.5), percentile(values, count, 0.95), values[0],
           values[count - 1]);
}

static int cmp_remove_desc(const void *left, const void *right) {
    const int *a = left, *b = right;
    return *a < *b ? 1 : *a > *b ? -1 : 0;
}

/* 合成一份带视图索引的目录快照；所有条目大小只在 10..109 之间，新增/替换项用 0 排到前面。 */
static void build_dir(afe_dir *d, int count) {
    memset(d, 0, sizeof *d);
    snprintf(d->path, sizeof d->path, "/tmp/afe-patch-bench");
    d->loaded = true;
    size_t cap = (size_t)count * 16 + 256 * 1024;
    d->names = malloc(cap);
    d->fold_names = malloc(cap);
    d->names_cap = d->fold_names_cap = cap;
    d->items = calloc((size_t)count + 1, sizeof *d->items);
    d->cap = count;
    if (!d->names || !d->fold_names || !d->items) {
        fprintf(stderr, "patch bench: out of memory\n");
        exit(1);
    }
    uint32_t sub_off = (uint32_t)d->names_len;
    memcpy(d->names + sub_off, "bench", 6);
    memcpy(d->fold_names + sub_off, "bench", 6);
    d->names_len = d->fold_names_len = 6;
    for (int i = 0; i < count; i++) {
        char name[32];
        int len = snprintf(name, sizeof name, "f%07d", i);
        uint32_t off = (uint32_t)d->names_len;
        memcpy(d->names + off, name, (size_t)len + 1);
        for (int k = 0; k <= len; k++)
            d->fold_names[off + k] = (char)(name[k] >= 'A' && name[k] <= 'Z'
                                            ? name[k] + 32 : name[k]);
        d->names_len += (size_t)len + 1;
        d->fold_names_len = d->names_len;
        afe_entry *e = &d->items[i];
        e->name_off = off;
        e->name_len = (uint32_t)len;
        e->subdir_off = sub_off;
        e->subdir_len = 5;
        e->depth = 1;
        e->size = 10 + (uint64_t)(i % 100);
        e->mtime = 1700000000 + i;
        e->mode = S_IFREG | 0644;
        e->kind = AFE_KIND_FILE;
        d->n_files++;
    }
    d->count = count;
    afe_dir_rebuild_view(d, AFE_SORT_SIZE, false, NULL, true, NULL);
}

static int remove_item(int i, int count, int batch) {
    return (int)((long long)i * count / batch);
}

static void fill_plan_inputs(op_kind op, int count, int batch, char (*bufs)[32],
                             const char **names, afe_child_stat *stats, afe_patch_plan *plans) {
    int adds = op == OP_ADD ? batch : op == OP_MIXED ? batch / 2 : 0;
    int removes = op == OP_REMOVE ? batch : op == OP_MIXED ? batch - adds : 0;
    int replaces = op == OP_REPLACE ? batch : 0;
    for (int i = 0; i < batch; i++) {
        names[i] = bufs[i];
        memset(&stats[i], 0, sizeof stats[i]);
        memset(&plans[i], 0, sizeof plans[i]);
        if (i < adds) {
            snprintf(bufs[i], sizeof bufs[i], "a%07d", i);
            stats[i].exists = true;
            stats[i].st.st_mode = S_IFREG | 0644;
            stats[i].st.st_size = 0;
            stats[i].st.st_mtime = 1700000000;
            plans[i].status = AFE_PATCH_ADDED;
            plans[i].item = -1;
        } else if (i < adds + removes) {
            int item = remove_item(i - adds, count, removes);
            snprintf(bufs[i], sizeof bufs[i], "f%07d", item);
            stats[i].exists = false;
            stats[i].err = ENOENT;
            plans[i].status = AFE_PATCH_REMOVED;
            plans[i].item = item;
        } else {
            int item = remove_item(i - adds - removes, count, replaces);
            snprintf(bufs[i], sizeof bufs[i], "f%07d", item);
            stats[i].exists = true;
            stats[i].st.st_mode = S_IFREG | 0644;
            stats[i].st.st_size = 0;
            stats[i].st.st_mtime = 1700000000;
            plans[i].status = AFE_PATCH_REPLACED;
            plans[i].item = item;
        }
    }
}

static int apply_legacy(afe_dir *d, const char **names, const afe_child_stat *stats,
                        afe_patch_plan *plans, int batch) {
    int *order = malloc((size_t)batch * sizeof *order);
    int *removes = malloc((size_t)batch * sizeof *removes);
    if (!order || !removes) { free(order); free(removes); return 0; }
    int on = 0, rn = 0;
    for (int i = 0; i < batch; i++) {
        if (plans[i].status == AFE_PATCH_REMOVED) removes[rn++] = i;
        else order[on++] = i;
    }
    /* 旧 pane.c 的删除顺序：按条目下标降序，先删大的避免后续下标错位。 */
    qsort(removes, (size_t)rn, sizeof *removes, cmp_remove_desc);
    for (int i = 0; i < rn; i++) order[on++] = removes[i];
    afe_dir_name_index_drop(d);
    int ok = 1;
    for (int k = 0; k < on; k++) {
        int i = order[k];
        afe_patch_status status = afe_dir_patch_apply_plan(d, names[i], &stats[i], &plans[i]);
        if (status == AFE_PATCH_FALLBACK) { ok = 0; break; }
        int item = status == AFE_PATCH_ADDED ? d->count - 1 : plans[i].item;
        if (!afe_dir_view_patch(d, status, item, AFE_SORT_SIZE, false, NULL, true, NULL)) {
            ok = 0;
            break;
        }
    }
    free(order);
    free(removes);
    return ok;
}

static int apply_batch(afe_dir *d, const char **names, const afe_child_stat *stats,
                       afe_patch_plan *plans, int batch, int *remap) {
    return afe_dir_patch_apply_batch(d, names, stats, plans, batch, AFE_SORT_SIZE, false,
                                     NULL, true, NULL, remap);
}

/* 名字索引不要求每批都有（小目录或刚好未建）；校验所有条目名字存在且可被 plan_child 定位。 */
static int check_names(afe_dir *d) {
    for (int i = 0; i < d->count; i++) {
        const char *name = afe_entry_name(d, i);
        if (!name || !*name) return 0;
        afe_child_stat cs;
        afe_patch_plan plan;
        memset(&cs, 0, sizeof cs);
        cs.exists = true;
        cs.st.st_mode = S_IFREG | 0644;
        if (afe_dir_patch_plan_child(d, name, &cs, false, &plan) != AFE_PATCH_REPLACED ||
            plan.item != i)
            return 0;
    }
    return 1;
}

/* 校验批量/逐项结果与整表重排、名字查找完全一致，并保持 row_of 尾部为 -1 不变量。 */
static int check_dir(afe_dir *d, int want) {
    if (d->count != want || d->view_count != want) return 0;
    for (int r = 0; r < d->view_count; r++) {
        int it = d->view[r];
        if (it < 0 || it >= d->count || d->row_of[it] != r) return 0;
    }
    for (int k = d->count; k < d->row_of_cap; k++)
        if (d->row_of[k] != -1) return 0;
    if (!afe_dir_patch_apply_begin(d) || !check_names(d)) return 0;
    int n = d->view_count;
    int *view = malloc((size_t)(n > 0 ? n : 1) * sizeof *view);
    int *row = malloc((size_t)(d->count > 0 ? d->count : 1) * sizeof *row);
    if (!view || !row) { free(view); free(row); return 0; }
    if (n > 0) memcpy(view, d->view, (size_t)n * sizeof *view);
    if (d->count > 0) memcpy(row, d->row_of, (size_t)d->count * sizeof *row);
    afe_dir_rebuild_view(d, AFE_SORT_SIZE, false, NULL, true, NULL);
    int ok = d->view_count == n &&
             (n == 0 || !memcmp(view, d->view, (size_t)n * sizeof *view)) &&
             (d->count == 0 || !memcmp(row, d->row_of, (size_t)d->count * sizeof *row));
    free(view);
    free(row);
    return ok;
}

static void run_dir_case(int count, int batch, op_kind op, const char *op_name, int repeats) {
    double legacy[64], batched[64];
    if (repeats > 64) repeats = 64;
    char (*bufs)[32] = calloc((size_t)batch, sizeof *bufs);
    const char **names = calloc((size_t)batch, sizeof *names);
    afe_child_stat *stats = calloc((size_t)batch, sizeof *stats);
    afe_patch_plan *plans = calloc((size_t)batch, sizeof *plans);
    int *remap = calloc((size_t)count, sizeof *remap);
    if (!bufs || !names || !stats || !plans || !remap) {
        fprintf(stderr, "patch bench: out of memory\n");
        exit(1);
    }
    int adds = op == OP_ADD ? batch : op == OP_MIXED ? batch / 2 : 0;
    int removes = op == OP_REMOVE ? batch : op == OP_MIXED ? batch - adds : 0;
    int want = count + adds - removes;
    for (int mode = 0; mode < 2; mode++) {
        double *out = mode == 0 ? legacy : batched;
        for (int r = 0; r < repeats; r++) {
            afe_dir d;
            build_dir(&d, count);
            fill_plan_inputs(op, count, batch, bufs, names, stats, plans);
            double t0 = afe_now_ms();
            int ok = afe_dir_patch_apply_begin(&d);
            for (int i = 0; ok && i < batch; i++) {
                afe_patch_plan plan;
                if (afe_dir_patch_plan_child(&d, names[i], &stats[i], false, &plan) !=
                    plans[i].status || plan.item != plans[i].item)
                    ok = 0;
                else
                    plans[i] = plan;
            }
            if (ok) {
                if (mode == 0) ok = apply_legacy(&d, names, stats, plans, batch);
                else ok = apply_batch(&d, names, stats, plans, batch, remap);
            }
            double elapsed = afe_now_ms() - t0;
            if (!ok || !check_dir(&d, want)) {
                fprintf(stderr, "patch bench: %s %s n=%d m=%d failed (count=%d/%d)\n",
                        op_name, mode == 0 ? "legacy" : "batch", count, batch, d.count, want);
                afe_dir_free(&d);
                exit(1);
            }
            out[r] = elapsed;
            afe_dir_free(&d);
        }
        print_row("dir", op_name, mode == 0 ? "legacy" : "batch", count, batch, out, repeats);
    }
    free(remap);
    free(plans);
    free(stats);
    free(names);
    free(bufs);
}

static void run_photo_case(int count, int batch, op_kind op, const char *op_name, int repeats) {
    double legacy[64], batched[64];
    if (repeats > 64) repeats = 64;
    afe_patch_plan *plans = calloc((size_t)batch, sizeof *plans);
    int *remap = calloc((size_t)count, sizeof *remap);
    uint8_t *gone = calloc((size_t)count, 1);
    uint8_t *replaced = op == OP_REPLACE ? calloc((size_t)count, 1) : NULL;
    if (!plans || !remap || !gone || (op == OP_REPLACE && !replaced)) {
        fprintf(stderr, "patch bench: out of memory\n");
        exit(1);
    }
    int adds = op == OP_ADD ? batch : 0;
    int removes = op == OP_REMOVE ? batch : 0;
    int want = count + adds - removes;
    for (int i = 0; i < batch; i++) {
        memset(&plans[i], 0, sizeof plans[i]);
        if (op == OP_ADD) {
            plans[i].status = AFE_PATCH_ADDED;
            plans[i].item = -1;
        } else {
            plans[i].status = op == OP_REMOVE ? AFE_PATCH_REMOVED : AFE_PATCH_REPLACED;
            plans[i].item = remove_item(i, count, batch);
            if (op == OP_REMOVE && plans[i].item >= 0 && plans[i].item < count)
                gone[plans[i].item] = 1;
            if (op == OP_REPLACE && plans[i].item >= 0 && plans[i].item < count)
                replaced[plans[i].item] = 1;
        }
    }
    for (int old = 0, w = 0; old < count; old++) {
        remap[old] = gone[old] ? -1 : w++;
    }
    int want_scan = op == OP_ADD ? count : op == OP_REMOVE ? want : count;
    if (op == OP_REPLACE) {
        for (int i = 0; i < batch; i++)
            if (plans[i].item >= 0 && plans[i].item < want_scan) want_scan = plans[i].item;
    }
    for (int mode = 0; mode < 2; mode++) {
        double *out = mode == 0 ? legacy : batched;
        for (int r = 0; r < repeats; r++) {
            static afe_pane pane;
            memset(&pane, 0, sizeof pane);
            pane.dir.count = count;
            if (!afe_photos_prepare(&pane)) {
                fprintf(stderr, "patch bench: photos prepare failed\n");
                exit(1);
            }
            for (int i = 0; i < count; i++)
                pane.photos->sizes[i] = (afe_photo_size){(uint32_t)(100 + i % 5), 100};
            pane.photos->scan = count;
            double t0 = afe_now_ms();
            if (mode == 0) {
                if (op == OP_ADD) {
                    for (int i = 0; i < batch; i++) {
                        pane.dir.count = count + i + 1;
                        afe_photos_patch(&pane, AFE_PATCH_ADDED, pane.dir.count - 1);
                    }
                } else if (op == OP_REMOVE) {
                    for (int i = batch - 1; i >= 0; i--)
                        afe_photos_patch(&pane, AFE_PATCH_REMOVED, plans[i].item);
                    pane.dir.count = count - batch;
                } else {
                    for (int i = 0; i < batch; i++)
                        afe_photos_patch(&pane, AFE_PATCH_REPLACED, plans[i].item);
                }
            } else {
                pane.dir.count = want;
                afe_photos_patch_batch(&pane, count, remap, plans, batch);
            }
            double elapsed = afe_now_ms() - t0;
            bool intact = pane.photos && pane.photos->count == want &&
                          pane.photos->scan == want_scan && !pane.photos->layout.valid;
            if (intact && op == OP_ADD) {
                for (int i = 0; i < want; i++) {
                    uint32_t ew = i < count ? (uint32_t)(100 + i % 5) : 0;
                    uint32_t eh = i < count ? 100 : 0;
                    if (pane.photos->sizes[i].w != ew || pane.photos->sizes[i].h != eh) {
                        intact = false;
                        break;
                    }
                }
            } else if (intact && op == OP_REMOVE) {
                for (int old = 0; old < count; old++) {
                    if (remap[old] < 0) continue;
                    int i = remap[old];
                    uint32_t ew = (uint32_t)(100 + old % 5), eh = 100;
                    if (i < 0 || i >= want ||
                        pane.photos->sizes[i].w != ew || pane.photos->sizes[i].h != eh) {
                        intact = false;
                        break;
                    }
                }
            } else if (intact) {
                for (int i = 0; i < want; i++) {
                    uint32_t ew = replaced[i] ? 0 : (uint32_t)(100 + i % 5);
                    uint32_t eh = replaced[i] ? 0 : 100;
                    if (pane.photos->sizes[i].w != ew || pane.photos->sizes[i].h != eh) {
                        intact = false;
                        break;
                    }
                }
                for (int k = 0; intact && k < batch; k++) {
                    int item = plans[k].item;
                    if (item < 0 || item >= want) intact = false;
                    else if (pane.photos->sizes[item].w || pane.photos->sizes[item].h) intact = false;
                }
            }
            if (!intact) {
                fprintf(stderr, "patch bench: photos %s %s n=%d m=%d failed\n",
                        op_name, mode == 0 ? "legacy" : "batch", count, batch);
                exit(1);
            }
            out[r] = elapsed;
            afe_photos_reset(&pane);
        }
        print_row("photos", op_name, mode == 0 ? "legacy" : "batch", count, batch, out, repeats);
    }
    free(gone);
    free(replaced);
    free(remap);
    free(plans);
}

/* 连续多个新增批次：旧路径每批都丢掉名字索引，下一批 apply_begin 得整份重建；批量路径保留索引。 */
static void run_repeat_add_case(int count, int batch, int batches, int repeats) {
    double legacy[64], batched[64];
    if (repeats > 64) repeats = 64;
    int total = batch * batches;
    char (*bufs)[32] = calloc((size_t)total, sizeof *bufs);
    const char **names = calloc((size_t)total, sizeof *names);
    afe_child_stat *stats = calloc((size_t)total, sizeof *stats);
    afe_patch_plan *plans = calloc((size_t)batch, sizeof *plans);
    int *remap = calloc((size_t)(count + total), sizeof *remap);
    if (!bufs || !names || !stats || !plans || !remap) {
        fprintf(stderr, "patch bench: out of memory\n");
        exit(1);
    }
    for (int i = 0; i < total; i++) {
        names[i] = bufs[i];
        snprintf(bufs[i], sizeof bufs[i], "a%02d%07d", i / batch, i % batch);
        memset(&stats[i], 0, sizeof stats[i]);
        stats[i].exists = true;
        stats[i].st.st_mode = S_IFREG | 0644;
        stats[i].st.st_size = 0;
        stats[i].st.st_mtime = 1700000000;
    }
    int want = count + total;
    for (int mode = 0; mode < 2; mode++) {
        double *out = mode == 0 ? legacy : batched;
        for (int r = 0; r < repeats; r++) {
            afe_dir d;
            build_dir(&d, count);
            double t0 = afe_now_ms();
            int ok = 1;
            for (int b = 0; b < batches && ok; b++) {
                const char **bn = names + b * batch;
                const afe_child_stat *bs = stats + b * batch;
                if (!afe_dir_patch_apply_begin(&d)) { ok = 0; break; }
                for (int i = 0; i < batch; i++) {
                    if (afe_dir_patch_plan_child(&d, bn[i], &bs[i], false, &plans[i]) !=
                        AFE_PATCH_ADDED)
                        ok = 0;
                }
                if (!ok) break;
                if (mode == 0) ok = apply_legacy(&d, bn, bs, plans, batch);
                else ok = apply_batch(&d, bn, bs, plans, batch, remap);
            }
            double elapsed = afe_now_ms() - t0;
            if (!ok || !check_dir(&d, want)) {
                fprintf(stderr, "patch bench: repeat %s n=%d m=%d b=%d failed\n",
                        mode == 0 ? "legacy" : "batch", count, batch, batches);
                afe_dir_free(&d);
                exit(1);
            }
            out[r] = elapsed;
            afe_dir_free(&d);
        }
        print_row("dir", "add5", mode == 0 ? "legacy" : "batch", count, batch, out, repeats);
    }
    free(remap);
    free(plans);
    free(stats);
    free(names);
    free(bufs);
}

int main(int argc, char **argv) {
    bool ci = argc > 1 && strcmp(argv[1], "--ci") == 0;
    int arg = ci ? 2 : 1;
    int repeats = argc > arg ? atoi(argv[arg]) : ci ? 1 : 3;
    if (repeats < 1) repeats = ci ? 1 : 3;
    static const int full_dir_sizes[] = {10000, 50000, 100000};
    static const int full_other_sizes[] = {10000, 100000};
    static const int ci_sizes[] = {1000};
    static const int full_batches[] = {1000, 4096};
    static const int ci_batches[] = {500};
    const int *dir_sizes = ci ? ci_sizes : full_dir_sizes;
    size_t dir_size_count = ci ? 1 : sizeof full_dir_sizes / sizeof full_dir_sizes[0];
    const int *other_sizes = ci ? ci_sizes : full_other_sizes;
    size_t other_size_count = ci ? 1 : sizeof full_other_sizes / sizeof full_other_sizes[0];
    const int *batches = ci ? ci_batches : full_batches;
    size_t batch_count = ci ? 1 : sizeof full_batches / sizeof full_batches[0];
    int repeat_batch = ci ? ci_batches[0] : 1000;
    puts("group,op,entries,batch,mode,median_ms,p95_ms,min_ms,max_ms");
    for (size_t si = 0; si < dir_size_count; si++) {
        for (size_t bi = 0; bi < batch_count; bi++) {
            int n = dir_sizes[si], m = batches[bi];
            run_dir_case(n, m, OP_ADD, "add", repeats);
            run_dir_case(n, m, OP_REMOVE, "remove", repeats);
            run_dir_case(n, m, OP_REPLACE, "replace", repeats);
            run_dir_case(n, m, OP_MIXED, "mixed", repeats);
        }
    }
    for (size_t si = 0; si < other_size_count; si++) {
        int n = other_sizes[si];
        for (size_t bi = 0; bi < batch_count; bi++) {
            int m = batches[bi];
            run_photo_case(n, m, OP_ADD, "add", repeats);
            run_photo_case(n, m, OP_REMOVE, "remove", repeats);
            run_photo_case(n, m, OP_REPLACE, "replace", repeats);
        }
    }
    for (size_t si = 0; si < other_size_count; si++)
        run_repeat_add_case(other_sizes[si], repeat_batch, 5, repeats);
    return 0;
}
