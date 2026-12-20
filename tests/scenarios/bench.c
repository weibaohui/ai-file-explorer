/*
 * 100k/200k 目录基准（tests/bench.sh 配套，AFE_SELFTEST=bench）。
 *
 * 夹具布局见 tests/bench_fixture.py：索引根下有 a_small（局部刷新目标）、
 * b_media（8 张 BMP）和 big（正好 AFE_BENCH_SIZE 项，内含 a_target 小目录）。
 * 场景按顺序走：
 * 首次读目录、后台排序、筛选、搜索防抖 + 后台索引、真实鼠标框选、缩略图解码、
 * 多栏后台重排、空间分析全量扫描、打开面板、对 a_small 做局部刷新。
 *
 * 每一步都等真实状态（加载/索引/解码/刷新任务结束），不按固定帧数判断结果；
 * 运行期间每帧申请一次唤醒，让界面在后台任务跑着的时候持续出帧供诊断统计。
 * 结束时打印 BENCH 行并退出；bench.sh 从 stderr 里取 AFE_DIAG_JSON。
 */
#include "internal.h"
#include "../../src/ai/ai_internal.h"
#include "../../src/input.h"

#include <dirent.h>
#include <errno.h>
#include <spawn.h>

extern char **environ;

enum {
    BENCH_LOAD = 0,
    BENCH_SORT,
    BENCH_SUBDIR,
    BENCH_FILTER_ON,
    BENCH_FILTER_OFF,
    BENCH_QUERY_1,
    BENCH_QUERY_2,
    BENCH_MARQUEE,
    BENCH_QUERY_OFF,
    BENCH_MEDIA_LOAD,
    BENCH_THUMBS,
    BENCH_ROOT_RETURN,
    BENCH_COLUMNS_OPEN,
    BENCH_COLUMNS_SORT,
    BENCH_COLUMNS_FILTER,
    BENCH_COLUMNS_FILTER_OFF,
    BENCH_ROOT_CLEAN,
    BENCH_USAGE_SCAN,
    BENCH_USAGE_PANEL,
    BENCH_USAGE_REFRESH,
    BENCH_BATCH_PREPARE,
    BENCH_BATCH_COPY,
    BENCH_BATCH_DELETE,
    BENCH_DUPE_SCAN,
    BENCH_WATCH_SETUP,
    BENCH_WATCH_CHURN,
    BENCH_WATCH_CLEANUP,
    BENCH_DONE
};

static int bench_phase = -1;
static bool bench_started;
static bool bench_done;
static bool bench_failed;
static int bench_stage;
static double bench_phase_start;
static double bench_timeout_ms = 300000.0;
static int bench_size;
static int bench_scan_records;
static char bench_root[AFE_PATH_MAX];
static char bench_target[AFE_PATH_MAX];
static char bench_media[AFE_PATH_MAX];
static char bench_usage_root[AFE_PATH_MAX];
static char bench_small[AFE_PATH_MAX];
static char bench_batch[AFE_PATH_MAX];
static char bench_batch_dupe[AFE_PATH_MAX];
static char bench_batch_copy[AFE_PATH_MAX];
static char bench_batch_target[AFE_PATH_MAX];
static char bench_watch_dir[AFE_PATH_MAX];
static int bench_batch_n = 2;
static int bench_batch_kilobytes = 64;
static int bench_create_n = 1000;
static int bench_rename_n = 500;
static int bench_delete_n = 1000;
static long bench_stage_reloads;
static int bench_churn_pid;
static int bench_churn_stage;
static double bench_watch_ready_at;
static bool bench_batch_scenario;
static bool bench_startup_scenario;
static bool bench_watch_scenario;
static bool bench_cross_volume;
static char **bench_bench_names;
static cui_vec2 bench_mq_from, bench_mq_to;

static void bench_fail(const char *msg) {
    if (!bench_failed) {
        printf("BENCH error=%s\n", msg);
        fflush(stdout);
    }
    bench_failed = true;
    bench_done = true;
    cui_app_quit(NULL);
}

static void bench_mark(const char *name, const char *detail) {
    if (detail && *detail) printf("BENCH phase=%s %s\n", name, detail);
    else printf("BENCH phase=%s\n", name);
    fflush(stdout);
}

static void bench_next(int phase) {
    bench_phase = phase;
    bench_started = false;
    bench_stage = 0;
    bench_phase_start = afe_now_ms();
    if (phase == BENCH_WATCH_SETUP || phase == BENCH_WATCH_CHURN || phase == BENCH_WATCH_CLEANUP)
        bench_stage_reloads = afe_watch_reload_count();
}

static void bench_copy_path(char *dst, size_t cap, const char *src) {
    snprintf(dst, cap, "%s", src ? src : "");
    size_t n = strlen(dst);
    while (n > 1 && dst[n - 1] == '/') dst[--n] = 0;
}

