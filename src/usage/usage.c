/*
 * usage.c —— 闲时磁盘占用索引：小工具、任务提交与收尾、监视对象和对外接口
 *
 * 只在接电源、夜间窗口内、用户闲着的时候，在独立的 usage 队列（limit 1）上慢慢扫。
 * 索引按目录一条记录、自底向上写：一个目录的子树扫完才落一条，父目录在它后面。走到某个
 * 目录时先看它自己这一条：mtime 没变而且是完整记录，就把整棵子树的总量直接加给父级，
 * 不再 opendir——续跑也就是从根再走一遍，没走完的目录自然要进去，走完的 O(1) 跳过。
 *
 * 要重扫的目录先把旧记录标成作废（I 行）再进去：万一中途关应用、窗口结束，父目录没有
 * 新记录，下次一定会再进；已经写完的子目录照常命中。索引里旧记录后面跟着新记录，
 * 加载时后者覆盖前者，完整跑完再原子替换成去掉作废项的压缩版。
 *
 * 按职责拆在 usage*.c 几个文件里：索引存储/增量日志在 usage_store.c，扫描在
 * usage_scan.c，分类与视图读取在 usage_view.c，空间分析工作区（过滤、待删列表、
 * 废纸篓）在 usage_workspace.c；跨文件的声明在 internal.h，对外只有 usage.h。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../monotonic.h"
#include "../nav.h"
#include "../platform/native.h"
#include "../platform/idle.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define USAGE_FULL_RESCAN_SEC  (30LL * 86400)
#define USAGE_DEFAULT_WINDOW   "01:30-05:00"
#define USAGE_DEFAULT_STALE    7
#define USAGE_COMPACT_IDLE_MS  60000.0

/* ------------------------------------------------------------------ */
/* 小工具                                                              */
/* ------------------------------------------------------------------ */

int64_t usage_now_sec(void) { return (int64_t)time(NULL); }
double usage_now_ms(void) { return afe_now_ms(); }

void usage_dir_path(char *out, size_t cap) {
    afe_user_data_file("AFE_USAGE_DIR", "usage", out, cap);
}

void usage_list_path(char *out, size_t cap) {
    afe_user_data_file("AFE_USAGE_LIST", "usage.txt", out, cap);
}

int64_t usage_mtime_ns(const struct stat *st) {
#if defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000LL + st->st_mtimespec.tv_nsec;
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    return (int64_t)st->st_mtim.tv_sec * 1000000000LL + st->st_mtim.tv_nsec;
#else
    return (int64_t)st->st_mtime * 1000000000LL;
#endif
}

uint64_t usage_hash_path(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 1099511628211ull; }
    return h;
}

void usage_root(const afe_app *a, char *out, size_t cap) {
    (void)a;
    const char *e = getenv("AFE_USAGE_ROOT");
    snprintf(out, cap, "%s", e && *e ? e : "/");
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
}

void afe_usage_root_path(const afe_app *a, char *out, size_t cap) { usage_root(a, out, cap); }

bool usage_power_ok(void) {
    const char *e = getenv("AFE_USAGE_POWER");
    if (e && *e) return e[0] == '1';
    return afe_native_on_power();
}

int usage_idle_sec(void) {
    const char *e = getenv("AFE_USAGE_IDLE_SEC");
    if (e && *e) return atoi(e);
    return 30;
}

int64_t usage_idle_ms(const afe_app *a) {
    double system_idle = afe_native_system_idle_sec();
    if (system_idle >= 0) return (int64_t)(system_idle * 1000.0);
    return (int64_t)usage_now_ms() - __atomic_load_n(&a->usage.last_input_ms, __ATOMIC_RELAXED);
}

double usage_compact_idle_ms(void) {
    const char *e = getenv("AFE_USAGE_COMPACT_IDLE_MS");
    if (e && *e) {
        double v = atof(e);
        if (v >= 0.0) return v;
    }
    return USAGE_COMPACT_IDLE_MS;
}

static bool parse_hhmm(const char *s, int *min) {
    int h = 0, m = 0, digits = 0;
    while (*s == ' ') s++;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9') {
        if (++digits > 2) return false;
        h = h * 10 + (*s++ - '0');
    }
    if (*s++ != ':') return false;
    if (*s < '0' || *s > '9') return false;
    digits = 0;
    while (*s >= '0' && *s <= '9') {
        if (++digits > 2) return false;
        m = m * 10 + (*s++ - '0');
    }
    while (*s == ' ') s++;
    if (*s || h > 23 || m > 59) return false;
    *min = h * 60 + m;
    return true;
}

bool usage_parse_window(const char *text, int *start, int *end) {
    if (!text || !*text) return false;
    const char *dash = strchr(text, '-');
    if (!dash) return false;
    char a[32], b[32];
    size_t n = (size_t)(dash - text);
    if (n >= sizeof a) return false;
    memcpy(a, text, n);
    a[n] = 0;
    snprintf(b, sizeof b, "%s", dash + 1);
    return parse_hhmm(a, start) && parse_hhmm(b, end);
}

int usage_parse_stale_days(const afe_app *a) {
    const char *v = afe_settings_get(a, "usage.stale_days");
    int d = v && *v ? atoi(v) : USAGE_DEFAULT_STALE;
    return d >= 1 && d <= 3650 ? d : USAGE_DEFAULT_STALE;
}

void usage_local_now(int *minute, int64_t *day_key) {
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    if (minute) *minute = lt.tm_hour * 60 + lt.tm_min;
    if (day_key) *day_key = (int64_t)(lt.tm_year + 1900) * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday;
}

bool usage_inside_window(int start, int end, int now_min) {
    if (start == end) return true;
    if (start < end) return now_min >= start && now_min < end;
    return now_min >= start || now_min < end;
}

int usage_secs_to_window(int start, int now_min) {
    int d = start - now_min;
    if (d <= 0) d += 24 * 60;
    return d * 60;
}

void usage_meta_path(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.meta", dir, (unsigned long long)usage_hash_path(root));
}

void usage_idx_path(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.idx", dir, (unsigned long long)usage_hash_path(root));
}

void usage_delta_path(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.delta", dir, (unsigned long long)usage_hash_path(root));
}

