/*
 * usage_view.c —— 空间分析的视图读取：文件类型分类、系统保护路径、当前目录的树
 *
 * 工作线程里按索引记录搭出当前目录的树（按磁盘占用排序，最多 AFE_USAGE_TREE_MAX 个
 * 节点、AFE_USAGE_TREE_DEPTH 层），再和 statvfs 对账；分类与保护规则也在这里。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "internal.h"
#include "../nav.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* 视图                                                                */
/* ------------------------------------------------------------------ */

/* ---- 文件类型分类和系统保护 ---------------------------------------- */

static char lower_ascii(char c) {
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool ci_equal(const char *a, const char *b) {
    while (*a && *b) {
        if (lower_ascii(*a) != lower_ascii(*b)) return false;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

bool usage_ci_contains(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] && lower_ascii(p[i]) == lower_ascii(needle[i])) i++;
        if (i == n) return true;
    }
    return false;
}

static bool has_component_ci(const char *path, const char *name) {
    const char *p = path;
    size_t n = strlen(name);
    while (*p) {
        while (*p == '/') p++;
        const char *s = p;
        while (*p && *p != '/') p++;
        if ((size_t)(p - s) == n) {
            size_t i = 0;
            while (i < n && lower_ascii(s[i]) == lower_ascii(name[i])) i++;
            if (i == n) return true;
        }
    }
    return false;
}

static bool has_suffix_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), xl = strlen(suffix);
    if (xl > sl) return false;
    const char *p = s + sl - xl;
    for (size_t i = 0; i < xl; i++)
        if (lower_ascii(p[i]) != lower_ascii(suffix[i])) return false;
    return true;
}

static bool ext_in(const char *ext, const char *const *list, size_t n) {
    if (!ext) return false;
    for (size_t i = 0; i < n; i++) if (ci_equal(ext, list[i])) return true;
    return false;
}

static uint8_t classify_file(const char *name) {
    const char *dot = afe_name_ext(name);
    if (!dot || !dot[1]) return AFE_USAGE_CAT_OTHER;
    const char *ext = dot + 1;
    /* 图片、音频、视频放在同一个「媒体」分类里 */
    static const char *const media[] = { "mp4", "mov", "mkv", "avi", "webm", "m4v", "flv", "wmv", "mpg", "mpeg", "ts", "3gp",
                                         "jpg", "jpeg", "png", "gif", "heic", "heif", "webp", "bmp", "tif", "tiff", "svg",
                                         "mp3", "wav", "flac", "aac", "m4a", "ogg", "opus" };
    static const char *const archive[] = { "zip", "rar", "7z", "tar", "gz", "tgz", "bz2", "xz", "zst", "dmg", "iso", "img",
                                           "pkg", "xip", "cab", "tbz", "tbz2", "txz" };
    static const char *const system[] = { "app", "framework", "bundle", "kext", "plugin", "dylib", "so", "a", "o", "obj",
                                          "plist", "dll", "exe", "sys", "ko", "pkg" };
    static const char *const docs[] = { "txt", "md", "markdown", "pdf", "doc", "docx", "xls", "xlsx", "ppt", "pptx",
                                        "pages", "numbers", "key", "rtf", "csv", "c", "h", "m", "mm", "cc", "cpp", "hpp",
                                        "py", "js", "ts", "jsx", "tsx", "json", "xml", "yaml", "yml", "toml", "html", "css",
                                        "scss", "sh", "bash", "zsh", "go", "rs", "java", "rb", "php", "sql", "swift", "kt",
                                        "vue", "svelte", "lua", "pl" };
    static const char *const cache[] = { "tmp", "cache", "log", "pyc", "pyo" };
    if (ext_in(ext, media, sizeof media / sizeof media[0])) return AFE_USAGE_CAT_MEDIA;
    if (ext_in(ext, archive, sizeof archive / sizeof archive[0])) return AFE_USAGE_CAT_ARCHIVE;
    if (ext_in(ext, system, sizeof system / sizeof system[0])) return AFE_USAGE_CAT_SYSTEM;
    if (ext_in(ext, docs, sizeof docs / sizeof docs[0])) return AFE_USAGE_CAT_DOCS;
    if (ext_in(ext, cache, sizeof cache / sizeof cache[0])) return AFE_USAGE_CAT_CACHE;
    return AFE_USAGE_CAT_OTHER;
}

