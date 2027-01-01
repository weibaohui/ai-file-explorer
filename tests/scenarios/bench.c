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
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "internal.h"
#include "../../src/ai/ai_internal.h"
#include "../../src/input.h"

#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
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
static char bench_run_dir[AFE_PATH_MAX];
static char bench_watch_dir[AFE_PATH_MAX];
static int bench_batch_n = 10000;
static int bench_batch_kilobytes = 1;
static int bench_create_n = 1000;
static int bench_rename_n = 500;
static int bench_delete_n = 1000;
static long bench_stage_reloads;
static int bench_churn_pid;
static double bench_watch_ready_at;
static bool bench_batch_scenario;
static bool bench_startup_scenario;
static bool bench_filter_scenario;
static bool bench_thumb_scenario;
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

static int bench_root_count(void) {
    if (bench_size == 0) return 0;
    return bench_size < 4 ? 4 : bench_size;
}

static int bench_query_count(int limit) {
    int dirs = bench_root_count() - 4;
    if (dirs <= 0) return 0;
    return dirs < limit ? dirs : limit;
}

static bool bench_batch_valid(const char *root) {
    char path[AFE_PATH_MAX], dupe_dir[AFE_PATH_MAX];
    struct stat st;
    if (lstat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    char expected[64];
    snprintf(expected, sizeof expected, "%d %d", bench_batch_n, bench_batch_kilobytes);
    bench_path_join(path, sizeof path, root, ".fixture");
    FILE *fp = fopen(path, "r");
    if (!fp) return false;
    char got[64] = "";
    bool ok = fgets(got, sizeof got, fp) != NULL;
    if (ok) got[strcspn(got, "\r\n")] = 0;
    fclose(fp);
    if (!ok || strcmp(got, expected) != 0) return false;
    bench_path_join(dupe_dir, sizeof dupe_dir, root, "dupe");
    if (lstat(dupe_dir, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    off_t bytes = (off_t)bench_batch_kilobytes * 1024;
    bench_path_join(path, sizeof path, root, "f0000.bin");
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != bytes) return false;
    bench_path_join(path, sizeof path, dupe_dir, "a.bin");
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != bytes) return false;
    bench_path_join(path, sizeof path, dupe_dir, "b.bin");
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != bytes) return false;
    if (bench_batch_n > 2) {
        bench_path_join(path, sizeof path, dupe_dir, "u00002.bin");
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != bytes) return false;
    }
    return true;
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

static bool bench_mkdir_fresh(const char *path) { return mkdir(path, 0755) == 0; }

static bool bench_dir_is_empty_nofollow(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    DIR *dp = fdopendir(fd);
    if (!dp) { close(fd); return false; }
    bool empty = true;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        empty = false;
        break;
    }
    closedir(dp);
    return empty;
}

static bool bench_read_int(const char *name, int min_value, int *out) {
    const char *value = getenv(name);
    if (!value || !*value) return true;
    char *end = NULL;
    errno = 0;
    long n = strtol(value, &end, 10);
    if (errno || !end || *end || n < min_value || n > INT_MAX) return false;
    *out = (int)n;
    return true;
}

static bool bench_pane_has(const afe_pane *p, const char *name) {
    for (int i = 0; i < p->dir.count; i++)
        if (!strcmp(afe_entry_name(&p->dir, i), name)) return true;
    return false;
}

static int bench_pane_prefix_count(const afe_pane *p, char prefix) {
    int n = 0;
    for (int i = 0; i < p->dir.count; i++) {
        const char *name = afe_entry_name(&p->dir, i);
        if (name[0] == prefix) n++;
    }
    return n;
}

