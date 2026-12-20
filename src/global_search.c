/*
 * global_search.c —— 可选全局文件名索引的调度层。
 *
 * 默认关闭：没有 index.enabled=1、没有任何显式授权根目录时，这里不读盘、不建监听、
 * 不申请任何唤醒。启用后也只在接电源、系统空闲达到门限时自动建/增量/周期重建；
 * 用户点“重建”是显式动作，才跳过电源/空闲门限。
 *
 * 维护分两路：
 *   - watcher（FSEvents）把事件折叠成“要刷新的目录”，增量任务只重读这些目录；
 *     事件丢失或根目录重建/RootChanged 时把索引标记不完整，等空闲时整根重建。
 *   - 周期重建：索引超过 index.stale_days 天（或根目录身份变了）在空闲时整根重走。
 * 事件路径按最长授权根归属；跨卷的目录不追（按卷显式授权）。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "app.h"
#include "monotonic.h"
#include "nav.h"
#include "platform/idle.h"
#include "platform/native.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#endif

typedef struct {
    afe_app *a;
    afe_job *job;
    uint32_t gen;
    int kind, root_index;
    char root[AFE_PATH_MAX], file[AFE_PATH_MAX];
    char excludes[AFE_INDEX_EXCLUDES_MAX][AFE_PATH_MAX];
    int exclude_count;
    char **rels;
    bool *subtrees;
    int rel_count;
    uint64_t dirty_cutoff;
    uint64_t lost_gen;
    afe_index_db *db;
    afe_index_meta meta;
    afe_index_status status;
    bool cancelled, incomplete, corrupt;
    uint64_t items, dirs, files, bytes;
    double ms;
} index_req;

static int64_t now_sec(void) { return (int64_t)time(NULL); }

static uint64_t path_hash(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ull;
    }
    return h;
}

static void index_dir(char *out, size_t cap) {
    afe_user_data_file("AFE_INDEX_DIR", "index", out, cap);
    char real[AFE_PATH_MAX];
    if (realpath(out, real)) snprintf(out, cap, "%s", real);
}

static void roots_file(char *out, size_t cap) {
    afe_user_data_file("AFE_INDEX_ROOTS", "index-roots.txt", out, cap);
}

static void excludes_file(char *out, size_t cap) {
    afe_user_data_file("AFE_INDEX_EXCLUDES", "index-excludes.txt", out, cap);
}

static void root_index_file(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    index_dir(dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.idx", dir, (unsigned long long)path_hash(root));
}

static void ensure_index_dir(void) {
    char dir[AFE_PATH_MAX];
    index_dir(dir, sizeof dir);
    (void)mkdir(dir, 0700);
}

static void normalize_root(const char *in, char *out, size_t cap) {
    char resolved[AFE_PATH_MAX];
    if (realpath(in, resolved)) snprintf(out, cap, "%s", resolved);
    else afe_path_normalize(in, out, cap);
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
}

static bool path_under(const char *path, const char *root) {
    size_t n = strlen(root);
    if (!n) return false;
    if (n == 1 && root[0] == '/') return path[0] == '/';
    if (strncmp(path, root, n)) return false;
    return path[n] == 0 || path[n] == '/';
}

static void read_lines(const char *file, char list[][AFE_PATH_MAX], int *count, int max) {
    *count = 0;
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + 8];
    while (*count < max && fgets(line, sizeof line, fp)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ' ||
                     line[n - 1] == '\t')) line[--n] = 0;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        snprintf(list[*count], AFE_PATH_MAX, "%s", p);
        (*count)++;
    }
    fclose(fp);
}

static void write_lines(const char *file, char list[][AFE_PATH_MAX], int count) {
    char tmp[AFE_PATH_MAX + 8];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return;
    for (int i = 0; i < count; i++) fprintf(fp, "%s\n", list[i]);
    (void)afe_user_data_end(fp, file, tmp);
}

static void dirty_push(afe_app *a, int root, const char *path, bool subtree);

bool afe_global_search_enabled(const afe_app *a) { return a && a->globalsearch.enabled; }

bool afe_global_search_set_enabled(afe_app *a, bool on) {
    afe_global_search *s = &a->globalsearch;
    if (s->enabled == on) return true;
    s->enabled = on;
    bool ok = afe_settings_set(a, "index.enabled", on ? "1" : "");
    if (!on) {
        pthread_mutex_lock(&s->save_lock);
        if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; }
        pthread_mutex_unlock(&s->save_lock);
        for (int i = 0; i < s->root_count; i++) {
            afe_index_free(s->db[i]);
            s->db[i] = NULL;
            s->roots[i].loaded = false;
        }
        s->result_count = 0;
        s->dirty_count = 0;
        s->need_rebuild = false;
        s->incomplete_pending = false;
        s->job_kind = AFE_INDEX_JOB_NONE;
    } else {
        bool rebuild = false;
        for (int i = 0; i < s->root_count; i++) {
            s->roots[i].available = true;
            (void)afe_index_read_meta(s->roots[i].file, &s->roots[i].meta);
            s->roots[i].incomplete = s->roots[i].meta.incomplete;
            s->roots[i].loaded = false;
            if (s->roots[i].meta.corrupt || s->roots[i].meta.version_mismatch ||
                s->roots[i].meta.last_full_sec == 0)
                rebuild = true;
        }
        if (rebuild) {
            s->need_rebuild = true;
            s->manual = true;          /* 刚显式启用：马上建一次，让用户看见进度 */
        }
    }
    return ok;
}

bool afe_global_search_auto(const afe_app *a) { return a->globalsearch.auto_rebuild; }

