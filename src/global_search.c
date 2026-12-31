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
#include "test_hooks.h"

#include <dirent.h>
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
    bool snapshot_unreadable;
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

/* 关闭态只算路径字符串，不 realpath 索引目录；显式清理/移除时再按需解析。 */
static void root_index_file_plain(const char *root, char *out, size_t cap) {
    char dir[AFE_PATH_MAX];
    afe_user_data_file("AFE_INDEX_DIR", "index", dir, sizeof dir);
    snprintf(out, cap, "%s/%016llx.idx", dir, (unsigned long long)path_hash(root));
}

static bool unlink_if_exists(const char *path) {
    return unlink(path) == 0 || errno == ENOENT;
}

static bool index_artifact_name(const char *name, const char *base) {
    size_t blen = strlen(base);
    if (strncmp(name, base, blen)) return false;
    const char *rest = name + blen;
    if (!*rest) return true;
    if (!strcmp(rest, ".corrupt") || !strcmp(rest, ".tmp")) return true;
    if (!strncmp(rest, ".tmp.", 5) || !strncmp(rest, ".corrupt.", 9)) return true;
    return false;
}

static bool remove_index_file_set(const char *file) {
    bool ok = unlink_if_exists(file);
    char path[AFE_PATH_MAX + 16];
    if ((size_t)snprintf(path, sizeof path, "%s.corrupt", file) >= sizeof path) return false;
    if (!unlink_if_exists(path)) ok = false;

    char dir[AFE_PATH_MAX];
    const char *base = strrchr(file, '/');
    base = base ? base + 1 : file;
    if (!afe_path_parent(file, dir, sizeof dir)) return false;
    DIR *d = opendir(dir);
    if (!d) return ok && (errno == ENOENT || errno == ENOTDIR);
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno != 0) ok = false;
            break;
        }
        if (!index_artifact_name(de->d_name, base)) continue;
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dir, de->d_name) >= sizeof path ||
            !unlink_if_exists(path))
            ok = false;
    }
    closedir(d);
    return ok;
}

static bool remove_root_index_files(const char *root, const char *file) {
    char computed[AFE_PATH_MAX];
    root_index_file(root, computed, sizeof computed);
    bool ok = remove_index_file_set(computed);
    if (file && *file && strcmp(file, computed)) ok = remove_index_file_set(file) && ok;
    return ok;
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

static bool root_is_symlink(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

static bool path_under(const char *path, const char *root) {
    size_t n = strlen(root);
    if (!n) return false;
    if (n == 1 && root[0] == '/') return path[0] == '/';
    if (strncmp(path, root, n)) return false;
    return path[n] == 0 || path[n] == '/';
}

static bool path_has_linebreak(const char *path) {
    return path && (strchr(path, '\n') || strchr(path, '\r'));
}

static void read_lines(const char *file, char list[][AFE_PATH_MAX], int *count, int max) {
    *count = 0;
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_PATH_MAX + 8];
    while (*count < max && fgets(line, sizeof line, fp)) {
        size_t n = strlen(line);
        /* 只去掉记录分隔符；文件名两头的空格也是路径的一部分。带换行的路径不能无损表示，
         * 在添加时就被拒绝，不会写到这里。 */
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        snprintf(list[*count], AFE_PATH_MAX, "%s", line);
        (*count)++;
    }
    fclose(fp);
}

static bool write_lines(const char *file, char list[][AFE_PATH_MAX], int count) {
    char tmp[AFE_PATH_MAX + 8];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    for (int i = 0; i < count; i++) fprintf(fp, "%s\n", list[i]);
    return afe_user_data_end(fp, file, tmp);
}

static void dirty_push(afe_app *a, int root, const char *path, bool subtree);
static void request_query_refresh(afe_global_search *s);

bool afe_global_search_enabled(const afe_app *a) { return a && a->globalsearch.enabled; }

bool afe_global_search_set_enabled(afe_app *a, bool on) {
    afe_global_search *s = &a->globalsearch;
    if (s->enabled == on) return true;
    bool ok = afe_settings_set_persistent(a, "index.enabled", on ? "1" : "");
    if (!ok) return false;
    s->enabled = on;
    if (!on) {
        pthread_mutex_lock(&s->save_lock);
        if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; }
        pthread_mutex_unlock(&s->save_lock);
        for (int i = 0; i < s->root_count; i++) {
            if (!s->roots[i].file[0])
                root_index_file(s->roots[i].path, s->roots[i].file, sizeof s->roots[i].file);
            afe_index_free(s->db[i]);
            s->db[i] = NULL;
            s->roots[i].loaded = false;
        }
        s->result_count = 0;
        /* 关闭只停止任务和监听，不替用户取消刚发生的排重建/丢事件标记；
         * 重新启用后仍要按这些标记补建索引。 */
        if (s->dirty_count > 0) s->need_rebuild = true;
        s->dirty_count = 0;
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->job_manual = false;
        s->manual = false;
        s->build_failed = false;
        s->watcher_failed = false;
    } else {
        ensure_index_dir();
        bool rebuild = false;
        for (int i = 0; i < s->root_count; i++) {
            char resolved[AFE_PATH_MAX];
            s->roots[i].identity_changed = false;
            if (root_is_symlink(s->roots[i].path)) {
                /* 授权时记下的是目录本身；之后被换成链接就不能再 realpath 到新目标，
                 * 否则等于静默扩大了授权范围。等用户显式移除/重建。 */
                root_index_file(s->roots[i].path, s->roots[i].file, sizeof s->roots[i].file);
                (void)afe_index_read_meta(s->roots[i].file, &s->roots[i].meta);
                s->roots[i].available = false;
                s->roots[i].identity_changed = true;
                s->roots[i].incomplete = true;
                s->roots[i].loaded = false;
                continue;
            }
            normalize_root(s->roots[i].path, resolved, sizeof resolved);
            snprintf(s->roots[i].path, sizeof s->roots[i].path, "%s", resolved);
            root_index_file(s->roots[i].path, s->roots[i].file, sizeof s->roots[i].file);
            struct stat st;
            s->roots[i].available = stat(s->roots[i].path, &st) == 0 && S_ISDIR(st.st_mode);
            (void)afe_index_read_meta(s->roots[i].file, &s->roots[i].meta);
            s->roots[i].incomplete = s->roots[i].meta.incomplete;
            s->roots[i].loaded = false;
            if (s->roots[i].available && s->roots[i].meta.root_dev &&
                (s->roots[i].meta.root_dev != (uint64_t)st.st_dev ||
                 (s->roots[i].meta.root_ino && s->roots[i].meta.root_ino != (uint64_t)st.st_ino))) {
                s->roots[i].identity_changed = true;
                s->roots[i].incomplete = true;
            }
            if (s->roots[i].meta.corrupt || s->roots[i].meta.version_mismatch ||
                s->roots[i].meta.last_full_sec == 0 ||
                (s->roots[i].incomplete && !s->roots[i].identity_changed))
                rebuild = true;
        }
        for (int i = 0; i < s->exclude_count; i++) {
            char resolved[AFE_PATH_MAX];
            normalize_root(s->excludes[i], resolved, sizeof resolved);
            snprintf(s->excludes[i], AFE_PATH_MAX, "%s", resolved);
        }
        if (rebuild) {
            s->need_rebuild = true;
        }
    }
    return true;
}