static void bench_spawn_churn(char stage, int count) {
    char argv0[] = "/bin/sh";
    /* mv/rm 写绝对路径：脚本继承应用的 PATH，裸 mv/rm 会走到 PATH 最前面的替身
     * （例如 Claude Code 的 rm-guard，每次 exec 约 10 ms），把 delete/cleanup 拖慢约 20 秒，
     * strict watch 基准因此误报 phase 25 timeout（issue #191）。 */
    char script[] =
        "i=0; dir=$1; stage=$2; limit=$3; while [ \"$i\" -lt \"$limit\" ]; do "
        "case \"$stage\" in "
        "c) : > \"$dir/w$i\" ;; "
        "r) /bin/mv \"$dir/w$i\" \"$dir/r$i\" ;; "
        "d) /bin/rm -f \"$dir/r$i\" ;; "
        "x) /bin/rm -f \"$dir/w$i\" \"$dir/r$i\" ;; esac; i=$((i+1)); done";
    char stage_arg[2] = {stage, 0}, count_arg[32];
    snprintf(count_arg, sizeof count_arg, "%d", count);
    char *argv[] = {argv0, "-c", script, "afe-bench-churn", bench_watch_dir, stage_arg, count_arg, NULL};
    pid_t pid;
    if (posix_spawn(&pid, "/bin/sh", NULL, NULL, argv, environ) == 0) {
        bench_churn_pid = pid;
    } else bench_fail("churn spawn failed");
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

static void bench_query_direct(afe_app *a, afe_pane *p, const char *query) {
    snprintf(p->query, sizeof p->query, "%s", query);
    p->index_due = 0;
    afe_pane_rebuild_uid(a, p->uid);
}

bool afe_pane_bench_gate_match(const char *path) {
    return strcmp(path, bench_watch_dir) == 0;
}

static bool bench_write_pattern(const char *path, int bytes, unsigned char fill, bool unique, uint64_t seed) {
    unsigned char data[4096];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    int left = bytes;
    bool ok = true;
    while (ok && left > 0) {
        int chunk = left < (int)sizeof data ? left : (int)sizeof data;
        memset(data, fill, (size_t)chunk);
        if (unique && bytes - left == 0 && chunk >= 8)
            for (int j = 0; j < 8; j++) data[j] = (unsigned char)(seed >> (j * 8));
        if (write(fd, data, (size_t)chunk) != chunk) ok = false;
        left -= chunk;
    }
    if (close(fd) != 0) ok = false;
    return ok;
}

static bool bench_batch_prepare(const char *root) {
    char path[AFE_PATH_MAX], dupe[AFE_PATH_MAX];
    if (bench_batch_n < 2 || bench_batch_kilobytes <= 0) return false;
    struct stat st;
    if (lstat(root, &st) == 0) return bench_batch_valid(root);
    if (mkdir(root, 0755) != 0) return false;
    int bytes = bench_batch_kilobytes * 1024;
    for (int i = 0; i < bench_batch_n; i++) {
        snprintf(path, sizeof path, "%s/f%04d.bin", root, i);
        if (!bench_write_pattern(path, bytes, 'x', false, 0)) return false;
    }
    snprintf(dupe, sizeof dupe, "%s/dupe", root);
    if (mkdir(dupe, 0755) != 0) return false;
    snprintf(path, sizeof path, "%s/a.bin", dupe);
    if (!bench_write_pattern(path, bytes, 'D', false, 0)) return false;
    snprintf(path, sizeof path, "%s/b.bin", dupe);
    if (!bench_write_pattern(path, bytes, 'D', false, 0)) return false;
    for (int i = 2; i < bench_batch_n; i++) {
        snprintf(path, sizeof path, "%s/u%05d.bin", dupe, i);
        if (!bench_write_pattern(path, bytes, (unsigned char)(65 + i % 26), true, (uint64_t)i)) return false;
    }
    snprintf(path, sizeof path, "%s/.fixture", root);
    FILE *fp = fopen(path, "w");
    if (!fp) return false;
    fprintf(fp, "%d %d\n", bench_batch_n, bench_batch_kilobytes);
    fclose(fp);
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
        bench_size = 0;
        const char *mode = getenv("AFE_BENCH_MODE");
        bench_batch_scenario = mode && (strcmp(mode, "batch") == 0 || strcmp(mode, "watch") == 0);
        bench_startup_scenario = mode && strcmp(mode, "startup") == 0;
        bench_filter_scenario = mode && strcmp(mode, "filter") == 0;
        bench_thumb_scenario = mode && strcmp(mode, "thumb") == 0;
        bench_watch_scenario = mode && strcmp(mode, "watch") == 0;
        bench_stage_reloads = afe_watch_reload_count();
        bench_cross_volume = false;
        bench_batch_target[0] = 0;
        bench_run_dir[0] = 0;
        bench_watch_dir[0] = 0;
        a->test.delete_req = NULL;
        afe_watch_bench_arm(false);
        if (!bench_read_int("AFE_BENCH_SIZE", 0, &bench_size) ||
            !bench_read_int("AFE_BENCH_BATCH_FILES", 2, &bench_batch_n) ||
            !bench_read_int("AFE_BENCH_BATCH_KB", 1, &bench_batch_kilobytes) ||
            !bench_read_int("AFE_BENCH_WATCH_CREATE", 1, &bench_create_n) ||
            !bench_read_int("AFE_BENCH_WATCH_RENAME", 1, &bench_rename_n) ||
            !bench_read_int("AFE_BENCH_WATCH_DELETE", 1, &bench_delete_n)) {
            bench_fail("invalid benchmark integer environment");
            return true;
        }
        if (bench_rename_n > bench_create_n) bench_rename_n = bench_create_n;
        if (bench_delete_n > bench_create_n) bench_delete_n = bench_create_n;
        const char *run_dir = getenv("AFE_BENCH_RUN_DIR");
        if (run_dir && *run_dir) bench_copy_path(bench_run_dir, sizeof bench_run_dir, run_dir);
        if (bench_batch_scenario && !bench_run_dir[0]) {
            bench_fail("missing AFE_BENCH_RUN_DIR for batch/watch");
            return true;
        }
        if (bench_batch_scenario) {
            struct stat st;
            if (lstat(bench_run_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
                bench_fail("AFE_BENCH_RUN_DIR must be an existing directory");
                return true;
            }
            if (bench_size < 1) {
                bench_fail("batch/watch size must be at least 1");
                return true;
            }
        }
        const char *to = getenv("AFE_BENCH_PHASE_TIMEOUT_MS");
        if (to && atof(to) > 0) bench_timeout_ms = atof(to);
        const char *cross = getenv("AFE_BENCH_CROSS_RUN");
        if (bench_batch_scenario && cross && *cross) {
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
        if (p->dir.count != bench_root_count()) {
            char msg[128];
            snprintf(msg, sizeof msg, "root count %d != %d", p->dir.count, bench_root_count());
            bench_fail(msg);
            break;
        }
        {
            char detail[160];
            snprintf(detail, sizeof detail, "entries=%d load_ms=%.1f", p->dir.count, p->dir.load_ms);
            bench_mark("load", detail);
        }
        if (bench_startup_scenario || bench_thumb_scenario) {
            bench_mark("startup", "");
            bench_next(bench_thumb_scenario ? BENCH_MEDIA_LOAD : BENCH_DONE);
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
        if (p->dir.view_count != bench_root_count()) break;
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
        if (p->dir.view_count != bench_root_count()) break;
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
        if (p->dir.view_count != bench_root_count()) break;
        bench_mark("filter_off", "type=any");
        bench_next(BENCH_QUERY_1);
        break;

    case BENCH_QUERY_1:
        if (!bench_started) {
            bench_started = true;
            if (bench_filter_scenario) bench_query_direct(a, p, "d000");
            else afe_set_query(a, "d000");
            break;
        }
        if (p->loading || p->index_due || p->index_job || strcmp(p->query, "d000") != 0) break;
        if (p->dir.view_count != bench_query_count(1000)) {
            if (++bench_stage > 5) {
                char msg[160];
                snprintf(msg, sizeof msg, "query count %d != %d query=%s due=%.1f job=%d",
                         p->dir.view_count, bench_query_count(1000), p->query, p->index_due,
                         p->index_job != NULL);
                bench_fail(msg);
            }
            break;
        }
        {
            char detail[64];
            snprintf(detail, sizeof detail, "q=d000 entries=%d", p->dir.view_count);
            bench_mark("query", detail);
        }
        bench_next(BENCH_QUERY_2);
        break;

    case BENCH_QUERY_2:
        if (!bench_started) {
            bench_started = true;
            if (bench_filter_scenario) bench_query_direct(a, p, "d00000");
            else afe_set_query(a, "d00000");
            break;
        }
        if (p->loading || p->index_due || p->index_job || strcmp(p->query, "d00000") != 0) break;
        if (p->dir.view_count != bench_query_count(10)) {
            if (++bench_stage > 5) {
                char msg[160];
                snprintf(msg, sizeof msg, "query2 count %d != %d", p->dir.view_count,
                         bench_query_count(10));
                bench_fail(msg);
            }
            break;
        }
        {
            char detail[64];
            snprintf(detail, sizeof detail, "q=d00000 entries=%d", p->dir.view_count);
            bench_mark("query2", detail);
        }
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
            if (bench_filter_scenario) bench_query_direct(a, p, "");
            else afe_set_query(a, "");
            break;
        }
        if (p->loading || p->index_due || p->index_job || p->query[0] != 0) break;
        if (p->dir.view_count != bench_root_count()) break;
        bench_mark("query_off", "q=");
        bench_next(bench_filter_scenario ? BENCH_DONE :
                   bench_batch_scenario ? BENCH_BATCH_PREPARE : BENCH_MEDIA_LOAD);
        break;

    case BENCH_MEDIA_LOAD:
        if (!bench_started) {
            if (bench_batch_scenario) {
                bench_mark("media_load", "skipped=mode");
                bench_next(BENCH_BATCH_PREPARE);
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
            snprintf(detail, sizeof detail, "entries=%d ms=%.1f", p->dir.count,
                     afe_now_ms() - bench_phase_start);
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
        if (afe_thumb_busy(a) || a->images.count < 8) break;
        {
            afe_thumb_cache_stats disk;
            afe_thumb_cache_snapshot(&a->images.disk_cache, &disk);
            char detail[256];
            snprintf(detail, sizeof detail,
                     "cached=%d ms=%.1f disk_hits=%llu disk_misses=%llu disk_writes=%llu "
                     "disk_entries=%llu disk_bytes=%llu",
                     a->images.count, afe_now_ms() - bench_phase_start,
                     (unsigned long long)disk.hits, (unsigned long long)disk.misses,
                     (unsigned long long)disk.writes, (unsigned long long)disk.entries,
                     (unsigned long long)disk.bytes);
            bench_mark("thumbs", detail);
        }
        bench_next(bench_thumb_scenario ? BENCH_DONE : BENCH_ROOT_RETURN);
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
        if (p->dir.count != bench_root_count()) break;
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
        if (p->cols[0].dir.count != bench_root_count()) break;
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
        if (p->cols[0].dir.view_count != bench_root_count()) break;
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
        if (p->cols[0].dir.view_count != bench_root_count() - 3) break;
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
        if (p->cols[0].dir.view_count != bench_root_count()) break;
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
            if (p->dir.count != bench_root_count()) break;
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
                bench_next(BENCH_BATCH_PREPARE);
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
            break;
        }
        if (a->usage.job || a->usage.refreshing) break;
        if (!a->usage.dbg_partial_updated) { bench_fail("usage partial refresh failed"); break; }
        if (bench_scan_records > 0 && a->usage.dbg_partial_records < bench_scan_records) {
            bench_fail("usage partial reload lost records");
            break;
        }
        if (a->usage.dbg_partial_bytes == 0 || a->usage.dbg_partial_load_bytes != 0 ||
            !a->usage.dbg_delta_pending) {
            bench_fail("usage partial delta bytes missing");
            break;
        }
        {
            char detail[320];
            snprintf(detail, sizeof detail,
                     "scanned=%d records=%d scan_ms=%.1f merge_ms=%.1f compact_ms=%.1f "
                     "load_ms=%.1f write_ms=%.1f read_ms=%.1f total_ms=%.1f "
                     "write_bytes=%llu read_bytes=%llu delta_pending=%d",
                     a->usage.dbg_partial_scanned, a->usage.dbg_partial_records,
                     a->usage.dbg_partial_scan_ms, a->usage.dbg_partial_merge_ms,
                     a->usage.dbg_partial_compact_ms, a->usage.dbg_partial_load_ms,
                     a->usage.dbg_partial_write_ms, a->usage.dbg_partial_read_ms,
                     a->usage.dbg_partial_total_ms,
                     (unsigned long long)a->usage.dbg_partial_bytes,
                     (unsigned long long)a->usage.dbg_partial_load_bytes,
                     a->usage.dbg_delta_pending);
            bench_mark("usage_refresh", detail);
        }
        afe_usage_close(a);
        bench_next(BENCH_DONE);
        break;

    case BENCH_BATCH_PREPARE:
        if (!bench_started) {
            bench_started = true;
            if (!bench_batch_valid(bench_batch) && !bench_batch_prepare(bench_batch)) {
                bench_fail("batch fixture prepare failed");
                break;
            }
            if (!bench_batch_valid(bench_batch)) { bench_fail("batch fixture invalid"); break; }
            bench_mark("batch_prepare", "fixture=ready");
            bench_next(BENCH_BATCH_COPY);
        }
        break;

    case BENCH_BATCH_COPY:
        if (!bench_started) {
            bench_started = true;
            bench_stage = 0;
            if (bench_cross_volume) {
                if (!bench_dir_is_empty_nofollow(bench_batch_target)) {
                    bench_fail("cross-volume target missing or not empty");
                    break;
                }
                snprintf(bench_batch_copy, sizeof bench_batch_copy, "%s", bench_batch_target);
            } else {
                snprintf(bench_batch_copy, sizeof bench_batch_copy, "%s/copy", bench_run_dir);
                if (!bench_mkdir_fresh(bench_batch_copy)) {
                    bench_fail("copy target create failed");
                    break;
                }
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
            if (!bench_bench_names) { bench_fail("out of memory for copy names"); break; }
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
        if (!bench_dir_is_empty_nofollow(bench_batch_copy)) {
            bench_fail("batch delete left items behind");
            break;
        }
        afe_pane_bench_load_gate(p, false);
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
            bench_batch_dupe[0] = 0;
            if (bench_batch_valid(bench_batch)) {
                snprintf(bench_batch_dupe, sizeof bench_batch_dupe, "%s/dupe", bench_batch);
            }
            if (!bench_batch_dupe[0]) { bench_fail("duplicate fixture missing"); break; }
            afe_go(a, bench_batch_dupe, false);
            bench_stage = 1;
            break;
        }
        if (bench_stage == 1) {
            if (!a->ai) {
                bench_mark("dupe_scan", "disabled=noai");
                afe_ai_dupe_dismiss(a);
                bench_next(bench_watch_scenario ? BENCH_WATCH_SETUP : BENCH_DONE);
                break;
            }
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_batch_dupe) != 0) break;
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
                const afe_ai_dupe *dupe = a->ai->dupe;
                if (dupe->group_n <= 0 || dupe->dbg_hashed <= 0 || dupe->dbg_verified < 2) {
                    char msg[160];
                    snprintf(msg, sizeof msg,
                             "duplicate scan produced no verified groups (groups=%d hashed=%d verified=%d)",
                             dupe->group_n, dupe->dbg_hashed, dupe->dbg_verified);
                    bench_fail(msg);
                    break;
                }
                char detail[224];
                snprintf(detail, sizeof detail,
                         "groups=%d walked=%d hashed=%d verified=%d partial=%d unverified=%d",
                         dupe->group_n, dupe->dbg_walked, dupe->dbg_hashed, dupe->dbg_verified,
                         dupe->partial_scan ? 1 : 0, dupe->unverified_scan ? 1 : 0);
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
            afe_pane_bench_load_gate(p, false);
            snprintf(bench_watch_dir, sizeof bench_watch_dir, "%s/watch", bench_run_dir);
            if (!bench_mkdir_fresh(bench_watch_dir)) {
                bench_fail("watch dir create failed");
                break;
            }
            afe_watch_bench_arm(true);
            bench_watch_ready_at = afe_now_ms() + 1000.0;
            afe_go(a, bench_watch_dir, false);
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
        bool ready = afe_now_ms() >= bench_watch_ready_at;
        if (!ready) break;
        if (!bench_watch_ready()) break;
        if (!afe_watch_tracking(bench_watch_dir)) {
            if (afe_now_ms() > bench_watch_ready_at + 10000.0) {
                bench_fail("watch stream did not start tracking");
                break;
            }
            break;
        }
        afe_watch_reset(bench_watch_dir);
        afe_watch_bench_arm(true);
        bench_next(BENCH_WATCH_CHURN);
        break;

    case BENCH_WATCH_CHURN:
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
        if (bench_stage == 0) {
            bench_stage_reloads = afe_watch_reload_count();
            bench_spawn_churn('c', bench_create_n);
            bench_stage = 1;
            break;
        }
        if (bench_stage == 1) {
            if (!bench_churn_done()) break;
            if (afe_watch_reload_count() <= bench_stage_reloads) break;
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
            if (p->dir.count != bench_create_n) break;
            if (afe_watch_pending_reloads(bench_watch_dir) == 1) break;
            {
                char detail[128];
                snprintf(detail, sizeof detail, "count=%d reloads=%ld", p->dir.count,
                         afe_watch_reload_count());
                bench_mark("watch_create", detail);
            }
            bench_stage = 2;
            break;
        }
        if (bench_stage == 2) {
            bench_stage_reloads = afe_watch_reload_count();
            bench_spawn_churn('r', bench_rename_n);
            bench_stage = 3;
            break;
        }
        if (bench_stage == 3) {
            if (!bench_churn_done()) break;
            if (afe_watch_reload_count() <= bench_stage_reloads) break;
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
            if (p->dir.count != bench_create_n) break;
            if (bench_rename_n > 0 && !bench_pane_has(p, "r0")) break;
            if (bench_pane_prefix_count(p, 'r') != bench_rename_n) break;
            if (bench_pane_prefix_count(p, 'w') != bench_create_n - bench_rename_n) break;
            if (afe_watch_pending_reloads(bench_watch_dir) == 1) break;
            {
                char detail[128];
                snprintf(detail, sizeof detail, "count=%d renamed=%d reloads=%ld",
                         p->dir.count, bench_rename_n, afe_watch_reload_count());
                bench_mark("watch_rename", detail);
            }
            bench_stage = 4;
            break;
        }
        if (bench_stage == 4) {
            bench_stage_reloads = afe_watch_reload_count();
            bench_spawn_churn('d', bench_delete_n);
            bench_stage = 5;
            break;
        }
        if (bench_stage == 5) {
            if (!bench_churn_done()) break;
            if (afe_watch_reload_count() <= bench_stage_reloads) break;
            if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
            int removed = bench_delete_n < bench_rename_n ? bench_delete_n : bench_rename_n;
            if (p->dir.count != bench_create_n - removed) break;
            if (bench_pane_prefix_count(p, 'r') != bench_rename_n - removed) break;
            if (bench_pane_prefix_count(p, 'w') != bench_create_n - bench_rename_n) break;
            if (afe_watch_pending_reloads(bench_watch_dir) == 1) break;
            {
                char detail[128];
                snprintf(detail, sizeof detail, "count=%d deleted=%d reloads=%ld",
                         p->dir.count, removed, afe_watch_reload_count());
                bench_mark("watch_delete", detail);
            }
            bench_next(BENCH_WATCH_CLEANUP);
        }
        break;

    case BENCH_WATCH_CLEANUP:
        if (!bench_started) {
            bench_started = true;
            if (p->dir.count != 0) {
                bench_stage_reloads = afe_watch_reload_count();
                bench_spawn_churn('x', bench_create_n);
                bench_stage = 1;
            } else {
                bench_stage = 2;
            }
            break;
        }
        if (p->loading || p->index_job || strcmp(p->dir.path, bench_watch_dir) != 0) break;
        if (bench_stage == 1) {
            if (!bench_churn_done()) break;
            if (afe_watch_reload_count() <= bench_stage_reloads) break;
            if (p->loading || p->index_job || p->dir.count != 0) break;
            if (afe_watch_pending_reloads(bench_watch_dir) == 1) break;
            bench_stage = 2;
            break;
        }
        if (p->dir.count != 0) break;
        if (afe_watch_pending_reloads(bench_watch_dir) == 1) break;
        {
            char detail[224];
            snprintf(detail, sizeof detail, "create=%d rename=%d delete=%d reloads=%ld",
                     bench_create_n, bench_rename_n, bench_delete_n,
                     afe_watch_reload_count());
            bench_mark("watch_churn", detail);
        }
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
