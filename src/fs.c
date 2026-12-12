/*
 * fs.c —— 目录读取、排序、过滤、文本格式化
 *
 * 只做两件事：把磁盘上的一个目录变成内存里的条目表，以及把条目表变成
 * "当前该显示哪些行"的视图索引。没有任何 UI 依赖，也不在帧循环里读盘。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "afe.h"

#include <dirent.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* 内存管理                                                            */
/* ------------------------------------------------------------------ */

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q && n) { fprintf(stderr, "afe: out of memory (%zu bytes)\n", n); abort(); }
    return q;
}

void afe_dir_free(afe_dir *d) {
    free(d->items);    d->items = NULL;    d->count = d->cap = 0;
    free(d->names);    d->names = NULL;    d->names_len = d->names_cap = 0;
    free(d->view);     d->view = NULL;     d->view_count = d->view_cap = 0;
    free(d->view_tmp); d->view_tmp = NULL;
    d->n_dirs = d->n_files = 0;
    d->loaded = false;
    d->have_space = false;
    d->truncated = false;
}

static afe_entry *dir_push(afe_dir *d) {
    if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 256;
        d->items = xrealloc(d->items, (size_t)d->cap * sizeof *d->items);
    }
    return &d->items[d->count++];
}

static uint32_t names_push(afe_dir *d, const char *name, size_t len) {
    if (d->names_len + len + 1 > d->names_cap) {
        size_t cap = d->names_cap ? d->names_cap : 4096;
        while (cap < d->names_len + len + 1) cap *= 2;
        d->names = xrealloc(d->names, cap);
        d->names_cap = cap;
    }
    uint32_t off = (uint32_t)d->names_len;
    memcpy(d->names + off, name, len);
    d->names[off + len] = 0;
    d->names_len += len + 1;
    return off;
}

const char *afe_entry_name(const afe_dir *d, int i) {
    if (i < 0 || i >= d->count) return "";
    return d->names + d->items[i].name_off;
}

/* ------------------------------------------------------------------ */
/* 类型判定                                                            */
/* ------------------------------------------------------------------ */

static bool ext_is(const char *ext, const char *const *list) {
    for (int i = 0; list[i]; i++) if (!strcasecmp(ext, list[i])) return true;
    return false;
}

afe_kind afe_kind_of(const char *name, bool is_dir) {
    static const char *const img[] = {"png","jpg","jpeg","gif","bmp","tif","tiff","webp","heic","heif","svg","ico","raw","cr2","dng",NULL};
    static const char *const aud[] = {"mp3","wav","flac","m4a","aac","ogg","aiff","aif","wma","opus","mid",NULL};
    static const char *const vid[] = {"mp4","mov","mkv","avi","wmv","flv","webm","m4v","mpg","mpeg","3gp",NULL};
    static const char *const arc[] = {"zip","tar","gz","tgz","bz2","xz","7z","rar","dmg","iso","pkg","jar","xz",NULL};
    static const char *const code[] = {"c","h","cpp","cc","cxx","hpp","m","mm","swift","rs","go","py","js","ts","tsx","jsx",
                                       "java","kt","rb","php","sh","bash","zsh","json","yaml","yml","toml","xml","html",
                                       "htm","css","scss","sql","pl","lua","r","vim","cmake","mk","gradle",NULL};
    static const char *const doc[] = {"txt","md","markdown","rtf","doc","docx","odt","pages","log","ini","conf","cfg",NULL};
    static const char *const sheet[] = {"xls","xlsx","csv","tsv","numbers","ods",NULL};
    static const char *const slide[] = {"ppt","pptx","key","odp",NULL};
    static const char *const font[] = {"ttf","otf","ttc","woff","woff2",NULL};

    if (is_dir) {
        size_t n = strlen(name);
        if (n > 4 && !strcasecmp(name + n - 4, ".app")) return AFE_KIND_APP;
        return AFE_KIND_FOLDER;
    }
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return AFE_KIND_FILE;
    const char *ext = dot + 1;
    if (!strcasecmp(ext, "pdf")) return AFE_KIND_PDF;
    if (ext_is(ext, img))   return AFE_KIND_IMAGE;
    if (ext_is(ext, aud))   return AFE_KIND_AUDIO;
    if (ext_is(ext, vid))   return AFE_KIND_VIDEO;
    if (ext_is(ext, arc))   return AFE_KIND_ARCHIVE;
    if (ext_is(ext, code))  return AFE_KIND_CODE;
    if (ext_is(ext, doc))   return AFE_KIND_DOC;
    if (ext_is(ext, sheet)) return AFE_KIND_SHEET;
    if (ext_is(ext, slide)) return AFE_KIND_SLIDE;
    if (ext_is(ext, font))  return AFE_KIND_FONT;
    return AFE_KIND_FILE;
}