bool afe_global_search_auto(const afe_app *a) { return a->globalsearch.auto_rebuild; }

bool afe_global_search_set_auto(afe_app *a, bool on) {
    if (!afe_settings_set_persistent(a, "index.auto", on ? "1" : "0")) return false;
    a->globalsearch.auto_rebuild = on;
    return true;
}

int afe_global_search_idle_sec(const afe_app *a) { return a->globalsearch.idle_sec; }

bool afe_global_search_set_idle_sec(afe_app *a, int sec) {
    if (sec < 5 || sec > 3600) return false;
    char buf[16];
    snprintf(buf, sizeof buf, "%d", sec);
    if (!afe_settings_set_persistent(a, "index.idle_sec", buf)) return false;
    a->globalsearch.idle_sec = sec;
    return true;
}

int afe_global_search_stale_days(const afe_app *a) { return a->globalsearch.stale_days; }

bool afe_global_search_set_stale_days(afe_app *a, int days) {
    if (days < 1 || days > 3650) return false;
    char buf[16];
    snprintf(buf, sizeof buf, "%d", days);
    if (!afe_settings_set_persistent(a, "index.stale_days", buf)) return false;
    a->globalsearch.stale_days = days;
    return true;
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
    if (!path || !*path || path_has_linebreak(path) || s->root_count >= AFE_INDEX_ROOTS_MAX)
        return false;
    char root[AFE_PATH_MAX];
    normalize_root(path, root, sizeof root);
    if (path_has_linebreak(root)) return false;
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    for (int i = 0; i < s->root_count; i++)
        if (!strcmp(s->roots[i].path, root)) return true;
    ensure_index_dir();
    afe_index_root candidate;
    memset(&candidate, 0, sizeof candidate);
    snprintf(candidate.path, sizeof candidate.path, "%s", root);
    root_index_file(root, candidate.file, sizeof candidate.file);
    candidate.available = true;
    (void)afe_index_read_meta(candidate.file, &candidate.meta);
    candidate.incomplete = candidate.meta.incomplete;
    char rf[AFE_PATH_MAX];
    roots_file(rf, sizeof rf);
    char paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    for (int i = 0; i < s->root_count; i++)
        snprintf(paths[i], sizeof paths[i], "%s", s->roots[i].path);
    snprintf(paths[s->root_count], sizeof paths[s->root_count], "%s", root);
    if (!write_lines(rf, paths, s->root_count + 1)) return false;
    s->roots[s->root_count++] = candidate;
    /* 关闭态移除排除项也记下待重建，下次启用时补回刚解除排除的子树。 */
    s->need_rebuild = true;
    if (s->job) s->rebuild_requested = true;
    return true;
}

bool afe_global_search_remove_root(afe_app *a, int index) {
    afe_global_search *s = &a->globalsearch;
    if (index < 0 || index >= s->root_count) return false;
    char rf[AFE_PATH_MAX];
    roots_file(rf, sizeof rf);
    char paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    int n = 0;
    for (int i = 0; i < s->root_count; i++)
        if (i != index) snprintf(paths[n++], sizeof paths[n], "%s", s->roots[i].path);
    /* 先把撤销写进授权列表；写不进去就不能删索引，否则重启后旧授权会复活。 */
    if (!write_lines(rf, paths, n)) return false;
    pthread_mutex_lock(&s->save_lock);
    if (s->job && s->job_root == index) {
        afe_job_cancel(s->job);
        s->gen++;
        s->job = NULL;
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->job_manual = false;
        s->manual = false;
    } else if (s->job) {
        /* 只删被移除的根；别的根的任务继续，根数组左移后同步任务里的下标。 */
        index_req *jr = s->job->user;
        if (jr && jr->root_index > index) jr->root_index--;
        if (s->job_root > index) s->job_root--;
    }
    bool unlink_ok = remove_root_index_files(s->roots[index].path, s->roots[index].file);
    afe_index_free(s->db[index]);
    pthread_mutex_unlock(&s->save_lock);
    for (int i = index; i < s->root_count - 1; i++) {
        s->roots[i] = s->roots[i + 1];
        s->db[i] = s->db[i + 1];
    }
    s->root_count--;
    s->db[s->root_count] = NULL;
    int dn = 0;
    for (int i = 0; i < s->dirty_count; i++) {
        if (s->dirty[i].root == index) continue;
        if (s->dirty[i].root > index) s->dirty[i].root--;
        s->dirty[dn++] = s->dirty[i];
    }
    s->dirty_count = dn;
    s->result_count = 0;
    s->selected = -1;
    return unlink_ok;
}

bool afe_global_search_add_exclude(afe_app *a, const char *path) {
    afe_global_search *s = &a->globalsearch;
    if (!path || !*path || path_has_linebreak(path) ||
        s->exclude_count >= AFE_INDEX_EXCLUDES_MAX)
        return false;
    char abs[AFE_PATH_MAX];
    normalize_root(path, abs, sizeof abs);
    if (path_has_linebreak(abs)) return false;
    for (int i = 0; i < s->exclude_count; i++)
        if (!strcmp(s->excludes[i], abs)) return true;
    char next[AFE_INDEX_EXCLUDES_MAX][AFE_PATH_MAX];
    for (int i = 0; i < s->exclude_count; i++)
        snprintf(next[i], AFE_PATH_MAX, "%s", s->excludes[i]);
    snprintf(next[s->exclude_count], AFE_PATH_MAX, "%s", abs);
    char ef[AFE_PATH_MAX];
    excludes_file(ef, sizeof ef);
    if (!write_lines(ef, next, s->exclude_count + 1)) return false;
    snprintf(s->excludes[s->exclude_count++], AFE_PATH_MAX, "%s", abs);
    /* 排除是显式隐私边界：先让当前内存里的旧名字失效，再让每一棵相交的授权根都排在下一轮增量前。 */
    pthread_mutex_lock(&s->save_lock);
    if (s->job) {
        afe_job_cancel(s->job);
        s->gen++;
        s->job = NULL;
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->rebuild_requested = true;
    }
    pthread_mutex_unlock(&s->save_lock);
    for (int i = 0; i < s->root_count; i++) {
        char rel[AFE_PATH_MAX];
        if (path_under(s->roots[i].path, abs)) {
            if (s->db[i] && !afe_index_remove_subtree(s->db[i], "")) {
                afe_index_free(s->db[i]);
                s->db[i] = NULL;
                s->roots[i].loaded = false;
                s->roots[i].incomplete = true;
                s->roots[i].meta.incomplete = true;
            }
            dirty_push(a, i, s->roots[i].path, true);
        } else if (path_under(abs, s->roots[i].path)) {
            size_t n = strlen(s->roots[i].path);
            const char *p = abs + n;
            while (*p == '/') p++;
            snprintf(rel, sizeof rel, "%s", p);
            if (s->db[i] && !afe_index_remove_subtree(s->db[i], rel)) {
                afe_index_free(s->db[i]);
                s->db[i] = NULL;
                s->roots[i].loaded = false;
                s->roots[i].incomplete = true;
                s->roots[i].meta.incomplete = true;
            }
            dirty_push(a, i, abs, true);
        }
    }
    s->need_rebuild = true;
    s->result_count = 0;
    s->selected = -1;
    request_query_refresh(s);
    return true;
}