static bool path_is_cache(const char *path) {
    static const char *const names[] = { "Caches", ".cache", "cache", "node_modules", "DerivedData",
                                         ".gradle", "__pycache__", ".pytest_cache", ".next", ".turbo" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (has_component_ci(path, names[i])) return true;
    return false;
}

/* 目录自己带的类别（不是从子项推出来的）：系统受保护目录、应用包、开发/系统缓存。 */
static uint8_t classify_dir_override(const char *path, const char *name, bool protected) {
    if (protected) return AFE_USAGE_CAT_SYSTEM;
    if (has_suffix_ci(name, ".app") || has_suffix_ci(name, ".framework") ||
        has_suffix_ci(name, ".bundle") || has_suffix_ci(name, ".kext") ||
        has_suffix_ci(name, ".plugin")) return AFE_USAGE_CAT_SYSTEM;
    if (path_is_cache(path)) return AFE_USAGE_CAT_CACHE;
    return 255;
}

static bool path_protected_component(const char *path) {
    if (!path || path[0] != '/') return true;
    if (path[1] == '.') return true;                           /* 根目录下的隐藏系统项 */
    static const char *const hidden[] = {
        ".Trash", ".Trashes", ".timemachine", ".Spotlight-V100",
        ".fseventsd", ".DocumentRevisions-V100", ".MobileBackups",
    };
    for (size_t i = 0; i < sizeof hidden / sizeof hidden[0]; i++)
        if (has_component_ci(path, hidden[i])) return true;
    return false;
}

static bool path_protected_literal(const char *path) {
    if (!path || path[0] != '/') return true;
    if (!strcmp(path, "/")) return true;
    static const char *const roots[] = {
        "/System", "/Library", "/Applications", "/usr", "/bin", "/sbin",
        "/private", "/dev", "/cores", "/opt", "/tmp", "/var", "/etc", "/Network",
    };
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++) {
        size_t n = strlen(roots[i]);
        if (!strncmp(path, roots[i], n) && (path[n] == 0 || path[n] == '/')) return true;
    }
    if (!strcmp(path, "/Volumes") || !strcmp(path, "/Users") || !strcmp(path, "/home"))
        return true;
    if (!strncmp(path, "/Volumes/", 9)) {
        const char *rest = path + 9;
        if (*rest && !strchr(rest, '/')) return true;          /* 卷的根本身不能删 */
    }
    return false;
}

bool usage_path_within(const char *path, const char *root) {
    size_t n = strlen(root);
    if (n == 1 && root[0] == '/') return path[0] == '/';
    return !strncmp(path, root, n) && (path[n] == 0 || path[n] == '/');
}

static bool selftest_usage_root_exempt(const char *path) {
    const char *scenario = getenv("AFE_SELFTEST");
    const char *root = getenv("AFE_USAGE_ROOT");
    if (!scenario || !*scenario || !root || !*root || !strcmp(root, "/")) return false;
    char resolved[AFE_PATH_MAX];
    const char *check = path;
    if (realpath(path, resolved)) check = resolved;
    char root_resolved[AFE_PATH_MAX];
    if (realpath(root, root_resolved)) root = root_resolved;
    return usage_path_within(check, root);
}

bool afe_usage_path_protected(const char *path) {
    if (path_protected_component(path)) return true;
    char resolved[AFE_PATH_MAX];
    const char *check = path;
    if (realpath(path, resolved)) check = resolved;
    if (path_protected_component(check)) return true;
    if (selftest_usage_root_exempt(check)) return false;
    return path_protected_literal(check);
}

/* ---- 当前目录的树 --------------------------------------------------- */

typedef struct {
    char name[AFE_UTF8_NAME_CAP];
    uint64_t bytes, disk;
    uint32_t files, dirs;
    int64_t mtime;
    uint8_t is_dir, category, incomplete, protected_path, cat_override, live_totals;
} tree_entry;

