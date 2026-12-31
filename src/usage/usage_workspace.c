/*
 * usage_workspace.c —— 空间分析工作区：过滤搜索、分栏、待删列表与移到废纸篓
 *
 * 界面线程上的状态操作，树和待删项都挂在 afe_app.usage 上；废纸篓任务在后台逐项
 * 核对指纹后调用 afe_op_trash，收尾时把成功的项从树和待删列表里扣掉并标脏索引。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../input.h"
#include "../nav.h"
#include "../ops.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* 待删项和移到废纸篓任务；退出时由 usage_trash_orphan_release 收尾 */
typedef struct {
    char *path;
    char root[AFE_PATH_MAX];
    uint64_t dev, ino;
    bool has_identity, ok;
} usage_trash_item;

typedef struct {
    afe_app *a;
    usage_trash_item *items;
    int count, ok_count, failed;
    char error[512];
    volatile int worker_done;
} usage_trash_req;

static void usage_trash_req_free(usage_trash_req *r) {
    if (!r) return;
    for (int i = 0; i < r->count; i++) free(r->items[i].path);
    free(r->items);
    free(r);
}

/* afe_usage_release 用：退出时叫停还没收尾的移到废纸篓任务，等它停下并把成功的项记成待扫描 */
void usage_trash_orphan_release(afe_app *a) {
    usage_trash_req *tr = NULL;
    if (a->usage.trash_job) {
        tr = a->usage.trash_job->user;
        afe_job_detach(&a->usage.trash_job);
    }
    if (!tr) return;
    while (!__atomic_load_n(&tr->worker_done, __ATOMIC_ACQUIRE)) usleep(1000);
    for (int i = 0; i < tr->count; i++) {
        if (!tr->items[i].ok) continue;
        usage_dirty_add(a, tr->items[i].root[0] ? tr->items[i].root : a->usage.root);
    }
    usage_trash_req_free(tr);
}

/* ------------------------------------------------------------------ */
/* 空间分析工作区                                                      */
/* ------------------------------------------------------------------ */

bool afe_usage_node_path(const afe_app *a, int node, char *out, size_t cap) {
    if (!a->usage.tree || node < 0 || node >= a->usage.tree_count) return false;
    return usage_node_path_in(a->usage.tree_root, a->usage.tree, node, out, cap);
}