void usage_test_crash(const char *point) {
    const char *scenario = getenv("AFE_SELFTEST");
    const char *want = getenv("AFE_USAGE_TEST_CRASH");
    if (scenario && *scenario && want && !strcmp(want, point)) _exit(86);
}

bool usage_test_fail(const char *point) {
    const char *scenario = getenv("AFE_SELFTEST");
    const char *want = getenv("AFE_USAGE_TEST_FAIL");
    return scenario && *scenario && want && !strcmp(want, point);
}

uint64_t usage_generation(void) {
    static uint64_t sequence;
    uint64_t value = ((uint64_t)usage_now_sec() << 32) ^ (uint64_t)(uintptr_t)&value ^
                     (uint64_t)getpid() ^ (uint64_t)time(NULL) ^ ++sequence;
    return value ? value : 1;
}

void usage_nag_path(char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    snprintf(out, cap, "%s/nagged", dir);
}

bool usage_path_under(const char *path, const char *root) {
    if (!path || !root || !*path || !*root) return false;
    size_t n = strlen(root);
    if (n == 1 && root[0] == '/') return path[0] == '/';
    return !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

static void usage_start_view_state(afe_app *a, int level, const char *path,
                                   const char *keep_sel, const char *keep_expand,
                                   bool keep_expand_on);
static void usage_start_scan(afe_app *a, const char *root, bool manual);
static void usage_start_compact(afe_app *a);

static void usage_reset_tree_view(afe_app *a) {
    memset(a->usage.expanded, 0, sizeof a->usage.expanded);
    a->usage.col_count = 1;
    a->usage.col_stack[0] = 0;
    a->usage.tree_cursor = -1;
    a->usage.hover_node = -1;
    a->usage.ctx_node = -1;
    a->usage.reveal_node = -1;
    a->usage.last_click_node = -1;
    a->usage.last_click_time = 0;
    for (int i = 0; i < a->usage.tree_count; i++) {
        afe_usage_node *n = &a->usage.tree[i];
        if (n->is_dir && n->depth <= 1 && n->first_child != UINT32_MAX) a->usage.expanded[i] = true;
    }
    a->usage.sel_node = a->usage.tree_count > 1 ? 1 : 0;
    afe_usage_recompute_filter(a);
    /* 过滤/搜索生效时，落在一个看得见的孩子上 */
    int pick = -1;
    for (uint32_t c = a->usage.tree_count ? a->usage.tree[0].first_child : UINT32_MAX;
         c != UINT32_MAX; c = a->usage.tree[c].next_sibling) {
        if (a->usage.tree[c].visible) { pick = (int)c; break; }
    }
    a->usage.sel_node = pick >= 0 ? pick : 0;
    if (a->usage.sel_node > 0)
        for (int p = (int)a->usage.tree[a->usage.sel_node].parent; p > 0; p = (int)a->usage.tree[p].parent)
            a->usage.expanded[p] = true;
}

static int usage_find_node_path(afe_app *a, const char *path) {
    afe_usage *u = &a->usage;
    if (!u->tree || !path || !*path) return -1;
    for (int i = 0; i < u->tree_count; i++) {
        char got[AFE_PATH_MAX];
        usage_node_path_in(u->tree_root, u->tree, i, got, sizeof got);
        if (!strcmp(got, path)) return i;
    }
    return -1;
}

static void finish_compact(afe_app *a, usage_req *r) {
    afe_usage *u = &a->usage;
    if (r->failed) u->compact_retry_at = usage_now_ms() + 60000.0;
    else if (r->stopped) u->compact_retry_at = usage_now_ms() + 1000.0;
    else {
        u->compact_retry_at = 0;
        u->dbg_compacts++;
    }
}

static void finish_refresh(afe_app *a, usage_req *r, afe_job *j) {
    afe_usage *u = &a->usage;
    bool dialog_open = a->dialogs.usage;
    u->refreshing = false;
    if (r->compact_failed) u->compact_retry_at = usage_now_ms() + 60000.0;
    u->dbg_refresh_open_calls = r->open_calls;
    u->dbg_finished = r->finished ? 1 : 0;
    u->dbg_partial_updated = r->partial_updated;
    u->dbg_partial_scanned = r->partial_scanned;
    u->dbg_partial_records = r->partial_records;
    u->dbg_partial_scan_ms = r->partial_scan_ms;
    u->dbg_partial_merge_ms = r->partial_merge_ms;
    u->dbg_partial_compact_ms = r->partial_compact_ms;
    u->dbg_partial_load_ms = r->partial_load_ms;
    u->dbg_partial_write_ms = r->partial_write_ms;
    u->dbg_partial_read_ms = r->partial_read_ms;
    u->dbg_partial_total_ms = r->partial_total_ms;
    u->dbg_partial_bytes = r->partial_write_bytes;
    u->dbg_delta_bytes = r->delta_bytes;
    u->dbg_delta_ops = r->delta_ops;
    u->dbg_delta_compacted = r->delta_compacted ? 1 : 0;
    u->dbg_partial_load_bytes = r->partial_read_bytes;
    if (u->refresh_node < 0) u->dbg_refresh_open_calls = -1;
    bool cancelled = afe_job_cancelled(j) || r->stopped;
    int node = u->refresh_node;
    bool found = node >= 0 && node < u->tree_count && !u->tree[node].removed;
    if (r->index_updated) {
        char def[AFE_PATH_MAX];
        usage_root(a, def, sizeof def);
        if (!strcmp(def, r->root)) u->meta = r->meta;
        if (dialog_open) {
            char sel_path[AFE_PATH_MAX] = "";
            if (u->sel_node >= 0 && u->sel_node < u->tree_count)
                usage_node_path_in(u->tree_root, u->tree, u->sel_node, sel_path, sizeof sel_path);
            bool keep_expanded = false;
            if (found) {
                afe_usage_node *n = &u->tree[node];
                uint64_t old_bytes = n->bytes, old_disk = n->disk;
                uint32_t old_files = n->files, old_dirs = n->dirs;
                n->bytes = r->bytes;
                n->disk = r->disk;
                n->files = r->files;
                n->dirs = r->dirs;
                n->incomplete = r->unreadable > 0 ? 1 : 0;
                for (int at = (int)n->parent; at >= 0; at = (int)u->tree[at].parent) {
                    u->tree[at].bytes = u->tree[at].bytes > old_bytes ? u->tree[at].bytes - old_bytes : 0;
                    u->tree[at].disk = u->tree[at].disk > old_disk ? u->tree[at].disk - old_disk : 0;
                    u->tree[at].files = u->tree[at].files > old_files ? u->tree[at].files - old_files : 0;
                    u->tree[at].dirs = u->tree[at].dirs > old_dirs ? u->tree[at].dirs - old_dirs : 0;
                    u->tree[at].bytes += r->bytes;
                    u->tree[at].disk += r->disk;
                    u->tree[at].files += r->files;
                    u->tree[at].dirs += r->dirs;
                }
                u->total_bytes = u->total_bytes > old_bytes ? u->total_bytes - old_bytes + r->bytes : r->bytes;
                u->total_disk = u->total_disk > old_disk ? u->total_disk - old_disk + r->disk : r->disk;
                u->view_meta.bytes = u->view_meta.bytes > old_bytes ? u->view_meta.bytes - old_bytes + n->bytes : n->bytes;
                u->view_meta.disk = u->view_meta.disk > old_disk ? u->view_meta.disk - old_disk + n->disk : n->disk;
                u->view_meta.files = u->view_meta.files > old_files ? u->view_meta.files - old_files + n->files : n->files;
                u->view_meta.dirs = u->view_meta.dirs > old_dirs ? u->view_meta.dirs - old_dirs + n->dirs : n->dirs;
                u->view_meta.last_complete = r->meta.last_complete;
                u->view_meta.incomplete = r->meta.incomplete;
                keep_expanded = u->expanded[node];
                afe_note(a, "已刷新", CUI_TONE_SUCCESS);
            }
            afe_usage_recompute_filter(a);
            usage_sync_picked(a);
            u->refresh_node = -1;
            if (u->want_view) usage_start_view(a, u->want_level, u->want_path);
            else usage_start_view_state(a, u->level, u->path, sel_path, r->path, keep_expanded);
        }
    } else if (dialog_open && !cancelled) {
        if (r->err == ENOENT) {
            usage_tree_subtract_path(a, r->path);
            usage_dirty_add(a, r->root);
            usage_flush_dirty(a);
            u->view_meta.dirty = true;
            u->view_meta.stale = true;
            if (u->tree) {
                afe_usage_recompute_filter(a);
                usage_sync_picked(a);
            }
            afe_note(a, "路径已不存在", CUI_TONE_WARNING);
        } else {
            afe_note(a, "刷新失败", CUI_TONE_WARNING);
        }
    }
    u->refresh_node = -1;
}

static void finish_scan(afe_app *a, usage_req *r) {
    a->usage.dbg_open_calls = r->open_calls;
    a->usage.dbg_skip_calls = r->skip_calls;
    a->usage.dbg_records = r->records;
    a->usage.dbg_finished = r->finished ? 1 : 0;
    a->usage.dbg_full_records = r->full_records;
    a->usage.dbg_full_scan_ms = r->full_scan_ms;
    a->usage.dbg_full_load_ms = r->full_load_ms;
    a->usage.dbg_full_load_bytes = r->full_load_bytes;
    a->usage.dbg_full_write_ms = r->full_write_ms;
    a->usage.dbg_full_write_bytes = r->full_write_bytes;
    a->usage.dbg_full_compact_ms = r->full_compact_ms;
    a->usage.dbg_full_compact_bytes = r->full_compact_bytes;
    if (r->too_big) r->too_big_done = true;
    if (r->finished) {
        a->usage.dbg_scans++;
        char def[AFE_PATH_MAX];
        usage_root(a, def, sizeof def);
        if (!strcmp(def, r->root)) a->usage.meta = r->meta;
    }
    if (!r->manual && ((r->finished && !r->too_big) || r->failed || r->too_big_done))
        a->usage.roster_index++;
    if (a->dialogs.usage) usage_start_view(a, a->usage.level, a->usage.path);
}

static void finish_view(afe_app *a, usage_req *r, afe_job *j) {
    if (r->gen != a->usage.gen) return;
    if (!afe_job_cancelled(j)) {
        a->usage.view_state = r->view_state;
        a->usage.row_count = r->row_count;
        a->usage.total_bytes = r->total_bytes;
        a->usage.total_disk = r->total_disk;
        a->usage.view_meta = r->meta;
        for (int i = 0; i < a->usage.dirty_root_count; i++) {
            if (!strcmp(a->usage.dirty_roots[i], r->root)) {
                a->usage.view_meta.dirty = true;
                a->usage.view_meta.stale = true;
                break;
            }
        }
        a->usage.recon_stale = r->recon_stale;
        memcpy(a->usage.rows, r->rows, (size_t)r->row_count * sizeof r->rows[0]);
        if (a->usage.sel >= r->row_count) a->usage.sel = r->row_count ? 0 : -1;
        free(a->usage.tree);
        a->usage.tree = r->tree;
        r->tree = NULL;
        a->usage.tree_count = r->tree_count;
        a->usage.tree_depth = r->tree_depth;
        a->usage.tree_incomplete = r->tree_incomplete;
        a->usage.tree_truncated = r->tree_truncated;
        a->usage.tree_index_missing = r->tree_index_missing;
        a->usage.dbg_tree_nodes = r->tree_count;
        a->usage.dbg_tree_depth = r->tree_depth;
        a->usage.dbg_treemap_tiles = 0;
        a->usage.space_total = r->space_total;
        a->usage.space_free = r->space_free;
        snprintf(a->usage.space_root, sizeof a->usage.space_root, "%s", r->space_root);
        snprintf(a->usage.tree_root, sizeof a->usage.tree_root, "%s", r->path);
        snprintf(a->usage.tree_index_root, sizeof a->usage.tree_index_root, "%s", r->root);
        a->usage.tree_seq++;
        if (a->usage.view_state == 2 && a->usage.tree_count > 0) {
            usage_reset_tree_view(a);
            if (r->keep_sel[0] || r->keep_expand[0]) {
                int sel = usage_find_node_path(a, r->keep_sel);
                if (sel >= 0 && a->usage.tree[sel].visible) {
                    a->usage.sel_node = sel;
                    for (int p = (int)a->usage.tree[sel].parent; p > 0; p = (int)a->usage.tree[p].parent) {
                        a->usage.expanded[p] = true;
                        if ((uint32_t)a->usage.tree[p].parent >= (uint32_t)a->usage.tree_count) break;
                    }
                }
                int ex = usage_find_node_path(a, r->keep_expand);
                if (ex >= 0 && r->keep_expand_on && a->usage.tree[ex].is_dir)
                    a->usage.expanded[ex] = true;
                usage_sync_cols(a);
            }
            usage_sync_picked(a);
        }
    } else if (a->usage.view_state == 1) {
        a->usage.view_state = 0;
    }
}

void usage_apply_result(usage_req *r, afe_job *j) {
    afe_app *a = r->a;
    if (r->db_owned && r->db) {
        usage_db_free(a->usage.db);
        a->usage.db = r->db;
        r->db_owned = false;
    }
    if (a->usage.db && a->usage.db->root[0])
        snprintf(a->usage.db_root, sizeof a->usage.db_root, "%s", a->usage.db->root);
    else
        a->usage.db_root[0] = 0;
    a->usage.dbg_delta_pending = a->usage.db && a->usage.db->delta_pending;
    switch (r->kind) {
    case AFE_USAGE_JOB_COMPACT:
        finish_compact(a, r);
        return;
    case AFE_USAGE_JOB_SCAN:
        if (r->partial) { finish_refresh(a, r, j); return; }
        finish_scan(a, r);
        break;
    case AFE_USAGE_JOB_VIEW:
        finish_view(a, r, j);
        break;
    case AFE_USAGE_JOB_NONE:
        return;
    }
    if (a->usage.want_view) usage_start_view(a, a->usage.want_level, a->usage.want_path);
}

static bool monitor_path_allowed(const char *path) {
    return path && *path && !strchr(path, '\t') && !strchr(path, '\n') && !strchr(path, '\r');
}

void usage_request_view(afe_app *a, int level, const char *path) {
    snprintf(a->usage.want_path, sizeof a->usage.want_path, "%s", path ? path : "");
    a->usage.want_level = level;
    a->usage.want_view = true;
    a->usage.gen++;
}

void usage_stage_view(afe_app *a) {
    a->usage.view_state = 1;
    a->usage.row_count = 0;
    a->usage.sel = -1;
}

static void usage_apply_request(afe_app *a, int level, const char *path) {
    snprintf(a->usage.path, sizeof a->usage.path, "%s", path ? path : "");
    a->usage.level = level;
}

static void usage_start_view_state(afe_app *a, int level, const char *path,
                                   const char *keep_sel, const char *keep_expand,
                                   bool keep_expand_on) {
    if (!a->dialogs.usage) {
        a->usage.want_view = false;
        return;
    }
    if (a->usage.job) {
        usage_request_view(a, level, path);
        usage_stage_view(a);
        if (a->usage.job_kind == AFE_USAGE_JOB_VIEW) afe_job_cancel(a->usage.job);
        return;
    }
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_VIEW;
    r->gen = ++a->usage.gen;
    r->level = level;
    r->stale_days = afe_usage_stale_days(a);
    if (level == 0) usage_root(a, r->root, sizeof r->root);
    else snprintf(r->root, sizeof r->root, "%s", a->usage.root);
    r->monitor_count = AFE_MIN(a->usage.monitor_count, AFE_USAGE_MONITORS_MAX);
    memcpy(r->monitors, a->usage.monitors, (size_t)r->monitor_count * sizeof r->monitors[0]);
    snprintf(r->path, sizeof r->path, "%s", path ? path : r->root);
    if (keep_sel && *keep_sel) snprintf(r->keep_sel, sizeof r->keep_sel, "%s", keep_sel);
    if (keep_expand && *keep_expand) {
        snprintf(r->keep_expand, sizeof r->keep_expand, "%s", keep_expand);
        r->keep_expand_on = keep_expand_on;
    }
    r->db = a->usage.db;
    r->db_owned = false;
    a->usage.want_view = false;
    a->usage.view_state = 1;
    usage_apply_request(a, level, r->path);
    if (!usage_submit(a, r, "正在读取占用索引")) {
        a->usage.view_state = 3;
    }
}

void usage_start_view(afe_app *a, int level, const char *path) {
    usage_start_view_state(a, level, path, NULL, NULL, false);
}

static void usage_start_scan(afe_app *a, const char *root, bool manual) {
    if (a->usage.job) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_SCAN;
    r->manual = manual;
    r->fast = a->test.enabled;
    r->stale_days = afe_usage_stale_days(a);
    r->idle_sec = usage_idle_sec();
    r->start_min = 0;
    r->end_min = 24 * 60;
    if (!usage_parse_window(afe_usage_window_text(a), &r->start_min, &r->end_min)) {
        r->start_min = 90;
        r->end_min = 300;
    }
    snprintf(r->root, sizeof r->root, "%s", root);
    size_t root_len = strlen(r->root);
    while (root_len > 1 && r->root[root_len - 1] == '/') r->root[--root_len] = 0;
    usage_meta_load(r->root, &r->meta);
    r->force_full = manual || r->meta.dirty || !r->meta.last_full ||
                    usage_now_sec() - r->meta.last_full > USAGE_FULL_RESCAN_SEC;
    if (r->force_full) r->meta.last_full = 0;
    r->db = a->usage.db;
    r->db_owned = false;
    if (!usage_submit(a, r, manual ? "正在分析磁盘占用" : "闲时分析磁盘占用")) {
        a->usage.dbg_finished = 0;
    }
}

static void usage_start_compact(afe_app *a) {
    afe_usage *u = &a->usage;
    if (u->job || !u->db || !u->db->loaded || !u->db->delta_pending) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_COMPACT;
    r->manual = false;
    snprintf(r->root, sizeof r->root, "%s", u->db->root);
    r->db = u->db;
    r->db_owned = false;
    if (!usage_submit(a, r, "正在整理占用索引")) u->compact_retry_at = usage_now_ms() + 60000.0;
}

static void usage_start_node_refresh(afe_app *a, const char *path, const afe_usage_node *node) {
    if (a->usage.job) return;
    usage_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->kind = AFE_USAGE_JOB_SCAN;
    r->manual = true;
    r->partial = true;
    r->force_full = true;
    r->fast = a->test.enabled;
    snprintf(r->root, sizeof r->root, "%s",
             a->usage.tree_index_root[0] ? a->usage.tree_index_root : a->usage.root);
    size_t root_len = strlen(r->root);
    while (root_len > 1 && r->root[root_len - 1] == '/') r->root[--root_len] = 0;
    snprintf(r->path, sizeof r->path, "%s", path);
    if (node) {
        r->old_bytes = node->bytes;
        r->old_disk = node->disk;
        r->old_files = node->files;
        r->old_dirs = node->dirs;
    }
    usage_meta_load(r->root, &r->meta);
    r->db = a->usage.db;
    r->db_owned = false;
    if (!usage_submit(a, r, "正在刷新选中项")) a->usage.dbg_finished = 0;
}

/* ------------------------------------------------------------------ */
/* 监控对象                                                            */
/* ------------------------------------------------------------------ */

static void monitors_load(afe_app *a) {
    if (a->usage.monitors_loaded) return;
    a->usage.monitors_loaded = true;
    a->usage.monitor_count = 0;
    char file[AFE_PATH_MAX];
    usage_list_path(file, sizeof file);
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + AFE_NAME_MAX + 8];
    while (fgets(line, sizeof line, fp) && a->usage.monitor_count < AFE_USAGE_MONITORS_MAX) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!line[0] || line[0] == '#') continue;
        char *tab = strchr(line, '\t');
        if (tab) *tab++ = 0;
        if (line[0] != '/') continue;
        afe_usage_monitor *m = &a->usage.monitors[a->usage.monitor_count++];
        snprintf(m->path, sizeof m->path, "%s", line);
        snprintf(m->name, sizeof m->name, "%s", tab && *tab ? tab : afe_path_last(m->path));
    }
    fclose(fp);
}