typedef struct {
    usage_req *r;
    afe_job *j;
    afe_usage_db *db;
    afe_usage_node *nodes;
    uint8_t *no_rec;
    int count;
    int max_depth;
    int max_entries;
    bool incomplete, truncated;
} tree_build;

static bool entry_before(const tree_entry *x, const tree_entry *y) {
    if (x->disk != y->disk) return x->disk > y->disk;
    if (x->bytes != y->bytes) return x->bytes > y->bytes;
    return strcmp(x->name, y->name) < 0;
}

static void tree_append_child(tree_build *b, int parent, tree_entry *e) {
    if (b->count >= AFE_USAGE_TREE_MAX) { b->truncated = true; return; }
    int idx = b->count++;
    afe_usage_node *n = &b->nodes[idx];
    n->parent = (uint32_t)parent;
    n->first_child = n->next_sibling = UINT32_MAX;
    n->bytes = e->bytes;
    n->disk = e->disk;
    n->files = e->files;
    n->dirs = e->dirs;
    n->mtime = e->mtime;
    n->is_dir = e->is_dir;
    n->category = e->category;
    n->cat_override = e->cat_override;
    n->incomplete = e->incomplete;
    n->protected_path = e->protected_path;
    n->depth = b->nodes[parent].depth + 1;
    if (b->no_rec) b->no_rec[idx] = e->live_totals;
    snprintf(n->name, sizeof n->name, "%s", e->name);
    if (n->depth > b->max_depth) b->max_depth = n->depth;
    afe_usage_node *p = &b->nodes[parent];
    if (p->first_child == UINT32_MAX) {
        p->first_child = (uint32_t)idx;
    } else {
        uint32_t at = p->first_child;
        while (b->nodes[at].next_sibling != UINT32_MAX) at = b->nodes[at].next_sibling;
        b->nodes[at].next_sibling = (uint32_t)idx;
    }
}

static void tree_build_children(tree_build *b, int parent, const char *path, int depth) {
    if (depth > AFE_USAGE_TREE_DEPTH) return;
    if (b->count >= AFE_USAGE_TREE_MAX) { b->truncated = true; return; }
    if (b->j && !afe_job_pause_point(b->j)) { b->r->view_state = 3; b->r->err = ECANCELED; return; }
    DIR *dp = opendir(path);
    if (!dp) {
        b->nodes[parent].incomplete = 1;
        b->incomplete = true;
        return;
    }
    tree_entry *top = malloc(AFE_USAGE_TREE_FANOUT * sizeof *top);
    if (!top) {
        closedir(dp);
        b->incomplete = true;
        b->nodes[parent].incomplete = 1;
        return;
    }
    int n = 0;
    bool truncated = false;
    int entries = 0;
    struct dirent *de;
    for (;;) {
        errno = 0;
        de = readdir(dp);
        if (!de) {
            if (errno) {
                b->incomplete = true;
                b->nodes[parent].incomplete = 1;
            }
            break;
        }
        if (afe_is_dot_name(de->d_name)) continue;
        if (++entries % 64 == 0) {
            if (b->j && !afe_job_pause_point(b->j)) {
                b->r->view_state = 3;
                b->r->err = ECANCELED;
                free(top);
                closedir(dp);
                return;
            }
            if (entries > b->max_entries) { truncated = true; break; }
        }
        if (depth == 1 && !strcmp(b->r->path, "/") && !strcmp(de->d_name, "Volumes")) continue;
        char full[AFE_PATH_MAX];
        if (strlen(de->d_name) >= AFE_UTF8_NAME_CAP ||
            !afe_path_join_checked(full, sizeof full, path, de->d_name)) {
            b->incomplete = true;
            b->nodes[parent].incomplete = 1;
            continue;
        }
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        tree_entry e;
        memset(&e, 0, sizeof e);
        snprintf(e.name, sizeof e.name, "%s", de->d_name);
        e.is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
        if (depth >= AFE_USAGE_TREE_DEPTH && e.is_dir) truncated = true;
        e.mtime = (int64_t)st.st_mtime;
        e.protected_path = afe_usage_path_protected(full) ? 1 : 0;
        if (e.is_dir) {
            usage_rec *rec = usage_db_find(b->db, full);
            if (rec) {
                e.bytes = rec->bytes;
                e.disk = rec->disk;
                e.files = rec->files;
                e.dirs = rec->dirs;
                e.incomplete = rec->flags != REC_COMPLETE;
            } else {
                e.incomplete = 1;
                e.live_totals = 1;
            }
            uint8_t cat = classify_dir_override(full, e.name, e.protected_path != 0);
            if (cat != 255) { e.category = cat; e.cat_override = 1; }
            else e.category = 255;
        } else {
            e.bytes = (uint64_t)st.st_size;
            e.disk = (uint64_t)st.st_blocks * 512;
            e.files = 1;
            e.category = classify_file(e.name);
        }
        int pos;
        if (n < AFE_USAGE_TREE_FANOUT) {
            pos = n++;
        } else if (entry_before(&e, &top[n - 1])) {
            pos = n - 1;
            truncated = true;
        } else {
            truncated = true;
            continue;
        }
        while (pos > 0 && entry_before(&e, &top[pos - 1])) {
            top[pos] = top[pos - 1];
            pos--;
        }
        top[pos] = e;
    }
    closedir(dp);
    if (truncated && b->no_rec && b->no_rec[parent]) b->nodes[parent].incomplete = 1;
    if (truncated) b->truncated = true;

    int first_new = b->count;
    for (int i = 0; i < n; i++) tree_append_child(b, parent, &top[i]);
    free(top);
    int last_new = b->count;

    /* 待补总量的目录（索引里没有记录的，或者根本身的记录也没有）：子项都建好以后从子项汇总 */
    if (first_new >= last_new) return;
    if (depth < AFE_USAGE_TREE_DEPTH) {
        uint32_t idx = (uint32_t)first_new;
        while (idx != UINT32_MAX && (int)idx < last_new) {
            afe_usage_node *nptr = &b->nodes[idx];
            uint32_t next = nptr->next_sibling;
            if (nptr->is_dir) {
                char child[AFE_PATH_MAX];
                if (!afe_path_join_checked(child, sizeof child, path, nptr->name)) { b->incomplete = true; return; }
                tree_build_children(b, (int)idx, child, depth + 1);
                if (b->r->view_state == 3) return;
            }
            idx = next;
        }
    }
}