const char *afe_kind_label(afe_kind k) {
    switch (k) {
    case AFE_KIND_FOLDER:  return "文件夹";
    case AFE_KIND_APP:     return "应用程序";
    case AFE_KIND_IMAGE:   return "图像";
    case AFE_KIND_AUDIO:   return "音频";
    case AFE_KIND_VIDEO:   return "视频";
    case AFE_KIND_ARCHIVE: return "压缩包";
    case AFE_KIND_CODE:    return "源代码";
    case AFE_KIND_DOC:     return "文稿";
    case AFE_KIND_PDF:     return "PDF";
    case AFE_KIND_SHEET:   return "表格";
    case AFE_KIND_SLIDE:   return "演示文稿";
    case AFE_KIND_FONT:    return "字体";
    case AFE_KIND_LINK:    return "替身";
    default:               return "文件";
    }
}

const char *afe_kind_icon(afe_kind k) {
    switch (k) {
    case AFE_KIND_FOLDER:  return CUI_ICON_FOLDER;
    case AFE_KIND_APP:     return CUI_ICON_PACKAGE;
    case AFE_KIND_IMAGE:   return CUI_ICON_IMAGE;
    case AFE_KIND_AUDIO:   return CUI_ICON_MUSIC;
    case AFE_KIND_VIDEO:   return CUI_ICON_VIDEO;
    case AFE_KIND_ARCHIVE: return CUI_ICON_ARCHIVE;
    case AFE_KIND_CODE:    return CUI_ICON_CODE;
    case AFE_KIND_DOC:     return CUI_ICON_FILE_TEXT;
    case AFE_KIND_PDF:     return CUI_ICON_FILE_TEXT;
    case AFE_KIND_SHEET:   return CUI_ICON_CHART_BAR;
    case AFE_KIND_SLIDE:   return CUI_ICON_LAYOUT_DASHBOARD;
    case AFE_KIND_FONT:    return CUI_ICON_TYPE;
    case AFE_KIND_LINK:    return CUI_ICON_LINK;
    default:               return CUI_ICON_FILE;
    }
}

cui_color afe_kind_color(cui_ctx *ui, afe_kind k) {
    switch (k) {
    case AFE_KIND_FOLDER:  return cui_color_of(ui, CUI_COLOR_ACCENT);
    case AFE_KIND_APP:     return cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
    case AFE_KIND_IMAGE:   return cui_color_of(ui, CUI_COLOR_SUCCESS);
    case AFE_KIND_AUDIO:   return cui_color_of(ui, CUI_COLOR_INFO);
    case AFE_KIND_VIDEO:   return cui_color_of(ui, CUI_COLOR_WARNING);
    case AFE_KIND_LINK:    return cui_color_of(ui, CUI_COLOR_INFO);
    case AFE_KIND_FILE:    return cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    default:               return cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
    }
}

/* 可执行文件不按种类画：带执行位的脚本能直接跑，要和不能跑的脚本、和一般的文件一眼分得开，
 * 所以换成终端的图标、用绿色（ls --color 里可执行文件也是绿的）。列表和图标视图都用这一对 */
const char *afe_entry_icon(const afe_entry *e) {
    return e->is_exec ? CUI_ICON_TERMINAL : afe_kind_icon((afe_kind)e->kind);
}

cui_color afe_entry_color(cui_ctx *ui, const afe_entry *e) {
    return e->is_exec ? cui_color_of(ui, CUI_COLOR_SUCCESS) : afe_kind_color(ui, (afe_kind)e->kind);
}