static bool monitors_save(afe_app *a) {
    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
    usage_list_path(file, sizeof file);
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    fprintf(fp, "# 重点监控的路径，一行一个；制表符后可以跟显示名（同 bookmarks.txt）\n");
    for (int i = 0; i < a->usage.monitor_count; i++) {
        const afe_usage_monitor *m = &a->usage.monitors[i];
        if (m->name[0] && strcmp(m->name, afe_path_last(m->path))) fprintf(fp, "%s\t%s\n", m->path, m->name);
        else fprintf(fp, "%s\n", m->path);
    }
    return afe_user_data_end(fp, file, tmp);
}

/* ------------------------------------------------------------------ */
/* 公开接口                                                            */
/* ------------------------------------------------------------------ */

void usage_dirty_add(afe_app *a, const char *root) {
    afe_usage *u = &a->usage;
    if (!root || root[0] != '/') return;
    for (int i = 0; i < u->dirty_root_count; i++)
        if (!strcmp(u->dirty_roots[i], root)) return;
    char (*grown)[AFE_PATH_MAX] =
        realloc(u->dirty_roots, (size_t)(u->dirty_root_count + 1) * sizeof *grown);
    if (!grown) return;
    u->dirty_roots = grown;
    snprintf(u->dirty_roots[u->dirty_root_count], AFE_PATH_MAX, "%s", root);
    u->dirty_root_count++;
}

