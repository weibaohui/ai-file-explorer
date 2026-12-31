/*
 * usage_scan.c —— 占用索引的扫描：全量遍历与局部刷新（子树重扫 + 增量合并）
 *
 * 多个 worker 在 usage 任务里并行遍历目录树，每个目录写一条记录（先作废旧的再进）。
 * 窗口/电源/空闲门限按处理过的条目数节流检查，取消后暂停点让任务尽快收手。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../test_hooks.h"
#include "../monotonic.h"
#include "../nav.h"
#include "../platform/native.h"
#include "../platform/idle.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define USAGE_MAX_DEPTH        128
#define USAGE_BATCH            512
#define USAGE_WORKERS          2   /* 连同调用线程最多两个 worker：实测 CPU/帧耗时不退化 */
#define USAGE_QUEUE_CAP        64
#define USAGE_FLUSH_RECORDS    256
#define USAGE_FLUSH_MS         2000.0

/* 硬链接去重（只收 st_nlink > 1 的文件）和扫描任务只在工作线程里用 */
typedef struct {
    uint64_t dev, ino;
} usage_ino;

typedef struct {
    usage_ino *key;
    size_t cap, count;
    bool capped;
} usage_ino_set;

typedef struct usage_task {
    struct usage_task *parent;
    size_t path_len;
    int64_t mtime;
    uint64_t bytes, disk;
    uint32_t files, dirs;
    int pending;
    int level;
    bool entries_done;
    bool incomplete;
    bool aborted;
    char path[];
} usage_task;

typedef struct {
    usage_req *r;
    afe_job *j;
    afe_usage_db *db;
    char path[AFE_PATH_MAX];
    afe_pool *pool;
    pthread_mutex_t lock;
    volatile int stop;
    volatile int limits_entries;
    volatile int window_busy;
    FILE *out;
    int written;
    uint64_t pend_bytes;
    int pend_items;
    double last_flush;
    bool diag;
    uint64_t diag_bytes;
    double diag_write_ms;
    usage_ino_set inos;
} usage_scan;

/* ------------------------------------------------------------------ */
/* 硬链接去重（只收 st_nlink > 1 的文件）                               */
/* ------------------------------------------------------------------ */

static uint64_t ino_hash(uint64_t dev, uint64_t ino) {
    uint64_t h = dev * 1099511628211ull ^ ino;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    return h;
}

static bool ino_seen(usage_ino_set *s, uint64_t dev, uint64_t ino) {
    if (s->capped) return false;
    if (!s->cap) {
        s->cap = 1u << 16;
        s->key = calloc(s->cap, sizeof *s->key);
        if (!s->key) { s->capped = true; return false; }
    }
    if ((s->count + 1) * 10 >= s->cap * 7) {
        if (s->cap >= (1u << 20)) { s->capped = true; return false; }
        size_t cap = s->cap * 2;
        usage_ino *n = calloc(cap, sizeof *n);
        if (!n) { s->capped = true; return false; }
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->key[i].dev && !s->key[i].ino) continue;
            size_t at = (size_t)ino_hash(s->key[i].dev, s->key[i].ino) & (cap - 1);
            while (n[at].dev || n[at].ino) at = (at + 1) & (cap - 1);
            n[at] = s->key[i];
        }
        free(s->key);
        s->key = n;
        s->cap = cap;
    }
    size_t at = (size_t)ino_hash(dev, ino) & (s->cap - 1);
    for (size_t n = 0; n < s->cap; n++) {
        usage_ino *k = &s->key[at];
        if (!k->dev && !k->ino) { k->dev = dev; k->ino = ino; s->count++; return false; }
        if (k->dev == dev && k->ino == ino) return true;
        at = (at + 1) & (s->cap - 1);
    }
    return false;
}

static void ino_free(usage_ino_set *s) { free(s->key); memset(s, 0, sizeof *s); }

/* ------------------------------------------------------------------ */
/* 扫描                                                                */
/* ------------------------------------------------------------------ */

static bool scan_is_stopped(const usage_scan *c) {
    return __atomic_load_n(&c->stop, __ATOMIC_RELAXED) != 0;
}

static void scan_stop_locked(usage_scan *c) {
    __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
}

static void scan_write_locked(usage_scan *c, const char *path, int64_t mtime, uint64_t bytes,
                              uint64_t disk, uint32_t files, uint32_t dirs, uint8_t flags) {
    usage_req *r = c->r;
    if (usage_db_live_count(c->db) >= USAGE_MAX_DIRS || usage_db_bytes(c->db) >= USAGE_MAX_BYTES) {
        r->too_big = true;
        scan_stop_locked(c);
        return;
    }
    if (!usage_db_set(c->db, path, mtime, bytes, disk, files, dirs, flags)) r->failed = true;
    if (strchr(path, '\t') || strchr(path, '\n')) { r->unreadable++; return; }
    if (!c->out) return;
    double w0 = c->diag ? usage_now_ms() : 0;
    int wrote = fprintf(c->out, "D\t%s\t%lld\t%llu\t%llu\t%u\t%u\t%c\n", path, (long long)mtime,
                        (unsigned long long)bytes, (unsigned long long)disk, files, dirs, flags);
    if (c->diag) {
        if (wrote > 0) c->diag_bytes += (uint64_t)wrote;
        c->diag_write_ms += usage_now_ms() - w0;
    }
    c->written++;
    if (ferror(c->out) || ftell(c->out) > (long)USAGE_MAX_BYTES) {
        r->too_big = true;
        scan_stop_locked(c);
    }
}