void afe_usage_recompute_filter(afe_app *a) {
    afe_usage *u = &a->usage;
    if (!u->tree || u->tree_count <= 0) {
        u->dbg_tree_match = 0;
        u->dbg_filter_match = 0;
        u->dbg_search_match = 0;
        u->sel_node = -1;
        usage_sync_cols(a);
        return;
    }
    const int filter = u->filter;
    const char *q = u->search;
    for (int i = u->tree_count - 1; i >= 1; i--) {
        afe_usage_node *n = &u->tree[i];
        n->self_match = n->visible = 0;
        n->match_bytes = n->match_disk = 0;
        n->match_files = 0;
        if (n->removed) continue;
        bool name_ok = !q[0] || usage_ci_contains(n->name, q);
        if (!n->is_dir) {
            bool cat_ok = filter == AFE_USAGE_CAT_ALL || n->category == filter;
            if (name_ok && cat_ok) {
                n->self_match = n->visible = 1;
                n->match_bytes = n->bytes;
                n->match_disk = n->disk;
                n->match_files = 1;
            }
            continue;
        }
        uint64_t mb = 0, md = 0;
        uint32_t mf = 0;
        bool desc = false;
        for (uint32_t c = n->first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
            if (!u->tree[c].visible) continue;
            desc = true;
            mb += u->tree[c].match_bytes;
            md += u->tree[c].match_disk;
            mf += u->tree[c].match_files;
        }
        bool self = name_ok && (filter == AFE_USAGE_CAT_ALL ||
                                (n->cat_override && n->category == filter));
        if (self) {
            n->self_match = n->visible = 1;
            n->match_bytes = n->bytes;
            n->match_disk = n->disk;
            n->match_files = n->files;
        } else if (desc) {
            n->visible = 1;
            n->match_bytes = mb;
            n->match_disk = md;
            n->match_files = mf;
        }
    }

    afe_usage_node *root = &u->tree[0];
    root->self_match = 0;
    uint64_t rb = 0, rd = 0;
    uint32_t rf = 0;
    bool desc = false;
    for (uint32_t c = root->first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
        if (!u->tree[c].visible) continue;
        desc = true;
        rb += u->tree[c].match_bytes;
        rd += u->tree[c].match_disk;
        rf += u->tree[c].match_files;
    }
    bool all = filter == AFE_USAGE_CAT_ALL && !q[0];
    if (all) {
        root->visible = 1;
        root->match_bytes = root->bytes ? root->bytes : rb;
        root->match_disk = root->disk ? root->disk : rd;
        root->match_files = root->files ? root->files : rf;
    } else if (desc) {
        root->visible = 1;
        root->match_bytes = rb;
        root->match_disk = rd;
        root->match_files = rf;
    } else {
        root->visible = 0;
        root->match_bytes = root->match_disk = root->match_files = 0;
    }

    /* 被删掉的目录连同其子树一起隐藏，避免子项从已删除的分支里露出来 */
    for (int i = 1; i < u->tree_count; i++) {
        afe_usage_node *n = &u->tree[i];
        if (!n->visible) continue;
        uint32_t parent = n->parent;
        if (parent >= (uint32_t)u->tree_count || u->tree[parent].removed || !u->tree[parent].visible) {
            n->self_match = n->visible = 0;
            n->match_bytes = n->match_disk = 0;
            n->match_files = 0;
        }
    }

    bool constrained = filter != AFE_USAGE_CAT_ALL || q[0] != 0;
    if (constrained) {
        u->expanded[0] = true;
        for (int i = 1; i < u->tree_count; i++) {
            if (!u->tree[i].visible) continue;
            int p = (int)u->tree[i].parent;
            for (int guard = 0; p > 0 && guard <= AFE_USAGE_TREE_DEPTH + 1; guard++) {
                u->expanded[p] = true;
                uint32_t next = u->tree[p].parent;
                if (next >= (uint32_t)u->tree_count || next == (uint32_t)p) break;
                p = (int)next;
            }
        }
    }

    int shown = 0;
    int filter_matches = 0, search_matches = 0;
    for (int i = 0; i < u->tree_count; i++) {
        const afe_usage_node *n = &u->tree[i];
        if (n->visible) shown++;
        if (n->removed) continue;
        if (filter == AFE_USAGE_CAT_ALL || n->category == filter) filter_matches++;
        if (!q[0] || usage_ci_contains(n->name, q)) search_matches++;
    }
    u->dbg_tree_match = shown;
    u->dbg_filter_match = filter_matches;
    u->dbg_search_match = search_matches;

    if (u->sel_node < 0 || u->sel_node >= u->tree_count || !u->tree[u->sel_node].visible) {
        int pick = -1;
        for (uint32_t c = root->first_child; c != UINT32_MAX; c = u->tree[c].next_sibling) {
            if (u->tree[c].visible) { pick = (int)c; break; }
        }
        if (pick < 0 && root->visible) pick = 0;
        u->sel_node = pick;
        if (pick > 0) {
            for (int p = (int)u->tree[pick].parent; p >= 0; p = (int)u->tree[p].parent) {
                u->expanded[p] = true;
                if (p == 0) break;
            }
        }
    }
    usage_sync_cols(a);
}

void usage_sync_picked(afe_app *a) {
    afe_usage *u = &a->usage;
    if (!u->tree) return;
    for (int i = 0; i < u->tree_count; i++) {
        u->tree[i].picked = 0;
        char path[AFE_PATH_MAX];
        usage_node_path_in(u->tree_root, u->tree, i, path, sizeof path);
        for (int k = 0; k < u->pick_count; k++) {
            if (!strcmp(u->picks[k].path, path)) {
                u->tree[i].picked = 1;
                break;
            }
        }
    }
}