static void usage_dirty_add_saved(afe_app *a, const char *path) {
    char dir[AFE_PATH_MAX];
    usage_dir_path(dir, sizeof dir);
    DIR *d = opendir(dir);
    if (!d) return;
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) break;
        size_t n = strlen(de->d_name);
        if (n <= 5 || strcmp(de->d_name + n - 5, ".meta")) continue;
        char file[AFE_PATH_MAX];
        int len = snprintf(file, sizeof file, "%s/%s", dir, de->d_name);
        if (len < 0 || (size_t)len >= sizeof file) continue;
        char root[AFE_PATH_MAX];
        if (!usage_meta_read_root(file, root, sizeof root)) continue;
        if (usage_path_within(path, root) || usage_path_within(root, path))
            usage_dirty_add(a, root);
    }
    closedir(d);
}

void usage_flush_dirty(afe_app *a) {
    afe_usage *u = &a->usage;
    if (u->job || u->dirty_root_count <= 0) return;
    int keep = 0;
    for (int i = 0; i < u->dirty_root_count; i++) {
        bool retry = false;
        bool ok = usage_meta_mark_dirty(u->dirty_roots[i], &retry);
        if (ok) {
            char def[AFE_PATH_MAX];
            usage_root(a, def, sizeof def);
            if (!strcmp(u->dirty_roots[i], def)) u->meta.dirty = true;
        } else if (retry) {
            if (keep != i)
                memcpy(u->dirty_roots[keep], u->dirty_roots[i], AFE_PATH_MAX);
            keep++;
        }
    }
    u->dirty_root_count = keep;
}