bool afe_global_search_set_auto(afe_app *a, bool on) {
    a->globalsearch.auto_rebuild = on;
    return afe_settings_set(a, "index.auto", on ? "1" : "0");
}

int afe_global_search_idle_sec(const afe_app *a) { return a->globalsearch.idle_sec; }

bool afe_global_search_set_idle_sec(afe_app *a, int sec) {
    if (sec < 5 || sec > 3600) return false;
    char buf[16];
    snprintf(buf, sizeof buf, "%d", sec);
    a->globalsearch.idle_sec = sec;
    return afe_settings_set(a, "index.idle_sec", buf);
}

int afe_global_search_stale_days(const afe_app *a) { return a->globalsearch.stale_days; }

bool afe_global_search_set_stale_days(afe_app *a, int days) {
    if (days < 1 || days > 3650) return false;
    char buf[16];
    snprintf(buf, sizeof buf, "%d", days);
    a->globalsearch.stale_days = days;
    return afe_settings_set(a, "index.stale_days", buf);
}

/* ------------------------------------------------------------------ */
/* 授权根目录                                                          */
/* ------------------------------------------------------------------ */

static int root_of_path(afe_global_search *s, const char *path) {
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < s->root_count; i++) {
        size_t n = strlen(s->roots[i].path);
        if (path_under(path, s->roots[i].path) && n > best_len) {
            best = i;
            best_len = n;
        }
    }
    return best;
}

bool afe_global_search_root_indexed(const afe_app *a, const char *path) {
    return root_of_path((afe_global_search *)&a->globalsearch, path) >= 0;
}

bool afe_global_search_add_root(afe_app *a, const char *path) {
    afe_global_search *s = &a->globalsearch;
    if (!path || !*path || s->root_count >= AFE_INDEX_ROOTS_MAX) return false;
    char root[AFE_PATH_MAX];
    normalize_root(path, root, sizeof root);
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    for (int i = 0; i < s->root_count; i++)
        if (!strcmp(s->roots[i].path, root)) return true;
    afe_index_root *r = &s->roots[s->root_count++];
    memset(r, 0, sizeof *r);
    snprintf(r->path, sizeof r->path, "%s", root);
    root_index_file(root, r->file, sizeof r->file);
    r->available = true;
    (void)afe_index_read_meta(r->file, &r->meta);
    r->incomplete = r->meta.incomplete;
    ensure_index_dir();
    char rf[AFE_PATH_MAX];
    roots_file(rf, sizeof rf);
    char paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    for (int i = 0; i < s->root_count; i++) snprintf(paths[i], sizeof paths[i], "%s", s->roots[i].path);
    write_lines(rf, paths, s->root_count);
    if (s->enabled) {
        s->need_rebuild = true;
        s->manual = true;
    }
    return true;
}

void afe_global_search_remove_root(afe_app *a, int index) {
    afe_global_search *s = &a->globalsearch;
    if (index < 0 || index >= s->root_count) return;
    pthread_mutex_lock(&s->save_lock);
    if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; s->job_kind = AFE_INDEX_JOB_NONE; }
    afe_index_free(s->db[index]);
    unlink(s->roots[index].file);
    pthread_mutex_unlock(&s->save_lock);
    for (int i = index; i < s->root_count - 1; i++) {
        s->roots[i] = s->roots[i + 1];
        s->db[i] = s->db[i + 1];
    }
    s->root_count--;
    s->db[s->root_count] = NULL;
    char rf[AFE_PATH_MAX];
    roots_file(rf, sizeof rf);
    char paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    for (int i = 0; i < s->root_count; i++) snprintf(paths[i], sizeof paths[i], "%s", s->roots[i].path);
    write_lines(rf, paths, s->root_count);
    s->dirty_count = 0;
    s->result_count = 0;
}

bool afe_global_search_add_exclude(afe_app *a, const char *path) {
    afe_global_search *s = &a->globalsearch;
    if (!path || !*path || s->exclude_count >= AFE_INDEX_EXCLUDES_MAX) return false;
    char abs[AFE_PATH_MAX];
    normalize_root(path, abs, sizeof abs);
    for (int i = 0; i < s->exclude_count; i++)
        if (!strcmp(s->excludes[i], abs)) return true;
    snprintf(s->excludes[s->exclude_count++], AFE_PATH_MAX, "%s", abs);
    char ef[AFE_PATH_MAX];
    excludes_file(ef, sizeof ef);
    write_lines(ef, s->excludes, s->exclude_count);
    int r = root_of_path(s, abs);
    if (r >= 0) {
        /* 让下一次增量把被排除的子树删掉。 */
        dirty_push(a, r, abs, true);
    }
    return true;
}

void afe_global_search_remove_exclude(afe_app *a, int index) {
    afe_global_search *s = &a->globalsearch;
    if (index < 0 || index >= s->exclude_count) return;
    for (int i = index; i < s->exclude_count - 1; i++)
        snprintf(s->excludes[i], AFE_PATH_MAX, "%s", s->excludes[i + 1]);
    s->exclude_count--;
    char ef[AFE_PATH_MAX];
    excludes_file(ef, sizeof ef);
    write_lines(ef, s->excludes, s->exclude_count);
    if (s->enabled) s->need_rebuild = true;
}

/* ------------------------------------------------------------------ */
/* 事件和 watcher                                                      */
/* ------------------------------------------------------------------ */

static void drop_dirty_root_upto(afe_global_search *s, int root, uint64_t cutoff) {
    int n = 0;
    for (int i = 0; i < s->dirty_count; i++)
        if (s->dirty[i].root != root || s->dirty[i].seq > cutoff)
            s->dirty[n++] = s->dirty[i];
    s->dirty_count = n;
}