bool afe_global_search_remove_exclude(afe_app *a, int index) {
    afe_global_search *s = &a->globalsearch;
    if (index < 0 || index >= s->exclude_count) return false;
    char next[AFE_INDEX_EXCLUDES_MAX][AFE_PATH_MAX];
    int n = 0;
    for (int i = 0; i < s->exclude_count; i++)
        if (i != index) snprintf(next[n++], AFE_PATH_MAX, "%s", s->excludes[i]);
    char ef[AFE_PATH_MAX];
    excludes_file(ef, sizeof ef);
    if (!write_lines(ef, next, n)) return false;
    for (int i = 0; i < n; i++) snprintf(s->excludes[i], AFE_PATH_MAX, "%s", next[i]);
    s->exclude_count = n;
    /* 关闭时也要记下重建，否则下次启用会沿用带旧排除边界的索引。 */
    s->need_rebuild = true;
    if (s->job) s->rebuild_requested = true;
    return true;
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
    bool matched = false;
    for (int i = 0; i < s->root_count; i++)
        if (path_under(path, s->roots[i].path)) matched = true;
    if (!matched) return;
    s->stat_events++;
    if (s->dirty_count >= AFE_INDEX_DIRTY_MAX) { afe_global_search_mark_lost(a); return; }
    char parent[AFE_PATH_MAX];
    /* 相交的根都要更新：只更新最长根会让外层根的数据库继续返回同一子树。 */
    for (int i = 0; i < s->root_count; i++) {
        const char *root = s->roots[i].path;
        if (!path_under(path, root)) continue;
        if (!s->roots[i].available || s->roots[i].identity_changed) continue;
        if (!strcmp(path, root)) snprintf(parent, sizeof parent, "%s", root);
        else if (!afe_path_parent(path, parent, sizeof parent)) continue;
        dirty_push(a, i, parent, false);
        if (is_dir_event && strcmp(path, root) != 0) dirty_push(a, i, path, true);
    }
    afe_native_wake();
}

void afe_global_search_mark_lost(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    s->stat_dropped++;
    pthread_mutex_lock(&s->save_lock);
    s->lost_gen++;
    pthread_mutex_unlock(&s->save_lock);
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
static char g_watch_pending_paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
static int g_watch_pending_count;

static bool watch_paths_equal(char a[][AFE_PATH_MAX], int an,
                              char b[][AFE_PATH_MAX], int bn) {
    if (an != bn) return false;
    for (int i = 0; i < an; i++)
        if (strcmp(a[i], b[i])) return false;
    return true;
}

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

static bool index_watch_update(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    int n = 0;
    char paths[AFE_INDEX_ROOTS_MAX][AFE_PATH_MAX];
    if (s->enabled) {
        for (int i = 0; i < s->root_count; i++)
            snprintf(paths[n++], sizeof paths[0], "%s", s->roots[i].path);
    }
    if (watch_paths_equal(paths, n, g_watch_paths, g_watch_count) &&
        (n == 0 || g_stream)) {
        g_watch_pending_count = 0;
        return true;
    }
    bool same_pending = watch_paths_equal(paths, n, g_watch_pending_paths,
                                          g_watch_pending_count);
    if (!same_pending) s->watch_retry_at = 0;
    /* 启动失败后别每帧重试；5 秒后和 watcher_failed 的唤醒对齐。 */
    if (same_pending && n > 0 && afe_now_ms() < s->watch_retry_at) return false;
    index_watch_stop();
    if (!n) {
        g_watch_pending_count = 0;
        s->watch_retry_at = 0;
        return true;
    }
    for (int i = 0; i < n; i++)
        snprintf(g_watch_pending_paths[i], sizeof g_watch_pending_paths[0], "%s", paths[i]);
    g_watch_pending_count = n;
    s->dbg_watch_attempts++;
    const char *test_fail = afe_test_index_env(AFE_INDEX_HOOK_WATCH_FAIL);
    if (test_fail && *test_fail && test_fail[0] != '0') {
        s->watch_retry_at = afe_now_ms() + 5000.0;
        return false;
    }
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
    if (!stream) {
        s->watch_retry_at = afe_now_ms() + 5000.0;
        return false;
    }
    FSEventStreamSetDispatchQueue(stream, dispatch_get_main_queue());
    if (!FSEventStreamStart(stream)) {
        FSEventStreamSetDispatchQueue(stream, NULL);
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        s->watch_retry_at = afe_now_ms() + 5000.0;
        return false;
    }
    g_stream = stream;
    s->watch_retry_at = 0;
    /* 只有 stream 真的启动成功才提交路径缓存；失败时下一 tick 还会重试。 */
    for (int i = 0; i < n; i++) snprintf(g_watch_paths[i], sizeof g_watch_paths[0], "%s", paths[i]);
    g_watch_count = n;
    g_watch_pending_count = 0;
    return true;
}

static void index_watch_release(void) {
    index_watch_stop();
    g_watch_pending_count = 0;
}
#else
static bool index_watch_update(afe_app *a) { (void)a; return true; }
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
    const char *hold = afe_test_index_env(AFE_INDEX_HOOK_HOLD_MS);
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
    /* 保存前把所有还没解决的“不完整”原因合并进这一份文件头：
     * 事件丢失、watcher 启动失败、以及尚未落盘的 pending 标记。 */
    if (valid && (s->lost_gen != r->lost_gen || s->watcher_failed || s->incomplete_pending))
        afe_index_set_incomplete(r->db, true);
    r->status = valid ? afe_index_save(r->db, r->file, append) : AFE_INDEX_ERR_CANCELLED;
    pthread_mutex_unlock(&s->save_lock);
    return valid;
}