static void scan_invalidate_locked(usage_scan *c, const char *path) {
    usage_req *r = c->r;
    if (!c->db || !usage_db_find(c->db, path)) return;
    usage_db_kill(c->db, path);
    if (!c->out) return;
    double w0 = c->diag ? usage_now_ms() : 0;
    int wrote = fprintf(c->out, "I\t%s\n", path);
    if (c->diag) {
        if (wrote > 0) c->diag_bytes += (uint64_t)wrote;
        c->diag_write_ms += usage_now_ms() - w0;
    }
    if (ferror(c->out)) {
        r->failed = true;
        scan_stop_locked(c);
        return;
    }
    double f0 = c->diag ? usage_now_ms() : 0;
    fflush(c->out);                         /* 作废先落盘：崩了以后父目录一定要再进 */
    if (c->diag) c->diag_write_ms += usage_now_ms() - f0;
    if (ferror(c->out)) { r->failed = true; scan_stop_locked(c); }
}

static void scan_flush_locked(usage_scan *c, bool force) {
    if (!c->out) return;
    double t = usage_now_ms();
    if (force || c->written >= USAGE_FLUSH_RECORDS || t - c->last_flush >= USAGE_FLUSH_MS) {
        double w0 = c->diag ? usage_now_ms() : 0;
        fflush(c->out);
        if (c->diag) c->diag_write_ms += usage_now_ms() - w0;
        c->written = 0;
        c->last_flush = t;
    }
}

static void scan_flush(usage_scan *c, bool force) {
    pthread_mutex_lock(&c->lock);
    scan_flush_locked(c, force);
    pthread_mutex_unlock(&c->lock);
}