static void dirty_push(afe_app *a, int root, const char *path, bool subtree) {
    afe_global_search *s = &a->globalsearch;
    uint64_t seq = ++s->dirty_gen;
    for (int i = 0; i < s->dirty_count; i++) {
        afe_index_dirty *d = &s->dirty[i];
        if (d->root != root) continue;
        if (d->subtree && path_under(path, d->path)) {             /* 已被整棵子树覆盖 */
            d->seq = seq;
            return;
        }
        if (!subtree && !strcmp(d->path, path)) {                  /* 同一个目录已经排上了 */
            d->seq = seq;
            return;
        }
    }
    if (subtree) {
        int n = 0;
        for (int i = 0; i < s->dirty_count; i++) {
            bool under = s->dirty[i].root == root && path_under(s->dirty[i].path, path);
            if (!under) s->dirty[n++] = s->dirty[i];
        }
        s->dirty_count = n;
    }
    if (s->dirty_count >= AFE_INDEX_DIRTY_MAX) {
        afe_global_search_mark_lost(a);
        return;
    }
    afe_index_dirty *d = &s->dirty[s->dirty_count++];
    snprintf(d->path, sizeof d->path, "%s", path);
    d->root = root;
    d->subtree = subtree;
    d->seq = seq;
}

static bool internal_path(const char *path) {
    char dir[AFE_PATH_MAX];
    index_dir(dir, sizeof dir);
    if (path_under(path, dir)) return true;
    char data[AFE_PATH_MAX];
    afe_user_data_dir(data, sizeof data);
    if (*data && path_under(path, data)) return true;
    const char *settings = getenv("AFE_SETTINGS_FILE");
    if (settings && *settings) {
        char parent[AFE_PATH_MAX];
        snprintf(parent, sizeof parent, "%s", settings);
        char *slash = strrchr(parent, '/');
        if (slash) {
            *slash = 0;
            if (path_under(path, parent)) return true;
        }
    }
    return false;
}

void afe_global_search_note_event(afe_app *a, const char *path, bool is_dir_event) {
    afe_global_search *s = &a->globalsearch;
    if (!s->enabled || !path || !*path || internal_path(path)) return;
    int r = root_of_path(s, path);
    if (r < 0) return;
    s->stat_events++;
    if (s->dirty_count >= AFE_INDEX_DIRTY_MAX) { afe_global_search_mark_lost(a); return; }
    const char *root = s->roots[r].path;
    char parent[AFE_PATH_MAX];
    if (!strcmp(path, root)) snprintf(parent, sizeof parent, "%s", root);
    else if (!afe_path_parent(path, parent, sizeof parent)) return;
    dirty_push(a, r, parent, false);
    if (is_dir_event && strcmp(path, root) != 0) dirty_push(a, r, path, true);
    afe_native_wake();
}

void afe_global_search_mark_lost(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    s->stat_dropped++;
    s->lost_gen++;
    s->dirty_lost = true;
    s->need_rebuild = true;
    s->incomplete_pending = true;
    for (int i = 0; i < s->root_count; i++) {
        s->roots[i].incomplete = true;
        s->roots[i].meta.incomplete = true;
    }
    afe_native_wake();
}

#if defined(__APPLE__)
static FSEventStreamRef g_stream;
static char g_watch_paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
static int g_watch_count;

static void index_watch_cb(ConstFSEventStreamRef stream, void *info, size_t n,
                           void *event_paths, const FSEventStreamEventFlags *flags,
                           const FSEventStreamEventId *ids) {
    (void)stream; (void)ids;
    afe_app *a = info;
    const char **paths = event_paths;
    for (size_t k = 0; k < n; k++) {
        uint32_t f = flags[k];
        if (f & kFSEventStreamEventFlagHistoryDone) continue;
        if (f & (kFSEventStreamEventFlagUserDropped | kFSEventStreamEventFlagKernelDropped |
                 kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagRootChanged |
                 kFSEventStreamEventFlagEventIdsWrapped)) {
            afe_global_search_mark_lost(a);
            continue;
        }
        afe_global_search_note_event(a, paths[k],
                                     (f & kFSEventStreamEventFlagItemIsDir) != 0);
    }
}

static void index_watch_stop(void) {
    if (!g_stream) return;
    FSEventStreamStop(g_stream);
    FSEventStreamInvalidate(g_stream);
    FSEventStreamRelease(g_stream);
    g_stream = NULL;
    g_watch_count = 0;
}

static void index_watch_update(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    int n = 0;
    char paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    if (s->enabled) {
        for (int i = 0; i < s->root_count; i++)
            snprintf(paths[n++], sizeof paths[0], "%s", s->roots[i].path);
    }
    bool same = n == g_watch_count;
    for (int i = 0; same && i < n; i++) same = !strcmp(paths[i], g_watch_paths[i]);
    if (same) return;
    index_watch_stop();
    if (!n) return;
    for (int i = 0; i < n; i++) snprintf(g_watch_paths[i], sizeof g_watch_paths[0], "%s", paths[i]);
    g_watch_count = n;
    CFStringRef cf[AFE_INDEX_ROOTS_MAX];
    for (int i = 0; i < n; i++) cf[i] = CFStringCreateWithCString(NULL, paths[i], kCFStringEncodingUTF8);
    CFArrayRef list = CFArrayCreate(NULL, (const void **)cf, n, &kCFTypeArrayCallBacks);
    FSEventStreamContext ctx = {0, a, NULL, NULL, NULL};
    FSEventStreamRef stream = FSEventStreamCreate(NULL, index_watch_cb, &ctx, list,
                                                  kFSEventStreamEventIdSinceNow, 0.5,
                                                  kFSEventStreamCreateFlagFileEvents |
                                                  kFSEventStreamCreateFlagWatchRoot);
    for (int i = 0; i < n; i++) CFRelease(cf[i]);
    CFRelease(list);
    if (!stream) return;
    FSEventStreamSetDispatchQueue(stream, dispatch_get_main_queue());
    if (!FSEventStreamStart(stream)) {
        FSEventStreamSetDispatchQueue(stream, NULL);
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        return;
    }
    g_stream = stream;
}