void usage_sync_cols(afe_app *a) {
    afe_usage *u = &a->usage;
    for (int k = 0; k < AFE_USAGE_COL_MAX; k++) {
        u->col_stack[k] = -1;
    }
    u->col_stack[0] = 0;
    u->col_count = 1;
    if (!u->tree || u->tree_count <= 0) return;
    int sel = u->sel_node;
    if (sel <= 0 || sel >= u->tree_count || !u->tree[sel].visible) return;
    int chain[AFE_USAGE_TREE_DEPTH + 4];
    int n = 0;
    for (int at = sel; at > 0 && n < (int)(sizeof chain / sizeof chain[0]); at = (int)u->tree[at].parent)
        chain[n++] = at;
    for (int i = n - 1; i >= 0; i--) {
        int node = chain[i];
        int col = u->col_count - 1;
        if (col < 0 || col >= AFE_USAGE_COL_MAX) break;
        if ((int)u->tree[node].parent != u->col_stack[col]) break;
        if (u->tree[node].is_dir && u->col_count < AFE_USAGE_COL_MAX) {
            u->col_stack[u->col_count] = node;
            u->col_count++;
        }
    }
}

void afe_usage_select_node(afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node < 0 || node >= u->tree_count) return;
    bool changed = u->sel_node != node;
    u->sel_node = node;
    if (changed) u->reveal_node = node;
    for (int p = (int)u->tree[node].parent; p > 0; p = (int)u->tree[p].parent) u->expanded[p] = true;
    u->expanded[0] = true;
    u->tree_cursor = node;
    usage_sync_cols(a);
}

static void usage_begin_root(afe_app *a, const char *path, bool force_root) {
    if (!a->dialogs.usage || !path || path[0] != '/') return;
    char norm[AFE_PATH_MAX];
    afe_path_normalize(path, norm, sizeof norm);
    if (norm[0] != '/') return;
    afe_usage *u = &a->usage;
    size_t rl = strlen(u->root);
    bool within = false;
    if (u->root[0] == '/') {
        if (rl == 1) within = true;
        else within = !strncmp(norm, u->root, rl) && (norm[rl] == 0 || norm[rl] == '/');
    }
    if (force_root || !within) snprintf(u->root, sizeof u->root, "%s", norm);
    u->space_total = u->space_free = 0;
    u->space_root[0] = 0;
    snprintf(u->path, sizeof u->path, "%s", norm);
    u->level = 1;
    u->sel = 0;
    u->sel_node = -1;
    u->tree_cursor = -1;
    u->reveal_node = -1;
    u->hover_node = -1;
    u->last_click_node = -1;
    u->last_click_time = 0;
    u->search[0] = 0;
    u->ctx_node = -1;
    u->tree_index_missing = false;
    u->tree_truncated = false;
    usage_start_view(a, 1, norm);
}

void afe_usage_set_root(afe_app *a, const char *path) {
    usage_begin_root(a, path, false);
}

void afe_usage_set_volume_root(afe_app *a, const char *path) {
    usage_begin_root(a, path, true);
}

void afe_usage_drill_node(afe_app *a, int node) {
    char path[AFE_PATH_MAX];
    if (!a->usage.tree || node < 0 || node >= a->usage.tree_count) return;
    if (!a->usage.tree[node].is_dir) return;
    if (afe_usage_node_path(a, node, path, sizeof path)) afe_usage_set_root(a, path);
}

void afe_usage_set_filter(afe_app *a, int filter) {
    if (filter < 0 || filter >= AFE_USAGE_CAT_COUNT) return;
    a->usage.filter = filter;
    afe_usage_recompute_filter(a);
}

void afe_usage_set_view_mode(afe_app *a, int mode) {
    if (mode != AFE_USAGE_VIEW_TREEMAP && mode != AFE_USAGE_VIEW_COLUMNS) return;
    a->usage.view_mode = mode;
    a->usage.ctx_node = -1;
    a->usage.last_click_node = -1;
    a->usage.last_click_time = 0;
}

void afe_usage_col_choose(afe_app *a, int col, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || col < 0 || col >= AFE_USAGE_COL_MAX || col >= u->col_count) return;
    if (node < 0 || node >= u->tree_count || !u->tree[node].visible) return;
    if ((int)u->tree[node].parent != u->col_stack[col]) return;
    afe_usage_select_node(a, node);
}

bool afe_usage_node_picked(const afe_app *a, int node) {
    return a->usage.tree && node >= 0 && node < a->usage.tree_count && a->usage.tree[node].picked;
}

static void pick_recalc(afe_app *a) {
    afe_usage *u = &a->usage;
    u->pick_bytes = u->pick_disk = 0;
    for (int i = 0; i < u->pick_count; i++) {
        u->pick_bytes += u->picks[i].bytes;
        u->pick_disk += u->picks[i].disk;
    }
}