static void mark_index_job_incomplete(afe_app *a, index_req *r, afe_job *j) {
    afe_global_search *s = &a->globalsearch;
    pthread_mutex_lock(&s->save_lock);
    bool valid = r->gen == s->gen && !__atomic_load_n(&j->cancel, __ATOMIC_RELAXED);
    if (valid) (void)afe_index_mark_file_incomplete(r->file, true);
    pthread_mutex_unlock(&s->save_lock);
}

/* 调用方必须持有 save_lock。把 all-roots 的 pending 不完整标记真正写回磁盘，
 * 这样活动任务还没收尾时退出、重启也不会把其它根的旧索引当成完整结果。 */
static bool flush_incomplete_pending_locked(afe_global_search *s) {
    if (!s->incomplete_pending) return true;
    bool ok = true;
    for (int i = 0; i < s->root_count; i++) {
        afe_index_root *root = &s->roots[i];
        root->incomplete = true;
        root->meta.incomplete = true;
        if (!root->file[0]) continue;
        afe_index_status st = afe_index_mark_file_incomplete(root->file, true);
        /* 缺失/损坏/版本不符的文件重启后本来就会重建；只有真正的写入失败值得下轮再试。 */
        if (st != AFE_INDEX_OK && st != AFE_INDEX_ERR_MISSING &&
            st != AFE_INDEX_ERR_CORRUPT && st != AFE_INDEX_ERR_VERSION)
            ok = false;
    }
    if (ok) s->incomplete_pending = false;
    return ok;
}

static void quarantine_index_job(afe_app *a, index_req *r, afe_job *j) {
    afe_global_search *s = &a->globalsearch;
    pthread_mutex_lock(&s->save_lock);
    bool valid = r->gen == s->gen && !__atomic_load_n(&j->cancel, __ATOMIC_RELAXED);
    if (valid) {
        char bad[AFE_PATH_MAX + 16];
        if ((size_t)snprintf(bad, sizeof bad, "%s.corrupt", r->file) < sizeof bad &&
            rename(r->file, bad) == 0)
            r->corrupt = true;
    }
    pthread_mutex_unlock(&s->save_lock);
}

static int apply_db_excludes(afe_index_db *db, const char *root,
                             char excludes[][AFE_PATH_MAX], int exclude_count);

static void index_work(afe_job *j) {
    index_req *r = j->user;
    r->job = j;
    double t0 = afe_now_ms();
    const char *excludes[AFE_INDEX_EXCLUDES_MAX];
    for (int i = 0; i < r->exclude_count; i++) excludes[i] = r->excludes[i];
    afe_index_opts opts = {
        .cancel = &j->cancel,
        .excludes = excludes,
        .exclude_count = r->exclude_count,
        .max_depth = AFE_INDEX_MAX_DEPTH,
        .max_entries = AFE_INDEX_DEFAULT_ENTRIES,
        .progress = index_progress_cb,
        .progress_user = r,
    };
    r->db = afe_index_new(r->root);
    if (!r->db) { r->status = AFE_INDEX_ERR_NOMEM; return; }
    /* 三种任务都先读已有快照。暂时性错误不能当成空库，否则重建时
     * 没有可供权限受限目录回退的名字，还会覆盖磁盘上的原件。 */
    r->status = afe_index_load(r->db, r->file, &r->meta);
    if (r->status == AFE_INDEX_ERR_CORRUPT || r->status == AFE_INDEX_ERR_VERSION)
        quarantine_index_job(r->a, r, j);
    else if (r->status != AFE_INDEX_OK && r->status != AFE_INDEX_ERR_MISSING) {
        r->snapshot_unreadable = true;
        r->ms = afe_now_ms() - t0;
        return;
    }
    if (r->kind == AFE_INDEX_JOB_LOAD) {
        if (r->status == AFE_INDEX_OK && r->meta.needs_rebuild) {
            /* 截断/条目数不符：立即把磁盘头也标不完整（重启后还会重建），
             * 内存里由 index_done 排一次整根重扫。 */
            mark_index_job_incomplete(r->a, r, j);
            r->meta.incomplete = true;
        } else if (r->status == AFE_INDEX_OK && r->meta.needs_rewrite) {
            /* 只有未提交的追加残留：整份重写丢掉尾部即可，不用重扫。 */
            if (apply_db_excludes(r->db, r->root, r->excludes, r->exclude_count) < 0) {
                r->status = AFE_INDEX_ERR_NOMEM;
            } else if (save_index_job(r->a, r, j, false)) {
                if (r->status != AFE_INDEX_OK) {
                    r->status = AFE_INDEX_OK;
                    r->meta.needs_rebuild = true;
                    r->meta.incomplete = true;
                    mark_index_job_incomplete(r->a, r, j);
                } else {
                    r->meta.needs_rewrite = false;
                }
            }
        }
    } else {
        bool need_build = r->kind == AFE_INDEX_JOB_BUILD ||
                          r->status != AFE_INDEX_OK || r->meta.needs_rebuild;
        if (need_build) {
            r->status = afe_index_build(r->db, &opts);
        } else {
            r->status = afe_index_refresh(r->db, (const char *const *)r->rels, r->subtrees,
                                          r->rel_count, &opts);
            if (r->status == AFE_INDEX_ERR_CORRUPT || r->status == AFE_INDEX_ERR_VERSION) {
                need_build = true;
                r->status = afe_index_build(r->db, &opts);
            }
        }
        if (r->status == AFE_INDEX_OK && __atomic_load_n(&j->cancel, __ATOMIC_RELAXED))
            r->status = AFE_INDEX_ERR_CANCELLED;
        if (r->status == AFE_INDEX_OK &&
            apply_db_excludes(r->db, r->root, r->excludes, r->exclude_count) < 0)
            r->status = AFE_INDEX_ERR_NOMEM;
        if (r->status == AFE_INDEX_OK) {
            bool append = r->kind == AFE_INDEX_JOB_INCREMENTAL && !need_build;
            afe_index_set_incomplete(r->db, afe_index_incomplete(r->db) || r->incomplete);
            const char *hold = afe_test_index_env(AFE_INDEX_HOOK_SAVE_HOLD_MS);
            if (hold && *hold) {
                __atomic_store_n(&r->a->globalsearch.test_save_ready, 1, __ATOMIC_RELEASE);
                long ms = atol(hold);
                if (ms > 0) usleep((useconds_t)(ms * 1000));
            }
            save_index_job(r->a, r, j, append);
            const char *post_hold = afe_test_index_env(AFE_INDEX_HOOK_POSTSAVE_HOLD_MS);
            if (post_hold && *post_hold && r->status == AFE_INDEX_OK) {
                __atomic_store_n(&r->a->globalsearch.test_save_done, 1, __ATOMIC_RELEASE);
                long ms = atol(post_hold);
                if (ms > 0) usleep((useconds_t)(ms * 1000));
            }
        }
    }
    if (r->db) {
        r->meta.present = true;
        snprintf(r->meta.root, sizeof r->meta.root, "%s", afe_index_db_root(r->db));
        r->meta.incomplete = afe_index_incomplete(r->db);
        r->meta.entries = afe_index_entry_count(r->db);
        r->meta.records = afe_index_record_count(r->db);
        r->meta.last_full_sec = afe_index_last_full_sec(r->db);
        r->meta.last_update_sec = afe_index_last_update_sec(r->db);
        if (r->kind != AFE_INDEX_JOB_LOAD) {
            r->meta.needs_rebuild = false;
            r->meta.needs_rewrite = false;
        }
        struct stat st;
        if (stat(r->file, &st) == 0) r->bytes = (uint64_t)st.st_size;
    }
    r->ms = afe_now_ms() - t0;
}