static void index_watch_release(void) {
    index_watch_stop();
}
#else
static void index_watch_update(afe_app *a) { (void)a; }
static void index_watch_release(void) {}
#endif

/* ------------------------------------------------------------------ */
/* 后台任务                                                            */
/* ------------------------------------------------------------------ */

static void index_progress_cb(void *user, uint64_t dirs, uint64_t files, bool incomplete) {
    index_req *r = user;
    uint64_t total = dirs + files;
    if (total > r->items) {
        uint64_t delta = total - r->items;
        if (delta > 1000000) delta = 1000000;
        afe_job_add(r->job, 0, (int)delta);
        r->items = total;
    }
    r->dirs = dirs;
    r->files = files;
    if (incomplete) r->incomplete = true;
    const char *hold = getenv("AFE_INDEX_TEST_HOLD_MS");
    static bool held;
    if (hold && *hold && !held && total > 0) {
        held = true;
        long ms = atol(hold);
        if (ms > 0) usleep((useconds_t)(ms * 1000));
    }
}

static bool save_index_job(afe_app *a, index_req *r, afe_job *j, bool append) {
    afe_global_search *s = &a->globalsearch;
    pthread_mutex_lock(&s->save_lock);
    bool valid = r->gen == s->gen && !__atomic_load_n(&j->cancel, __ATOMIC_RELAXED);
    r->status = valid ? afe_index_save(r->db, r->file, append) : AFE_INDEX_ERR_CANCELLED;
    pthread_mutex_unlock(&s->save_lock);
    return valid;
}

static void index_work(afe_job *j) {
    index_req *r = j->user;
    r->job = j;
    double t0 = afe_now_ms();
    afe_index_opts opts = {
        .cancel = &j->cancel,
        .excludes = (const char *const *)r->excludes,
        .exclude_count = r->exclude_count,
        .max_depth = AFE_INDEX_MAX_DEPTH,
        .max_entries = AFE_INDEX_DEFAULT_ENTRIES,
        .progress = index_progress_cb,
        .progress_user = r,
    };
    r->db = afe_index_new(r->root);
    if (!r->db) { r->status = AFE_INDEX_ERR_NOMEM; return; }
    if (r->kind == AFE_INDEX_JOB_LOAD) {
        r->status = afe_index_load(r->db, r->file, &r->meta);
        if (r->status == AFE_INDEX_ERR_CORRUPT || r->status == AFE_INDEX_ERR_VERSION) {
            char bad[AFE_PATH_MAX + 16];
            snprintf(bad, sizeof bad, "%s.corrupt", r->file);
            (void)rename(r->file, bad);
            r->corrupt = true;
        }
    } else {
        bool need_build = r->kind == AFE_INDEX_JOB_BUILD;
        if (need_build) {
            /* 先读旧索引：重建遇到权限拒绝时用旧名字兜底，不能先清空再丢数据。 */
            r->status = afe_index_load(r->db, r->file, &r->meta);
            if (r->status == AFE_INDEX_ERR_CORRUPT || r->status == AFE_INDEX_ERR_VERSION) {
                char bad[AFE_PATH_MAX + 16];
                snprintf(bad, sizeof bad, "%s.corrupt", r->file);
                (void)rename(r->file, bad);
                r->corrupt = true;
            }
        } else {
            r->status = afe_index_load(r->db, r->file, &r->meta);
            if (r->status == AFE_INDEX_ERR_CORRUPT || r->status == AFE_INDEX_ERR_VERSION) {
                char bad[AFE_PATH_MAX + 16];
                snprintf(bad, sizeof bad, "%s.corrupt", r->file);
                (void)rename(r->file, bad);
                r->corrupt = true;
                need_build = true;
            } else if (r->status != AFE_INDEX_OK) {
                need_build = true;
            }
        }
        if (need_build) {
            r->status = afe_index_build(r->db, &opts);
        } else {
            r->status = afe_index_refresh(r->db, (const char *const *)r->rels, r->subtrees,
                                          r->rel_count, &opts);
            if (r->status == AFE_INDEX_ERR_CORRUPT || r->status == AFE_INDEX_ERR_VERSION)
                r->status = afe_index_build(r->db, &opts);
        }
        if (r->status == AFE_INDEX_OK && __atomic_load_n(&j->cancel, __ATOMIC_RELAXED))
            r->status = AFE_INDEX_ERR_CANCELLED;
        if (r->status == AFE_INDEX_OK) {
            bool append = r->kind == AFE_INDEX_JOB_INCREMENTAL && !need_build;
            afe_index_set_incomplete(r->db, afe_index_incomplete(r->db) || r->incomplete);
            const char *hold = getenv("AFE_INDEX_TEST_SAVE_HOLD_MS");
            if (hold && *hold) {
                __atomic_store_n(&r->a->globalsearch.test_save_ready, 1, __ATOMIC_RELEASE);
                long ms = atol(hold);
                if (ms > 0) usleep((useconds_t)(ms * 1000));
            }
            save_index_job(r->a, r, j, append);
        }
    }
    if (r->db) {
        r->meta.present = true;
        snprintf(r->meta.root, sizeof r->meta.root, "%s", afe_index_db_root(r->db));
        r->meta.incomplete = afe_index_incomplete(r->db);
        r->meta.entries = afe_index_entry_count(r->db);
        struct stat st;
        if (stat(r->file, &st) == 0) r->bytes = (uint64_t)st.st_size;
    }
    r->ms = afe_now_ms() - t0;
}