static void tree_sum_missing(tree_build *b, const uint8_t *no_rec) {
    for (int i = b->count - 1; i >= 0; i--) {
        afe_usage_node *n = &b->nodes[i];
        if (!n->is_dir) continue;
        uint64_t bytes = 0, disk = 0;
        uint32_t files = 0, dirs = 0;
        uint64_t cat_disk[AFE_USAGE_CAT_COUNT] = {0};
        for (uint32_t c = n->first_child; c != UINT32_MAX; c = b->nodes[c].next_sibling) {
            afe_usage_node *ch = &b->nodes[c];
            bytes += ch->bytes;
            disk += ch->disk;
            files += ch->files;
            if (ch->is_dir) dirs += 1 + ch->dirs;
            if (ch->category < AFE_USAGE_CAT_COUNT && ch->category != AFE_USAGE_CAT_ALL)
                cat_disk[ch->category] += ch->disk ? ch->disk : ch->bytes;
        }
        if (no_rec[i]) {
            n->bytes = bytes;
            n->disk = disk;
            n->files = files;
            n->dirs = dirs;
        }
        if (n->category == 255) {
            uint8_t best = AFE_USAGE_CAT_OTHER;
            uint64_t best_v = 0;
            for (int c = AFE_USAGE_CAT_MEDIA; c < AFE_USAGE_CAT_COUNT; c++) {
                if (cat_disk[c] > best_v) { best_v = cat_disk[c]; best = (uint8_t)c; }
            }
            n->category = best;
        }
    }
}

bool usage_node_path_in(const char *root, const afe_usage_node *nodes, int node, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = 0;
    int chain[AFE_USAGE_TREE_DEPTH + 4], n = 0;
    while (node > 0) {
        if (n == (int)(sizeof chain / sizeof chain[0])) return false;
        chain[n++] = node;
        node = (int)nodes[node].parent;
    }
    size_t len = strlen(root);
    if (!len || len >= cap) return false;
    memcpy(out, root, len + 1);
    while (n) {
        const char *name = nodes[chain[--n]].name;
        size_t size = strlen(name);
        bool slash = out[len - 1] != '/';
        if (!size || size + slash >= cap - len) { out[0] = 0; return false; }
        if (slash) out[len++] = '/';
        memcpy(out + len, name, size + 1);
        len += size;
    }
    return true;
}