void afe_usage_pick_remove(afe_app *a, int index) {
    afe_usage *u = &a->usage;
    if (index < 0 || index >= u->pick_count) return;
    free(u->picks[index].path);
    if (index < u->pick_count - 1)
        memmove(&u->picks[index], &u->picks[index + 1],
                (size_t)(u->pick_count - index - 1) * sizeof u->picks[0]);
    u->pick_count--;
    pick_recalc(a);
    usage_sync_picked(a);
}

void afe_usage_pick_toggle(afe_app *a, int node) {
    afe_usage *u = &a->usage;
    if (!u->tree || node <= 0 || node >= u->tree_count) return;
    afe_usage_node *n = &u->tree[node];
    if (n->removed || !n->visible) return;
    if (n->protected_path) {
        u->dbg_protected_blocked++;
        return;
    }
    char path[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;
    if (n->picked) {
        for (int i = 0; i < u->pick_count; i++)
            if (!strcmp(u->picks[i].path, path)) { afe_usage_pick_remove(a, i); return; }
        return;
    }
    for (int i = 0; i < u->pick_count; i++) {
        size_t pl = strlen(u->picks[i].path);
        if (!strncmp(path, u->picks[i].path, pl) && (path[pl] == '/' || path[pl] == 0)) return;
    }
    int replaced = 0;
    for (int i = 0; i < u->pick_count; i++)
        if (usage_path_within(u->picks[i].path, path)) replaced++;
    if (u->pick_count - replaced >= AFE_USAGE_PICK_MAX) {
        afe_note(a, "待删列表已经到上限了", CUI_TONE_WARNING);
        return;
    }
    char *copy = strdup(path);
    if (!copy) return;
    struct stat st;
    bool have_identity = lstat(path, &st) == 0;
    /* 选了一个文件夹：先前选在它里面的子项就不重复算了 */
    for (int i = u->pick_count - 1; i >= 0; i--) {
        if (usage_path_within(u->picks[i].path, path))
            afe_usage_pick_remove(a, i);
    }
    afe_usage_pick *p = &u->picks[u->pick_count];
    memset(p, 0, sizeof *p);
    p->path = copy;
    snprintf(p->root, sizeof p->root, "%s",
             u->tree_index_root[0] ? u->tree_index_root : (u->root[0] ? u->root : u->tree_root));
    snprintf(p->name, sizeof p->name, "%s", n->name);
    p->bytes = n->bytes;
    p->disk = n->disk;
    p->is_dir = n->is_dir != 0;
    p->has_identity = have_identity;
    if (have_identity) {
        p->dev = (uint64_t)st.st_dev;
        p->ino = (uint64_t)st.st_ino;
    }
    u->pick_count++;
    pick_recalc(a);
    usage_sync_picked(a);
}

void usage_tree_subtract_path(afe_app *a, const char *path) {
    afe_usage *u = &a->usage;
    if (!u->tree) return;
    int target = -1;
    for (int i = 1; i < u->tree_count; i++) {
        char p[AFE_PATH_MAX];
        usage_node_path_in(u->tree_root, u->tree, i, p, sizeof p);
        if (!strcmp(p, path)) { target = i; break; }
    }
    if (target < 0 || u->tree[target].removed) return;
    uint64_t sb = u->tree[target].bytes, sd = u->tree[target].disk;
    uint32_t sf = u->tree[target].files;
    uint32_t sdirs = u->tree[target].dirs + (u->tree[target].is_dir ? 1u : 0u);
    for (int i = 1; i < u->tree_count; i++) {
        bool under = i == target;
        if (!under) {
            int p = (int)u->tree[i].parent;
            for (int guard = 0; p > 0 && guard <= AFE_USAGE_TREE_DEPTH + 1; guard++) {
                if (p == target) { under = true; break; }
                uint32_t next = u->tree[p].parent;
                if (next >= (uint32_t)u->tree_count || next == (uint32_t)p) break;
                p = (int)next;
            }
        }
        if (!under) continue;
        u->tree[i].removed = 1;
        u->tree[i].visible = 0;
        u->tree[i].picked = 0;
        u->tree[i].self_match = 0;
        u->tree[i].bytes = u->tree[i].disk = 0;
        u->tree[i].match_bytes = u->tree[i].match_disk = 0;
        u->tree[i].files = u->tree[i].match_files = 0;
    }
    for (int at = target; ; at = (int)u->tree[at].parent) {
        afe_usage_node *n = &u->tree[at];
        n->bytes = n->bytes > sb ? n->bytes - sb : 0;
        n->disk = n->disk > sd ? n->disk - sd : 0;
        n->files = n->files > sf ? n->files - sf : 0;
        n->dirs = n->dirs > sdirs ? n->dirs - sdirs : 0;
        if (at == 0) break;
    }
    u->total_bytes = u->total_bytes > sb ? u->total_bytes - sb : 0;
    u->total_disk = u->total_disk > sd ? u->total_disk - sd : 0;
    u->view_meta.bytes = u->view_meta.bytes > sb ? u->view_meta.bytes - sb : 0;
    u->view_meta.disk = u->view_meta.disk > sd ? u->view_meta.disk - sd : 0;
    u->view_meta.files = u->view_meta.files > sf ? u->view_meta.files - sf : 0;
    u->view_meta.dirs = u->view_meta.dirs > sdirs ? u->view_meta.dirs - sdirs : 0;
}

static bool path_affects_view(const char *path, const char *view_root) {
    if (!path || !*path || !view_root || !*view_root) return false;
    return usage_path_under(path, view_root) || usage_path_under(view_root, path);
}

static const char *usage_view_path(const afe_usage *u) {
    if (u->view_state == 1) {
        if (u->want_view && u->want_path[0] == '/') return u->want_path;
        if (u->job && u->job_kind == AFE_USAGE_JOB_VIEW) {
            const usage_req *r = u->job->user;
            if (r && r->path[0]) return r->path;
        }
    }
    if (u->tree_root[0]) return u->tree_root;
    if (u->want_view && u->want_path[0] == '/') return u->want_path;
    return u->path;
}

static bool usage_trash_hits_path(const usage_trash_req *r, const char *path) {
    if (!path || !*path) return false;
    for (int i = 0; i < r->count; i++)
        if (r->items[i].ok && path_affects_view(r->items[i].path, path)) return true;
    return false;
}

static bool usage_trash_identity_ok(const usage_trash_item *it) {
    if (!it->has_identity) return false;
    struct stat st;
    if (lstat(it->path, &st) != 0) return false;
    return (uint64_t)st.st_dev == it->dev && (uint64_t)st.st_ino == it->ino;
}

static void usage_trash_work(afe_job *j) {
    usage_trash_req *r = j->user;
    for (int i = 0; i < r->count; i++) {
        if (!afe_job_pause_point(j)) break;
        char err[256] = "";
        bool ok;
        if (usage_trash_identity_ok(&r->items[i])) {
            ok = afe_op_trash(r->items[i].path, err, sizeof err);
        } else {
            ok = false;
            snprintf(err, sizeof err, "项目已变化，请重新选择");
        }
        afe_job_add(j, 0, 1);
        if (ok) {
            r->items[i].ok = true;
            r->ok_count++;
        } else {
            if (afe_job_cancelled(j)) break;
            r->failed++;
            if (!r->error[0]) snprintf(r->error, sizeof r->error, "%s", err);
        }
    }
    __atomic_store_n(&r->worker_done, 1, __ATOMIC_RELEASE);
}

static void usage_trash_done(afe_job *j) {
    usage_trash_req *r = j->user;
    afe_app *a = r->a;
    afe_usage *u = &a->usage;
    if (u->trash_job == j) u->trash_job = NULL;
    u->trashing = false;
    u->pick_confirm_open = false;
    u->dbg_trash_ok = r->ok_count;
    u->dbg_trash_failed = r->failed;
    bool view_removed = false;
    bool any_ok = false;
    bool view_affected = false;
    char next_root[AFE_PATH_MAX] = "";
    const char *view_path = usage_view_path(u);
    const char *view_root = u->root[0] ? u->root : u->tree_index_root;
    for (int i = 0; i < r->count; i++) {
        usage_trash_item *it = &r->items[i];
        if (!it->ok) continue;
        any_ok = true;
        if (a->dialogs.usage && !view_removed && view_path[0] &&
            usage_path_under(view_path, it->path)) {
            view_removed = true;
            if (!afe_path_parent(it->path, next_root, sizeof next_root)) next_root[0] = 0;
        }
        if ((view_root[0] && it->root[0] && !strcmp(view_root, it->root)) ||
            path_affects_view(it->path, view_path))
            view_affected = true;
        usage_tree_subtract_path(a, it->path);
        for (int k = u->pick_count - 1; k >= 0; k--) {
            if (!strcmp(u->picks[k].path, it->path)) afe_usage_pick_remove(a, k);
        }
        usage_dirty_add(a, it->root[0] ? it->root : view_root);
    }
    if (any_ok) {
        if (view_affected) {
            u->view_meta.dirty = true;
            u->view_meta.stale = true;
            u->recon_stale = true;
        }
        usage_flush_dirty(a);
    }
    if (view_removed && a->dialogs.usage) {
        afe_usage_set_root(a, next_root[0] ? next_root : "/");
    } else if (a->dialogs.usage && any_ok && u->job && u->job_kind == AFE_USAGE_JOB_VIEW && !u->want_view) {
        usage_req *vr = u->job->user;
        if (vr && usage_trash_hits_path(r, vr->path)) {
            usage_request_view(a, u->level, u->path);
            usage_stage_view(a);
            afe_job_cancel(u->job);
        } else {
            if (u->tree) afe_usage_recompute_filter(a);
            if (u->tree) usage_sync_picked(a);
        }
    } else if (!u->tree && a->dialogs.usage) {
        afe_usage_refresh_view(a);
    } else {
        if (u->tree) afe_usage_recompute_filter(a);
        if (u->tree) usage_sync_picked(a);
    }
    char msg[640];
    if (afe_job_cancelled(j)) snprintf(msg, sizeof msg, "已取消：移到废纸篓 %d 项", r->ok_count);
    else if (r->failed) snprintf(msg, sizeof msg, "%d 项没能移到废纸篓：%s", r->failed, r->error);
    else snprintf(msg, sizeof msg, "已移到废纸篓 %d 项", r->ok_count);
    afe_note(a, msg, r->failed ? CUI_TONE_DANGER : afe_job_cancelled(j) ? CUI_TONE_NEUTRAL : CUI_TONE_SUCCESS);
    if (r->failed) afe_job_fail(j);
    usage_trash_req_free(r);
}

void afe_usage_trash_picks(afe_app *a) {
    afe_usage *u = &a->usage;
    if (u->trashing || u->pick_count <= 0) return;
    usage_trash_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->count = u->pick_count;
    r->items = calloc((size_t)r->count, sizeof *r->items);
    if (!r->items) {
        free(r);
        return;
    }
    for (int i = 0; i < r->count; i++) {
        usage_trash_item *it = &r->items[i];
        it->path = strdup(u->picks[i].path);
        if (!it->path) {
            usage_trash_req_free(r);
            return;
        }
        snprintf(it->root, sizeof it->root, "%s",
                 u->picks[i].root[0] ? u->picks[i].root : u->root);
        it->dev = u->picks[i].dev;
        it->ino = u->picks[i].ino;
        it->has_identity = u->picks[i].has_identity;
    }
    u->trashing = true;
    afe_job *job = afe_job_run(a, AFE_JOB_DELETE, usage_trash_work, usage_trash_done, r, "正在移到废纸篓");
    if (!job) {
        u->trashing = false;
        usage_trash_req_free(r);
        afe_note(a, "无法启动移到废纸篓任务", CUI_TONE_DANGER);
        return;
    }
    u->trash_job = job;
}

void afe_usage_reveal_node(afe_app *a, int node) {
    char path[AFE_PATH_MAX];
    if (afe_usage_node_path(a, node, path, sizeof path)) afe_reveal_path(a, path);
}

void afe_usage_open_node(afe_app *a, int node) {
    char path[AFE_PATH_MAX];
    if (!afe_usage_node_path(a, node, path, sizeof path)) return;
    if (a->usage.tree[node].is_dir) {
        a->dialogs.usage = false;
        afe_defer_go(a, path);
        return;
    }
    char parent[AFE_PATH_MAX];
    if (!afe_path_parent(path, parent, sizeof parent)) return;
    a->dialogs.usage = false;
    afe_defer_tab_open(a, parent, afe_path_last(path));
}