void afe_usage_note_removed(afe_app *a, const char *path) {
    if (!a || !path || path[0] != '/') return;
    afe_usage *u = &a->usage;
    char def[AFE_PATH_MAX];
    usage_root(a, def, sizeof def);
    if (def[0]) usage_dirty_add(a, def);
    const char *roots[] = {
        u->root, u->tree_root, u->tree_index_root, u->space_root,
        u->db_root, u->active_job_root,
    };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        const char *root = roots[i];
        if (!root || !root[0]) continue;
        if (usage_path_within(path, root) || usage_path_within(root, path))
            usage_dirty_add(a, root);
    }
    for (int i = 0; i < u->monitor_count; i++) {
        if (u->monitors[i].path[0] &&
            (usage_path_within(path, u->monitors[i].path) ||
             usage_path_within(u->monitors[i].path, path)))
            usage_dirty_add(a, u->monitors[i].path);
    }
    usage_dirty_add_saved(a, path);
    usage_flush_dirty(a);
    u->meta.dirty = true;
    u->view_meta.dirty = true;
    u->view_meta.stale = true;
    u->recon_stale = true;
}

void afe_usage_init(afe_app *a) {
    a->usage.dbg_compacts = 0;
    a->usage.compact_retry_at = 0;
    a->usage.last_input_ms = (int64_t)usage_now_ms();
    a->usage.sel = -1;
    a->usage.sel_node = -1;
    a->usage.tree_cursor = -1;
    a->usage.hover_node = -1;
    a->usage.ctx_node = -1;
    a->usage.reveal_node = -1;
    a->usage.last_click_node = -1;
    a->usage.last_click_time = 0;
    a->usage.view_mode = AFE_USAGE_VIEW_TREEMAP;
    a->usage.split_ratio = 0.38f;
    a->usage.space_total = a->usage.space_free = 0;
    a->usage.space_root[0] = 0;
    a->usage.dbg_tree_nodes = a->usage.dbg_tree_depth = 0;
    a->usage.dbg_tree_match = a->usage.dbg_filter_match = a->usage.dbg_search_match = 0;
    a->usage.dbg_protected_blocked = 0;
    a->usage.dbg_treemap_tiles = 0;
    a->usage.dbg_trash_ok = a->usage.dbg_trash_failed = 0;
    a->usage.dbg_start_disabled = -1;
    a->usage.dbg_workspace_checks = 0;
    a->usage.tree_truncated = false;
    a->usage.tree_index_missing = false;
    a->usage.tree_root[0] = 0;
    a->usage.tree_index_root[0] = 0;
    a->usage.db_root[0] = 0;
    a->usage.active_job_root[0] = 0;
    a->usage.trash_job = NULL;
    a->usage.dirty_roots = NULL;
    a->usage.dirty_root_count = 0;
    a->usage.col_count = 1;
    a->usage.col_stack[0] = 0;
    a->usage.roster_index = 0;
    monitors_load(a);
    char root[AFE_PATH_MAX];
    usage_root(a, root, sizeof root);
    usage_meta_load(root, &a->usage.meta);
    char nag[AFE_PATH_MAX];
    usage_nag_path(nag, sizeof nag);
    FILE *fp = fopen(nag, "r");
    if (fp) {
        if (!fgets(a->usage.note_date, sizeof a->usage.note_date, fp)) a->usage.note_date[0] = 0;
        char *nl = strchr(a->usage.note_date, '\n');
        if (nl) *nl = 0;
        fclose(fp);
    }
}