static bool start_root_job(afe_app *a, int kind, int root_index, bool manual);

static int apply_db_excludes(afe_index_db *db, const char *root,
                             char excludes[][AFE_PATH_MAX], int exclude_count) {
    if (!db || !root) return 0;
    uint64_t before = afe_index_entry_count(db);
    bool ok = true;
    for (int i = 0; i < exclude_count; i++) {
        const char *ex = excludes[i];
        if (path_under(root, ex)) {
            if (!afe_index_remove_subtree(db, "")) ok = false;
        } else if (path_under(ex, root)) {
            const char *rel = ex + strlen(root);
            while (*rel == '/') rel++;
            if (!afe_index_remove_subtree(db, rel)) ok = false;
        }
    }
    if (!ok) return -1;
    return afe_index_entry_count(db) != before ? 1 : 0;
}

/* 返回 -1 表示排除裁剪失败，调用方必须丢弃内存索引，避免已排除路径继续可搜。 */
static int apply_root_excludes(afe_global_search *s, int index) {
    if (index < 0 || index >= s->root_count || !s->db[index]) return 0;
    return apply_db_excludes(s->db[index], s->roots[index].path,
                             s->excludes, s->exclude_count);
}

static void request_query_refresh(afe_global_search *s) {
    if (s->open && s->query[0]) {
        s->query_pending = true;
        s->query_due = 0;
    }
}

static void free_index_req(index_req *r) {
    if (!r) return;
    for (int i = 0; i < r->rel_count; i++) free(r->rels[i]);
    free(r->rels);
    free(r->subtrees);
    afe_index_free(r->db);
    free(r);
}

/* 自动维护、接续任务和唤醒共用同一套根筛选规则。 */
static bool auto_build_due(const afe_global_search *s, int i, double now) {
    const afe_index_root *root = &s->roots[i];
    if (root->identity_changed) return false;
    if (root->read_retry_ms) return now >= root->read_retry_ms;
    return s->need_rebuild ||
           root->meta.last_full_sec < now_sec() - (int64_t)s->stale_days * 86400;
}