static void scan_report(usage_scan *c, uint64_t *bytes, int *items) {
    if (*items) {
        afe_job_add(c->j, *bytes, *items);
        *bytes = 0;
        *items = 0;
        afe_usage *u = &c->r->a->usage;
        if (__atomic_load_n(&u->dbg_hold_progress, __ATOMIC_RELAXED)) {
            int held = 0;
            if (__atomic_compare_exchange_n(&u->dbg_held, &held, 1, false,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                /* 自测：停在检查点上等驱动发出取消；有上限，驱动异常时不把进程挂住。 */
                for (int i = 0; i < 2000 && !afe_job_cancelled(c->j); i++) usleep(1000);
            }
        }
    }
}

static void scan_set_why(usage_scan *c, const char *why) {
    usage_req *r = c->r;
    pthread_mutex_lock(&c->lock);
    if (!r->why[0]) snprintf(r->why, sizeof r->why, "%s", why);
    pthread_mutex_unlock(&c->lock);
}

static bool scan_limits_ok(usage_scan *c) {
    if (!afe_job_pause_point(c->j)) { scan_set_why(c, "cancelled"); return false; }
    return true;
}

static bool scan_claim_window_check(usage_scan *c) {
    int cur = __atomic_load_n(&c->limits_entries, __ATOMIC_RELAXED);
    while (cur >= USAGE_BATCH) {
        if (__atomic_compare_exchange_n(&c->limits_entries, &cur, cur - USAGE_BATCH, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

/* 窗口/电源/空闲门限：查系统状态比看取消标志贵，按处理过的条目数节流。 */
static bool scan_window_ok(usage_scan *c) {
    usage_req *r = c->r;
    if (r->manual) return true;
    if (__atomic_exchange_n(&c->window_busy, 1, __ATOMIC_ACQUIRE)) return true;
    bool ok = true;
    int minute = 0;
    usage_local_now(&minute, NULL);
    if (!usage_inside_window(r->start_min, r->end_min, minute)) {
        scan_set_why(c, "window");
        ok = false;
    } else if (!usage_power_ok()) {
        scan_set_why(c, "battery");
        ok = false;
    } else if (r->idle_sec > 0) {
        int64_t idle = usage_idle_ms(r->a);
        if (idle < (int64_t)r->idle_sec * 1000) {
            scan_set_why(c, "user");
            ok = false;
        }
    }
    __atomic_store_n(&c->window_busy, 0, __ATOMIC_RELEASE);
    return ok;
}

static bool scan_limits_full(usage_scan *c) {
    return scan_limits_ok(c) && scan_window_ok(c);
}

static void scan_prepare(usage_scan *c) {
    usage_req *r = c->r;
    errno = 0;
    if (!scan_limits_full(c)) r->stopped = true;
}

static usage_task *usage_task_new(usage_task *parent, const char *path, size_t len,
                                  int64_t mtime, int level) {
    usage_task *t = calloc(1, sizeof *t + len + 1);
    if (!t) return NULL;
    memcpy(t->path, path, len);
    t->path[len] = 0;
    t->path_len = len;
    t->mtime = mtime;
    t->parent = parent;
    t->level = level;
    return t;
}

/* 子目录扫完（或中止）以后写自己的记录、把总量加到父目录，父目录的子项也齐了就继续往上收。
 * 调用方持有 c->lock。 */
static void usage_task_complete_locked(usage_scan *c, usage_task *t) {
    usage_task *p = t->parent;
    if (!t->aborted && !scan_is_stopped(c)) {
        uint8_t flags = t->incomplete ? REC_PARTIAL : REC_COMPLETE;
        scan_write_locked(c, t->path, t->mtime, t->bytes, t->disk, t->files, t->dirs, flags);
    }
    if (p) {
        if (!t->aborted) {
            p->bytes += t->bytes;
            p->disk += t->disk;
            p->files += t->files;
            p->dirs += t->dirs;
        }
        if (t->incomplete || t->aborted) p->incomplete = true;
        p->pending--;
    }
    free(t);
    if (p && p->entries_done && p->pending == 0) usage_task_complete_locked(c, p);
}

static void usage_task_abort(usage_scan *c, usage_task *t) {
    pthread_mutex_lock(&c->lock);
    t->aborted = true;
    t->entries_done = true;
    if (t->pending == 0) usage_task_complete_locked(c, t);
    pthread_mutex_unlock(&c->lock);
}

static void usage_task_run(void *ctx, void *arg) {
    usage_scan *c = ctx;
    usage_req *r = c->r;
    usage_task *t = arg;

    if (scan_is_stopped(c)) { usage_task_abort(c, t); return; }
    if (!scan_limits_ok(c)) {
        __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
        usage_task_abort(c, t);
        return;
    }
    if (scan_claim_window_check(c)) {
        usleep(r->fast ? 1000 : 4000);   /* 测试里也留一个短检查点，别把界面挤掉 */
        if (!scan_window_ok(c)) {
            __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
            usage_task_abort(c, t);
            return;
        }
    }

    afe_dir_iter *it = afe_dir_iter_open(t->path);
    if (!it) {
        int err = errno;
        pthread_mutex_lock(&c->lock);
        if (!t->parent) {
            r->failed = true;
            if (!r->err) r->err = err;
            scan_stop_locked(c);
        }
        t->incomplete = true;
        t->entries_done = true;
        if (t->pending == 0) usage_task_complete_locked(c, t);
        pthread_mutex_unlock(&c->lock);
        return;
    }
    __atomic_add_fetch(&r->open_calls, 1, __ATOMIC_RELAXED);

    int dfd = afe_dir_iter_dirfd(it);
    char child[AFE_PATH_MAX];
    uint64_t own_bytes = 0, own_disk = 0;
    uint32_t own_files = 0, own_dirs = 0;
    bool own_incomplete = false;
    int seen = 0;
    uint64_t pend_bytes = 0;
    int pend_items = 0;

    for (;;) {
        if (scan_is_stopped(c)) { t->aborted = true; break; }
        afe_dirent_meta m;
        afe_iter_status status = afe_dir_iter_next(it, &m);
        if (status == AFE_ITER_END) break;
        if (status == AFE_ITER_ERROR) { own_incomplete = true; break; }

        const char *nm = m.name;
        size_t nl = m.name_len;
        /* 默认范围是整盘：外置卷、网络卷都挂在 /Volumes 下面，默认不跟进去；
         * 用户要盯的话，把那个卷加成重点对象（这时 root 不是 /，照常扫） */
        if (!strcmp(r->root, "/") && t->level == 0 && !strcmp(nm, "Volumes")) continue;
        size_t slash = t->path_len == 1 && t->path[0] == '/' ? 0 : 1;
        if (t->path_len + slash + nl >= sizeof child) { own_incomplete = true; continue; }
        memcpy(child, t->path, t->path_len);
        if (slash) child[t->path_len] = '/';
        memcpy(child + t->path_len + slash, nm, nl);
        child[t->path_len + slash + nl] = 0;
        size_t child_len = t->path_len + slash + nl;
        seen++;

        bool bulk_ok = m.from_bulk && m.valid && m.err == 0;
        if (bulk_ok && !S_ISDIR(m.mode) &&
            (!m.has_size || !m.has_alloc || !m.has_nlink || !m.has_identity))
            bulk_ok = false;
        struct stat st;
        bool have = false;
        bool is_dir = false;
        int64_t mt = -1;
        uint64_t fsize = 0, falloc = 0, fdev = 0, fino = 0;
        uint32_t fnlink = 1;
        if (bulk_ok) {
            have = true;
            is_dir = S_ISDIR(m.mode);
            mt = m.mtime_sec * 1000000000LL + m.mtime_nsec;
            fsize = m.size;
            falloc = m.alloc;
            fdev = m.dev;
            fino = m.ino;
            fnlink = m.nlink;
        } else if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            have = true;
            is_dir = S_ISDIR(st.st_mode);
            mt = usage_mtime_ns(&st);
            fsize = (uint64_t)st.st_size;
            falloc = (uint64_t)st.st_blocks * 512;
            fdev = (uint64_t)st.st_dev;
            fino = (uint64_t)st.st_ino;
            fnlink = (uint32_t)st.st_nlink;
        } else {
            is_dir = S_ISDIR(m.mode) || m.objtype == AFE_OBJ_DIR;
        }

        if (is_dir) {
            own_dirs++;
            bool hit = false;
            if (!r->force_full) {
                pthread_mutex_lock(&c->lock);
                usage_rec *rec = usage_db_find(c->db, child);
                if (rec && rec->mtime == mt && rec->flags == REC_COMPLETE) {
                    own_bytes += rec->bytes;
                    own_disk += rec->disk;
                    own_files += rec->files;
                    own_dirs += rec->dirs;
                    r->skip_calls++;
                    pend_items++;
                    hit = true;
                }
                pthread_mutex_unlock(&c->lock);
            }
            if (hit) {
                /* 整棵子树直接用缓存总量 */
            } else {
                if (!have) own_incomplete = true;
                if (t->level + 1 >= USAGE_MAX_DEPTH) {
                    own_incomplete = true;
                    pthread_mutex_lock(&c->lock);
                    scan_write_locked(c, child, mt, 0, 0, 0, 0, REC_PARTIAL);
                    pthread_mutex_unlock(&c->lock);
                } else {
                    usage_task *ct = NULL;
                    pthread_mutex_lock(&c->lock);
                    if (scan_is_stopped(c)) {
                        t->aborted = true;
                        pthread_mutex_unlock(&c->lock);
                        break;
                    }
                    ct = usage_task_new(t, child, child_len, mt, t->level + 1);
                    if (!ct) {
                        r->failed = true;
                        if (!r->err) r->err = ENOMEM;
                        scan_stop_locked(c);
                        own_incomplete = true;
                    } else {
                        scan_invalidate_locked(c, child);
                        t->pending++;
                    }
                    pthread_mutex_unlock(&c->lock);
                    if (ct && (!c->pool || !afe_pool_submit(c->pool, ct))) usage_task_run(c, ct);
                }
            }
        } else {
            if (!have) { own_incomplete = true; continue; }
            bool counted = true;
            if (fnlink > 1) {
                pthread_mutex_lock(&c->lock);
                if (ino_seen(&c->inos, fdev, fino)) counted = false;
                pthread_mutex_unlock(&c->lock);
            }
            if (counted) {
                own_files++;
                own_bytes += fsize;
                own_disk += falloc;
                pend_bytes += fsize;
            }
            pend_items++;
        }

        if (seen % USAGE_BATCH == 0) {
            scan_report(c, &pend_bytes, &pend_items);
            pthread_mutex_lock(&c->lock);
            scan_flush_locked(c, false);
            pthread_mutex_unlock(&c->lock);
            usleep(r->fast ? 1000 : 4000);   /* 每批让出一次，保持后台优先级 */
            if (!scan_limits_full(c)) {
                __atomic_store_n(&c->stop, 1, __ATOMIC_RELAXED);
                t->aborted = true;
                break;
            }
        }
    }
    afe_dir_iter_close(it);
    scan_report(c, &pend_bytes, &pend_items);
    if (seen) __atomic_add_fetch(&c->limits_entries, seen, __ATOMIC_RELAXED);

    pthread_mutex_lock(&c->lock);
    if (!t->aborted) {
        t->bytes += own_bytes;
        t->disk += own_disk;
        t->files += own_files;
        t->dirs += own_dirs;
        if (own_incomplete) t->incomplete = true;
    }
    t->entries_done = true;
    if (t->pending == 0) usage_task_complete_locked(c, t);
    scan_flush_locked(c, false);
    pthread_mutex_unlock(&c->lock);
}

static void scan_walk(usage_scan *c, int64_t root_mtime) {
    usage_req *r = c->r;
    c->pool = afe_pool_new(c, usage_task_run, USAGE_WORKERS, USAGE_QUEUE_CAP);
    usage_task *root = usage_task_new(NULL, c->path, strlen(c->path), root_mtime, 0);
    if (!root) {
        pthread_mutex_lock(&c->lock);
        r->failed = true;
        r->err = ENOMEM;
        scan_stop_locked(c);
        pthread_mutex_unlock(&c->lock);
        if (c->pool) { afe_pool_free(c->pool); c->pool = NULL; }
        return;
    }
    if (c->pool) {
        afe_pool_run(c->pool, root);
        afe_pool_free(c->pool);
        c->pool = NULL;
    } else {
        usage_task_run(c, root);
    }
    if (!scan_is_stopped(c)) {
        /* 根记录已经写进 db；从根记录取回来当这一趟的结果 */
        const char *root = c->path;
        char root2[AFE_PATH_MAX];
        snprintf(root2, sizeof root2, "%s", r->root);
        usage_rec *rec = usage_db_find(c->db, r->partial ? root : root2);
        if (rec) {
            r->bytes = rec->bytes;
            r->disk = rec->disk;
            r->files = rec->files;
            r->dirs = rec->dirs;
            r->unreadable += rec->flags == REC_COMPLETE ? 0u : 1u;
            r->finished = true;
        } else {
            (void)root;
            r->failed = true;
            r->err = EIO;
        }
    }
}

static void partial_index_update(usage_req *r, afe_usage_db *db, usage_delta *delta) {
    char path[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s", r->path);
    size_t root_len = strlen(r->root);
    if (root_len == 0 || !usage_path_under(path, r->root) || strlen(path) <= root_len) return;
    while (strcmp(path, r->root) != 0) {
        char *slash = strrchr(path, '/');
        if (!slash) break;
        if (slash == path) path[1] = 0;
        else *slash = 0;
        usage_rec *rec = usage_db_find(db, path);
        if (!rec) continue;
        rec->bytes = (uint64_t)((int64_t)rec->bytes + (int64_t)r->bytes - (int64_t)r->old_bytes);
        rec->disk = (uint64_t)((int64_t)rec->disk + (int64_t)r->disk - (int64_t)r->old_disk);
        rec->files = (uint32_t)((int64_t)rec->files + (int64_t)r->files - (int64_t)r->old_files);
        rec->dirs = (uint32_t)((int64_t)rec->dirs + (int64_t)r->dirs - (int64_t)r->old_dirs);
        usage_delta_add_record(delta, path, rec->mtime, rec->bytes, rec->disk, rec->files, rec->dirs, rec->flags);
    }
}

/* 用按路径排序的 treap 只找目标子树里的旧记录，不再遍历整份索引。
 * 返回 0 成功、1 内存失败、2 超过目录/字节上限。 */
static int partial_merge_subtree(afe_usage_db *shared, afe_usage_db *sub, const char *target,
                                 usage_delta *delta) {
    if (!shared || !sub || !delta) return 1;
    db_idx_vec old = {0};
    if (strcmp(target, "/") != 0) {
        usage_rec *exact = usage_db_find(shared, target);
        if (exact) usage_db_vec_push(&old, (int)(exact - shared->rec));
    }
    char prefix[AFE_PATH_MAX];
    int pn = snprintf(prefix, sizeof prefix, "%s%s", strcmp(target, "/") ? target : "", "/");
    if (pn <= 0 || (size_t)pn >= sizeof prefix) { free(old.v); return 1; }
    usage_db_tree_collect_prefix(shared, shared->tree_root, prefix, (size_t)pn, &old);
    if (old.oom) { free(old.v); return 1; }
    int old_live = 0;
    for (int i = 0; i < old.n; i++)
        if (!shared->rec[old.v[i]].dead) old_live++;
    int sub_live = usage_db_live_count(sub);
    if (shared->live_count - old_live + sub_live > USAGE_MAX_DIRS ||
        usage_db_bytes(shared) + sub->arena_len + (size_t)sub_live * sizeof(usage_rec) > USAGE_MAX_BYTES) {
        free(old.v);
        return 2;
    }
    for (int i = 0; i < old.n; i++) {
        int idx = old.v[i];
        usage_rec *rec = &shared->rec[idx];
        if (rec->dead) continue;
        usage_delta_add_invalid(delta, usage_rec_path(shared, rec));
        usage_db_kill_idx(shared, idx);
    }
    for (int i = 0; i < sub->count; i++) {
        usage_rec *rec = &sub->rec[i];
        if (rec->dead) continue;
        const char *path = usage_rec_path(sub, rec);
        usage_delta_add_record(delta, path, rec->mtime, rec->bytes, rec->disk,
                               rec->files, rec->dirs, rec->flags);
        if (!usage_db_set(shared, path, rec->mtime, rec->bytes, rec->disk,
                          rec->files, rec->dirs, rec->flags)) {
            free(old.v);
            return 1;
        }
    }
    free(old.v);
    return delta->oom ? 1 : 0;
}

static bool partial_save_index(usage_req *r, afe_usage_db *db, usage_delta *delta) {
    const bool diag = afe_diagnostics();
    double all0 = diag ? usage_now_ms() : 0;
    r->partial_write_bytes = 0;
    r->partial_read_bytes = 0;
    r->partial_write_ms = 0;
    r->partial_read_ms = 0;
    r->partial_compact_ms = 0;
    r->partial_load_ms = 0;
    delta_io io;
    if (!usage_db_delta_write(r->root, db, delta, &io)) {
        r->partial_total_ms = diag ? usage_now_ms() - all0 : 0;
        return false;
    }
    r->partial_write_bytes = io.write_bytes;
    r->partial_read_bytes = io.read_bytes;
    r->partial_write_ms = io.write_ms;
    r->partial_read_ms = io.read_ms;
    usage_rec *rootrec = usage_db_find(db, r->root);
    if (!rootrec) {
        r->partial_total_ms = diag ? usage_now_ms() - all0 : 0;
        return false;
    }
    r->partial_records = usage_db_live_count(db);
    r->meta.bytes = rootrec->bytes;
    r->meta.disk = rootrec->disk;
    r->meta.files = rootrec->files;
    r->meta.dirs = rootrec->dirs;
    r->meta.incomplete = rootrec->flags != REC_COMPLETE;
    struct statvfs vfs;
    if (statvfs(r->root, &vfs) == 0) {
        r->meta.space_total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
        r->meta.space_free = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
    }
    r->meta.present = true;
    if (!strcmp(r->path, r->root)) {
        r->meta.last_complete = usage_now_sec();
        r->meta.last_full = r->meta.last_complete;
        r->meta.dirty = false;
    }
    db->delta_pending = true;
    bool saved = usage_meta_save(r->root, &r->meta);
    r->delta_bytes = db->delta_bytes;
    r->delta_ops = db->delta_ops;
    afe_test_usage_crash(AFE_USAGE_HOOK_DELTA_SAVED);
    if (saved && usage_db_delta_limit_hit(db)) {
        double c0 = diag ? usage_now_ms() : 0;
        afe_test_usage_crash(AFE_USAGE_HOOK_DELTA_BEFORE_COMPACT);
        r->delta_compacted = usage_compact_request(r, "delta-limit", true);
        if (!r->delta_compacted) r->compact_failed = true;
        if (diag) r->partial_compact_ms = usage_now_ms() - c0;
    }
    r->partial_total_ms = diag ? usage_now_ms() - all0 : 0;
    return saved;
}

static void partial_scan(usage_req *r, afe_job *j) {
    double t0 = usage_now_ms();
    usage_scan c;
    memset(&c, 0, sizeof c);
    pthread_mutex_init(&c.lock, NULL);
    afe_usage_db *sub = NULL;
    bool is_dir = false;
    c.r = r;
    c.j = j;
    if (!r->db) { r->db = usage_db_new(); r->db_owned = true; }
    if (!r->db) { r->failed = true; r->err = ENOMEM; goto out; }
    scan_prepare(&c);
    if (r->stopped) goto out;
    usage_db_use_root(r->db, r->root, NULL);
    snprintf(c.path, sizeof c.path, "%s", r->path);
    size_t n = strlen(c.path);
    while (n > 1 && c.path[n - 1] == '/') c.path[--n] = 0;
    snprintf(r->path, sizeof r->path, "%s", c.path);
    {
        usage_rec *oldrec = usage_db_find(r->db, c.path);
        if (oldrec) {
            r->old_bytes = oldrec->bytes;
            r->old_disk = oldrec->disk;
            r->old_files = oldrec->files;
            r->old_dirs = oldrec->dirs;
        }
    }

    struct stat st;
    if (lstat(c.path, &st) != 0) {
        r->failed = true;
        r->err = errno ? errno : ENOTDIR;
        goto out;
    }
    if (!S_ISDIR(st.st_mode)) {
        r->bytes = (uint64_t)st.st_size;
        r->disk = (uint64_t)st.st_blocks * 512;
        r->files = 1;
        r->dirs = 0;
        r->unreadable = 0;
        r->finished = true;
        goto out;
    }
    is_dir = true;
    sub = usage_db_new();
    if (!sub) {
        r->failed = true;
        r->err = ENOMEM;
        goto out;
    }
    c.db = sub;
    scan_walk(&c, usage_mtime_ns(&st));

out:
    if (scan_is_stopped(&c)) r->stopped = true;
    r->records = c.db ? usage_db_live_count(c.db) : 0;
    r->scan_ms = usage_now_ms() - t0;
    ino_free(&c.inos);
    if (r->finished && !r->stopped && !r->failed) {
        usage_delta delta = {0};
        bool merged = true;
        const bool diag = afe_diagnostics();
        double m0 = diag ? usage_now_ms() : 0;
        if (is_dir) {
            int rc = partial_merge_subtree(r->db, sub, r->path, &delta);
            if (rc != 0) {
                r->failed = true;
                r->err = rc == 2 ? EOVERFLOW : ENOMEM;
                if (rc == 2) r->too_big = true;
                merged = false;
            }
        } else {
            /* 目标不再是目录：旧的目录记录和替换前留下的子目录记录一起作废 */
            char prefix[AFE_PATH_MAX];
            int pn = snprintf(prefix, sizeof prefix, "%s/", r->path);
            if (pn > 0 && (size_t)pn < sizeof prefix) {
                db_idx_vec stale = {0};
                usage_db_tree_collect_prefix(r->db, r->db->tree_root, prefix, (size_t)pn, &stale);
                for (int i = 0; i < stale.n; i++) {
                    usage_rec *stale_rec = &r->db->rec[stale.v[i]];
                    if (stale_rec->dead) continue;
                    usage_delta_add_invalid(&delta, usage_rec_path(r->db, stale_rec));
                    usage_db_kill_idx(r->db, stale.v[i]);
                }
                free(stale.v);
            }
            usage_rec *oldrec = usage_db_find(r->db, r->path);
            if (oldrec) {
                usage_delta_add_invalid(&delta, r->path);
                usage_db_kill_idx(r->db, (int)(oldrec - r->db->rec));
            }
        }
        if (merged) {
            partial_index_update(r, r->db, &delta);
            if (delta.oom) {
                r->failed = true;
                r->err = ENOMEM;
                merged = false;
            }
            r->partial_merge_ms = diag ? usage_now_ms() - m0 : 0;
            r->partial_scan_ms = r->scan_ms;
            r->partial_scanned = r->records;
            if (merged && partial_save_index(r, r->db, &delta)) r->index_updated = true;
            else {
                r->failed = true;
                if (!r->err) r->err = EIO;
            }
            r->partial_updated = r->index_updated ? 1 : 0;
            if (diag) {
                r->partial_total_ms = usage_now_ms() - t0;
                fprintf(stderr,
                        "afe usage partial scan_ms=%.1f merge_ms=%.1f write_ms=%.1f read_ms=%.1f "
                        "compact_ms=%.1f load_ms=%.1f total_ms=%.1f scanned=%d records=%d "
                        "bytes=%llu read_bytes=%llu updated=%d%s\n",
                        r->partial_scan_ms, r->partial_merge_ms, r->partial_write_ms,
                        r->partial_read_ms, r->partial_compact_ms, r->partial_load_ms,
                        r->partial_total_ms, r->partial_scanned, r->partial_records,
                        (unsigned long long)r->partial_write_bytes,
                        (unsigned long long)r->partial_read_bytes, r->partial_updated,
                        r->partial_total_ms >= 200.0 ? " slow" : "");
                afe_diag_usage_partial(r->partial_scan_ms, r->partial_merge_ms,
                                       r->partial_write_ms, r->partial_read_ms,
                                       r->partial_compact_ms, r->partial_load_ms,
                                       r->partial_total_ms, r->partial_scanned,
                                       r->partial_records, r->partial_write_bytes,
                                       r->partial_read_bytes, r->partial_updated != 0);
            }
        }
        usage_delta_free(&delta);
        if (!r->index_updated) {
            usage_db_reload_root(r->db, r->root);
        }
    }
    usage_db_free(sub);
    pthread_mutex_destroy(&c.lock);
}

void usage_scan_run(usage_req *r, afe_job *j) {
    if (r->partial) {
        partial_scan(r, j);
        return;
    }
    double t0 = usage_now_ms();
    usage_scan c;
    memset(&c, 0, sizeof c);
    pthread_mutex_init(&c.lock, NULL);
    c.r = r;
    c.j = j;
    const bool diag = afe_diagnostics();
    c.diag = diag;
    if (!r->db) { r->db = usage_db_new(); r->db_owned = true; }
    if (!r->db) { r->failed = true; r->err = ENOMEM; goto out; }
    scan_prepare(&c);
    if (r->stopped) goto out;
    {
        uint64_t loaded = 0;
        double l0 = diag ? usage_now_ms() : 0;
        usage_db_use_root(r->db, r->root, &loaded);
        r->full_load_bytes += loaded;
        if (diag) r->full_load_ms += usage_now_ms() - l0;
    }
    c.db = r->db;
    snprintf(c.path, sizeof c.path, "%s", r->root);
    size_t n = strlen(c.path);
    while (n > 1 && c.path[n - 1] == '/') c.path[--n] = 0;
    snprintf(r->path, sizeof r->path, "%s", c.path);
    c.last_flush = usage_now_ms();

    usage_rec *cached = NULL;
    struct stat st;
    int64_t mt = -1;
    if (lstat(c.path, &st) != 0 || !S_ISDIR(st.st_mode)) {
        r->failed = true;
        r->err = errno ? errno : ENOTDIR;
        goto out;
    }
    mt = usage_mtime_ns(&st);
    if (r->meta.dirty) r->force_full = true;
    if (!r->force_full) cached = usage_db_find(c.db, c.path);
    if (cached && cached->mtime == mt && cached->flags == REC_COMPLETE) {
        r->bytes = cached->bytes;
        r->disk = cached->disk;
        r->files = cached->files;
        r->dirs = cached->dirs;
        r->unreadable = 0;
        r->skip_calls = 1;
        r->finished = true;
        goto out;
    }

    {
        char dir[AFE_PATH_MAX], file[AFE_PATH_MAX];
        usage_dir_path(dir, sizeof dir);
        (void)mkdir(dir, 0700);
        usage_idx_path(r->root, file, sizeof file);
        if (r->force_full) {
            /* 新快照先在内存里扫完，提交时再由 usage_db_compact 写独立临时文件原子替换；
             * 提交前不删旧增量、不截断旧索引。 */
            usage_db_reset(c.db);
        } else {
            if (r->db->delta_pending) {
                /* 非全量重扫在 .idx 后面追加：先把 .delta 并进 .idx，避免它以后再覆盖新记录 */
                delta_io dio;
                if (!usage_db_delta_fold(r->root, r->db, &dio)) {
                    r->failed = true;
                    r->err = EIO;
                    goto out;
                }
                r->full_load_bytes += dio.read_bytes;
                r->full_write_bytes += dio.write_bytes;
                if (diag) {
                    r->full_load_ms += dio.read_ms;
                    r->full_write_ms += dio.write_ms;
                }
                r->db->delta_pending = false;
                r->db->delta_bytes = 0;
                r->db->delta_ops = 0;
            }
            if (!usage_db_truncate_partial_tail(file)) {
                r->failed = true;
                r->err = EIO;
                goto out;
            }
            c.out = fopen(file, "a");
            if (!c.out) {
                r->failed = true;
                r->err = errno;
                goto out;
            }
            afe_test_usage_crash(AFE_USAGE_HOOK_SCAN_AFTER_FOLD);
        }
        c.last_flush = usage_now_ms();
    }

    scan_walk(&c, mt);
    if (scan_is_stopped(&c)) r->stopped = true;
    if (r->too_big) r->stopped = true;
    scan_flush(&c, true);
    if (c.out) {
        double w0 = c.diag ? usage_now_ms() : 0;
        if (fsync(fileno(c.out)) != 0) r->failed = true;
        fclose(c.out);
        c.out = NULL;
        if (c.diag) {
            c.diag_write_ms += usage_now_ms() - w0;
            if (c.diag_bytes) afe_diag_io_write(c.diag_bytes, c.diag_write_ms);
        }
        r->full_write_bytes += c.diag_bytes;
        r->full_write_ms += c.diag_write_ms;
    }

out:
    if (c.out) fclose(c.out);
    if (scan_is_stopped(&c)) r->stopped = true;
    if (r->too_big) r->stopped = true;
    if (r->too_big) {
        r->meta.incomplete = true;
        if (r->meta.last_complete > 0 && !usage_meta_save(r->root, &r->meta)) r->failed = true;
    }
    r->records = c.db ? usage_db_live_count(c.db) : 0;
    r->scan_ms = usage_now_ms() - t0;
    ino_free(&c.inos);
    bool compacted = false;
    if (r->finished) {
        afe_usage_meta saved_meta = r->meta;
        int64_t previous_full = r->meta.last_full;
        r->meta.last_complete = usage_now_sec();
        if (r->force_full) r->meta.last_full = r->meta.last_complete;
        else r->meta.last_full = previous_full;
        r->meta.bytes = r->bytes;
        r->meta.disk = r->disk;
        r->meta.files = r->files;
        r->meta.dirs = r->dirs;
        struct statvfs vfs;
        if (statvfs(r->root, &vfs) == 0) {
            r->meta.space_total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
            r->meta.space_free = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        }
        r->meta.incomplete = r->unreadable > 0;
        bool was_dirty = r->meta.dirty;
        r->meta.dirty = false;
        char file[AFE_PATH_MAX];
        usage_idx_path(r->root, file, sizeof file);
        double c0 = diag ? usage_now_ms() : 0;
        uint64_t old_generation = c.db->generation;
        if (r->force_full) {
            uint64_t next = usage_generation();
            while (next == old_generation) next = usage_generation();
            c.db->generation = next;
        }
        afe_test_usage_crash(AFE_USAGE_HOOK_FULL_BEFORE_COMMIT);
        compacted = usage_db_compact(c.db, file, &r->full_compact_bytes);
        afe_test_usage_crash(AFE_USAGE_HOOK_FULL_AFTER_COMMIT);
        if (diag) r->full_compact_ms += usage_now_ms() - c0;
        if (!compacted) {
            c.db->generation = old_generation;
            r->meta = saved_meta;
            r->failed = true;
        } else if (!usage_meta_save(r->root, &r->meta)) {
            r->meta.dirty = was_dirty;
            r->failed = true;
        } else {
            if (!usage_db_delta_remove(r->root)) {
                r->meta.dirty = was_dirty;
                r->failed = true;
                compacted = false;
            } else {
                r->db->delta_pending = false;
                r->db->delta_bytes = 0;
                r->db->delta_ops = 0;
            }
        }
        r->full_records = usage_db_live_count(c.db);
        r->full_updated = compacted;
        r->full_scan_ms = r->scan_ms;
        if (diag) {
            r->full_total_ms = usage_now_ms() - t0;
            usage_diag_full(r, "full", r->full_updated);
        }
    }
    if (r->force_full && (!r->finished || r->failed)) usage_db_reload_root(c.db, r->root);
    pthread_mutex_destroy(&c.lock);
}