static void bench_path_join(char *out, size_t cap, const char *dir, const char *name) {
    snprintf(out, cap, "%s/%s", dir, name);
}

static void bench_remove_tree(const char *path) {
    DIR *dp = opendir(path);
    if (!dp) { unlink(path); return; }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[AFE_PATH_MAX];
        bench_path_join(child, sizeof child, path, de->d_name);
        bench_remove_tree(child);
    }
    closedir(dp);
    rmdir(path);
}

static bool bench_batch_valid(const char *root) {
    char path[AFE_PATH_MAX];
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    char expected[64];
    snprintf(expected, sizeof expected, "%d", bench_batch_n);
    bench_path_join(path, sizeof path, root, ".fixture");
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    char got[64] = "";
    bool ok = fgets(got, sizeof got, fp) != NULL;
    if (ok) got[strcspn(got, "\r\n")] = 0;
    ok = ok && strcmp(got, expected) == 0;
    fclose(fp);
    return ok;
}

static bool bench_watch_ready(void) {
    char real[AFE_PATH_MAX];
    afe_watch_resolve(bench_watch_dir, real, sizeof real);
    struct stat st;
    return stat(real, &st) == 0;
}

static bool bench_watch_supported(void) {
    const char *watch = getenv("AFE_WATCH");
    return !watch || strcmp(watch, "0") != 0;
}

static bool bench_path_within(const char *root, const char *path) {
    size_t n = strlen(root);
    while (n && root[n - 1] == '/') n--;
    return strncmp(path, root, n) == 0 && (path[n] == '/' || path[n] == 0);
}

static void bench_spawn_churn(char stage, int count) {
    char argv0[] = "/bin/sh";
    char script[512];
    snprintf(script, sizeof script,
             "i=0; while [ \"$i\" -lt %d ]; do "
             "case %c in "
             "c) : > '%s/w'$i ;; "
             "r) mv '%s/w'$i '%s/r'$i ;; "
             "d) rm -f '%s/r'$i ;; "
             "x) rm -f '%s/w'$i ;; esac; i=$((i+1)); done",
             count, stage, bench_watch_dir, bench_watch_dir, bench_watch_dir,
             bench_watch_dir, bench_watch_dir);
    char *argv[] = {argv0, "-c", script, NULL};
    pid_t pid;
    if (posix_spawn(&pid, "/bin/sh", NULL, NULL, argv, environ) == 0) {
        bench_churn_pid = pid;
        bench_churn_stage = stage;
    }
}

static bool bench_churn_done(void) {
    if (!bench_churn_pid) return true;
    int status;
    pid_t pid = waitpid(bench_churn_pid, &status, WNOHANG);
    if (pid == bench_churn_pid) {
        bench_churn_pid = 0;
        return true;
    }
    return false;
}

static void bench_watch_after_churn(afe_app *a) {
    if (!bench_watch_scenario || !afe_watch_using_benchmark_queue()) return;
    double now = afe_now_ms();
    afe_pane *p = afe_active(a);
    if (!p->watch_dirty) {
        p->watch_dirty = true;
        p->watch_first = now;
        p->watch_last = now;
    } else {
        p->watch_last = now;
    }
}

bool afe_pane_bench_gate_match(const char *path) {
    return strcmp(path, bench_watch_dir) == 0;
}

static bool bench_batch_prepare(const char *root) {
    char path[AFE_PATH_MAX], data[65536];
    int fd;
    memset(data, 'x', sizeof data);
    if (mkdir(root, 0755) != 0 && errno != EEXIST) return false;
    for (int i = 0; i < bench_batch_n; i++) {
        snprintf(path, sizeof path, "%s/f%04d.bin", root, i);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return false;
        int left = bench_batch_kilobytes * 1024;
        while (left > 0) {
            int chunk = left < (int)sizeof data ? left : (int)sizeof data;
            if (write(fd, data, (size_t)chunk) != chunk) { close(fd); return false; }
            left -= chunk;
        }
        close(fd);
    }
    snprintf(path, sizeof path, "%s/.fixture", root);
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    fprintf(fp, "%d\n", bench_batch_n);
    fclose(fp);
    char dupe[256];
    snprintf(dupe, sizeof dupe, "%s", "dupe payload shared by the benchmark fixtures");
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/dup%d.bin", root, i);
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) return false;
        if (write(fd, dupe, strlen(dupe)) != (ssize_t)strlen(dupe)) { close(fd); return false; }
        close(fd);
    }
    return true;
}

static void bench_select_all(afe_app *a, const char *name) {
    afe_pane *p = afe_active(a);
    afe_clear_selection(a);
    for (int i = 0; i < p->dir.count; i++)
        if (!strncmp(afe_entry_name(&p->dir, i), name, strlen(name))) afe_select_toggle(a, i);
}