static void index_done(afe_job *j) {
    index_req *r = j->user;
    afe_app *a = r->a;
    afe_global_search *s = &a->globalsearch;
    s->dbg_done++;
    bool owns = s->job == j && r->gen == s->gen;
    if (s->job == j) s->job = NULL;
    if (!owns) {
        /* 关闭、清理、移除根之后可能还有旧任务回来；它只能释放自己，不能改新任务的状态。 */
        free_index_req(r);
        return;
    }
    bool cancelled = afe_job_cancelled(j) || r->cancelled;
    if (cancelled) {
        s->dbg_cancelled++;
        bool lost_during = s->lost_gen != r->lost_gen;
        bool load_truncated = r->kind == AFE_INDEX_JOB_LOAD && r->meta.needs_rebuild;
        if (lost_during || load_truncated) {
            s->need_rebuild = true;
            s->incomplete_pending = true;
            int idx = r->root_index;
            if (idx >= 0 && idx < s->root_count &&
                !strcmp(s->roots[idx].path, r->root)) {
                s->roots[idx].incomplete = true;
                s->roots[idx].meta.incomplete = true;
            }
            /* 任务在保存后、完成回调前被取消：保存可能已经把磁盘头写成完整。
             * 按当前代际立刻补回不完整标记，重启后仍会触发重建。 */
            pthread_mutex_lock(&s->save_lock);
            if (r->gen == s->gen)
                (void)afe_index_mark_file_incomplete(r->file, true);
            pthread_mutex_unlock(&s->save_lock);
        }
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->job_manual = false;
        s->manual = false;
        free_index_req(r);
        return;
    }
    bool this_manual = s->job_manual;
    int idx = r->root_index;
    bool current = idx >= 0 && idx < s->root_count &&
                   !strcmp(s->roots[idx].path, r->root);
    if (current) {
        afe_index_root *root = &s->roots[idx];
        if (r->status == AFE_INDEX_OK && r->kind != AFE_INDEX_JOB_LOAD)
            root->read_retry_ms = 0;
        if (r->snapshot_unreadable) {
            /* 既有快照保留到读取恢复。局部读错误不传播到其他根的磁盘头。 */
            if (r->kind == AFE_INDEX_JOB_LOAD) {
                root->loaded = true;
                s->stat_load_ms += (uint64_t)r->ms;
            }
            root->incomplete = true;
            root->meta.incomplete = true;
            root->read_retry_ms = afe_now_ms() + 60000.0;
        } else if (r->kind == AFE_INDEX_JOB_LOAD) {
            if (r->status == AFE_INDEX_OK) {
                bool lost_during = s->lost_gen != r->lost_gen ||
                                   s->lost_gen != s->load_lost_gen;
                bool truncated = r->meta.needs_rebuild;
                afe_index_free(s->db[idx]);
                s->db[idx] = r->db;
                r->db = NULL;
                root->loaded = true;
                root->meta = r->meta;
                int pruned = apply_root_excludes(s, idx);
                if (pruned < 0) {
                    afe_index_free(s->db[idx]);
                    s->db[idx] = NULL;
                    root->loaded = false;
                    root->incomplete = true;
                    root->meta.incomplete = true;
                    s->need_rebuild = true;
                    s->incomplete_pending = true;
                } else {
                    root->incomplete = r->meta.incomplete || lost_during || s->watcher_failed ||
                                       truncated;
                    root->meta.incomplete = root->incomplete;
                    root->meta.needs_rebuild = false;
                    root->meta.needs_rewrite = false;
                    root->meta.entries = afe_index_entry_count(s->db[idx]);
                    root->bytes = r->bytes;
                    root->available = true;
                    bool changed = false;
                    root->available = afe_index_root_available(s->db[idx], &changed);
                    root->identity_changed = changed;
                    if (changed) {
                        /* 换挂载点/重建目录后不能静默把另一个卷当成原来授权的根；等用户显式重建。 */
                        root->available = false;
                        root->incomplete = true;
                        drop_dirty_root_upto(s, idx, s->dirty_gen);
                    }
                    if (pruned) {
                        s->need_rebuild = true;
                        s->incomplete_pending = true;
                    }
                    if (lost_during) {
                        s->need_rebuild = true;
                        s->incomplete_pending = true;
                    }
                    if (truncated) {
                        s->need_rebuild = true;
                        s->incomplete_pending = true;
                    }
                    request_query_refresh(s);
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
                bool lost_during = s->lost_gen != r->lost_gen ||
                                   (r->kind == AFE_INDEX_JOB_BUILD &&
                                    s->lost_gen != s->build_lost_gen);
                afe_index_free(s->db[idx]);
                s->db[idx] = r->db;
                r->db = NULL;
                root->loaded = true;
                root->meta = r->meta;
                int pruned = apply_root_excludes(s, idx);
                if (pruned < 0) {
                    afe_index_free(s->db[idx]);
                    s->db[idx] = NULL;
                    root->loaded = false;
                    root->incomplete = true;
                    root->meta.incomplete = true;
                    s->need_rebuild = true;
                    s->incomplete_pending = true;
                    if (r->kind == AFE_INDEX_JOB_BUILD) s->build_failed = true;
                } else {
                    root->meta.needs_rebuild = false;
                    root->meta.needs_rewrite = false;
                    root->meta.entries = afe_index_entry_count(s->db[idx]);
                    root->incomplete = r->meta.incomplete || lost_during || s->watcher_failed;
                    root->meta.incomplete = root->incomplete;
                    root->meta.corrupt = false;
                    if (r->kind == AFE_INDEX_JOB_BUILD && r->meta.incomplete) {
                        /* 重建本身不完整（权限拒绝/预算截断等）：保留旧 last_full_sec 并退避重试。 */
                        s->build_failed = true;
                    }
                    bool changed = false;
                    root->available = afe_index_root_available(s->db[idx], &changed);
                    root->identity_changed = changed;
                    if (changed) {
                        root->available = false;
                        root->incomplete = true;
                        drop_dirty_root_upto(s, idx, s->dirty_gen);
                    }
                    if (lost_during) {
                        s->need_rebuild = true;
                        s->incomplete_pending = true;
                    }
                    if (pruned) {
                        root->incomplete = true;
                        root->meta.incomplete = true;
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
                    request_query_refresh(s);
                }
            } else if (r->status == AFE_INDEX_ERR_DENIED) {
                root->incomplete = true;
                root->meta.incomplete = true;
                s->need_rebuild = true;
                s->incomplete_pending = true;
                if (r->kind == AFE_INDEX_JOB_BUILD) s->build_failed = true;
            } else if (r->status != AFE_INDEX_ERR_CANCELLED) {
                root->incomplete = true;
                s->need_rebuild = true;
                s->incomplete_pending = true;
                if (r->kind == AFE_INDEX_JOB_BUILD) s->build_failed = true;
            }
        }
    }
    if (r->kind == AFE_INDEX_JOB_BUILD || r->kind == AFE_INDEX_JOB_LOAD) {
        int next = r->root_index + 1;
        while (next < s->root_count &&
               ((r->kind == AFE_INDEX_JOB_LOAD && s->roots[next].loaded) ||
                (r->kind == AFE_INDEX_JOB_BUILD && !this_manual &&
                 !auto_build_due(s, next, afe_now_ms()))))
            next++;
        if (next < s->root_count) {
            s->job_kind = r->kind;
            if (!start_root_job(a, r->kind, next, this_manual)) s->job_kind = AFE_INDEX_JOB_NONE;
        } else {
            s->job_kind = AFE_INDEX_JOB_NONE;
            s->job_manual = false;
            if (r->kind == AFE_INDEX_JOB_BUILD) {
                if (s->lost_gen == s->build_lost_gen && !s->build_failed &&
                    !s->rebuild_requested && !s->watcher_failed &&
                    !s->incomplete_pending)
                    s->need_rebuild = false;
                else
                    s->need_rebuild = true;
                bool failed = s->build_failed;
                if (failed) s->auto_hold_ms = afe_now_ms() + 60000.0;
                s->build_failed = false;
                s->rebuild_requested = false;
                if (s->dirty_count > 0) s->manual = false;   /* 建完再接着增量 */
                if (!failed) s->auto_hold_ms = 0;
            }
            if (r->kind == AFE_INDEX_JOB_LOAD && s->query_pending) s->query_due = 0;
        }
    } else {
        s->job_kind = AFE_INDEX_JOB_NONE;
        s->job_manual = false;
    }
    /* watcher 失败或仍有 pending 原因：保存出来的头即使这次是完整扫描，
     * 也要在内存里恢复重建请求并重新写盘，不能靠 BUILD 完成把它们清掉。 */
    if (s->watcher_failed || s->incomplete_pending) {
        s->need_rebuild = true;
        s->incomplete_pending = true;
        for (int i = 0; i < s->root_count; i++) {
            s->roots[i].incomplete = true;
            s->roots[i].meta.incomplete = true;
        }
    }
    free_index_req(r);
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
    __atomic_store_n(&s->test_save_done, 0, __ATOMIC_RELEASE);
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
    int first = 0;
    if (!s->manual)
        while (first < s->root_count && !auto_build_due(s, first, afe_now_ms())) first++;
    if (first >= s->root_count) return;
    s->auto_hold_ms = 0;
    s->build_lost_gen = s->lost_gen;
    s->build_failed = false;
    s->rebuild_requested = false;
    start_root_job(a, AFE_INDEX_JOB_BUILD, first, s->manual);
}

static void start_load_all(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job || !s->root_count) return;
    int first = 0;
    while (first < s->root_count && s->roots[first].loaded) first++;
    if (first >= s->root_count) return;
    s->load_lost_gen = s->lost_gen;
    start_root_job(a, AFE_INDEX_JOB_LOAD, first, false);
}

static void start_incremental(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job || !s->dirty_count) return;
    int root = -1;
    for (int i = 0; i < s->dirty_count; i++) {
        int candidate = s->dirty[i].root;
        if (candidate < 0 || candidate >= s->root_count) continue;
        if (!s->manual && (s->roots[candidate].identity_changed ||
                           s->roots[candidate].read_retry_ms)) continue;
        root = candidate;
        break;
    }
    if (root < 0) return;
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
            afe_index_result *r = &s->results[s->result_count];
            if (!afe_path_join_checked(r->path, sizeof r->path, p->dir.path, name)) continue;
            r->name_off = (uint16_t)(strlen(r->path) - strlen(name));
            r->match = 0;
            s->result_count++;
            r->is_dir = p->dir.items[i].is_dir;
        }
    } else {
        afe_index_result *tmp = calloc(AFE_INDEX_RESULTS_MAX, sizeof *tmp);
        if (!tmp) return;
        for (int i = 0; i < s->root_count; i++) {
            afe_index_db *db = s->db[i];
            if (!db) continue;
            bool changed = false;
            bool was_available = s->roots[i].available;
            if (!afe_index_root_available(db, &changed)) {
                s->roots[i].available = false;
                s->roots[i].identity_changed = changed;
                if (changed) {
                    s->roots[i].incomplete = true;
                    drop_dirty_root_upto(s, i, s->dirty_gen);
                }
                continue;
            }
            s->roots[i].available = true;
            if (!was_available) {
                s->roots[i].incomplete = true;
                s->need_rebuild = true;
            }
            int n = afe_index_search(db, s->query, tmp, AFE_INDEX_RESULTS_MAX);
            s->result_count = afe_index_merge_results(s->results, s->result_count, tmp, n);
        }
        free(tmp);
    }
    s->dbg_queries++;
    s->dbg_results = s->result_count;
    s->stat_query_ms = (uint64_t)(afe_now_ms() - t0);
}