static bool start_root_job(afe_app *a, int kind, int root_index, bool manual);

static void index_done(afe_job *j) {
    index_req *r = j->user;
    afe_app *a = r->a;
    afe_global_search *s = &a->globalsearch;
    if (s->job == j) s->job = NULL;
    bool cancelled = afe_job_cancelled(j) || r->cancelled || r->gen != s->gen;
    if (cancelled) {
        s->dbg_cancelled++;
        afe_index_free(r->db);
        r->db = NULL;
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->job_manual = false;
        s->manual = false;
        goto out;
    }
    bool this_manual = s->job_manual;
    int idx = r->root_index;
    bool current = idx >= 0 && idx < s->root_count &&
                   !strcmp(s->roots[idx].path, r->root);
    if (current) {
        afe_index_root *root = &s->roots[idx];
        if (r->kind == AFE_INDEX_JOB_LOAD) {
            if (r->status == AFE_INDEX_OK) {
                bool lost_during = s->lost_gen != r->lost_gen;
                afe_index_free(s->db[idx]);
                s->db[idx] = r->db;
                r->db = NULL;
                root->loaded = true;
                root->meta = r->meta;
                root->incomplete = r->meta.incomplete || lost_during;
                root->meta.incomplete = root->incomplete;
                root->available = true;
                bool changed = false;
                root->available = afe_index_root_available(s->db[idx], &changed);
                root->identity_changed = changed;
                if (changed) { root->incomplete = true; s->need_rebuild = true; }
                if (lost_during) {
                    s->need_rebuild = true;
                    s->incomplete_pending = true;
                }
            } else {
                root->loaded = true;       /* 缺失/损坏也记一笔，免得每次查询反复重试 */
                root->meta.corrupt = r->status == AFE_INDEX_ERR_CORRUPT;
                root->meta.version_mismatch = r->status == AFE_INDEX_ERR_VERSION;
                root->incomplete = true;
                if (root->meta.corrupt || root->meta.version_mismatch) {
                    s->dbg_corrupt++;
                    s->need_rebuild = true;
                }
            }
            s->stat_load_ms += (uint64_t)r->ms;
        } else {
            if (r->status == AFE_INDEX_OK) {
                bool lost_during = s->lost_gen != r->lost_gen;
                afe_index_free(s->db[idx]);
                s->db[idx] = r->db;
                r->db = NULL;
                root->loaded = true;
                root->meta = r->meta;
                root->meta.last_full_sec = r->kind == AFE_INDEX_JOB_BUILD ?
                    now_sec() : root->meta.last_full_sec;
                root->meta.last_update_sec = now_sec();
                root->incomplete = r->meta.incomplete || lost_during;
                root->meta.incomplete = root->incomplete;
                root->meta.corrupt = false;
                bool changed = false;
                root->available = afe_index_root_available(s->db[idx], &changed);
                root->identity_changed = changed;
                if (lost_during) {
                    s->need_rebuild = true;
                    s->incomplete_pending = true;
                }
                if (r->kind == AFE_INDEX_JOB_INCREMENTAL) {
                    s->stat_updates++;
                    s->stat_incremental_ms += (uint64_t)r->ms;
                    drop_dirty_root_upto(s, idx, r->dirty_cutoff);
                } else {
                    s->stat_rebuilds++;
                    s->stat_build_ms += (uint64_t)r->ms;
                    drop_dirty_root_upto(s, idx, r->dirty_cutoff);
                }
                root->bytes = r->bytes;
            } else if (r->status == AFE_INDEX_ERR_DENIED) {
                root->incomplete = true;
                root->meta.incomplete = true;
                s->need_rebuild = true;
            } else if (r->status != AFE_INDEX_ERR_CANCELLED) {
                root->incomplete = true;
                s->need_rebuild = true;
            }
        }
    }
    if (r->kind == AFE_INDEX_JOB_BUILD || r->kind == AFE_INDEX_JOB_LOAD) {
        int next = r->root_index + 1;
        while (next < s->root_count && r->kind == AFE_INDEX_JOB_LOAD && s->roots[next].loaded)
            next++;
        if (next < s->root_count) {
            s->job_kind = r->kind;
            if (!start_root_job(a, r->kind, next, this_manual)) s->job_kind = AFE_INDEX_JOB_NONE;
        } else {
            s->job_kind = AFE_INDEX_JOB_NONE;
            s->job_manual = false;
            if (r->kind == AFE_INDEX_JOB_BUILD) {
                if (s->lost_gen == s->build_lost_gen) s->need_rebuild = false;
                else s->need_rebuild = true;
                if (s->dirty_count > 0) s->manual = false;   /* 建完再接着增量 */
                s->auto_hold_ms = 0;
            }
            if (r->kind == AFE_INDEX_JOB_LOAD && s->query_pending) s->query_due = 0;
        }
    } else {
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->job_manual = false;
    }
out:
    for (int i = 0; i < r->rel_count; i++) free(r->rels[i]);
    free(r->rels);
    free(r->subtrees);
    afe_index_free(r->db);
    free(r);
}