static bool view_build_tree(usage_req *r, afe_job *j) {
    afe_usage_node *nodes = calloc(AFE_USAGE_TREE_MAX, sizeof *nodes);
    uint8_t *no_rec = calloc(AFE_USAGE_TREE_MAX, 1);
    if (!nodes || !no_rec) {
        free(nodes);
        free(no_rec);
        return false;
    }
    tree_build b = { .r = r, .j = j, .db = r->db, .nodes = nodes, .no_rec = no_rec, .count = 1, .max_entries = 16384 };
    afe_usage_node *root = &nodes[0];
    root->parent = root->first_child = root->next_sibling = UINT32_MAX;
    root->is_dir = 1;
    root->protected_path = afe_usage_path_protected(r->path) ? 1 : 0;
    snprintf(root->name, sizeof root->name, "%s", strcmp(r->path, "/") ? afe_path_last(r->path) : "/");
    uint8_t root_cat = classify_dir_override(r->path, root->name, root->protected_path != 0);
    root->category = root_cat == 255 ? 255 : root_cat;
    root->cat_override = root_cat != 255;

    usage_rec *rec = usage_db_find(r->db, r->path);
    if (!strcmp(r->path, r->root) && !rec) {
        root->incomplete = 0;
        r->tree = nodes;
        r->tree_count = 1;
        r->tree_depth = 0;
        r->tree_incomplete = false;
        r->tree_truncated = false;
        r->tree_index_missing = true;
        free(no_rec);
        return true;
    }

    DIR *probe = opendir(r->path);
    if (!probe) {
        r->view_state = 3;
        r->err = errno;
        free(nodes);
        free(no_rec);
        return false;
    }
    closedir(probe);

    if (rec) {
        root->bytes = rec->bytes;
        root->disk = rec->disk;
        root->files = rec->files;
        root->dirs = rec->dirs;
        root->incomplete = rec->flags != REC_COMPLETE;
    } else if (!strcmp(r->path, r->root) && r->meta.present) {
        root->bytes = r->meta.bytes;
        root->disk = r->meta.disk;
        root->files = r->meta.files;
        root->dirs = r->meta.dirs;
        root->incomplete = r->meta.incomplete ? 1 : 0;
    } else {
        root->incomplete = 1;
        no_rec[0] = 1;
    }

    tree_build_children(&b, 0, r->path, 1);
    if (r->view_state == 3) {
        free(nodes);
        free(no_rec);
        return false;
    }
    tree_sum_missing(&b, no_rec);
    free(no_rec);

    r->tree = nodes;
    r->tree_count = b.count;
    r->tree_depth = b.max_depth;
    r->tree_incomplete = b.incomplete || (root->incomplete != 0);
    r->tree_truncated = b.truncated;
    r->tree_index_missing = false;
    return true;
}

static void view_rows_from_tree(usage_req *r) {
    afe_usage_node *root = r->tree;
    int n = 0;
    uint64_t disk = 0, bytes = 0;
    afe_usage_node *nodes = r->tree;
    for (uint32_t c = root->first_child; c != UINT32_MAX; c = nodes[c].next_sibling) {
        disk += nodes[c].disk;
        bytes += nodes[c].bytes;
        if (n >= AFE_USAGE_ROWS_MAX) continue;
        afe_usage_row *row = &r->rows[n++];
        memset(row, 0, sizeof *row);
        snprintf(row->name, sizeof row->name, "%s", nodes[c].name);
        if (!usage_node_path_in(r->path, nodes, (int)c, row->path, sizeof row->path)) { n--; continue; }
        row->bytes = nodes[c].bytes;
        row->disk = nodes[c].disk;
        row->is_dir = nodes[c].is_dir != 0;
        row->incomplete = nodes[c].incomplete != 0;
    }
    r->row_count = n;
    r->total_disk = root->disk ? root->disk : disk;
    r->total_bytes = root->bytes ? root->bytes : bytes;
}