void afe_global_search_set_query(afe_app *a, const char *q) {
    afe_global_search *s = &a->globalsearch;
    if (!q) q = "";
    if (q != s->query) snprintf(s->query, sizeof s->query, "%s", q);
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
    if (s->enabled) {
        for (int i = 0; i < s->root_count; i++) {
            if (!s->roots[i].available) {
                struct stat st;
                s->roots[i].available = stat(s->roots[i].path, &st) == 0 && S_ISDIR(st.st_mode);
            }
        }
        if (s->root_count > 0 && !all_loaded(s)) start_load_all(a);
    }
    if (s->query[0]) afe_global_search_run(a);
}

void afe_global_search_close(afe_app *a) { a->globalsearch.open = false; }

void afe_global_search_rebuild(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (!s->enabled || !s->root_count) return;
    s->need_rebuild = true;
    s->manual = true;
    if (s->job) { s->rebuild_requested = true; return; }
    start_build_all(a);
    s->manual = false;
}

void afe_global_search_cancel(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    if (s->job) afe_job_cancel(s->job);
    s->manual = false;
    /* 用户按下取消：别在同一 idle 周期里立刻又自动重建；一分钟后再按门限重试。 */
    s->auto_hold_ms = afe_now_ms() + 60000.0;
}

bool afe_global_search_clear(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    bool unlink_ok = true;
    pthread_mutex_lock(&s->save_lock);
    if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; s->job_kind = AFE_INDEX_JOB_NONE; }
    for (int i = 0; i < s->root_count; i++) {
        if (!remove_root_index_files(s->roots[i].path, s->roots[i].file)) unlink_ok = false;
    }
    pthread_mutex_unlock(&s->save_lock);
    for (int i = 0; i < s->root_count; i++) {
        afe_index_free(s->db[i]);
        s->db[i] = NULL;
        memset(&s->roots[i].meta, 0, sizeof s->roots[i].meta);
        s->roots[i].loaded = false;
        s->roots[i].incomplete = false;
        s->roots[i].bytes = 0;
        s->roots[i].read_retry_ms = 0;
    }
    s->dirty_count = 0;
    s->dirty_lost = false;
    s->need_rebuild = false;
    s->build_failed = false;
    s->rebuild_requested = false;
    s->incomplete_pending = false;
    s->result_count = 0;
    s->selected = -1;
    s->auto_hold_ms = afe_now_ms() + 3600000.0;
    return unlink_ok;
}