bool afe_usage_enabled(const afe_app *a) {
    const char *v = afe_settings_get(a, "usage.enabled");
    return v && !strcmp(v, "1");
}

bool afe_usage_set_enabled(afe_app *a, bool on) {
    bool ok = afe_settings_set(a, "usage.enabled", on ? "1" : "0");
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    if (on) __atomic_store_n(&a->usage.last_input_ms, (int64_t)usage_now_ms(), __ATOMIC_RELAXED);
    if (!on) {
        if ((a->usage.job_kind == AFE_USAGE_JOB_SCAN || a->usage.job_kind == AFE_USAGE_JOB_COMPACT) && a->usage.job)
            afe_job_cancel(a->usage.job);
    }
    return ok;
}

const char *afe_usage_window_text(const afe_app *a) {
    const char *v = afe_settings_get(a, "usage.window");
    return v && *v ? v : USAGE_DEFAULT_WINDOW;
}

bool afe_usage_window_valid(const char *text) {
    int s, e;
    return usage_parse_window(text, &s, &e);
}

bool afe_usage_window_times(const afe_app *a, int *start_min, int *end_min) {
    return usage_parse_window(afe_usage_window_text(a), start_min, end_min);
}

bool afe_usage_set_window(afe_app *a, const char *text) {
    if (!afe_usage_window_valid(text)) return false;
    bool ok = afe_settings_set(a, "usage.window", text);
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    return ok;
}

int afe_usage_stale_days(const afe_app *a) { return usage_parse_stale_days(a); }

bool afe_usage_set_stale_days(afe_app *a, int days) {
    if (days < 1 || days > 3650) return false;
    char buf[16];
    snprintf(buf, sizeof buf, "%d", days);
    return afe_settings_set(a, "usage.stale_days", buf);
}

void afe_usage_input(cui_ctx *ui, afe_app *a) {
    if (!afe_usage_enabled(a)) return;
    bool active = false;
    cui_vec2 mp = cui_mouse_pos(ui);
    if (!a->usage.have_mouse || mp.x != a->usage.last_mouse_x || mp.y != a->usage.last_mouse_y) {
        a->usage.have_mouse = true;
        a->usage.last_mouse_x = mp.x;
        a->usage.last_mouse_y = mp.y;
        active = true;
    }
    if (cui_mouse_down(ui, CUI_MOUSE_LEFT) || cui_mouse_down(ui, CUI_MOUSE_RIGHT) ||
        cui_mouse_clicked(ui, CUI_MOUSE_LEFT) || cui_mouse_clicked(ui, CUI_MOUSE_RIGHT))
        active = true;
    for (int k = 1; !active && k < CUI_KEY_COUNT; k++)
        if (cui_key_pressed(ui, (cui_key)k)) active = true;
    if (active) __atomic_store_n(&a->usage.last_input_ms, (int64_t)usage_now_ms(), __ATOMIC_RELAXED);
}