/* ------------------------------------------------------------------ */
/* 读目录                                                              */
/* ------------------------------------------------------------------ */

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

afe_load_status afe_dir_load(afe_dir *d, const char *path, double budget_ms) {
    afe_dir_free(d);
    if (!path || !*path) path = "/";
    snprintf(d->path, sizeof d->path, "%s", path);
    double t0 = now_ms();

    DIR *dp = opendir(d->path);
    if (!dp) {
        d->err = errno;
        d->loaded = true;
        d->load_ms = now_ms() - t0;
        return AFE_LOAD_ERROR;
    }
    /* 条目的属性用目录句柄去取（fstatat），比逐个拼完整路径再 stat 少走一遍路径解析；
     * 十万项的目录上这一项就省下一大半时间 */
    int dfd = dirfd(dp);

    struct dirent *de;
    long checked = 0;
    while ((de = readdir(dp)) != NULL) {
        const char *nm = de->d_name;
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;
        if (d->count >= AFE_MAX_ENTRIES) { d->truncated = true; break; }

        struct stat st;
        if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;

        afe_entry *e = dir_push(d);
        memset(e, 0, sizeof *e);
        size_t nl = strlen(nm);
        e->name_off = names_push(d, nm, nl);
        e->name_len = (uint32_t)nl;
        e->mtime = (int64_t)st.st_mtime;
        e->is_link = S_ISLNK(st.st_mode);
        e->is_hidden = nm[0] == '.';
#if defined(__APPLE__)
        if (st.st_flags & UF_HIDDEN) e->is_hidden = true;
#endif
        if (e->is_link) {
            /* 替身按它指向的东西来归类：指向文件夹就能进得去 */
            struct stat target;
            if (fstatat(dfd, nm, &target, 0) == 0) {
                e->is_dir = S_ISDIR(target.st_mode);
                e->size = e->is_dir ? 0 : (uint64_t)target.st_size;
                e->mtime = (int64_t)target.st_mtime;
                e->mode = (uint16_t)target.st_mode;    /* 权限也记它指向的东西的：替身自己的权限位系统不看，各台机器上也不一样 */
            }
        } else {
            e->is_dir = S_ISDIR(st.st_mode);
            e->size = e->is_dir ? 0 : (uint64_t)st.st_size;
            e->mode = (uint16_t)st.st_mode;
        }
        /* 可执行文件：普通文件，带执行位（同 ls -F 的 *、ls --color 的绿色）。文件夹都有执行位，
         * 那是"进得去"的意思，不算；指向的东西已经不在了的替身（mode 是 0）也不算 */
        e->is_exec = S_ISREG(e->mode) && (e->mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
        e->kind = (uint8_t)(e->is_link && !e->is_dir ? AFE_KIND_LINK : afe_kind_of(nm, e->is_dir));
        if (e->is_dir) d->n_dirs++; else d->n_files++;

        /* 界面线程上的时间预算：每 64 项看一次表，超了就把读了一半的丢掉，
         * 让调用方转给后台线程从头读（刚才读过的都还在系统缓存里，不亏）*/
        if (budget_ms >= 0 && (++checked & 63) == 0 && now_ms() - t0 > budget_ms) {
            closedir(dp);
            double spent = now_ms() - t0;
            afe_dir_free(d);
            snprintf(d->path, sizeof d->path, "%s", path);
            d->load_ms = spent;
            return AFE_LOAD_SLOW;
        }
    }
    closedir(dp);

    struct statvfs vfs;
    if (statvfs(d->path, &vfs) == 0) {
        d->free_bytes = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        d->total_bytes = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
        d->have_space = true;
    }

    d->loaded = true;
    d->err = 0;
    d->load_ms = now_ms() - t0;
    return AFE_LOAD_OK;
}

/* ------------------------------------------------------------------ */
/* 排序与过滤                                                          */
/* ------------------------------------------------------------------ */

/* 名称排序，同访达的规矩：忽略 ASCII 大小写，数字按数值比（"文件 2" 排在 "文件 10" 前面），
 * 其余字节按原值比。只做 ASCII 折叠，所以比 strcasecmp 快一个量级，
 * 二十万项的目录排序时这个差别是几十毫秒和零点几秒的差别 */
static int name_cmp(const char *na, const char *nb) {
    const unsigned char *a = (const unsigned char *)na, *b = (const unsigned char *)nb;
    while (*a && *b) {
        unsigned char ca = *a, cb = *b;
        if (ca >= '0' && ca <= '9' && cb >= '0' && cb <= '9') {
            while (*a == '0') a++;
            while (*b == '0') b++;
            size_t la = strspn((const char *)a, "0123456789"), lb = strspn((const char *)b, "0123456789");
            if (la != lb) return la < lb ? -1 : 1;          /* 位数多的数值大 */
            int c = memcmp(a, b, la);
            if (c) return c > 0 ? 1 : -1;
            a += la; b += lb;
            continue;
        }
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)ca - (int)cb;
        a++; b++;
    }
    return *a ? 1 : *b ? -1 : 0;
}