void afe_global_search_open_result(afe_app *a, int index) {
    afe_global_search *s = &a->globalsearch;
    if (index < 0 || index >= s->result_count) return;
    afe_index_result *r = &s->results[index];
    if (r->is_dir) {
        afe_tab_open(a, r->path, NULL);
    } else {
        char dir[AFE_PATH_MAX];
        if (afe_path_parent(r->path, dir, sizeof dir)) afe_tab_open(a, dir, afe_index_result_name(r));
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

static bool dirty_on_healthy_root(const afe_global_search *s) {
    for (int i = 0; i < s->dirty_count; i++) {
        int r = s->dirty[i].root;
        if (r < 0 || r >= s->root_count) continue;
        if (!s->roots[r].identity_changed && !s->roots[r].read_retry_ms) return true;
    }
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
    bool watching = index_watch_update(a);
    if (s->enabled && s->root_count && !watching) {
        if (!s->watcher_failed) {
            s->need_rebuild = true;
            s->incomplete_pending = true;
            for (int i = 0; i < s->root_count; i++) {
                s->roots[i].incomplete = true;
                s->roots[i].meta.incomplete = true;
            }
        }
        s->watcher_failed = true;
    } else if (watching) {
        s->watcher_failed = false;
    }
    /* 丢事件/截断标记要先落盘，别让活动任务或退出流程把它们留在内存里。 */
    if (s->incomplete_pending) {
        pthread_mutex_lock(&s->save_lock);
        (void)flush_incomplete_pending_locked(s);
        pthread_mutex_unlock(&s->save_lock);
    }
    /* 当前目录搜索只读已打开的目录快照，不依赖索引是否启用或授权。 */
    if (s->query_pending && afe_now_ms() >= s->query_due) {
        if (s->scope == AFE_SEARCH_SCOPE_CURRENT) {
            afe_global_search_run(a);
        } else if (s->enabled && s->root_count) {
            if (!all_loaded(s)) start_load_all(a);
            else afe_global_search_run(a);
        } else {
            s->result_count = 0;
            s->selected = -1;
            s->query_pending = false;
        }
    }
    if (!s->enabled) {
        if (s->job) afe_job_cancel(s->job);
        report_diag(s);
        return;
    }
    if (!s->root_count) {
        report_diag(s);
        return;
    }
    bool power = index_power();
    int64_t idle = index_idle_ms(a);
    bool ready = power && idle >= (int64_t)s->idle_sec * 1000;
    if (s->job) {
        if (!s->job_manual && s->job_kind != AFE_INDEX_JOB_LOAD && !ready) {
            s->need_rebuild = true;
            afe_job_cancel(s->job);
            s->manual = false;       /* 资源条件消失：条件恢复后立即继续，不加用户取消的退避 */
        }
        cui_request_wakeup(ui, 0.1f);
        report_diag(s);
        return;
    }
    if (s->dirty_count > 0 && !ready && !s->manual && !s->job) {
        if (!power) s->dbg_power_blocked++;
        else s->dbg_idle_blocked++;
    }
    double now = afe_now_ms();
    bool hold = now < s->auto_hold_ms;
    bool build_due = false;
    for (int i = 0; i < s->root_count; i++) {
        const afe_index_root *root = &s->roots[i];
        if (root->identity_changed) continue;
        if (s->auto_rebuild && root->read_retry_ms > now)
            cui_request_wakeup(ui, (float)((root->read_retry_ms - now) / 1000.0));
        if (auto_build_due(s, i, now)) build_due = true;
    }
    bool dirty_healthy = dirty_on_healthy_root(s);
    /* watcher 没起来时不自动重建，等 watcher 重试成功或用户手动重建。 */
    bool auto_ok = s->auto_rebuild && ready && !hold && !s->watcher_failed;
    if (s->manual) {
        if (s->need_rebuild) {
            start_build_all(a);
        } else if (s->dirty_count > 0) {
            start_incremental(a);
        } else if (s->auto_rebuild && index_stale(a)) {
            start_build_all(a);
        }
        s->manual = false;
    } else if (auto_ok) {
        if (s->need_rebuild && build_due) {
            start_build_all(a);
        } else if (dirty_healthy) {
            start_incremental(a);
        } else if (build_due) {
            start_build_all(a);
        }
    }
    if (s->job) {
        cui_request_wakeup(ui, 0.1f);
        return;
    }
    bool maintenance_pending = build_due || dirty_healthy;
    if (s->auto_rebuild && maintenance_pending) {
        if (hold) {
            double wait = (s->auto_hold_ms - afe_now_ms()) / 1000.0;
            if (wait < 0.25) wait = 0.25;
            if (wait > 3600.0) wait = 3600.0;
            cui_request_wakeup(ui, (float)wait);
        } else if (!ready) {
            double wait = 30.0;       /* 电池：有界轮询，等到接电 */
            if (power) {
                int64_t remain = (int64_t)s->idle_sec * 1000 - idle;
                wait = remain > 0 ? (double)remain / 1000.0 + 0.05 : 1.0;
                if (wait < 0.25) wait = 0.25;
                if (wait > 3600.0) wait = 3600.0;
            }
            cui_request_wakeup(ui, (float)wait);
        }
    }
    /* 启用且授权后才有的周期检查：约到最早过期、退避结束或空闲门限到期的时刻，
     * 空闲时也有界唤醒，不会因为此刻还不 ready/仍在退避就永远不检查。 */
    if (s->auto_rebuild && !maintenance_pending) {
        int64_t earliest = 0;
        for (int i = 0; i < s->root_count; i++) {
            if (s->roots[i].identity_changed || s->roots[i].read_retry_ms) continue;
            int64_t due = s->roots[i].meta.last_full_sec + (int64_t)s->stale_days * 86400;
            if (!earliest || due < earliest) earliest = due;
        }
        if (earliest) {
            double wait_ms = (double)(earliest - now_sec()) * 1000.0;
            if (wait_ms < 1000.0) wait_ms = 1000.0;
            if (wait_ms > 3600000.0) wait_ms = 3600000.0;
            if (hold) {
                double hold_ms = s->auto_hold_ms - afe_now_ms();
                if (hold_ms < 250.0) hold_ms = 250.0;
                if (hold_ms < wait_ms) wait_ms = hold_ms;
            } else if (!ready) {
                double idle_ms = power
                    ? (double)s->idle_sec * 1000.0 - (double)idle + 50.0 : 30000.0;
                if (idle_ms < 250.0) idle_ms = 250.0;
                if (idle_ms < wait_ms) wait_ms = idle_ms;
            }
            cui_request_wakeup(ui, (float)(wait_ms / 1000.0));
        }
    }
    if (s->watcher_failed && s->auto_rebuild) cui_request_wakeup(ui, 5.0f);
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
        if (s->enabled) {
            if (root_is_symlink(roots[i])) {
                /* 启动时保存的根已经变成链接：保留原路径，不跟到链接目标去索引。 */
                afe_path_normalize(roots[i], r->path, sizeof r->path);
                root_index_file(r->path, r->file, sizeof r->file);
                (void)afe_index_read_meta(r->file, &r->meta);
                r->available = false;
                r->identity_changed = true;
                r->incomplete = true;
                continue;
            }
            normalize_root(roots[i], r->path, sizeof r->path);
            root_index_file(r->path, r->file, sizeof r->file);
            struct stat st;
            r->available = stat(r->path, &st) == 0 && S_ISDIR(st.st_mode);
            (void)afe_index_read_meta(r->file, &r->meta);
            r->incomplete = r->meta.incomplete;
            if (r->available && r->meta.root_dev &&
                (r->meta.root_dev != (uint64_t)st.st_dev ||
                 (r->meta.root_ino && r->meta.root_ino != (uint64_t)st.st_ino))) {
                r->identity_changed = true;
                r->incomplete = true;
            }
        } else {
            /* 默认关闭：只保留配置里的路径，不 realpath、不 stat、不碰索引目录。
             * 索引文件名也只按文本路径算；显式清理/移除时 remove_root_index_files
             * 会再算一次 realpath 路径，两种位置都删。 */
            afe_path_normalize(roots[i], r->path, sizeof r->path);
            root_index_file_plain(r->path, r->file, sizeof r->file);
            r->available = true;
        }
    }
    for (int i = 0; i < s->exclude_count; i++) {
        if (s->enabled) normalize_root(excludes[i], s->excludes[i], sizeof s->excludes[i]);
        else afe_path_normalize(excludes[i], s->excludes[i], sizeof s->excludes[i]);
    }
    if (s->enabled) {
        for (int i = 0; i < s->root_count; i++) {
            if (s->roots[i].meta.incomplete) s->dbg_init_incomplete++;
            if (s->roots[i].meta.last_full_sec == 0 ||
                s->roots[i].meta.corrupt || s->roots[i].meta.version_mismatch ||
                (s->roots[i].incomplete && !s->roots[i].identity_changed))
                s->need_rebuild = true;
        }
    }
}

void afe_global_search_release(afe_app *a) {
    afe_global_search *s = &a->globalsearch;
    pthread_mutex_lock(&s->save_lock);
    /* 退出时还有没做完的增量/重建：把磁盘头标成不完整，重启后重扫，
     * 不让完整头配着尚未处理的目录事件继续返回陈旧结果。 */
    if (s->enabled && s->root_count && s->need_rebuild) s->incomplete_pending = true;
    if (s->enabled && !s->incomplete_pending) {
        bool pending[AFE_INDEX_ROOTS_MAX] = {0};
        for (int i = 0; i < s->dirty_count; i++) {
            int idx = s->dirty[i].root;
            if (idx >= 0 && idx < s->root_count) pending[idx] = true;
        }
        for (int i = 0; i < s->root_count; i++)
            if (pending[i] || s->roots[i].read_retry_ms)
                (void)afe_index_mark_file_incomplete(s->roots[i].file, true);
    }
    (void)flush_incomplete_pending_locked(s);
    if (s->job) { afe_job_cancel(s->job); s->gen++; s->job = NULL; }
    pthread_mutex_unlock(&s->save_lock);
    index_watch_release();
    for (int i = 0; i < s->root_count; i++) afe_index_free(s->db[i]);
    memset(s->db, 0, sizeof s->db);
}