void afe_usage_tick(cui_ctx *ui, afe_app *a) {
    if (!afe_usage_enabled(a)) {
        if ((a->usage.job_kind == AFE_USAGE_JOB_SCAN || a->usage.job_kind == AFE_USAGE_JOB_COMPACT) && a->usage.job)
            afe_job_cancel(a->usage.job);
        return;
    }
    usage_flush_dirty(a);
    int start = 90, end = 300;
    if (!usage_parse_window(afe_usage_window_text(a), &start, &end)) { start = 90; end = 300; }
    int minute = 0;
    usage_local_now(&minute, NULL);
    bool inside = usage_inside_window(start, end, minute);

    /* 过期提醒不看窗口：白天打开应用也该知道上次的数据是旧的；每天最多一次 */
    if (a->usage.meta.present &&
        usage_now_sec() - a->usage.meta.last_complete > (int64_t)afe_usage_stale_days(a) * 86400) {
        int64_t day = 0;
        usage_local_now(NULL, &day);
        char today[16];
        snprintf(today, sizeof today, "%lld", (long long)day);
        if (strcmp(today, a->usage.note_date)) {
            afe_note(a, "磁盘占用数据已经过期，打开「文件 → 空间分析…」可以重新分析", CUI_TONE_WARNING);
            char nag[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 16];
            usage_nag_path(nag, sizeof nag);
            FILE *fp = afe_user_data_begin(nag, tmp, sizeof tmp);
            if (fp) {
                fprintf(fp, "%s\n", today);
                (void)afe_user_data_end(fp, nag, tmp);
            }
            snprintf(a->usage.note_date, sizeof a->usage.note_date, "%s", today);
        }
    }

    if (inside && !a->usage.was_inside) a->usage.roster_index = 0;
    a->usage.was_inside = inside;

    if (a->usage.job) {
        usage_req *req = a->usage.job->user;
        bool manual = req && req->kind == AFE_USAGE_JOB_SCAN && req->manual;
        if ((a->usage.job_kind == AFE_USAGE_JOB_SCAN || a->usage.job_kind == AFE_USAGE_JOB_COMPACT) && !manual && !a->usage.job->unwatched) {
            int idle_sec = usage_idle_sec();
            int64_t idle = usage_idle_ms(a);
            bool allow = true;
            if (!inside || (idle_sec > 0 && idle < (int64_t)idle_sec * 1000)) allow = false;
            if (!allow) afe_job_cancel(a->usage.job);
        }
        return;
    }
    if (a->usage.want_view) {
        usage_start_view(a, a->usage.want_level, a->usage.want_path);
        return;
    }
    if (!inside) {
        int s = usage_secs_to_window(start, minute);
        cui_request_wakeup(ui, (float)AFE_MIN(s, 300));
        return;
    }
    if (!usage_power_ok()) {
        cui_request_wakeup(ui, 300.0f);
        return;
    }
    int idle_sec = usage_idle_sec();
    int64_t idle = usage_idle_ms(a);
    if (idle_sec > 0 && idle < (int64_t)idle_sec * 1000) {
        int wait = (int)(((int64_t)idle_sec * 1000 - idle) / 1000);
        cui_request_wakeup(ui, (float)AFE_MAX(wait, 1));
        return;
    }

    /* 局部刷新先把增量留在 .delta 里，等真正空闲（距上次操作满一分钟）再整理成压缩索引 */
    if (a->usage.db && a->usage.db->loaded && a->usage.db->delta_pending &&
        usage_now_ms() - (double)__atomic_load_n(&a->usage.last_input_ms, __ATOMIC_RELAXED) >=
            usage_compact_idle_ms() &&
        usage_now_ms() >= a->usage.compact_retry_at) {
        usage_start_compact(a);
        if (a->usage.job) return;
    }

    int objects = a->usage.monitor_count + 1;
    if (a->usage.roster_index < objects) {
        char path[AFE_PATH_MAX];
        int i = a->usage.roster_index;
        if (i < a->usage.monitor_count) snprintf(path, sizeof path, "%s", a->usage.monitors[i].path);
        else usage_root(a, path, sizeof path);
        usage_start_scan(a, path, false);
        if (!a->usage.job) a->usage.roster_index++;
        return;
    }

    int s = usage_secs_to_window(start, minute);
    cui_request_wakeup(ui, (float)AFE_MIN(s > 0 ? s : 60, 300));
}

void afe_usage_release(afe_app *a) {
    afe_usage_db *exit_db = NULL;
    usage_req *ur = NULL;
    if (a->usage.job) {
        ur = a->usage.job->user;
        if (ur) ur->orphaned = true;
        afe_job_detach(&a->usage.job);
    }
    usage_trash_orphan_release(a);
    if (ur) {
        while (!__atomic_load_n(&ur->worker_done, __ATOMIC_ACQUIRE)) usleep(1000);
        exit_db = ur->db_owned && ur->db ? ur->db : a->usage.db;
    } else {
        exit_db = a->usage.db;
    }
    if (exit_db && exit_db->loaded && exit_db->delta_pending) {
        usage_req compact;
        memset(&compact, 0, sizeof compact);
        compact.db = exit_db;
        snprintf(compact.root, sizeof compact.root, "%s", exit_db->root);
        (void)usage_compact_request(&compact, "exit");
    }
    if (ur) usage_request_free(ur);
    usage_db_free(a->usage.db);
    a->usage.db = NULL;
    a->usage.job_kind = AFE_USAGE_JOB_NONE;
    a->usage.trashing = false;
    usage_flush_dirty(a);
    free(a->usage.dirty_roots);
    a->usage.dirty_roots = NULL;
    a->usage.dirty_root_count = 0;
    free(a->usage.tree);
    a->usage.tree = NULL;
    a->usage.tree_count = 0;
    for (int i = 0; i < a->usage.pick_count; i++) {
        free(a->usage.picks[i].path);
        a->usage.picks[i].path = NULL;
    }
    a->usage.pick_count = 0;
    a->usage.pick_bytes = a->usage.pick_disk = 0;
}

void afe_usage_open(afe_app *a) {
    if (!a->dialogs.usage) {
        if (a->usage.monitor_count == 0) monitors_load(a);
        a->dialogs.usage = true;
        a->usage.pick_list_open = false;
        a->usage.pick_confirm_open = false;
        a->usage.space_total = a->usage.space_free = 0;
        a->usage.space_root[0] = 0;
        a->usage.filter = AFE_USAGE_CAT_ALL;
        a->usage.search[0] = 0;
        a->usage.search_open = false;
        a->usage.ctx_node = -1;
        a->usage.last_click_node = -1;
        a->usage.last_click_time = 0;
        a->usage.tree_truncated = false;
        a->usage.tree_index_missing = false;
        a->usage.dbg_start_disabled = -1;
        if (a->usage.split_ratio <= 0.0f) a->usage.split_ratio = 0.38f;
        /* 没有重点对象时直接看整盘的下一层：一打开就是「谁最占空间」 */
        a->usage.level = a->usage.monitor_count > 0 ? 0 : 1;
        usage_root(a, a->usage.root, sizeof a->usage.root);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", a->usage.root);
        a->usage.sel = 0;
        usage_start_view(a, a->usage.level, a->usage.root);
    }
}

void afe_usage_close(afe_app *a) {
    if (a->usage.job && a->usage.job_kind == AFE_USAGE_JOB_VIEW) afe_job_cancel(a->usage.job);
    a->dialogs.usage = false;
    a->usage.want_view = false;
    a->usage.gen++;
    a->usage.view_state = 0;
    a->usage.pick_list_open = false;
    a->usage.pick_confirm_open = false;
    a->usage.ctx_node = -1;
    a->usage.hover_node = -1;
    free(a->usage.tree);
    a->usage.tree = NULL;
    a->usage.tree_count = 0;
    a->usage.tree_cursor = -1;
}