static bool start_root_job(afe_app *a, int kind, int root_index, bool manual) {
    afe_global_search *s = &a->globalsearch;
    if (root_index < 0 || root_index >= s->root_count) return false;
    ensure_index_dir();
    index_req *r = calloc(1, sizeof *r);
    if (!r) return false;
    r->a = a;
    r->kind = kind;
    r->root_index = root_index;
    r->gen = ++s->gen;
    r->dirty_cutoff = s->dirty_gen;
    r->lost_gen = s->lost_gen;
    snprintf(r->root, sizeof r->root, "%s", s->roots[root_index].path);
    snprintf(r->file, sizeof r->file, "%s", s->roots[root_index].file);
    r->exclude_count = s->exclude_count;
    for (int i = 0; i < s->exclude_count; i++)
        snprintf(r->excludes[i], AFE_PATH_MAX, "%s", s->excludes[i]);
    if (kind == AFE_INDEX_JOB_INCREMENTAL) {
        int n = 0;
        for (int i = 0; i < s->dirty_count; i++) if (s->dirty[i].root == root_index) n++;
        r->rels = calloc((size_t)n, sizeof *r->rels);
        r->subtrees = calloc((size_t)n, sizeof *r->subtrees);
        if (!r->rels || !r->subtrees) {
            free(r->rels); free(r->subtrees); free(r);
            return false;
        }
        size_t root_len = strlen(r->root);
        for (int i = 0; i < s->dirty_count; i++) {
            if (s->dirty[i].root != root_index) continue;
            const char *abs = s->dirty[i].path;
            const char *rel = abs;
            if (!strncmp(abs, r->root, root_len)) {
                rel = abs + root_len;
                if (*rel == '/') rel++;
            }
            r->rels[r->rel_count] = strdup(rel);
            if (!r->rels[r->rel_count]) {
                for (int k = 0; k < r->rel_count; k++) free(r->rels[k]);
                free(r->rels); free(r->subtrees); free(r);
                return false;
            }
            r->subtrees[r->rel_count] = s->dirty[i].subtree;
            r->rel_count++;
        }
        if (!r->rel_count) { free(r->rels); free(r->subtrees); free(r); return false; }
    }
    __atomic_store_n(&s->test_save_ready, 0, __ATOMIC_RELEASE);
    const char *title = kind == AFE_INDEX_JOB_BUILD ? "重建全局索引" :
                        kind == AFE_INDEX_JOB_LOAD ? "读取全局索引" : "更新全局索引";
    s->job = afe_job_run(a, AFE_JOB_INDEX, index_work, index_done, r, title);
    if (!s->job) {
        for (int i = 0; i < r->rel_count; i++) free(r->rels[i]);
        free(r->rels); free(r->subtrees); free(r);
        return false;
    }
    s->job_kind = kind;
    s->job_manual = manual;
    s->job_root = root_index;
    r->gen = s->gen;
    s->dbg_jobs++;
    afe_job_set_detail(s->job, r->root);
    return true;
}

static void start_build_all(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job || !s->root_count) return;
    s->auto_hold_ms = 0;
    s->build_lost_gen = s->lost_gen;
    start_root_job(a, AFE_INDEX_JOB_BUILD, 0, s->manual);
}

static void start_load_all(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job || !s->root_count) return;
    int first = 0;
    while (first < s->root_count && s->roots[first].loaded) first++;
    if (first >= s->root_count) return;
    start_root_job(a, AFE_INDEX_JOB_LOAD, first, false);
}

static void start_incremental(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job || !s->dirty_count) return;
    int root = s->dirty[0].root;
    start_root_job(a, AFE_INDEX_JOB_INCREMENTAL, root, s->manual);
}

/* ------------------------------------------------------------------ */
/* 搜索                                                                */
/* ------------------------------------------------------------------ */

static bool fold_has(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return true;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]) {
            char a = p[i] >= 'A' && p[i] <= 'Z' ? (char)(p[i] - 'A' + 'a') : p[i];
            char b = needle[i] >= 'A' && needle[i] <= 'Z' ? (char)(needle[i] - 'A' + 'a') : needle[i];
            if (a != b) break;
            i++;
        }
        if (i == nl) return true;
    }
    return false;
}

static bool result_exists(afe_global_search *s, const char *path) {
    for (int i = 0; i < s->result_count; i++)
        if (!strcmp(s->results[i].path, path)) return true;
    return false;
}

void afe_global_search_run(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    double t0 = afe_now_ms();
    s->result_count = 0;
    s->selected = -1;
    s->query_pending = false;
    if (!s->query[0]) return;
    if (s->scope == AFE_SEARCH_SCOPE_CURRENT) {
        afe_pane *p = afe_active(a);
        for (int i = 0; i < p->dir.count && s->result_count < AFE_INDEX_RESULTS_MAX; i++) {
            const char *name = afe_entry_name(&p->dir, i);
            if (!fold_has(name, s->query)) continue;
            afe_index_result *r = &s->results[s->result_count++];
            memset(r, 0, sizeof *r);
            afe_path_join(r->path, sizeof r->path, p->dir.path, name);
            snprintf(r->name, sizeof r->name, "%s", name);
            snprintf(r->root, sizeof r->root, "%s", p->dir.path);
            r->is_dir = p->dir.items[i].is_dir;
        }
    } else {
        for (int i = 0; i < s->root_count && s->result_count < AFE_INDEX_RESULTS_MAX; i++) {
            afe_index_db *db = s->db[i];
            if (!db) continue;
            bool changed = false;
            bool was_available = s->roots[i].available;
            if (!afe_index_root_available(db, &changed)) {
                s->roots[i].available = false;
                s->roots[i].identity_changed = changed;
                if (changed) { s->roots[i].incomplete = true; s->need_rebuild = true; }
                continue;
            }
            s->roots[i].available = true;
            if (!was_available) {
                s->roots[i].incomplete = true;
                s->need_rebuild = true;
            }
            afe_index_result tmp[AFE_INDEX_RESULTS_MAX];
            int n = afe_index_search(db, s->query, tmp, AFE_INDEX_RESULTS_MAX);
            for (int k = 0; k < n && s->result_count < AFE_INDEX_RESULTS_MAX; k++)
                if (!result_exists(s, tmp[k].path)) s->results[s->result_count++] = tmp[k];
        }
    }
    s->dbg_queries++;
    s->dbg_results = s->result_count;
    s->stat_query_ms = (uint64_t)(afe_now_ms() - t0);
}