static void view_roots(usage_req *r) {
    uint64_t total = 0;
    int n = 0;
    for (int i = 0; i < r->monitor_count && n < AFE_USAGE_ROWS_MAX; i++) {
        afe_usage_row *row = &r->rows[n];
        const afe_usage_monitor *m = &r->monitors[i];
        snprintf(row->name, sizeof row->name, "%s", m->name[0] ? m->name : afe_path_last(m->path));
        snprintf(row->path, sizeof row->path, "%s", m->path);
        row->is_dir = true;
        usage_rec *rec = usage_db_find(r->db, m->path);
        if (rec) {
            row->bytes = rec->bytes;
            row->disk = rec->disk;
            row->incomplete = rec->flags != REC_COMPLETE;
        } else {
            afe_usage_meta mm;
            usage_meta_load(m->path, &mm);
            if (mm.present) {
                row->bytes = mm.bytes;
                row->disk = mm.disk;
                row->incomplete = mm.incomplete;
            } else {
                row->incomplete = false;
            }
        }
        total += row->disk;
        n++;
    }
    char root[AFE_PATH_MAX];
    usage_root(r->a, root, sizeof root);
    if (n < AFE_USAGE_ROWS_MAX) {
        afe_usage_row *row = &r->rows[n++];
        snprintf(row->name, sizeof row->name, "整盘");
        snprintf(row->path, sizeof row->path, "%s", root);
        row->is_dir = true;
        usage_rec *rec = usage_db_find(r->db, root);
        if (rec) {
            row->bytes = rec->bytes;
            row->disk = rec->disk;
            row->incomplete = rec->flags != REC_COMPLETE;
        } else if (r->meta.present) {
            row->bytes = r->meta.bytes;
            row->disk = r->meta.disk;
            row->incomplete = r->meta.incomplete;
        } else {
            row->incomplete = false;
        }
        total += row->disk;
    }
    r->row_count = n;
    r->total_disk = total;
    r->total_bytes = 0;
    for (int i = 0; i < n; i++) r->total_bytes += r->rows[i].bytes;
    r->view_state = 2;
}

static bool view_reconcile(usage_req *r) {
    if (!r->meta.space_total || !r->meta.space_free) return false;
    struct statvfs vfs;
    if (statvfs(r->root, &vfs) != 0) return false;
    uint64_t total = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
    uint64_t freeb = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
    if (total != r->meta.space_total) return true;
    uint64_t base = r->meta.space_free ? r->meta.space_free : 1;
    uint64_t diff = freeb > r->meta.space_free ? freeb - r->meta.space_free : r->meta.space_free - freeb;
    return diff * 100 > base * 5;
}

void usage_view_run(usage_req *r, afe_job *j) {
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    if (!r->db) { r->db = usage_db_new(); r->db_owned = true; }
    if (!r->db) { r->view_state = 3; r->err = ENOMEM; return; }
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    usage_db_use_root(r->db, r->root, NULL);
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    usage_meta_load(r->root, &r->meta);
    r->meta.stale = r->meta.present &&
                    (r->meta.dirty ||
                     usage_now_sec() - r->meta.last_complete > (int64_t)r->stale_days * 86400);
    {
        struct statvfs sv;
        /* 容量标签是卷根，测量也用卷根，保证标签和测量属于同一个文件系统 */
        const char *vp = r->root;
        if (statvfs(vp, &sv) == 0) {
            r->space_total = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
            r->space_free = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
            snprintf(r->space_root, sizeof r->space_root, "%s", r->root);
        }
    }
    if (r->level == 0) {
        view_roots(r);
        r->recon_stale = view_reconcile(r);
        if (r->recon_stale) r->meta.stale = true;
        return;
    }
    if (!view_build_tree(r, j)) {
        if (r->view_state != 3) { r->view_state = 3; r->err = ENOMEM; }
        return;
    }
    view_rows_from_tree(r);
    r->view_state = 2;
    if (!afe_job_pause_point(j)) { r->view_state = 3; r->err = ECANCELED; return; }
    r->recon_stale = view_reconcile(r);
    if (r->recon_stale) r->meta.stale = true;
}