/* a 排在 b 前面时返回 true（已含升序/降序） */
static bool entry_before(const afe_dir *d, int a, int b, afe_sort_key key, bool desc) {
    const afe_entry *ea = &d->items[a], *eb = &d->items[b];
    /* 文件夹永远排前面，方向不影响这一条 */
    if (ea->is_dir != eb->is_dir) return ea->is_dir;
    int c = 0;
    switch (key) {
    case AFE_SORT_SIZE:  c = (ea->size > eb->size) - (ea->size < eb->size); break;
    case AFE_SORT_MTIME: c = (ea->mtime > eb->mtime) - (ea->mtime < eb->mtime); break;
    case AFE_SORT_KIND:  c = (int)ea->kind - (int)eb->kind; break;
    case AFE_SORT_MODE:  c = (int)(ea->mode & 07777) - (int)(eb->mode & 07777); break;
    default: break;
    }
    const char *na = d->names + ea->name_off, *nb = d->names + eb->name_off;
    if (!c) c = name_cmp(na, nb);
    if (!c) c = strcmp(na, nb);
    return desc ? c > 0 : c < 0;
}

/* 自底向上的归并排序（稳定）。不用 qsort 是因为它的比较函数拿不到上下文，
 * 而界面线程和后台线程可能同时在排两个目录，不能靠全局变量传参数 */
static void sort_view(afe_dir *d, int n, afe_sort_key key, bool desc) {
    int *src = d->view, *dst = d->view_tmp;
    for (int width = 1; width < n; width *= 2) {
        for (int lo = 0; lo < n; lo += 2 * width) {
            int mid = lo + width < n ? lo + width : n, hi = lo + 2 * width < n ? lo + 2 * width : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi) dst[k++] = entry_before(d, src[i], src[j], key, desc) ? src[i++] : src[j++];
            while (i < mid) dst[k++] = src[i++];
            while (j < hi)   dst[k++] = src[j++];
        }
        int *t = src; src = dst; dst = t;
    }
    if (src != d->view) memcpy(d->view, src, (size_t)n * sizeof *src);
}