void afe_global_search_set_query(afe_app *a, const char *q) {
    afe_global_search *s = &a->globalsearch;
    snprintf(s->query, sizeof s->query, "%s", q ? q : "");
    s->query_pending = true;
    s->query_due = afe_now_ms() + 120.0;
    if (a->ui) cui_request_wakeup(a->ui, 0.12f);
}

void afe_global_search_set_scope(afe_app *a, int scope) {
    afe_global_search *s = &a->globalsearch;
    s->scope = scope;
    if (s->query[0]) afe_global_search_set_query(a, s->query);
}

static bool all_loaded(const afe_global_search *s) {
    for (int i = 0; i < s->root_count; i++) if (!s->roots[i].loaded) return false;
    return true;
}

void afe_global_search_open(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    s->open = true;
    s->scope = s->enabled ? AFE_SEARCH_SCOPE_INDEX : AFE_SEARCH_SCOPE_CURRENT;
    for (int i = 0; i < s->root_count; i++) {
        if (!s->roots[i].available) {
            struct stat st;
            s->roots[i].available = stat(s->roots[i].path, &st) == 0 && S_ISDIR(st.st_mode);
        }
    }
    if (s->enabled && s->root_count > 0 && !all_loaded(s)) start_load_all(a);
    if (s->query[0]) afe_global_search_run(a);
}

void afe_global_search_close(afe_app *a) { a->globalsearch.open = false; }

void afe_global_search_rebuild(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (!s->enabled || !s->root_count) return;
    s->need_rebuild = true;
    s->manual = true;
    if (s->job) return;
    start_build_all(a);
    s->manual = false;
}

void afe_global_search_cancel(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job) afe_job_cancel(s->job);
    s->manual = false;
}

void afe_global_search_clear(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    pthread_mutex_lock(&s->save_lock);
    if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; s->job_kind = AFE_INDEX_JOB_NONE; }
    for (int i = 0; i < s->root_count; i++) unlink(s->roots[i].file);
    pthread_mutex_unlock(&s->save_lock);
    for (int i = 0; i < s->root_count; i++) {
        afe_index_free(s->db[i]);
        s->db[i] = NULL;
        memset(&s->roots[i].meta, 0, sizeof s->roots[i].meta);
        s->roots[i].loaded = false;
        s->roots[i].incomplete = false;
    }
    s->dirty_count = 0;
    s->dirty_lost = false;
    s->need_rebuild = false;
    s->incomplete_pending = false;
    s->result_count = 0;
    s->selected = -1;
    s->auto_hold_ms = afe_now_ms() + 3600000.0;
}

void afe_global_search_open_result(afe_app *a, int index) {
    afe_global_search *s = &a->globalsearch;
    if (index < 0 || index >= s->result_count) return;
    afe_index_result *r = &s->results[index];
    if (r->is_dir) {
        afe_tab_open(a, r->path, NULL);
    } else {
        char dir[AFE_PATH_MAX];
        if (afe_path_parent(r->path, dir, sizeof dir)) afe_tab_open(a, dir, r->name);
    }
    s->open = false;
}

/* ------------------------------------------------------------------ */
/* 输入、tick                                                          */
/* ------------------------------------------------------------------ */

void afe_global_search_input(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (!s->enabled) return;
    bool active = false;
    cui_vec2 mp = cui_mouse_pos(ui);
    static float lx, ly;
    if (mp.x != lx || mp.y != ly) { lx = mp.x; ly = mp.y; active = true; }
    if (cui_mouse_down(ui, CUI_MOUSE_LEFT) || cui_mouse_down(ui, CUI_MOUSE_RIGHT) ||
        cui_mouse_clicked(ui, CUI_MOUSE_LEFT) || cui_mouse_clicked(ui, CUI_MOUSE_RIGHT))
        active = true;
    for (int k = 1; !active && k < CUI_KEY_COUNT; k++)
        if (cui_key_pressed(ui, (cui_key)k)) active = true;
    if (active) s->last_input_ms = (int64_t)afe_now_ms();
}

static bool index_power(void) {
    const char *e = getenv("AFE_INDEX_POWER");
    if (e && *e) return e[0] == '1';
    return afe_native_on_power();
}

static int64_t index_idle_ms(const afe_app *a) {
    const char *e = getenv("AFE_INDEX_IDLE_SEC");
    if (e && *e) return (int64_t)atol(e) * 1000;
    double sys = afe_native_system_idle_sec();
    if (sys >= 0) return (int64_t)(sys * 1000.0);
    return (int64_t)afe_now_ms() - a->globalsearch.last_input_ms;
}

static bool index_stale(const afe_app *a) {
    afe_global_search *s = (afe_global_search *)&a->globalsearch;
    int64_t cutoff = now_sec() - (int64_t)s->stale_days * 86400;
    for (int i = 0; i < s->root_count; i++)
        if (s->roots[i].meta.last_full_sec < cutoff) return true;
    return false;
}