void afe_usage_reanalyze(afe_app *a) {
    if (!afe_usage_enabled(a)) afe_usage_set_enabled(a, true);
    char root[AFE_PATH_MAX];
    if (a->usage.level == 0) usage_root(a, root, sizeof root);
    else snprintf(root, sizeof root, "%s", a->usage.root);
    usage_start_scan(a, root, true);
}

void afe_usage_stop(afe_app *a) {
    if (a->usage.job && a->usage.job_kind == AFE_USAGE_JOB_SCAN) afe_job_cancel(a->usage.job);
    if (a->usage.refreshing) {
        a->usage.refreshing = false;
        a->usage.refresh_node = -1;
    }
}

void afe_usage_refresh_node(afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node < 0 || node >= u->tree_count || u->tree[node].removed) return;
    if (u->job || u->view_state == 1) return;
    char path[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;
    u->refreshing = true;
    u->refresh_node = node;
    usage_start_node_refresh(a, path, &u->tree[node]);
    if (!u->job) { u->refreshing = false; u->refresh_node = -1; }
}

void afe_usage_refresh_view(afe_app *a) {
    if (a->usage.view_state == 1) {
        usage_request_view(a, a->usage.level, a->usage.path);
        usage_stage_view(a);
        return;
    }
    usage_start_view(a, a->usage.level, a->usage.path);
}

void afe_usage_drill(afe_app *a, int row) {
    if (a->usage.view_state == 1) return;
    if (row < 0 || row >= a->usage.row_count) return;
    afe_usage_row *r = &a->usage.rows[row];
    a->usage.sel = row;
    if (!r->is_dir) return;
    if (a->usage.level == 0) {
        snprintf(a->usage.root, sizeof a->usage.root, "%s", r->path);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", r->path);
        a->usage.level = 1;
    } else {
        snprintf(a->usage.path, sizeof a->usage.path, "%s", r->path);
    }
    a->usage.sel = 0;
    usage_start_view(a, a->usage.level, a->usage.path);
}

void afe_usage_up(afe_app *a) {
    if (a->usage.view_state == 1) return;
    if (a->usage.level == 0) return;
    if (!strcmp(a->usage.path, a->usage.root)) {
        a->usage.level = 0;
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.root);
        return;
    }
    char parent[AFE_PATH_MAX];
    size_t rl = strlen(a->usage.root);
    bool within;
    if (!afe_path_parent(a->usage.path, parent, sizeof parent)) within = false;
    else if (rl == 1 && a->usage.root[0] == '/') within = parent[0] == '/';
    else within = !strncmp(parent, a->usage.root, rl) && (parent[rl] == 0 || parent[rl] == '/');
    if (!within) {
        a->usage.level = 0;
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.root);
        return;
    }
    snprintf(a->usage.path, sizeof a->usage.path, "%s", parent);
    a->usage.sel = 0;
    usage_start_view(a, 1, a->usage.path);
}

void afe_usage_open_selected(afe_app *a) {
    int i = a->usage.sel;
    if (i < 0 || i >= a->usage.row_count) return;
    const afe_usage_row *r = &a->usage.rows[i];
    if (!r->is_dir) {
        char parent[AFE_PATH_MAX];
        if (afe_path_parent(r->path, parent, sizeof parent)) {
            a->dialogs.usage = false;
            afe_defer_tab_open(a, parent, afe_path_last(r->path));
        }
        return;
    }
    a->dialogs.usage = false;
    afe_defer_go(a, r->path);
}

void afe_usage_reveal_selected(afe_app *a) {
    int i = a->usage.sel;
    if (i < 0 || i >= a->usage.row_count) return;
    afe_reveal_path(a, a->usage.rows[i].path);
}

void afe_usage_add_current(afe_app *a) {
    const char *path = afe_active(a)->dir.path;
    if (!path || path[0] != '/') return;
    if (!monitor_path_allowed(path)) {
        afe_note(a, "这个路径包含换行或制表符，不能加成重点监控对象", CUI_TONE_WARNING);
        return;
    }
    for (int i = 0; i < a->usage.monitor_count; i++)
        if (!strcmp(a->usage.monitors[i].path, path)) return;
    if (a->usage.monitor_count >= AFE_USAGE_MONITORS_MAX) {
        afe_note(a, "重点监控对象已经到上限了", CUI_TONE_WARNING);
        return;
    }
    afe_usage_monitor *m = &a->usage.monitors[a->usage.monitor_count++];
    snprintf(m->path, sizeof m->path, "%s", path);
    snprintf(m->name, sizeof m->name, "%s", afe_path_last(path));
    if (!monitors_save(a)) {
        a->usage.monitor_count--;
        afe_note(a, "重点监控对象没有保存下来，请重试", CUI_TONE_WARNING);
        return;
    }
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    if (a->dialogs.usage) usage_start_view(a, a->usage.level, a->usage.path);
}

void afe_usage_remove_monitor(afe_app *a, int index) {
    if (index < 0 || index >= a->usage.monitor_count) return;
    afe_usage_monitor removed = a->usage.monitors[index];
    int previous_count = a->usage.monitor_count;
    memmove(&a->usage.monitors[index], &a->usage.monitors[index + 1],
            (size_t)(a->usage.monitor_count - index - 1) * sizeof a->usage.monitors[0]);
    a->usage.monitor_count--;
    if (!monitors_save(a)) {
        memmove(&a->usage.monitors[index + 1], &a->usage.monitors[index],
                (size_t)(previous_count - index - 1) * sizeof a->usage.monitors[0]);
        a->usage.monitors[index] = removed;
        a->usage.monitor_count = previous_count;
        afe_note(a, "重点监控对象没有保存下来，请重试", CUI_TONE_WARNING);
        return;
    }
    a->usage.roster_index = 0;
    a->usage.was_inside = false;
    if (a->dialogs.usage) {
        a->usage.level = 0;
        usage_root(a, a->usage.root, sizeof a->usage.root);
        snprintf(a->usage.path, sizeof a->usage.path, "%s", a->usage.root);
        a->usage.sel = 0;
        usage_start_view(a, 0, a->usage.path);
    }
}