static bool name_contains(const char *name, const char *needle) {
    if (!*needle) return true;
    size_t nl = strlen(needle);
    for (const char *p = name; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}

bool afe_filter_active(const afe_filter *f) {
    return f && (f->type != AFE_TYPE_ANY || f->size != AFE_SIZE_ANY || f->date != AFE_DATE_ANY);
}

static bool filter_type_matches(const afe_filter *f, const afe_entry *e, const char *name) {
    switch (f->type) {
    case AFE_TYPE_ANY: return true;
    case AFE_TYPE_FOLDER: return e->kind == AFE_KIND_FOLDER;
    case AFE_TYPE_FILE: return e->kind != AFE_KIND_FOLDER;
    case AFE_TYPE_DOCUMENT:
        return e->kind == AFE_KIND_DOC || e->kind == AFE_KIND_PDF ||
               e->kind == AFE_KIND_SHEET || e->kind == AFE_KIND_SLIDE;
    case AFE_TYPE_IMAGE: return e->kind == AFE_KIND_IMAGE;
    case AFE_TYPE_AUDIO: return e->kind == AFE_KIND_AUDIO;
    case AFE_TYPE_VIDEO: return e->kind == AFE_KIND_VIDEO;
    case AFE_TYPE_ARCHIVE: return e->kind == AFE_KIND_ARCHIVE;
    case AFE_TYPE_INSTALLER:
    case AFE_TYPE_EXTENSION: {
        if (e->kind == AFE_KIND_FOLDER) return false;
        const char *dot = strrchr(name, '.');
        if (!dot || dot == name || !dot[1]) return false;
        const char *ext = dot + 1;
        if (f->type == AFE_TYPE_EXTENSION) return strcasecmp(ext, f->extension) == 0;
        static const char *const installers[] = {"pkg", "mpkg", "dmg", "msi", "msix", "deb", "rpm", "apk", NULL};
        return ext_is(ext, installers);
    }
    }
    return false;
}

static int64_t local_midnight(cui_date date, int day_offset) {
    struct tm tm = {.tm_year = date.year - 1900, .tm_mon = date.month - 1,
                    .tm_mday = date.day + day_offset, .tm_isdst = -1};
    return (int64_t)mktime(&tm);
}

static void filter_dates(const afe_filter *f, int64_t *since, int64_t *before) {
    if (f->date == AFE_DATE_ANY) return;
    if (f->date == AFE_DATE_CUSTOM) {
        if (f->start.year) *since = local_midnight(f->start, 0);
        if (f->end.year) *before = local_midnight(f->end, 1);
        return;
    }
    time_t now = time(NULL);
    struct tm tm;
    if (!localtime_r(&now, &tm)) return;
    cui_date today = {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday};
    static const int offsets[] = {
        [AFE_DATE_TODAY] = 0, [AFE_DATE_YESTERDAY] = -1, [AFE_DATE_WEEK] = -6,
        [AFE_DATE_MONTH] = -29, [AFE_DATE_YEAR] = -364
    };
    *since = local_midnight(today, offsets[f->date]);
    *before = local_midnight(today, f->date == AFE_DATE_YESTERDAY ? 0 : 1);
}

void afe_dir_rebuild_view(afe_dir *d, afe_sort_key key, bool desc, const char *query, bool show_hidden,
                          const afe_filter *filter) {
    if (d->view_cap < d->count + 1) {
        d->view_cap = d->count + 1;
        d->view = xrealloc(d->view, (size_t)d->view_cap * sizeof *d->view);
        d->view_tmp = xrealloc(d->view_tmp, (size_t)d->view_cap * sizeof *d->view_tmp);
    }
    const afe_filter empty = {0};
    if (!filter) filter = &empty;
    static const uint64_t size_edges[] = {0, 1000000, 10000000, 100000000, 1000000000};
    uint64_t min_size = 0, max_size = UINT64_MAX;
    if (filter->size == AFE_SIZE_CUSTOM) {
        min_size = filter->min_bytes;
        max_size = filter->max_bytes;
    } else if (filter->size != AFE_SIZE_ANY) {
        min_size = size_edges[filter->size - 1];
        if (filter->size != AFE_SIZE_1GB_UP) max_size = size_edges[filter->size] - 1;
    }
    int64_t since = INT64_MIN, before = INT64_MAX;
    filter_dates(filter, &since, &before);

    int n = 0;
    for (int i = 0; i < d->count; i++) {
        const afe_entry *e = &d->items[i];
        const char *name = d->names + e->name_off;
        if (!show_hidden && e->is_hidden) continue;
        if (query && *query && !name_contains(name, query)) continue;
        if (!filter_type_matches(filter, e, name)) continue;
        if (filter->size != AFE_SIZE_ANY && (e->is_dir || e->size < min_size || e->size > max_size)) continue;
        if (e->mtime < since || e->mtime >= before) continue;
        d->view[n++] = i;
    }
    if (n > 1) sort_view(d, n, key, desc);
    d->view_count = n;
}

int afe_view_row_of_item(const afe_dir *d, int item) {
    for (int i = 0; i < d->view_count; i++) if (d->view[i] == item) return i;
    return -1;
}

/* /Volumes 下的挂载卷（跳过隐藏项和指向根卷的别名），供侧栏用 */
int afe_list_volumes(afe_place *out, int max) {
    if (max <= 0) return 0;
    DIR *dp = opendir("/Volumes");
    if (!dp) return 0;
    struct stat root;
    bool have_root = stat("/", &root) == 0;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && n < max) {
        const char *nm = de->d_name;
        if (nm[0] == '.') continue;
        char path[AFE_PATH_MAX];
        snprintf(path, sizeof path, "/Volumes/%s", nm);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        /* /Volumes/Macintosh HD 常常只是指向 / 的符号链接，别和根目录重复列 */
        if (have_root && st.st_dev == root.st_dev && st.st_ino == root.st_ino) continue;
        afe_place *pl = &out[n++];
        snprintf(pl->label, sizeof pl->label, "%s", nm);
        snprintf(pl->path, sizeof pl->path, "%s", path);
        pl->icon = CUI_ICON_SERVER;
        pl->is_volume = true;
    }
    closedir(dp);
    return n;
}