static void report_diag(const afe_global_search *s) {
    uint64_t entries = 0;
    uint64_t bytes = 0;
    bool incomplete = false;
    for (int i = 0; i < s->root_count; i++) {
        if (s->db[i]) entries += afe_index_entry_count(s->db[i]);
        bytes += s->roots[i].bytes;
        incomplete = incomplete || s->roots[i].incomplete;
    }
    afe_diag_index((uint64_t)s->root_count, entries, s->stat_build_ms, s->stat_incremental_ms,
                   s->stat_query_ms, s->stat_events, s->stat_dropped, bytes,
                   incomplete || s->need_rebuild, s->enabled);
}

void afe_global_search_tick(cui_ctx *ui, afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    index_watch_update(a);
    if (!s->enabled) {
        if (s->job) afe_job_cancel(s->job);
        report_diag(s);
        return;
    }
    if (!s->root_count) return;
    if (s->incomplete_pending) {
        for (int i = 0; i < s->root_count; i++) {
            (void)afe_index_mark_file_incomplete(s->roots[i].file, true);
            s->roots[i].incomplete = true;
            s->roots[i].meta.incomplete = true;
        }
        s->incomplete_pending = false;
    }
    bool power = index_power();
    int64_t idle = index_idle_ms(a);
    bool ready = power && idle >= (int64_t)s->idle_sec * 1000;
    if (s->job) {
        if (!s->job_manual && s->job_kind != AFE_INDEX_JOB_LOAD && !ready) {
            s->need_rebuild = true;
            afe_global_search_cancel(a);
        }
        cui_request_wakeup(ui, 0.1f);
        report_diag(s);
        return;
    }
    if (s->query_pending && afe_now_ms() >= s->query_due) {
        if (s->scope == AFE_SEARCH_SCOPE_INDEX && !all_loaded(s)) start_load_all(a);
        else afe_global_search_run(a);
        if (s->job) return;
    }
    if (s->dirty_count > 0 && !ready && !s->manual && !s->job) {
        if (!power) s->dbg_power_blocked++;
        else s->dbg_idle_blocked++;
    }
    bool hold = afe_now_ms() < s->auto_hold_ms;
    bool auto_ok = s->auto_rebuild && ready && !hold;
    if (s->manual || auto_ok) {
        if (s->need_rebuild) {
            start_build_all(a);
        } else if (s->dirty_count > 0) {
            start_incremental(a);
        } else if (s->auto_rebuild && index_stale(a)) {
            start_build_all(a);
        }
        s->manual = false;
    }
    if (s->job) {
        cui_request_wakeup(ui, 0.1f);
        return;
    }
    /* 启用且授权后才有的周期检查：只约到最早过期的那一刻，不每秒醒。 */
    if (s->auto_rebuild && ready && !hold) {
        int64_t earliest = 0;
        for (int i = 0; i < s->root_count; i++) {
            int64_t due = s->roots[i].meta.last_full_sec + (int64_t)s->stale_days * 86400;
            if (!earliest || due < earliest) earliest = due;
        }
        double wait_ms = (double)(earliest - now_sec()) * 1000.0;
        if (wait_ms < 1000.0) wait_ms = 1000.0;
        if (wait_ms > 3600000.0) wait_ms = 3600000.0;
        cui_request_wakeup(ui, (float)(wait_ms / 1000.0));
    }
    report_diag(s);
}

/* ------------------------------------------------------------------ */
/* 生命周期                                                            */
/* ------------------------------------------------------------------ */

void afe_global_search_init(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->save_lock, NULL);
    s->last_input_ms = (int64_t)afe_now_ms();
    s->enabled = !strcmp(afe_settings_get(a, "index.enabled"), "1");
    s->auto_rebuild = strcmp(afe_settings_get(a, "index.auto"), "0") != 0;
    int idle = atoi(afe_settings_get(a, "index.idle_sec"));
    s->idle_sec = idle >= 5 && idle <= 3600 ? idle : 60;
    int stale = atoi(afe_settings_get(a, "index.stale_days"));
    s->stale_days = stale >= 1 && stale <= 3650 ? stale : 7;
    s->selected = -1;
    char rf[AFE_PATH_MAX], ef[AFE_PATH_MAX];
    roots_file(rf, sizeof rf);
    excludes_file(ef, sizeof ef);
    char roots[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    char excludes[AFE_INDEX_EXCLUDES_MAX][AFE_PATH_MAX];
    read_lines(rf, roots, &s->root_count, AFE_INDEX_ROOTS_MAX);
    read_lines(ef, excludes, &s->exclude_count, AFE_INDEX_EXCLUDES_MAX);
    for (int i = 0; i < s->root_count; i++) {
        afe_index_root *r = &s->roots[i];
        memset(r, 0, sizeof *r);
        normalize_root(roots[i], r->path, sizeof r->path);
        root_index_file(r->path, r->file, sizeof r->file);
        struct stat st;
        r->available = stat(r->path, &st) == 0 && S_ISDIR(st.st_mode);
        if (s->enabled) {
            (void)afe_index_read_meta(r->file, &r->meta);
            r->incomplete = r->meta.incomplete;
        }
    }
    for (int i = 0; i < s->exclude_count; i++)
        normalize_root(excludes[i], s->excludes[i], sizeof s->excludes[i]);
    if (s->enabled) {
        for (int i = 0; i < s->root_count; i++)
            if (s->roots[i].meta.last_full_sec == 0 ||
                s->roots[i].meta.corrupt || s->roots[i].meta.version_mismatch ||
                s->roots[i].incomplete)
                s->need_rebuild = true;
    }
}

void afe_global_search_release(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    pthread_mutex_lock(&s->save_lock);
    if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; }
    pthread_mutex_unlock(&s->save_lock);
    index_watch_release();
    for (int i = 0; i < s->root_count; i++) afe_index_free(s->db[i]);
    memset(s->db, 0, sizeof s->db);
}