/* 窗口放到两分钟以后：手动重新分析照常跑，但 tick 不会在扫描结束后又自己起一遍。 */
static void bench_usage_outside_window(afe_app *a) {
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    int now = lt.tm_hour * 60 + lt.tm_min;
    int start = (now + 2) % (24 * 60), end = (start + 1) % (24 * 60);
    char win[16];
    snprintf(win, sizeof win, "%02d:%02d-%02d:%02d",
             start / 60, start % 60, end / 60, end % 60);
    afe_settings_set(a, "usage.window", win);
}

bool selftest_bench(cui_ctx *ui, afe_app *a, const char *what, uint64_t frame, const selftest_paths *paths) {
    (void)frame;
    if (strcmp(what, "bench") != 0) return false;
    if (bench_done) return true;

    if (bench_phase < 0) {
        if (!paths->in || !*paths->in) { bench_fail("missing AFE_SELFTEST_IN"); return true; }
        bench_copy_path(bench_root, sizeof bench_root, paths->in);
        if (paths->arg && *paths->arg) bench_copy_path(bench_media, sizeof bench_media, paths->arg);
        else {
            snprintf(bench_usage_root, sizeof bench_usage_root, "%s", bench_root);
            char *slash = strrchr(bench_usage_root, '/');
            if (slash && !strcmp(slash + 1, "big")) *slash = 0;
            snprintf(bench_media, sizeof bench_media, "%s/b_media", bench_usage_root);
        }
        const char *usage_root = getenv("AFE_BENCH_USAGE_ROOT");
        if (usage_root && *usage_root) bench_copy_path(bench_usage_root, sizeof bench_usage_root, usage_root);
        else if (!bench_usage_root[0]) {
            bench_copy_path(bench_usage_root, sizeof bench_usage_root, bench_media);
            char *slash = strrchr(bench_usage_root, '/');
            if (slash && !strcmp(slash + 1, "b_media")) *slash = 0;
        }
        snprintf(bench_small, sizeof bench_small, "%s/a_small", bench_usage_root);
        snprintf(bench_target, sizeof bench_target, "%s/a_target", bench_root);
        snprintf(bench_batch, sizeof bench_batch, "%s/a_batch", bench_usage_root);
        const char *sz = getenv("AFE_BENCH_SIZE");
        bench_size = sz ? atoi(sz) : 0;
        const char *mode = getenv("AFE_BENCH_MODE");
        bench_batch_scenario = mode && (strcmp(mode, "batch") == 0 || strcmp(mode, "watch") == 0);
        bench_startup_scenario = mode && strcmp(mode, "startup") == 0;
        bench_watch_scenario = mode && strcmp(mode, "watch") == 0;
        bench_stage_reloads = afe_watch_reload_count();
        bench_cross_volume = false;
        bench_batch_target[0] = 0;
        a->test.delete_req = NULL;
        const char *batch = getenv("AFE_BENCH_BATCH_FILES");
        if (batch && atoi(batch) > 0) bench_batch_n = atoi(batch);
        batch = getenv("AFE_BENCH_BATCH_KB");
        if (batch && atoi(batch) > 0) bench_batch_kilobytes = atoi(batch);
        batch = getenv("AFE_BENCH_WATCH_CREATE");
        if (batch && atoi(batch) > 0) bench_create_n = atoi(batch);
        batch = getenv("AFE_BENCH_WATCH_RENAME");
        if (batch && atoi(batch) > 0) bench_rename_n = atoi(batch);
        batch = getenv("AFE_BENCH_WATCH_DELETE");
        if (batch && atoi(batch) > 0) bench_delete_n = atoi(batch);
        const char *to = getenv("AFE_BENCH_PHASE_TIMEOUT_MS");
        if (to && atof(to) > 0) bench_timeout_ms = atof(to);
        const char *cross = getenv("AFE_BENCH_CROSS_DIR");
        if (bench_batch_scenario && cross && *cross) {
            if (!bench_path_within(bench_usage_root, cross)) {
                bench_fail("cross-volume target must be under fixture root");
                return true;
            }
            bench_copy_path(bench_batch_target, sizeof bench_batch_target, cross);
            bench_cross_volume = true;
        }
        a->test.dump_after = 1000000000;
        bench_next(BENCH_LOAD);
    }

    if (afe_now_ms() - bench_phase_start > bench_timeout_ms) {
        char msg[96];
        snprintf(msg, sizeof msg, "phase %d timeout", bench_phase);
        bench_fail(msg);
        return true;
    }
    afe_pane *p = afe_active(a);
    cui_request_wakeup(ui, 0.016f);
    if (bench_phase >= BENCH_WATCH_SETUP) cui_request_wakeup(ui, 1.0f);

    switch (bench_phase) {
    case BENCH_LOAD:
        if (p->loading || p->index_job) break;
        if (strcmp(p->dir.path, bench_root) != 0) break;
        if (p->dir.truncated) { bench_fail("root directory truncated"); break; }
        if (bench_size > 0 && p->dir.count != bench_size) {
            char msg[128];
            snprintf(msg, sizeof msg, "root count %d != %d", p->dir.count, bench_size);
            bench_fail(msg);
            break;
        }
        {
            char detail[160];
            snprintf(detail, sizeof detail, "entries=%d load_ms=%.1f", p->dir.count, p->dir.load_ms);
            bench_mark("load", detail);
        }
        if (bench_startup_scenario) {
            bench_mark("startup", "");
            bench_next(BENCH_DONE);
            break;
        }
        bench_next(BENCH_SORT);
        break;

    case BENCH_SORT:
        if (!bench_started) {
            bench_started = true;
            afe_set_sort(a, AFE_SORT_SIZE);
            break;
        }
        if (p->loading || p->index_job || p->sort != AFE_SORT_SIZE) break;
        if (bench_size > 0 && p->dir.view_count != bench_size) break;
        {
            char detail[128];
            snprintf(detail, sizeof detail, "entries=%d", p->dir.view_count);
            bench_mark("sort", detail);
        }
        bench_next(BENCH_SUBDIR);
        break;

    case BENCH_SUBDIR:
        if (!bench_started) {
            bench_started = true;
            afe_set_sort(a, AFE_SORT_SUBDIR);
            break;
        }
        if (p->loading || p->index_job || p->sort != AFE_SORT_SUBDIR) break;
        if (bench_size > 0 && p->dir.view_count != bench_size) break;
        {
            int item = p->dir.view_count > 0 ? p->dir.view[0] : -1;
            char detail[256];
            snprintf(detail, sizeof detail, "entries=%d subdir=%s depth=%d",
                     p->dir.view_count, afe_entry_subdir(&p->dir, item), afe_entry_depth(&p->dir, item));
            bench_mark("subdir_sort", detail);
        }
        bench_next(BENCH_FILTER_ON);
        break;

    case BENCH_FILTER_ON:
        if (!bench_started) {
            bench_started = true;
            afe_filter f = { .type = AFE_TYPE_IMAGE };
            afe_set_filter(a, &f);
            break;
        }
        if (p->loading || p->index_job || p->filter.type != AFE_TYPE_IMAGE) break;
        if (p->dir.view_count != 1) { bench_fail("image filter did not match one file"); break; }
        bench_mark("filter", "type=image entries=1");
        bench_next(BENCH_FILTER_OFF);
        break;

    case BENCH_FILTER_OFF:
        if (!bench_started) {
            bench_started = true;
            afe_filter f = {0};
            afe_set_filter(a, &f);
            break;
        }
        if (p->loading || p->index_job || p->filter.type != AFE_TYPE_ANY) break;
        if (bench_size > 0 && p->dir.view_count != bench_size) break;
        bench_mark("filter_off", "type=any");
        bench_next(BENCH_QUERY_1);
        break;

    case BENCH_QUERY_1:
        if (!bench_started) {
            bench_started = true;
            afe_set_query(a, "d000");
            break;
        }
        if (p->loading || p->index_due || p->index_job || strcmp(p->query, "d000") != 0) break;
        if (p->dir.view_count != 1000) break;
        bench_mark("query", "q=d000 entries=1000");
        bench_next(BENCH_QUERY_2);
        break;

    case BENCH_QUERY_2:
        if (!bench_started) {
            bench_started = true;
            afe_set_query(a, "d00000");
            break;
        }
        if (p->loading || p->index_due || p->index_job || strcmp(p->query, "d00000") != 0) break;
        if (p->dir.view_count != 10) break;
        bench_mark("query2", "q=d00000 entries=10");
        bench_next(BENCH_MARQUEE);
        break;

    case BENCH_MARQUEE: {
            if (bench_batch_scenario) { bench_next(BENCH_QUERY_OFF); break; }
        cui_rect area = a->test.list;
        cui_rect row0 = a->test.row_count > 0 ? a->test.row[0] : area;
        if (area.w <= 0 || area.h <= 0 || row0.h <= 0) break;
        if (bench_stage == 0) {
            afe_clear_selection(a);
            bench_mq_from = (cui_vec2){ area.x + area.w * 0.8f, area.y + area.h - 24.0f };
            bench_mq_to = (cui_vec2){ area.x + area.w * 0.5f,
                                      row0.y + 3 * AFE_ROW_H + AFE_ROW_H * 0.5f };
            bench_stage = 1;
            break;
        }
        if (bench_stage == 1) {
            cui_input_mouse_move(ui, bench_mq_from.x, bench_mq_from.y);
            bench_stage = 2;
        } else if (bench_stage == 2) {
            cui_input_mouse_button(ui, CUI_MOUSE_LEFT, true);
            bench_stage = 3;
        } else if (bench_stage == 3) {
            cui_input_mouse_move(ui, bench_mq_to.x, bench_mq_to.y);
            bench_stage = 4;
        } else if (bench_stage < 14) {
            bench_stage++;
        } else if (bench_stage == 14) {
            cui_input_mouse_button(ui, CUI_MOUSE_LEFT, false);
            bench_stage = 15;
        } else {
            if (p->sel.count <= 0) { bench_fail("marquee selected nothing"); break; }
            char detail[64];
            snprintf(detail, sizeof detail, "selected=%d", p->sel.count);
            afe_clear_selection(a);
            bench_mark("marquee", detail);
            bench_next(BENCH_QUERY_OFF);
        }
        break;
    }

    case BENCH_QUERY_OFF:
        if (!bench_started) {
            bench_started = true;
            p->index_due = 0;
            afe_set_query(a, "");
            break;
        }
        if (p->loading || p->index_due || p->index_job || p->query[0] != 0) break;
        if (bench_size > 0 && p->dir.view_count != bench_size) break;
        bench_mark("query_off", "q=");
        bench_next(BENCH_MEDIA_LOAD);
        break;

    case BENCH_MEDIA_LOAD:
        if (!bench_started) {
            if (bench_batch_scenario) {
                bench_mark("media_load", "skipped=mode");
                bench_next(BENCH_BATCH_COPY);
                break;
            }
            bench_started = true;
            afe_go(a, bench_media, true);
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_media) != 0) break;
        if (p->dir.count < 8) break;
        {
            char detail[128];
            snprintf(detail, sizeof detail, "entries=%d", p->dir.count);
            bench_mark("media_load", detail);
        }
        bench_next(BENCH_THUMBS);
        break;

    case BENCH_THUMBS:
        if (!bench_started) {
            bench_started = true;
            afe_set_view(a, AFE_VIEW_THUMB);
            break;
        }
        if (p->view != AFE_VIEW_THUMB || p->loading) break;
        if (a->images.queued > 0 || a->images.thumb_job || a->images.count < 8) break;
        {
            char detail[160];
            snprintf(detail, sizeof detail, "cached=%d hits=%llu misses=%llu bytes=%zu",
                     a->images.count, (unsigned long long)a->images.hits,
                     (unsigned long long)a->images.misses, a->images.bytes);
            bench_mark("thumbs", detail);
        }
        bench_next(BENCH_ROOT_RETURN);
        break;

    case BENCH_ROOT_RETURN:
        if (!bench_started) {
            bench_started = true;
            afe_set_view(a, AFE_VIEW_LIST);
            afe_go(a, bench_root, false);
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_root) != 0) break;
        if (p->view != AFE_VIEW_LIST || p->filter.type != AFE_TYPE_ANY) break;
        if (bench_size > 0 && p->dir.count != bench_size) break;
        bench_mark("root_return", "view=list");
        bench_next(BENCH_COLUMNS_OPEN);
        break;

    case BENCH_COLUMNS_OPEN:
        if (!bench_started) {
            bench_started = true;
            afe_set_view(a, AFE_VIEW_COLUMNS);
            int item = -1;
            for (int i = 0; i < p->dir.count; i++)
                if (!strcmp(afe_entry_name(&p->dir, i), "a_target")) { item = i; break; }
            if (item < 0) { bench_fail("a_target missing in root"); break; }
            afe_columns_open_item(a, item);
            break;
        }
        if (p->loading || p->index_job || p->col_count != 1) break;
        if (strcmp(p->cols[0].dir.path, bench_root) != 0 || strcmp(p->dir.path, bench_target) != 0) break;
        if (bench_size > 0 && p->cols[0].dir.count != bench_size) break;
        bench_mark("columns_open", "cols=1");
        bench_next(BENCH_COLUMNS_SORT);
        break;

    case BENCH_COLUMNS_SORT:
        if (!bench_started) {
            bench_started = true;
            afe_set_sort(a, AFE_SORT_MTIME);
            break;
        }
        if (p->loading || p->index_job || p->col_count < 1 || p->sort != AFE_SORT_MTIME) break;
        if (bench_size > 0 && p->cols[0].dir.view_count != bench_size) break;
        bench_mark("columns_sort", "sort=mtime");
        bench_next(BENCH_COLUMNS_FILTER);
        break;

    case BENCH_COLUMNS_FILTER:
        if (!bench_started) {
            bench_started = true;
            afe_filter f = { .type = AFE_TYPE_FOLDER };
            afe_set_filter(a, &f);
            break;
        }
        if (p->loading || p->index_job || p->col_count < 1 || p->filter.type != AFE_TYPE_FOLDER) break;
        if (bench_size > 0 && p->cols[0].dir.view_count != bench_size - 3) break;
        bench_mark("columns_filter", "type=folder");
        bench_next(BENCH_COLUMNS_FILTER_OFF);
        break;

    case BENCH_COLUMNS_FILTER_OFF:
        if (!bench_started) {
            bench_started = true;
            afe_filter f = {0};
            afe_set_filter(a, &f);
            break;
        }
        if (p->loading || p->index_job || p->col_count < 1 || p->filter.type != AFE_TYPE_ANY) break;
        if (bench_size > 0 && p->cols[0].dir.view_count != bench_size) break;
        bench_mark("columns_filter_off", "type=any");
        bench_next(BENCH_ROOT_CLEAN);
        break;

    case BENCH_ROOT_CLEAN:
        if (!bench_started) {
            bench_started = true;
            afe_set_view(a, AFE_VIEW_LIST);
            afe_go(a, bench_root, false);
            break;
        }
        if (bench_stage == 0) {
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_root) != 0) break;
            if (bench_size > 0 && p->dir.count != bench_size) break;
            bench_stage = 1;
            afe_set_view(a, AFE_VIEW_LIST);
            break;
        }
        if (p->loading || p->index_job || p->view != AFE_VIEW_LIST || p->col_count != 0) break;
        bench_mark("root_clean", "view=list cols=0");
        bench_next(BENCH_USAGE_SCAN);
        break;

    case BENCH_USAGE_SCAN:
        if (!bench_started) {
            if (bench_batch_scenario) {
                bench_mark("usage_scan", "skipped=mode");
                bench_next(BENCH_BATCH_COPY);
                break;
            }
            bench_started = true;
            afe_settings_set(a, "usage.enabled", "1");
            bench_usage_outside_window(a);
            afe_settings_set(a, "usage.stale_days", "7");
            afe_usage_reanalyze(a);
            break;
        }
        if (a->usage.job || a->usage.dbg_scans <= 0 || !a->usage.dbg_finished) break;
        if (a->usage.dbg_records <= 0) { bench_fail("usage scan recorded nothing"); break; }
        {
            char detail[160];
            snprintf(detail, sizeof detail, "records=%d open_calls=%d",
                     a->usage.dbg_records, a->usage.dbg_open_calls);
            bench_mark("usage_scan", detail);
        }
        bench_scan_records = a->usage.dbg_records;
        bench_next(BENCH_USAGE_PANEL);
        break;

    case BENCH_USAGE_PANEL: {
        if (!bench_started) {
            bench_started = true;
            afe_usage_open(a);
            break;
        }
        if (!a->dialogs.usage || a->usage.job || a->usage.view_state != 2 || a->usage.tree_count <= 0) break;
        int node = -1;
        for (int i = 0; i < a->usage.tree_count; i++) {
            char got[AFE_PATH_MAX];
            if (!afe_usage_node_path(a, i, got, sizeof got)) continue;
            if (!strcmp(got, bench_small)) { node = i; break; }
        }
        if (node < 0) { bench_fail("a_small missing in usage tree"); break; }
        afe_usage_refresh_node(a, node);
        if (!a->usage.job) { bench_fail("usage refresh did not start"); break; }
        {
            char detail[128];
            snprintf(detail, sizeof detail, "nodes=%d refresh_node=%d",
                     a->usage.tree_count, node);
            bench_mark("usage_panel", detail);
        }
        bench_next(BENCH_USAGE_REFRESH);
        break;
    }

    case BENCH_USAGE_REFRESH:
        if (!bench_started) {
            bench_started = true;
            bench_mark("usage_refresh", "sample=ready");
            afe_usage_close(a);
            bench_next(BENCH_BATCH_PREPARE);
            break;
        }
        if (a->usage.job || a->usage.refreshing) break;
        if (!a->usage.dbg_partial_updated) { bench_fail("usage partial refresh failed"); break; }
        if (bench_scan_records > 0 && a->usage.dbg_partial_records < bench_scan_records) {
            bench_fail("usage partial reload lost records");
            break;
        }
        if (a->usage.dbg_partial_bytes == 0 || a->usage.dbg_partial_load_bytes == 0) {
            bench_fail("usage partial compact/reload bytes missing");
            break;
        }
        {
            char detail[320];
            snprintf(detail, sizeof detail,
                     "scanned=%d records=%d scan_ms=%.1f compact_ms=%.1f load_ms=%.1f "
                     "total_ms=%.1f write_bytes=%llu read_bytes=%llu",
                     a->usage.dbg_partial_scanned, a->usage.dbg_partial_records,
                     a->usage.dbg_partial_scan_ms, a->usage.dbg_partial_compact_ms,
                     a->usage.dbg_partial_load_ms, a->usage.dbg_partial_total_ms,
                     (unsigned long long)a->usage.dbg_partial_bytes,
                     (unsigned long long)a->usage.dbg_partial_load_bytes);
            bench_mark("usage_refresh", detail);
        }
        afe_usage_close(a);
        bench_next(BENCH_BATCH_PREPARE);
        break;

    case BENCH_BATCH_PREPARE:
        if (!bench_started) {
            bench_started = true;
            bench_stage = 0;
            if (!bench_batch_valid(bench_batch) && !bench_batch_prepare(bench_batch)) {
                bench_fail("batch fixture prepare failed");
                break;
            }
            afe_pane_reload(a, p, NULL);
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_root) != 0) break;
        if (bench_stage == 0) {
            bench_stage = 1;
            break;
        }
        bench_mark("batch_prepare", "fixture=ready");
        bench_next(BENCH_BATCH_COPY);
        break;

    case BENCH_BATCH_COPY:
        if (!bench_started) {
            bench_started = true;
            bench_stage = 0;
            snprintf(bench_batch_copy, sizeof bench_batch_copy, "%s.copy", bench_batch);
            if (bench_cross_volume) snprintf(bench_batch_copy, sizeof bench_batch_copy, "%s", bench_batch_target);
            bench_remove_tree(bench_batch_copy);
            if (mkdir(bench_batch_copy, 0755) != 0 && errno != EEXIST) {
                bench_fail("copy target create failed");
                break;
            }
            memset(&a->test.bench_transfer, 0, sizeof a->test.bench_transfer);
            break;
        }
        if (bench_stage == 0) {
            if (strcmp(p->dir.path, bench_root) != 0 || p->loading || p->index_job) break;
            if (!bench_batch_valid(bench_batch)) { bench_fail("batch fixture invalid"); break; }
            snprintf(a->test.bench_transfer.src_dir, sizeof a->test.bench_transfer.src_dir, "%s", bench_batch);
            snprintf(a->test.bench_transfer.dst_dir, sizeof a->test.bench_transfer.dst_dir, "%s", bench_batch_copy);
            a->test.bench_transfer.done = 0;
            bench_bench_names = malloc((size_t)bench_batch_n * sizeof *bench_bench_names);
            for (int i = 0; i < bench_batch_n; i++) {
                char name[16];
                snprintf(name, sizeof name, "f%04d.bin", i);
                bench_bench_names[i] = strdup(name);
            }
            afe_transfers_state *tr = &a->transfers;
            tr->clip.valid = true;
            tr->clip.cut = false;
            tr->clip.count = bench_batch_n;
            snprintf(tr->clip.dir, sizeof tr->clip.dir, "%s", bench_batch);
            free(tr->clip.names);
            tr->clip.names = bench_bench_names;
            bench_bench_names = NULL;
            tr->clip_revision++;
            afe_paste_to(a, bench_batch_copy);
            bench_stage = 1;
            break;
        }
        if (afe_jobs_next(a, AFE_JOB_TRANSFER, NULL) || p->loading || p->index_job ||
            p->watch_dirty || a->test.bench_transfer.done == 0) break;
        afe_bench_transfer_clear(a);
        bench_mark("batch_copy", "fixture=complete");
        bench_next(BENCH_BATCH_DELETE);
        break;

    case BENCH_BATCH_DELETE:
        if (!bench_started) {
            bench_started = true;
            bench_stage = 0;
            p->dbg_no_reload = 1;
            afe_watch_reset(p->dir.path);
            a->test.delete_req = NULL;
            afe_go(a, bench_batch_copy, false);
            break;
        }
        if (bench_stage == 0) {
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_batch_copy) != 0) break;
            afe_clear_selection(a);
            bench_select_all(a, "f");
            if (p->sel.count != bench_batch_n) {
                bench_fail("delete selection failed");
                break;
            }
            afe_delete_start(a);
            bench_stage = 1;
            break;
        }
        if (a->test.delete_req) break;
        if (p->loading || p->index_job || p->watch_dirty) break;
        {
            char detail[64];
            snprintf(detail, sizeof detail, "items=%d", bench_batch_n);
            bench_mark("batch_delete", detail);
        }
        bench_next(BENCH_DUPE_SCAN);
        break;

    case BENCH_DUPE_SCAN:
        if (!bench_started) {
            bench_started = true;
            afe_watch_reset(p->dir.path);
            bench_path_join(bench_batch_dupe, sizeof bench_batch_dupe, bench_usage_root, "a_dupe");
            if (bench_batch_valid(bench_batch)) {
                snprintf(bench_batch_dupe, sizeof bench_batch_dupe, "%s/dupe", bench_batch);
            }
            if (!bench_batch_valid(bench_batch)) bench_batch_dupe[0] = 0;
            if (bench_batch_dupe[0]) afe_go(a, bench_batch_dupe, false);
            bench_stage = 1;
            break;
        }
        if (bench_stage == 1) {
            if (!a->ai) {
                bench_mark("dupe_scan", "disabled=noai");
                afe_ai_dupe_dismiss(a);
                bench_next(BENCH_DONE);
                break;
            }
            if (p->loading || p->index_job || !bench_batch_dupe[0] ||
                strcmp(p->dir.path, bench_batch_dupe) != 0) break;
            bench_stage = 2;
            break;
        }
        if (bench_stage == 2) {
            bench_stage = 3;
            afe_ai_dupe_begin(a, p);
            break;
        }
        if (bench_stage == 3) {
            if (!a->ai || !a->ai->dupe) { bench_fail("duplicate scan did not start"); break; }
            if (a->ai->dupe->state == AFE_DUPE_FAILED || a->ai->dupe->state == AFE_DUPE_CANCELLED) {
                bench_fail("duplicate scan failed");
                break;
            }
            if (a->ai->dupe->state != AFE_DUPE_REVIEWING && a->ai->dupe->state != AFE_DUPE_DONE) break;
            {
                char detail[96];
                snprintf(detail, sizeof detail, "groups=%d walked=%d",
                         a->ai->dupe->group_n, a->ai->dupe->partial_scan ? -1 : 2);
                bench_mark("dupe_scan", detail);
            }
            afe_ai_dupe_dismiss(a);
            bench_next(bench_watch_scenario ? BENCH_WATCH_SETUP : BENCH_DONE);
            break;
        }
        break;

    case BENCH_WATCH_SETUP:
        if (!bench_started) {
            bench_started = true;
            bench_stage = 0;
            if (!bench_watch_supported()) {
                bench_mark("watch_churn", "supported=0");
                bench_next(BENCH_DONE);
                break;
            }
            snprintf(bench_watch_dir, sizeof bench_watch_dir, "%s/a_watch", bench_usage_root);
            bench_remove_tree(bench_watch_dir);
            mkdir(bench_watch_dir, 0755);
            bench_watch_ready_at = afe_now_ms() + 1000.0;
            afe_go(a, bench_watch_dir, false);
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
        bool ready = afe_now_ms() >= bench_watch_ready_at;
        if (!ready) break;
        if (!bench_watch_ready()) break;
        bench_stage_reloads = afe_watch_reload_count();
        if (bench_churn_stage != 'c') bench_spawn_churn('c', bench_create_n);
        else if (!bench_churn_done()) break;
        else {
            bench_started = false;
            bench_stage = 1;
            bench_next(BENCH_WATCH_CHURN);
            afe_watch_reset(bench_watch_dir);
            break;
        }
        break;

    case BENCH_WATCH_CHURN:
        if (bench_stage == 0) {
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
            bench_stage = 1;
            break;
        }
        if (bench_stage == 1) {
            bool ready = afe_now_ms() >= bench_watch_ready_at;
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0)
                break;
            if (!ready) break;
            if (!bench_watch_ready()) break;
            bench_stage_reloads = afe_watch_reload_count();
            if (bench_churn_stage != 'r') bench_spawn_churn('r', bench_rename_n);
            else if (!bench_churn_done()) break;
            else {
                bench_started = false;
                bench_stage = 2;
            }
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
        if (afe_watch_pending_reloads(bench_watch_dir) == 1) break;
        if (bench_churn_stage != 'd') bench_spawn_churn('d', bench_delete_n);
        if (!bench_churn_done()) break;
        afe_watch_expect_churn((uint64_t)bench_delete_n);
        bench_watch_after_churn(a);
        afe_pane_bench_load_gate(p, false);
        bench_started = false;
        bench_stage = 4;
        bench_next(BENCH_WATCH_CLEANUP);
        break;

    case BENCH_WATCH_CLEANUP:
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
        if (bench_churn_stage != 'x' && p->dir.count != 0)
            bench_spawn_churn('x', bench_create_n);
        if (!bench_churn_done()) break;
        bench_watch_after_churn(a);
        if (p->dir.count != 0) break;
        {
            char detail[192];
            snprintf(detail, sizeof detail, "create=%d rename=%d delete=%d reloads=%ld",
                     bench_create_n, bench_rename_n, bench_delete_n,
                     afe_watch_reload_count());
            bench_mark("watch_churn", detail);
        }
        bench_stage = 4;
        bench_next(BENCH_DONE);
        break;

    case BENCH_DONE:
        bench_mark("done", "");
        bench_done = true;
        cui_app_quit(NULL);
        break;

    default:
        bench_fail("invalid phase");
        break;
    }
    return true;
}