/* ------------------------------------------------------------------ */
/* 文本格式化                                                          */
/* ------------------------------------------------------------------ */

void afe_fmt_size(uint64_t bytes, char *out, size_t cap) {
    const double kb = 1024.0, mb = kb * 1024, gb = mb * 1024, tb = gb * 1024;
    double v = (double)bytes;
    if (bytes < 1024)              snprintf(out, cap, "%llu 字节", (unsigned long long)bytes);
    else if (v < mb)               snprintf(out, cap, "%.0f KB", v / kb);
    else if (v < gb)               snprintf(out, cap, "%.1f MB", v / mb);
    else if (v < tb)               snprintf(out, cap, "%.2f GB", v / gb);
    else                           snprintf(out, cap, "%.2f TB", v / tb);
}

void afe_fmt_time(int64_t t, char *out, size_t cap) {
    if (t <= 0) { snprintf(out, cap, "—"); return; }
    time_t tt = (time_t)t, now = time(NULL);
    struct tm lt, ln, ly;
    localtime_r(&tt, &lt);
    localtime_r(&now, &ln);
    time_t yest = now - 86400;
    localtime_r(&yest, &ly);

    if (lt.tm_year == ln.tm_year && lt.tm_mon == ln.tm_mon && lt.tm_mday == ln.tm_mday)
        snprintf(out, cap, "今天 %02d:%02d", lt.tm_hour, lt.tm_min);
    else if (lt.tm_year == ly.tm_year && lt.tm_mon == ly.tm_mon && lt.tm_mday == ly.tm_mday)
        snprintf(out, cap, "昨天 %02d:%02d", lt.tm_hour, lt.tm_min);
    else if (lt.tm_year == ln.tm_year)
        snprintf(out, cap, "%d月%d日 %02d:%02d", lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min);
    else
        snprintf(out, cap, "%d年%d月%d日", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
}

void afe_fmt_mode(uint16_t mode, char *out, size_t cap) {
    if (!mode) { snprintf(out, cap, "—"); return; }
    snprintf(out, cap, "%.3o", (unsigned)(mode & 07777));   /* 至少三位：没有权限的文件是 000 */
}

void afe_mode_string(mode_t mode, char out[12]) {
    char type = '-';
    if (S_ISDIR(mode)) type = 'd';
    else if (S_ISLNK(mode)) type = 'l';
    else if (S_ISBLK(mode)) type = 'b';
    else if (S_ISCHR(mode)) type = 'c';
    else if (S_ISFIFO(mode)) type = 'p';
    else if (S_ISSOCK(mode)) type = 's';
    out[0] = type;
    for (int i = 0; i < 9; i++) out[1 + i] = (mode & (0400 >> i)) ? "rwx"[i % 3] : '-';
    if (mode & S_ISUID) out[3] = (mode & S_IXUSR) ? 's' : 'S';
    if (mode & S_ISGID) out[6] = (mode & S_IXGRP) ? 's' : 'S';
    if (mode & S_ISVTX) out[9] = (mode & S_IXOTH) ? 't' : 'T';
    out[10] = 0;
}
