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

#include "fs.h"
#include "monotonic.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <time.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#endif

/* ------------------------------------------------------------------ */
/* 内存管理                                                            */
/* ------------------------------------------------------------------ */

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n);
    if (!q && n) { fprintf(stderr, "afe: out of memory (%zu bytes)\n", n); abort(); }
    return q;
}

static char ascii_fold(char c) {
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

bool afe_remove_tree(const char *root) {
    struct stat st;
    if (lstat(root, &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return unlink(root) == 0;
    if ((st.st_mode & 0700) != 0700 && chmod(root, (st.st_mode & 07777) | 0700) != 0) return false;
    DIR *dp = opendir(root);
    if (!dp) return false;
    struct dirent *de;
    bool ok = true;
    while ((de = readdir(dp)) != NULL) {
        if (afe_is_dot_name(de->d_name)) continue;
        char path[AFE_PATH_MAX];
        if (snprintf(path, sizeof path, "%s/%s", root, de->d_name) >= (int)sizeof path) { ok = false; break; }
        struct stat child;
        if (lstat(path, &child) != 0) { ok = false; break; }
        if (S_ISDIR(child.st_mode)) ok = afe_remove_tree(path);
        else ok = unlink(path) == 0;
        if (!ok) break;
    }
    closedir(dp);
    return ok && rmdir(root) == 0;
}

void afe_dir_share_entries(afe_dir *out, afe_dir *source) {
    if (!source->entry_refs) {
        source->entry_refs = xrealloc(NULL, sizeof *source->entry_refs);
        *source->entry_refs = 1;
    }
    __atomic_add_fetch(source->entry_refs, 1, __ATOMIC_RELAXED);
    *out = *source;
    out->cache_valid = false;
    out->cache_count = 0;
    out->view = out->view_tmp = NULL;
    out->view_count = out->view_cap = 0;
    out->row_of = NULL;
    out->row_of_cap = 0;
    out->name_index = NULL;
    out->name_index_cap = 0;
    out->name_index_tombs = 0;
    out->read_bytes = source->read_bytes;
    out->stat_calls = source->stat_calls;
}

void afe_dir_free(afe_dir *d) {
    if (!d->entry_refs || !__atomic_sub_fetch(d->entry_refs, 1, __ATOMIC_ACQ_REL)) {
        free(d->entry_refs);
        free(d->items);
        free(d->names);
        free(d->fold_names);
    }
    d->entry_refs = NULL;
    d->items = NULL; d->count = d->cap = 0;
    d->names = NULL; d->names_len = d->names_cap = 0;
    d->fold_names = NULL; d->fold_names_len = d->fold_names_cap = 0;
    free(d->view);     d->view = NULL;     d->view_count = d->view_cap = 0;
    free(d->view_tmp); d->view_tmp = NULL;
    free(d->row_of);   d->row_of = NULL; d->row_of_cap = 0;
    free(d->name_index); d->name_index = NULL; d->name_index_cap = 0; d->name_index_tombs = 0;
    d->n_dirs = d->n_files = d->n_links = 0;
    d->read_bytes = 0;
    d->stat_calls = 0;
    d->loaded = false;
    d->cache_valid = false;
    d->cache_count = 0;
    d->cache_since = d->cache_before = 0;
    d->have_space = false;
    d->truncated = false;
    d->root_dev = d->root_inode = 0;
}

static afe_entry *dir_push(afe_dir *d) {
    if (d->count == d->cap) {
        d->cap = d->cap ? d->cap * 2 : 256;
        d->items = xrealloc(d->items, (size_t)d->cap * sizeof *d->items);
    }
    return &d->items[d->count++];
}

static uint32_t names_push(afe_dir *d, const char *name, size_t len) {
    if (!d->fold_names && d->names_len) {
        d->fold_names_cap = d->names_cap ? d->names_cap : d->names_len;
        d->fold_names = xrealloc(NULL, d->fold_names_cap);
        for (size_t i = 0; i < d->names_len; i++)
            d->fold_names[i] = (char)((d->names[i] >= 'A' && d->names[i] <= 'Z')
                                      ? d->names[i] + 32 : d->names[i]);
        d->fold_names_len = d->names_len;
    }
    if (d->names_len + len + 1 > d->names_cap) {
        size_t cap = d->names_cap ? d->names_cap : 4096;
        while (cap < d->names_len + len + 1) cap *= 2;
        d->names = xrealloc(d->names, cap);
        d->fold_names = xrealloc(d->fold_names, cap);
        d->names_cap = cap;
        d->fold_names_cap = cap;
    }
    uint32_t off = (uint32_t)d->names_len;
    memcpy(d->names + off, name, len);
    d->names[off + len] = 0;
    for (size_t i = 0; i < len; i++)
        d->fold_names[off + i] = (char)((name[i] >= 'A' && name[i] <= 'Z')
                                        ? name[i] + 32 : name[i]);
    d->fold_names[off + len] = 0;
    d->names_len += len + 1;
    d->fold_names_len = d->names_len;
    return off;
}

const char *afe_entry_name(const afe_dir *d, int i) {
    if (i < 0 || i >= d->count) return "";
    return d->names + d->items[i].name_off;
}

const char *afe_entry_subdir(const afe_dir *d, int i) {
    if (i < 0 || i >= d->count || !d->items[i].subdir_len) return "";
    return d->names + d->items[i].subdir_off;
}

int afe_entry_depth(const afe_dir *d, int i) {
    return i < 0 || i >= d->count ? 0 : d->items[i].depth;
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

/* ------------------------------------------------------------------ */
/* 读目录                                                              */
/* ------------------------------------------------------------------ */

#define AFE_BULK_BUF (32u * 1024u)
/* 很大的目录（实测 20 万项）getattrlistbulk 会比 readdir + fstatat 慢一点，
 * 先问一下条目数，超过这个门槛就不走批量接口。 */
#define AFE_BULK_MAX_ENTRIES 131072u

struct afe_dir_iter {
    int fd;
    DIR *dir;
    bool bulk;
    bool eof;
    bool io_error;
    int iter_errno;
    int count, index;
    char *next;
    char buf[];
};

#if defined(__APPLE__)
static uint16_t bulk_mode(uint32_t objtype, uint32_t access, bool *ok) {
    uint32_t type = 0;
    switch (objtype) {
    case AFE_OBJ_REG:  type = S_IFREG; break;
    case AFE_OBJ_DIR:  type = S_IFDIR; break;
    case AFE_OBJ_BLK:  type = S_IFBLK; break;
    case AFE_OBJ_CHR:  type = S_IFCHR; break;
    case AFE_OBJ_LNK:  type = S_IFLNK; break;
    case AFE_OBJ_SOCK: type = S_IFSOCK; break;
    case AFE_OBJ_FIFO: type = S_IFIFO; break;
    default:    *ok = false; return 0;
    }
    *ok = true;
    return (uint16_t)(type | (access & 07777u));
}

static void bulk_attrlist(struct attrlist *al) {
    memset(al, 0, sizeof *al);
    al->bitmapcount = ATTR_BIT_MAP_COUNT;
    al->commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME |
                     ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_MODTIME |
                     ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS | ATTR_CMN_FILEID;
    al->dirattr = ATTR_DIR_MOUNTSTATUS;
    al->fileattr = ATTR_FILE_LINKCOUNT | ATTR_FILE_ALLOCSIZE | ATTR_FILE_DATALENGTH;
}

static bool bulk_parse_entry(char *entry, size_t avail, afe_dirent_meta *out) {
    if (avail < 4 + sizeof(attribute_set_t)) return false;
    uint32_t len;
    memcpy(&len, entry, sizeof len);
    if (len < 4 + sizeof(attribute_set_t) || len > avail) return false;

    attribute_set_t returned;
    memcpy(&returned, entry + 4, sizeof returned);
    char *p = entry + 4 + sizeof returned;
    char *end = entry + len;
    uint32_t err = 0;
    if (returned.commonattr & ATTR_CMN_ERROR) {
        if ((size_t)(end - p) < sizeof err) return false;
        memcpy(&err, p, sizeof err);
        p += sizeof err;
    }

    const char *name = NULL;
    size_t name_len = 0;
    if (returned.commonattr & ATTR_CMN_NAME) {
        if ((size_t)(end - p) < sizeof(attrreference_t)) return false;
        char *refp = p;
        attrreference_t ref;
        memcpy(&ref, p, sizeof ref);
        p += sizeof ref;
        char *data = refp + ref.attr_dataoffset;
        size_t bytes = (size_t)ref.attr_length;
        if (ref.attr_dataoffset < 0 || data < entry || data > end || bytes > (size_t)(end - data))
            return false;
        name = data;
        while (name_len < bytes && data[name_len]) name_len++;
        if (name_len == bytes) return false;
    }

    dev_t dev = 0;
    bool have_dev = false;
    if (returned.commonattr & ATTR_CMN_DEVID) {
        if ((size_t)(end - p) < sizeof dev) return false;
        memcpy(&dev, p, sizeof dev);
        p += sizeof dev;
        have_dev = true;
    }
    fsobj_type_t objtype = 0;
    bool have_type = false;
    if (returned.commonattr & ATTR_CMN_OBJTYPE) {
        if ((size_t)(end - p) < sizeof objtype) return false;
        memcpy(&objtype, p, sizeof objtype);
        p += sizeof objtype;
        have_type = true;
    }
    struct timespec mtime = {0, 0};
    bool have_mtime = false;
    if (returned.commonattr & ATTR_CMN_MODTIME) {
        if ((size_t)(end - p) < sizeof mtime) return false;
        memcpy(&mtime, p, sizeof mtime);
        p += sizeof mtime;
        have_mtime = true;
    }
    uint32_t access = 0;
    bool have_access = false;
    if (returned.commonattr & ATTR_CMN_ACCESSMASK) {
        if ((size_t)(end - p) < sizeof access) return false;
        memcpy(&access, p, sizeof access);
        p += sizeof access;
        have_access = true;
    }
    uint32_t flags = 0;
    bool have_flags = false;
    if (returned.commonattr & ATTR_CMN_FLAGS) {
        if ((size_t)(end - p) < sizeof flags) return false;
        memcpy(&flags, p, sizeof flags);
        p += sizeof flags;
        have_flags = true;
    }
    uint64_t ino = 0;
    bool have_ino = false;
    if (returned.commonattr & ATTR_CMN_FILEID) {
        if ((size_t)(end - p) < sizeof ino) return false;
        memcpy(&ino, p, sizeof ino);
        p += sizeof ino;
        have_ino = true;
    }
    uint32_t mount_status = 0;
    bool have_mount_status = false;
    if (returned.dirattr & ATTR_DIR_MOUNTSTATUS) {
        if ((size_t)(end - p) < sizeof mount_status) return false;
        memcpy(&mount_status, p, sizeof mount_status);
        p += sizeof mount_status;
        have_mount_status = true;
    }
    uint32_t nlink = 0;
    bool have_nlink = false;
    if (returned.fileattr & ATTR_FILE_LINKCOUNT) {
        if ((size_t)(end - p) < sizeof nlink) return false;
        memcpy(&nlink, p, sizeof nlink);
        p += sizeof nlink;
        have_nlink = true;
    }
    off_t alloc = 0;
    bool have_alloc = false;
    if (returned.fileattr & ATTR_FILE_ALLOCSIZE) {
        if ((size_t)(end - p) < sizeof alloc) return false;
        memcpy(&alloc, p, sizeof alloc);
        p += sizeof alloc;
        have_alloc = true;
    }
    off_t size = 0;
    bool have_size = false;
    if (returned.fileattr & ATTR_FILE_DATALENGTH) {
        if ((size_t)(end - p) < sizeof size) return false;
        memcpy(&size, p, sizeof size);
        p += sizeof size;
        have_size = true;
    }

    memset(out, 0, sizeof *out);
    out->name = name;
    out->name_len = (uint32_t)name_len;
    out->objtype = (uint32_t)objtype;
    out->flags = flags;
    out->has_flags = have_flags;
    out->nlink = nlink;
    out->has_nlink = have_nlink;
    out->dev = (uint64_t)dev;
    out->ino = ino;
    out->has_identity = have_ino && have_dev;
    out->size = size >= 0 && have_size ? (uint64_t)size : 0;
    out->has_size = have_size;
    out->alloc = alloc >= 0 && have_alloc ? (uint64_t)alloc : 0;
    out->has_alloc = have_alloc;
    out->mtime_sec = (int64_t)mtime.tv_sec;
    out->mtime_nsec = (int64_t)mtime.tv_nsec;
    out->err = (int)err;
    out->from_bulk = true;
    bool mode_ok = false;
    if (have_type && have_access) out->mode = bulk_mode(objtype, access, &mode_ok);
    /* 挂载点和 firmlink 在 bulk 结果里给的是底层挂载目录 / 链接自身的属性，
     * 与按路径 fstatat 的结果不同；这两类条目交给调用方逐项查询。 */
    bool special_dir = have_mount_status &&
                       (mount_status & (DIR_MNTSTATUS_MNTPOINT | DIR_MNTSTATUS_TRIGGER));
    if (have_flags && (flags & SF_FIRMLINK)) special_dir = true;
    out->valid = err == 0 && have_type && have_access && have_mtime && mode_ok && !special_dir;
    return true;
}

static int bulk_fetch(afe_dir_iter *it) {
    struct attrlist al;
    bulk_attrlist(&al);
    int n = getattrlistbulk(it->fd, &al, it->buf, AFE_BULK_BUF, 0);
    if (n < 0) {
        it->io_error = true;
        it->iter_errno = errno;
        it->eof = true;
        return -1;
    }
    it->count = n;
    it->index = 0;
    it->next = it->buf;
    if (n == 0) it->eof = true;
    return n;
}

typedef struct {
    uint32_t len;
    attribute_set_t returned;
    uint32_t count;
} __attribute__((aligned(8))) bulk_dir_count;

static bool bulk_entry_count(int fd, uint32_t *count) {
    struct attrlist al;
    memset(&al, 0, sizeof al);
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS;
    al.dirattr = ATTR_DIR_ENTRYCOUNT;
    bulk_dir_count r;
    memset(&r, 0, sizeof r);
    if (fgetattrlist(fd, &al, &r, sizeof r, 0) != 0) return false;
    if (!(r.returned.dirattr & ATTR_DIR_ENTRYCOUNT) ||
        r.len < offsetof(bulk_dir_count, count) + sizeof r.count)
        return false;
    *count = r.count;
    return true;
}
#endif

static uint16_t dtype_mode(unsigned char dtype) {
    switch (dtype) {
    case DT_DIR:  return S_IFDIR;
    case DT_REG:  return S_IFREG;
    case DT_LNK:  return S_IFLNK;
    case DT_BLK:  return S_IFBLK;
    case DT_CHR:  return S_IFCHR;
    case DT_FIFO: return S_IFIFO;
    case DT_SOCK: return S_IFSOCK;
    default:      return 0;
    }
}

afe_dir_iter *afe_dir_iter_open_fd(int fd) {
    if (fd < 0) { errno = EINVAL; return NULL; }
    int scan = openat(fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0) {
        int err = errno;
        close(fd);
        errno = err;
        return NULL;
    }
    afe_dir_iter *it = malloc(sizeof *it + AFE_BULK_BUF);
    if (!it) { close(fd); close(scan); errno = ENOMEM; return NULL; }
    memset(it, 0, sizeof *it);
    it->fd = fd;
#if defined(__APPLE__)
    uint32_t entries = 0;
    it->bulk = !(bulk_entry_count(fd, &entries) && entries > AFE_BULK_MAX_ENTRIES);
    if (it->bulk && bulk_fetch(it) < 0) {
        /* 有些文件系统（网络卷、外置卷）不支持 getattrlistbulk：换成独立描述符逐项 fstatat */
        close(it->fd);
        it->fd = scan;
        it->bulk = false;
        it->io_error = false;
        it->eof = false;
        it->dir = fdopendir(scan);
        if (!it->dir) {
            int err = errno;
            close(scan);
            free(it);
            errno = err;
            return NULL;
        }
        it->fd = dirfd(it->dir);
    } else if (!it->bulk) {
        close(it->fd);
        it->fd = scan;
        it->dir = fdopendir(scan);
        if (!it->dir) {
            int err = errno;
            close(scan);
            free(it);
            errno = err;
            return NULL;
        }
        it->fd = dirfd(it->dir);
    }
    if (it->bulk) close(scan);          /* 批量接口直接用 fd，scan 只是回退时用 */
#else
    it->bulk = false;
    close(fd);
    it->fd = scan;
    it->dir = fdopendir(scan);
    if (!it->dir) { close(scan); free(it); return NULL; }
    it->fd = dirfd(it->dir);
#endif
    return it;
}

afe_dir_iter *afe_dir_iter_open(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return NULL;
    return afe_dir_iter_open_fd(fd);
}

int afe_dir_iter_dirfd(const afe_dir_iter *it) { return it ? it->fd : -1; }
bool afe_dir_iter_error(const afe_dir_iter *it) { return it && it->io_error; }
int afe_dir_iter_errno(const afe_dir_iter *it) { return it ? it->iter_errno : 0; }

afe_iter_status afe_dir_iter_next(afe_dir_iter *it, afe_dirent_meta *out) {
    if (!it || it->eof) return AFE_ITER_END;
    memset(out, 0, sizeof *out);
#if defined(__APPLE__)
    if (it->bulk) {
        for (;;) {
            if (it->index >= it->count) {
                int n = bulk_fetch(it);
                if (n < 0) return AFE_ITER_ERROR;
                if (n == 0) return AFE_ITER_END;
            }
            char *entry = it->next;
            size_t avail = (size_t)(it->buf + AFE_BULK_BUF - entry);
            uint32_t len = 0;
            if (avail >= sizeof len) memcpy(&len, entry, sizeof len);
            if (len < 4 + sizeof(attribute_set_t) || len > avail) {
                it->io_error = true;
                it->iter_errno = EIO;
                it->eof = true;
                return AFE_ITER_ERROR;
            }
            it->next = entry + len;
            it->index++;
            afe_dirent_meta meta;
            if (!bulk_parse_entry(entry, avail, &meta)) {
                it->io_error = true;
                it->iter_errno = EIO;
                it->eof = true;
                return AFE_ITER_ERROR;
            }
            if (!meta.name || !meta.name[0] || afe_is_dot_name(meta.name)) continue;
            *out = meta;
            return AFE_ITER_ENTRY;
        }
    }
#endif
    struct dirent *de;
    errno = 0;
    while ((de = readdir(it->dir)) != NULL) {
        if (afe_is_dot_name(de->d_name)) continue;
        memset(out, 0, sizeof *out);
        out->name = de->d_name;
        out->name_len = (uint32_t)strlen(de->d_name);
        out->mode = dtype_mode(de->d_type);
        switch (de->d_type) {
        case DT_DIR:  out->objtype = AFE_OBJ_DIR; break;
        case DT_REG:  out->objtype = AFE_OBJ_REG; break;
        case DT_LNK:  out->objtype = AFE_OBJ_LNK; break;
        case DT_BLK:  out->objtype = AFE_OBJ_BLK; break;
        case DT_CHR:  out->objtype = AFE_OBJ_CHR; break;
        case DT_FIFO: out->objtype = AFE_OBJ_FIFO; break;
        case DT_SOCK: out->objtype = AFE_OBJ_SOCK; break;
        default: break;
        }
        out->from_bulk = false;
        out->valid = false;
        return AFE_ITER_ENTRY;
    }
    if (errno != 0) {
        it->io_error = true;
        it->iter_errno = errno;
        return AFE_ITER_ERROR;
    }
    it->eof = true;
    return AFE_ITER_END;
}

void afe_dir_iter_close(afe_dir_iter *it) {
    if (!it) return;
    if (it->dir) closedir(it->dir);
    else if (it->fd >= 0) close(it->fd);
    free(it);
}

afe_load_status afe_dir_load(afe_dir *d, const char *path, double budget_ms) {
    return afe_dir_load_cancelable(d, path, budget_ms, NULL);
}

static bool cancelled(const volatile int *flag) {
    return flag && __atomic_load_n(flag, __ATOMIC_RELAXED);
}

/* path 是不是 root 本身或在 root 下面（按路径边界判断，/a/bc 不算在 /a/b 下面）。 */
static bool path_within(const char *path, const char *root, size_t root_len) {
    if (strncmp(path, root, root_len)) return false;
    return path[root_len] == 0 || path[root_len] == '/' || (root_len == 1 && root[0] == '/');
}

/* 把一条绝对路径变成相对 $HOME 的路径；不在家目录下时相对文件系统根。
 * 只做一次，结果放进 afe_dir 的名字池，界面和排序都直接读指针。 */
static void relative_path(const char *path, char *out, size_t cap, int *depth) {
    const char *home = getenv("HOME");
    const char *rel = path;
    size_t home_len = 0;
    if (home && *home) {
        home_len = strlen(home);
        while (home_len > 1 && home[home_len - 1] == '/') home_len--;
    }
    if (home_len && path_within(path, home, home_len)) {
        rel = path + home_len;
        while (*rel == '/') rel++;
    } else if (path[0] == '/') {
        rel = path + 1;
        while (*rel == '/') rel++;
    }
    if (!*rel) {
        snprintf(out, cap, ".");
        *depth = 0;
        return;
    }
    snprintf(out, cap, "%s", rel);
    int n = 0;
    for (const char *p = rel; *p; p++)
        if (*p != '/' && (p == rel || p[-1] == '/')) n++;
    *depth = n;
}

static void path_normalize_segments(char *path) {
    char *read = path;
    const bool absolute = *read == '/';
    const size_t root = absolute ? 1 : 0;
    size_t write = root;
    while (*read) {
        while (*read == '/') read++;
        if (!*read) break;
        char *start = read;
        while (*read && *read != '/') read++;
        size_t len = (size_t)(read - start);
        if (len == 1 && start[0] == '.') continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (write == root) {
                if (!absolute) {
                    if (write) path[write++] = '/';
                    memmove(path + write, start, len);
                    write += len;
                }
                continue;
            }
            size_t segment = write;
            while (segment > root && path[segment - 1] != '/') segment--;
            if (!absolute && write - segment == 2 && path[segment] == '.' && path[segment + 1] == '.') {
                path[write++] = '/';
                memmove(path + write, start, len);
                write += len;
                continue;
            }
            write = segment;
            if (write > root) write--;
            continue;
        }
        if (write > root) path[write++] = '/';
        memmove(path + write, start, len);
        write += len;
    }
    if (!absolute && write == 0) path[write++] = '.';
    path[write] = 0;
}

static uint32_t stat_mtime_nsec(const struct stat *st) {
#if defined(__APPLE__)
    return (uint32_t)st->st_mtimespec.tv_nsec;
#else
    return (uint32_t)st->st_mtim.tv_nsec;
#endif
}

afe_load_status afe_dir_load_cancelable(afe_dir *d, const char *path, double budget_ms, const volatile int *cancel) {
    afe_dir_free(d);
    if (cancelled(cancel)) return AFE_LOAD_CANCELLED;
    if (!path || !*path) path = "/";
    /* 重新加载当前目录时 path 可以直接指向 d->path。 */
    if (path != d->path) snprintf(d->path, sizeof d->path, "%s", path);
    double t0 = afe_now_ms();

    afe_dir_iter *it = afe_dir_iter_open(d->path);
    if (!it) {
        d->err = errno;
        d->loaded = true;
        d->load_ms = afe_now_ms() - t0;
        return AFE_LOAD_ERROR;
    }
    /* 条目的属性用目录句柄去取（bulk 或 fstatat），比逐个拼完整路径再 stat 少走一遍路径解析；
     * 十万项的目录上这一项就省下一大半时间 */
    int dfd = afe_dir_iter_dirfd(it);
    struct stat root_st;
    if (fstat(dfd, &root_st) == 0) {
        d->root_dev = (uint64_t)root_st.st_dev;
        d->root_inode = (uint64_t)root_st.st_ino;
    }

    long checked = 0;
    uint64_t read_bytes = 0, stat_calls = 0;
    afe_dirent_meta meta;
    afe_iter_status st = AFE_ITER_END;
    while (!cancelled(cancel)) {
        st = afe_dir_iter_next(it, &meta);
        if (st != AFE_ITER_ENTRY) break;
        const char *nm = meta.name;
        if (d->count >= AFE_MAX_ENTRIES) { d->truncated = true; break; }

        bool from_bulk = meta.from_bulk && meta.valid && meta.err == 0 && meta.has_flags &&
                         (S_ISDIR(meta.mode) || S_ISLNK(meta.mode) || meta.has_size);
        uint16_t mode = 0;
        bool is_link = false, is_dir = false, hidden = nm[0] == '.';
        uint64_t size = 0;
        int64_t mtime = 0;
        uint32_t mtime_nsec;
        if (from_bulk) {
            mode = meta.mode;
            is_link = S_ISLNK(mode);
            is_dir = S_ISDIR(mode);
            size = is_dir ? 0 : meta.size;
            mtime = meta.mtime_sec;
            mtime_nsec = (uint32_t)meta.mtime_nsec;
#if defined(__APPLE__)
            if (meta.flags & UF_HIDDEN) hidden = true;
#endif
        } else {
            struct stat st;
            stat_calls++;
            if (fstatat(dfd, nm, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            mode = (uint16_t)st.st_mode;
            is_link = S_ISLNK(st.st_mode);
            is_dir = S_ISDIR(st.st_mode);
            size = is_dir ? 0 : (uint64_t)st.st_size;
            mtime = (int64_t)st.st_mtime;
            mtime_nsec = stat_mtime_nsec(&st);
#if defined(__APPLE__)
            if (st.st_flags & UF_HIDDEN) hidden = true;
#endif
        }
        read_bytes += (uint64_t)(meta.name_len + 1);

        afe_entry *e = dir_push(d);
        memset(e, 0, sizeof *e);
        size_t nl = meta.name_len;
        e->name_off = names_push(d, nm, nl);
        e->name_len = (uint32_t)nl;
        e->mtime = mtime;
        e->mtime_nsec = mtime_nsec;
        e->is_link = is_link;
        e->is_hidden = hidden;
        if (e->is_link) {
            /* 替身按它指向的东西来归类：指向文件夹就能进得去 */
            struct stat target;
            stat_calls++;
            if (fstatat(dfd, nm, &target, 0) == 0) {
                e->is_dir = S_ISDIR(target.st_mode);
                e->size = e->is_dir ? 0 : (uint64_t)target.st_size;
                e->mtime = (int64_t)target.st_mtime;
                e->mtime_nsec = stat_mtime_nsec(&target);
                e->mode = (uint16_t)target.st_mode;    /* 权限也记它指向的东西的：替身自己的权限位系统不看，各台机器上也不一样 */
            }
        } else {
            e->is_dir = is_dir;
            e->size = size;
            e->mode = mode;
        }
        /* 可执行文件：普通文件，带执行位（同 ls -F 的 *、ls --color 的绿色）。文件夹都有执行位，
         * 那是"进得去"的意思，不算；指向的东西已经不在了的替身（mode 是 0）也不算 */
        e->is_exec = S_ISREG(e->mode) && (e->mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
        e->kind = (uint8_t)(e->is_link && !e->is_dir ? AFE_KIND_LINK : afe_kind_of(nm, e->is_dir));
        if (e->is_dir) d->n_dirs++; else d->n_files++;
        if (e->is_link) d->n_links++;

        /* 界面线程上的时间预算：每 64 项看一次表，超了就把读了一半的丢掉，
         * 让调用方转给后台线程从头读（刚才读过的都还在系统缓存里，不亏）*/
        if (budget_ms >= 0 && (++checked & 63) == 0 && afe_now_ms() - t0 > budget_ms) {
            afe_dir_iter_close(it);
            double spent = afe_now_ms() - t0;
            afe_dir_free(d);
            d->load_ms = spent;
            return AFE_LOAD_SLOW;
        }
    }
    int iter_err = st == AFE_ITER_ERROR ? afe_dir_iter_errno(it) : 0;
    afe_dir_iter_close(it);
    if (cancelled(cancel)) {
        afe_dir_free(d);
        return AFE_LOAD_CANCELLED;
    }
    if (st == AFE_ITER_ERROR) {
        d->err = iter_err ? iter_err : EIO;
        d->loaded = true;
        d->load_ms = afe_now_ms() - t0;
        d->read_bytes = read_bytes;
        d->stat_calls = stat_calls;
        return AFE_LOAD_ERROR;
    }

    /* 快照阶段就把“所在子目录”和层数算好：同一目录里的条目共用一份字符串，
     * 十万项也不会在界面线程上逐个拼路径。这个偏移也是 AFE_SORT_SUBDIR 的排序键。 */
    char subdir[AFE_PATH_MAX];
    char normalized[AFE_PATH_MAX];
    snprintf(subdir, sizeof subdir, "%s", ".");
    int depth = 0;
    if (d->path[0] != '/') {
        char cwd[AFE_PATH_MAX];
        if (!getcwd(cwd, sizeof cwd)) goto metadata_error;
        size_t used = strlen(cwd);
        if (used + 1 + strlen(d->path) >= sizeof normalized) {
            goto metadata_error;
        }
        memcpy(normalized, cwd, used + 1);
        normalized[used] = '/';
        memcpy(normalized + used + 1, d->path, strlen(d->path) + 1);
    } else {
        size_t used = strlen(d->path);
        if (used >= sizeof normalized) goto metadata_error;
        memcpy(normalized, d->path, used + 1);
    }
    path_normalize_segments(normalized);
    relative_path(normalized, subdir, sizeof subdir, &depth);
    uint32_t subdir_off = names_push(d, subdir, strlen(subdir));
    uint32_t subdir_len = (uint32_t)strlen(subdir);
    for (int i = 0; i < d->count; i++) {
        d->items[i].subdir_off = subdir_off;
        d->items[i].subdir_len = subdir_len;
        d->items[i].depth = (uint16_t)(depth > UINT16_MAX ? UINT16_MAX : depth);
    }
    (void)subdir_off;

metadata_error:;
    struct statvfs vfs;
    if (statvfs(d->path, &vfs) == 0) {
        d->free_bytes = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        d->total_bytes = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
        d->have_space = true;
    }

    d->loaded = true;
    d->err = 0;
    d->load_ms = afe_now_ms() - t0;
    d->read_bytes = read_bytes;
    d->stat_calls = stat_calls;
    return AFE_LOAD_OK;
}

static void dir_remove_at(afe_dir *d, int item) {
    if (d->items[item].is_dir) d->n_dirs--;
    else d->n_files--;
    if (d->items[item].is_link) d->n_links--;
    memmove(d->items + item, d->items + item + 1,
            (size_t)(d->count - item - 1) * sizeof *d->items);
    d->count--;
}

/* 名字 -> 条目下标。条目多的时候，一个事件批次里逐项线性找名字太慢。 */
#define NAME_INDEX_TOMB (-2)

static uint64_t name_hash(const char *s) {
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ull;
    }
    return h;
}

static bool name_index_build(afe_dir *d) {
    int cap = 64;
    while (cap < d->count * 2 + 1) cap *= 2;
    free(d->name_index);
    int *index = xrealloc(NULL, (size_t)cap * sizeof *index);
    for (int i = 0; i < cap; i++) index[i] = -1;
    d->name_index = index;
    d->name_index_cap = cap;
    d->name_index_tombs = 0;
    for (int i = 0; i < d->count; i++) {
        uint64_t h = name_hash(afe_entry_name(d, i)) & (uint64_t)(cap - 1);
        while (index[h] >= 0) h = (h + 1) & (uint64_t)(cap - 1);
        index[h] = i;
    }
    return true;
}

static int name_index_find(const afe_dir *d, const char *name) {
    if (!d->name_index) return -1;
    uint64_t h = name_hash(name) & (uint64_t)(d->name_index_cap - 1);
    for (int probes = 0; probes < d->name_index_cap; probes++) {
        int item = d->name_index[h];
        if (item == -1) return -1;
        if (item >= 0 && !strcmp(afe_entry_name(d, item), name)) return item;
        h = (h + 1) & (uint64_t)(d->name_index_cap - 1);
    }
    return -1;                       /* 墓碑把空槽吃光了：当作没找到，别在这里转圈 */
}

static void name_index_insert(afe_dir *d, int item) {
    /* item 必须已经追加到 d->items，且 d->count 已包含它。触发重建时 name_index_build
     * 覆盖 d->count 全部条目、已经包含这一项，所以直接返回，不能再补插一次。 */
    if (!d->name_index) {
        if (d->count < 32) return;
        name_index_build(d);
        return;
    }
    if ((d->count + d->name_index_tombs + 1) * 2 > d->name_index_cap) {
        name_index_build(d);
        return;
    }
    uint64_t h = name_hash(afe_entry_name(d, item)) & (uint64_t)(d->name_index_cap - 1);
    int probes = 0;
    while (d->name_index[h] >= 0 && probes++ < d->name_index_cap)
        h = (h + 1) & (uint64_t)(d->name_index_cap - 1);
    if (probes >= d->name_index_cap) {
        name_index_build(d);
        return;
    }
    if (d->name_index[h] == NAME_INDEX_TOMB) d->name_index_tombs--;
    d->name_index[h] = item;
}

static void name_index_remove(afe_dir *d, int item, const char *name) {
    if (!d->name_index) return;
    uint64_t h = name_hash(name) & (uint64_t)(d->name_index_cap - 1);
    for (int probes = 0; probes < d->name_index_cap; probes++) {
        if (d->name_index[h] == item) break;
        if (d->name_index[h] == -1) return;
        h = (h + 1) & (uint64_t)(d->name_index_cap - 1);
        if (probes + 1 == d->name_index_cap) return;
    }
    d->name_index[h] = NAME_INDEX_TOMB;
    d->name_index_tombs++;
    for (int i = 0; i < d->name_index_cap; i++)
        if (d->name_index[i] > item) d->name_index[i]--;
}

static int dir_find_name(const afe_dir *d, const char *name) {
    if (d->name_index) return name_index_find(d, name);
    for (int i = 0; i < d->count; i++)
        if (!strcmp(afe_entry_name(d, i), name)) return i;
    return -1;
}

static void dir_fill_entry(afe_dir *d, afe_entry *e, const char *name,
                           const struct stat *st, const struct stat *target,
                           uint32_t subdir_off, uint16_t depth, uint32_t name_off) {
    size_t len = strlen(name);
    memset(e, 0, sizeof *e);
    e->name_off = name_off == UINT32_MAX ? names_push(d, name, len) : name_off;
    e->name_len = (uint32_t)len;
    e->subdir_off = subdir_off;
    e->subdir_len = (uint32_t)strlen(d->names + subdir_off);
    e->depth = depth;
    e->mtime = (int64_t)st->st_mtime;
    e->mtime_nsec = stat_mtime_nsec(st);
    e->is_link = S_ISLNK(st->st_mode);
    e->is_hidden = name[0] == '.';
#if defined(__APPLE__)
    if (st->st_flags & UF_HIDDEN) e->is_hidden = true;
#endif
    if (e->is_link) {
        if (target) {
            e->is_dir = S_ISDIR(target->st_mode);
            e->size = e->is_dir ? 0 : (uint64_t)target->st_size;
            e->mtime = (int64_t)target->st_mtime;
            e->mtime_nsec = stat_mtime_nsec(target);
            e->mode = (uint16_t)target->st_mode;
        }
    } else {
        e->is_dir = S_ISDIR(st->st_mode);
        e->size = e->is_dir ? 0 : (uint64_t)st->st_size;
        e->mode = (uint16_t)st->st_mode;
    }
    e->is_exec = S_ISREG(e->mode) && (e->mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
    e->kind = (uint8_t)(e->is_link && !e->is_dir ? AFE_KIND_LINK : afe_kind_of(name, e->is_dir));
    if (e->is_dir) d->n_dirs++; else d->n_files++;
    if (e->is_link) d->n_links++;
}

static bool dir_subdir_meta(afe_dir *d, uint32_t *off, uint16_t *depth) {
    char subdir[AFE_PATH_MAX], normalized[AFE_PATH_MAX];
    if (d->count > 0) {
        *off = d->items[0].subdir_off;
        *depth = d->items[0].depth;
        return true;
    }
    int level = 0;
    if (d->path[0] != '/') {
        char cwd[AFE_PATH_MAX];
        if (!getcwd(cwd, sizeof cwd) ||
            snprintf(normalized, sizeof normalized, "%s/%s", cwd, d->path) >= (int)sizeof normalized)
            return false;
    } else {
        snprintf(normalized, sizeof normalized, "%s", d->path);
    }
    path_normalize_segments(normalized);
    relative_path(normalized, subdir, sizeof subdir, &level);
    *off = names_push(d, subdir, strlen(subdir));
    *depth = (uint16_t)(level > UINT16_MAX ? UINT16_MAX : level);
    return true;
}

bool afe_dir_patch_apply_begin(afe_dir *d) {
    if (!d || !d->loaded || d->err || d->truncated) return false;
    /* 后台索引任务还共享着这份条目表时不能原地改：它会同时读 items/names。 */
    if (d->entry_refs && __atomic_load_n(d->entry_refs, __ATOMIC_ACQUIRE) > 1)
        return false;
    /* 删除只挪下标，名字池里的旧名字还留着。历史变更太多时回退重读，
     * 让整份快照重新分配，避免内存随总变更次数一直涨。 */
    if (d->names_len > 64 * 1024) {
        size_t live = 0;
        for (int i = 0; i < d->count; i++) live += d->items[i].name_len + 1;
        if (d->count && d->items[0].subdir_len) live += d->items[0].subdir_len + 1;
        if (d->names_len > live * 2) return false;
    }
    if (!d->name_index && d->count >= 32) name_index_build(d);
    if (d->name_index && (d->count + d->name_index_tombs + 1) * 2 > d->name_index_cap)
        name_index_build(d);
    return true;
}

bool afe_dir_patch_begin(afe_dir *d, afe_patch_ctx *ctx) {
    ctx->fd = -1;
    if (!afe_dir_patch_apply_begin(d)) return false;

    int fd = open(d->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat root_st;
    bool same_root = fstat(fd, &root_st) == 0 &&
                     d->root_dev == (uint64_t)root_st.st_dev &&
                     d->root_inode == (uint64_t)root_st.st_ino;
    if (!same_root) {
        close(fd);
        return false;
    }
    ctx->fd = fd;
    return true;
}

void afe_dir_patch_end(afe_patch_ctx *ctx) {
    if (ctx && ctx->fd >= 0) close(ctx->fd);
    if (ctx) ctx->fd = -1;
}

afe_patch_status afe_dir_patch_plan_child(afe_dir *d, const char *name,
                                          const afe_child_stat *cs, bool removed_hint,
                                          afe_patch_plan *plan) {
    if (plan) {
        plan->status = AFE_PATCH_FALLBACK;
        plan->item = -1;
        plan->old_size = 0;
    }
    if (!d || !cs || !name || !*name ||
        afe_is_dot_name(name) || strchr(name, '/') || !plan) return AFE_PATCH_FALLBACK;

    int at = dir_find_name(d, name);
    if (!cs->exists) {
        bool gone = cs->err == ENOENT || cs->err == ENOTDIR;
        if (!gone) return AFE_PATCH_FALLBACK;
        /* lstat 说没有就是没有：快照里有就删掉，没有就不用动。事件只是提示，
         * 改名/删除合并后可能只留下一条不带删除标记的事件。 */
        (void)removed_hint;
        if (at < 0) {
            plan->status = AFE_PATCH_UNCHANGED;
            return AFE_PATCH_UNCHANGED;
        }
        plan->status = AFE_PATCH_REMOVED;
        plan->item = at;
        plan->old_size = d->items[at].size;
        return AFE_PATCH_REMOVED;
    }
    if (at >= 0) {
        plan->status = AFE_PATCH_REPLACED;
        plan->item = at;
        plan->old_size = d->items[at].size;
        return AFE_PATCH_REPLACED;
    }
    if (d->count >= AFE_MAX_ENTRIES) return AFE_PATCH_FALLBACK;
    plan->status = AFE_PATCH_ADDED;
    return AFE_PATCH_ADDED;
}

afe_patch_status afe_dir_patch_apply_plan(afe_dir *d, const char *name,
                                          const afe_child_stat *cs, const afe_patch_plan *plan) {
    if (!d || !cs || !name || !plan) return AFE_PATCH_FALLBACK;
    if (plan->status == AFE_PATCH_UNCHANGED) return AFE_PATCH_UNCHANGED;
    if (plan->status == AFE_PATCH_REMOVED) {
        if (plan->item < 0 || plan->item >= d->count) return AFE_PATCH_FALLBACK;
        dir_remove_at(d, plan->item);
        d->cache_valid = false;
        return AFE_PATCH_REMOVED;
    }
    if (plan->status != AFE_PATCH_ADDED && plan->status != AFE_PATCH_REPLACED)
        return AFE_PATCH_FALLBACK;
    d->read_bytes += (uint64_t)(strlen(name) + 1);
    uint32_t subdir_off;
    uint16_t depth;
    if (!dir_subdir_meta(d, &subdir_off, &depth)) return AFE_PATCH_FALLBACK;
    if (plan->status == AFE_PATCH_REPLACED) {
        if (plan->item < 0 || plan->item >= d->count) return AFE_PATCH_FALLBACK;
        bool was_dir = d->items[plan->item].is_dir;
        bool was_link = d->items[plan->item].is_link;
        uint32_t name_off = d->items[plan->item].name_off;
        if (was_dir) d->n_dirs--;
        else d->n_files--;
        if (was_link) d->n_links--;
        dir_fill_entry(d, &d->items[plan->item], name, &cs->st,
                       cs->target_valid ? &cs->target : NULL, subdir_off, depth, name_off);
        d->cache_valid = false;
        return AFE_PATCH_REPLACED;
    }
    if (d->count >= AFE_MAX_ENTRIES) return AFE_PATCH_FALLBACK;
    afe_entry *e = dir_push(d);
    dir_fill_entry(d, e, name, &cs->st, cs->target_valid ? &cs->target : NULL,
                   subdir_off, depth, UINT32_MAX);
    d->cache_valid = false;
    return AFE_PATCH_ADDED;
}

afe_patch_status afe_dir_patch_child_stat(afe_dir *d, const char *name,
                                          const afe_child_stat *cs, bool removed_hint,
                                          int *item, uint64_t *old_size) {
    if (item) *item = -1;
    if (old_size) *old_size = 0;
    afe_patch_plan plan;
    afe_patch_status status = afe_dir_patch_plan_child(d, name, cs, removed_hint, &plan);
    if (status == AFE_PATCH_FALLBACK || status == AFE_PATCH_UNCHANGED) return status;
    if (status == AFE_PATCH_REMOVED) name_index_remove(d, plan.item, name);
    status = afe_dir_patch_apply_plan(d, name, cs, &plan);
    if (status == AFE_PATCH_FALLBACK) return status;
    if (status == AFE_PATCH_ADDED) {
        name_index_insert(d, d->count - 1);
        if (item) *item = d->count - 1;
    } else if (item) {
        *item = plan.item;
    }
    if (old_size) *old_size = plan.old_size;
    return status;
}

void afe_dir_name_index_drop(afe_dir *d) {
    if (!d) return;
    free(d->name_index);
    d->name_index = NULL;
    d->name_index_cap = 0;
    d->name_index_tombs = 0;
}

afe_patch_status afe_dir_patch_child_at(afe_dir *d, afe_patch_ctx *ctx, const char *name,
                                        bool removed_hint, int *item, uint64_t *old_size) {
    afe_child_stat cs;
    memset(&cs, 0, sizeof cs);
    if (!d || !ctx || ctx->fd < 0 || !name) return AFE_PATCH_FALLBACK;
    d->stat_calls++;
    if (fstatat(ctx->fd, name, &cs.st, AT_SYMLINK_NOFOLLOW) == 0) {
        cs.exists = true;
        if (S_ISLNK(cs.st.st_mode)) {
            d->stat_calls++;
            if (fstatat(ctx->fd, name, &cs.target, 0) == 0) cs.target_valid = true;
        }
    } else {
        cs.err = errno;
    }
    return afe_dir_patch_child_stat(d, name, &cs, removed_hint, item, old_size);
}

afe_patch_status afe_dir_patch_child(afe_dir *d, const char *name, bool removed_hint, int *item,
                                     uint64_t *old_size) {
    if (item) *item = -1;
    if (old_size) *old_size = 0;
    afe_patch_ctx ctx;
    if (!afe_dir_patch_begin(d, &ctx)) return AFE_PATCH_FALLBACK;
    afe_patch_status status = afe_dir_patch_child_at(d, &ctx, name, removed_hint, item, old_size);
    afe_dir_patch_end(&ctx);
    return status;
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
    case AFE_SORT_SUBDIR:
        c = (int)ea->depth - (int)eb->depth;
        /* 同一个快照里的条目通常共用一份“所在子目录”：偏移相同就不用再比字符串。 */
        if (!c && ea->subdir_off != eb->subdir_off && ea->subdir_len && eb->subdir_len)
            c = strcmp(d->names + ea->subdir_off, d->names + eb->subdir_off);
        break;
    default: break;
    }
    const char *na = d->names + ea->name_off, *nb = d->names + eb->name_off;
    if (!c) {
        if (d->fold_names) {
            c = name_cmp(d->fold_names + ea->name_off, d->fold_names + eb->name_off);
            if (!c) c = strcmp(na, nb);
        } else {
            c = name_cmp(na, nb);
            if (!c) c = strcmp(na, nb);
        }
    }
    return desc ? c > 0 : c < 0;
}

/* 稳定排序的比较：同键时按下标先后排，和整表归并排序的结果一致。 */
static bool view_less(const afe_dir *d, int a, int b, afe_sort_key key, bool desc) {
    if (entry_before(d, a, b, key, desc)) return true;
    if (entry_before(d, b, a, key, desc)) return false;
    return a < b;
}

/* 自底向上的归并排序（稳定）。不用 qsort 是因为它的比较函数拿不到上下文，
 * 而界面线程和后台线程可能同时在排两个目录，不能靠全局变量传参数。
 * 单条视图补丁、批量归并和整表重排共用这一套排序规则。 */
static bool sort_view_items(const afe_dir *d, int *arr, int *tmp, int n,
                            afe_sort_key key, bool desc, const volatile int *cancel) {
    int *src = arr, *dst = tmp;
    for (int width = 1; width < n; width *= 2) {
        if (cancelled(cancel)) return false;
        for (int lo = 0; lo < n; lo += 2 * width) {
            int mid = lo + width < n ? lo + width : n, hi = lo + 2 * width < n ? lo + 2 * width : n;
            int i = lo, j = mid, k = lo;
            while (i < mid && j < hi)
                dst[k++] = view_less(d, src[i], src[j], key, desc) ? src[i++] : src[j++];
            while (i < mid) dst[k++] = src[i++];
            while (j < hi)   dst[k++] = src[j++];
        }
        int *t = src; src = dst; dst = t;
    }
    if (src != arr) memcpy(arr, src, (size_t)n * sizeof *arr);
    return true;
}

static bool name_contains_fold(const afe_dir *d, int item, const char *needle, size_t nl) {
    const afe_entry *e = &d->items[item];
    const char *haystack = d->fold_names ? d->fold_names + e->name_off
                                         : d->names + e->name_off;
    const char *end = haystack + e->name_len;
    unsigned char first = (unsigned char)needle[0];
    for (const char *p = haystack; p + nl <= end; p++) {
        if ((unsigned char)ascii_fold(*p) != first) {
            if (!d->fold_names) continue;
            const char *next = memchr(p + 1, needle[0], (size_t)(end - p - 1));
            if (!next) return false;
            p = next - 1;
            continue;
        }
        if (d->fold_names) {
            if (!memcmp(p, needle, nl)) return true;
        } else {
            size_t j = 0;
            while (j < nl && (p[j] >= 'A' && p[j] <= 'Z' ? p[j] + 32 : p[j]) == needle[j]) j++;
            if (j == nl) return true;
        }
    }
    return false;
}

static bool name_contains(const afe_dir *d, int item, const char *query) {
    if (!*query) return true;
    size_t nl = strlen(query);
    char stack[256];
    char *needle = stack;
    if (nl >= sizeof stack) needle = xrealloc(NULL, nl + 1);
    for (size_t i = 0; i < nl; i++)
        needle[i] = ascii_fold(query[i]);
    needle[nl] = 0;
    bool found = name_contains_fold(d, item, needle, nl);
    if (needle != stack) free(needle);
    return found;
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

static int64_t local_midnight(afe_date date, int day_offset) {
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
    afe_date today = {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday};
    static const int offsets[] = {
        [AFE_DATE_TODAY] = 0, [AFE_DATE_YESTERDAY] = -1, [AFE_DATE_WEEK] = -6,
        [AFE_DATE_MONTH] = -29, [AFE_DATE_YEAR] = -364
    };
    *since = local_midnight(today, offsets[f->date]);
    *before = local_midnight(today, f->date == AFE_DATE_YESTERDAY ? 0 : 1);
}

void afe_dir_rebuild_view(afe_dir *d, afe_sort_key key, bool desc, const char *query, bool show_hidden,
                          const afe_filter *filter) {
    afe_dir_rebuild_cancelable(d, key, desc, query, show_hidden, filter, NULL);
}

static bool query_cache_matches(const afe_dir *d, afe_sort_key key, bool desc, const char *query,
                                bool show_hidden, const afe_filter *filter,
                                int64_t since, int64_t before) {
    size_t prefix_len = strlen(d->cache_query);
    return d->cache_valid && prefix_len < sizeof d->cache_query &&
           strlen(query) >= prefix_len && strlen(query) < sizeof d->cache_query &&
           !memcmp(query, d->cache_query, prefix_len) &&
           d->cache_sort == key && d->cache_desc == desc && d->cache_hidden == show_hidden &&
           d->cache_since == since && d->cache_before == before &&
           !memcmp(&d->cache_filter, filter, sizeof *filter);
}

typedef struct {
    const afe_filter *filter;
    const char *query;
    bool show_hidden;
    uint64_t min_size, max_size;
    int64_t since, before;
} view_query;

static void view_query_init(view_query *vq, const char *query, bool show_hidden,
                            const afe_filter *filter, int64_t since, int64_t before) {
    static const uint64_t size_edges[] = {0, 1000000, 10000000, 100000000, 1000000000};
    static const afe_filter empty = {0};
    if (!filter) filter = &empty;
    vq->filter = filter;
    vq->query = query ? query : "";
    vq->show_hidden = show_hidden;
    vq->min_size = 0;
    vq->max_size = UINT64_MAX;
    if (filter->size == AFE_SIZE_CUSTOM) {
        vq->min_size = filter->min_bytes;
        vq->max_size = filter->max_bytes;
    } else if (filter->size != AFE_SIZE_ANY) {
        vq->min_size = size_edges[filter->size - 1];
        if (filter->size != AFE_SIZE_1GB_UP) vq->max_size = size_edges[filter->size] - 1;
    }
    vq->since = since;
    vq->before = before;
}

static bool view_entry_visible(const afe_dir *d, int i, const view_query *vq) {
    const afe_entry *e = &d->items[i];
    const char *name = d->names + e->name_off;
    if (!vq->show_hidden && e->is_hidden) return false;
    if (vq->query[0] && !name_contains(d, i, vq->query)) return false;
    if (!filter_type_matches(vq->filter, e, name)) return false;
    if (vq->filter->size != AFE_SIZE_ANY &&
        (e->is_dir || e->size < vq->min_size || e->size > vq->max_size)) return false;
    if (e->mtime < vq->since || e->mtime >= vq->before) return false;
    return true;
}

static void row_of_ensure_to(afe_dir *d, int need) {
    if (d->row_of_cap >= need) return;
    int cap = d->row_of_cap ? d->row_of_cap : 64;
    while (cap < need) cap *= 2;
    int old = d->row_of_cap;
    d->row_of = xrealloc(d->row_of, (size_t)cap * sizeof *d->row_of);
    for (int i = old; i < cap; i++) d->row_of[i] = -1;
    d->row_of_cap = cap;
}

static void row_of_ensure(afe_dir *d) {
    row_of_ensure_to(d, d->count);
}

static void view_ensure(afe_dir *d, int need) {
    if (d->view_cap < need + 1) {
        int cap = d->view_cap ? d->view_cap : 64;
        while (cap < need + 1) cap *= 2;
        d->view_cap = cap;
        d->view = xrealloc(d->view, (size_t)cap * sizeof *d->view);
        d->view_tmp = xrealloc(d->view_tmp, (size_t)cap * sizeof *d->view_tmp);
    } else {
        if (!d->view) d->view = xrealloc(NULL, (size_t)d->view_cap * sizeof *d->view);
        if (!d->view_tmp) d->view_tmp = xrealloc(NULL, (size_t)d->view_cap * sizeof *d->view_tmp);
    }
}

/* 视图换过或条目下标挪过之后重建 row_of；超出 count 的尾部槽位一起清成 -1。 */
static void view_rebuild_rows(afe_dir *d, int min_cap) {
    row_of_ensure_to(d, min_cap > d->count ? min_cap : d->count);
    if (!d->row_of) return;
    for (int r = 0; r < d->row_of_cap; r++) d->row_of[r] = -1;
    for (int r = 0; r < d->view_count; r++) {
        int it = d->view[r];
        if (it >= 0 && it < d->count) d->row_of[it] = r;
    }
}

bool afe_dir_rebuild_cancelable(afe_dir *d, afe_sort_key key, bool desc, const char *query,
                                bool show_hidden, const afe_filter *filter, const volatile int *cancel) {
    const char *query_text = query ? query : "";
    int64_t since = INT64_MIN, before = INT64_MAX;
    const afe_filter empty = {0};
    if (!filter) filter = &empty;
    filter_dates(filter, &since, &before);
    view_query vq;
    view_query_init(&vq, query_text, show_hidden, filter, since, before);

    bool incremental = query_cache_matches(d, key, desc, query_text, show_hidden, filter,
                                           since, before);
    if (!incremental) d->cache_valid = false;
    d->view_count = 0;
    if (cancelled(cancel)) return false;
    if (d->view_cap < d->count + 1) {
        d->view_cap = d->count + 1;
        d->view = xrealloc(d->view, (size_t)d->view_cap * sizeof *d->view);
        d->view_tmp = xrealloc(d->view_tmp, (size_t)d->view_cap * sizeof *d->view_tmp);
    }
    int source_count = incremental ? d->cache_count : d->count;
    const int *source = incremental ? d->view : NULL;
    int n = 0;
    for (int source_index = 0; source_index < source_count; source_index++) {
        if (!(source_index & 255) && cancelled(cancel)) return false;
        int i = incremental ? source[source_index] : source_index;
        if (!view_entry_visible(d, i, &vq)) continue;
        if (incremental) d->view_tmp[n++] = i;
        else d->view[n++] = i;
    }
    if (incremental) {
        int *view = d->view, *view_tmp = d->view_tmp;
        d->view = view_tmp; d->view_tmp = view;
        d->view_count = n;
    } else if (n > 1 && !sort_view_items(d, d->view, d->view_tmp, n, key, desc, cancel)) {
        return false;
    }
    d->view_count = n;
    view_rebuild_rows(d, 0);
    d->view_revision++;
    if (strlen(query_text) < sizeof d->cache_query) {
        snprintf(d->cache_query, sizeof d->cache_query, "%s", query_text);
        d->cache_sort = key; d->cache_desc = desc; d->cache_hidden = show_hidden;
        d->cache_filter = *filter;
        d->cache_count = n;
        d->cache_since = since; d->cache_before = before;
        d->cache_valid = true;
    } else d->cache_valid = false;
    return true;
}

static void view_remove_row(afe_dir *d, int row) {
    if (row < 0 || row >= d->view_count) return;
    memmove(d->view + row, d->view + row + 1,
            (size_t)(d->view_count - row - 1) * sizeof *d->view);
    d->view_count--;
    for (int r = row; r < d->view_count; r++) d->row_of[d->view[r]] = r;
}

static void view_insert_item(afe_dir *d, int item, afe_sort_key key, bool desc) {
    int lo = 0, hi = d->view_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (view_less(d, item, d->view[mid], key, desc)) hi = mid;
        else lo = mid + 1;
    }
    memmove(d->view + lo + 1, d->view + lo,
            (size_t)(d->view_count - lo) * sizeof *d->view);
    d->view[lo] = item;
    d->view_count++;
    for (int r = lo; r < d->view_count; r++) d->row_of[d->view[r]] = r;
}

static bool view_patch_item(afe_dir *d, afe_patch_status status, int item,
                            afe_sort_key key, bool desc, const char *query,
                            bool show_hidden, const afe_filter *filter,
                            int64_t since, int64_t before) {
    if (!d || item < 0) return true;
    d->cache_valid = false;
    if (status == AFE_PATCH_REMOVED) {
        if (!d->view || !d->row_of) return true;
        int old_count = d->count + 1;
        row_of_ensure_to(d, old_count);
        int row = item < old_count ? d->row_of[item] : -1;
        view_remove_row(d, row);
        for (int r = 0; r < d->view_count; r++)
            if (d->view[r] > item) d->view[r]--;
        if (item < d->row_of_cap) {
            int moved = d->count - item;
            if (moved > 0)
                memmove(d->row_of + item, d->row_of + item + 1,
                        (size_t)moved * sizeof *d->row_of);
            d->row_of[d->count] = -1;
        }
        if (row >= 0) d->view_revision++;
        return true;
    }
    if (status != AFE_PATCH_ADDED && status != AFE_PATCH_REPLACED) return true;
    if (item >= d->count) return true;
    view_ensure(d, d->count);
    row_of_ensure(d);
    view_query vq;
    view_query_init(&vq, query, show_hidden, filter, since, before);
    bool visible = view_entry_visible(d, item, &vq);
    int old_row = item < d->row_of_cap ? d->row_of[item] : -1;
    if (old_row >= 0) view_remove_row(d, old_row);
    d->row_of[item] = -1;
    if (!visible) {
        if (old_row >= 0) d->view_revision++;
        return true;
    }
    view_insert_item(d, item, key, desc);
    if (old_row != d->row_of[item]) d->view_revision++;
    return true;
}

bool afe_dir_view_patch(afe_dir *d, afe_patch_status status, int item,
                        afe_sort_key key, bool desc, const char *query,
                        bool show_hidden, const afe_filter *filter) {
    if (!d || item < 0) return true;
    const afe_filter empty = {0};
    if (!filter) filter = &empty;
    int64_t since = INT64_MIN, before = INT64_MAX;
    filter_dates(filter, &since, &before);
    /* “今天”这类相对日期跨过午夜后，旧视图是按昨天筛的：交给整目录重读，
     * 让重排在后台按新边界做，别在界面线程上重排十万项。 */
    if (d->cache_since != since || d->cache_before != before) return false;
    return view_patch_item(d, status, item, key, desc, query, show_hidden, filter,
                           since, before);
}

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

typedef enum { BATCH_INVALID = 0, BATCH_NOOP, BATCH_APPLY } batch_check;

typedef struct {
    uint8_t *kind;                 /* 长度 old_count：0 不动，1 删除，2 替换 */
    int old_count, new_count;
    int adds, removes, replaces, survivors;
    uint32_t subdir_off;
    uint16_t depth;
    int64_t since, before;
} batch_info;

static batch_check batch_invalid(batch_info *bi) {
    free(bi->kind);
    bi->kind = NULL;
    return BATCH_INVALID;
}

/* 校验整批计划并算出各类变化数量；任何失败都不动条目表和视图。 */
static batch_check batch_validate(afe_dir *d, const char *const *names,
                                  const afe_patch_plan *plans, int n,
                                  const afe_filter *filter, batch_info *bi) {
    memset(bi, 0, sizeof *bi);
    int old_count = d->count;
    bi->old_count = old_count;
    bi->kind = xrealloc(NULL, (size_t)(old_count ? old_count : 1));
    memset(bi->kind, 0, (size_t)(old_count ? old_count : 1));
    int adds = 0, removes = 0, replaces = 0;
    bool bad = false;
    for (int i = 0; i < n && !bad; i++) {
        afe_patch_status status = plans[i].status;
        if (status == AFE_PATCH_UNCHANGED) continue;
        if (!names[i] || !*names[i] || afe_is_dot_name(names[i]) || strchr(names[i], '/')) {
            bad = true;
            break;
        }
        if (status == AFE_PATCH_ADDED) {
            if (dir_find_name(d, names[i]) >= 0) {
                bad = true;
                break;
            }
            adds++;
            continue;
        }
        if (status != AFE_PATCH_REMOVED && status != AFE_PATCH_REPLACED) {
            bad = true;
            break;
        }
        int at = plans[i].item;
        if (at < 0 || at >= old_count || bi->kind[at] != 0 ||
            strcmp(afe_entry_name(d, at), names[i]) != 0) {
            bad = true;
            break;
        }
        if (status == AFE_PATCH_REMOVED) {
            bi->kind[at] = 1;
            removes++;
        } else {
            bi->kind[at] = 2;
            replaces++;
        }
    }
    int new_count = old_count + adds - removes;
    if (bad || old_count + adds > AFE_MAX_ENTRIES || new_count < 0 ||
        new_count > AFE_MAX_ENTRIES)
        return batch_invalid(bi);
    if (adds == 0 && removes == 0 && replaces == 0) {
        free(bi->kind);
        bi->kind = NULL;
        return BATCH_NOOP;
    }
    if (adds > 1) {
        const char **added = xrealloc(NULL, (size_t)adds * sizeof *added);
        int an = 0;
        for (int i = 0; i < n; i++)
            if (plans[i].status == AFE_PATCH_ADDED) added[an++] = names[i];
        qsort(added, (size_t)an, sizeof *added, cmp_str_ptr);
        for (int i = 1; i < an && !bad; i++)
            if (!strcmp(added[i - 1], added[i])) bad = true;
        free(added);
        if (bad) return batch_invalid(bi);
    }
    int64_t since = INT64_MIN, before = INT64_MAX;
    filter_dates(filter, &since, &before);
    if (d->cache_since != since || d->cache_before != before)
        return batch_invalid(bi);
    if (old_count > 0) {
        if (!d->view || !d->view_tmp || !d->row_of) return batch_invalid(bi);
        for (int r = 0; r < d->view_count; r++)
            if (d->view[r] < 0 || d->view[r] >= old_count) return batch_invalid(bi);
    } else if (d->view_count != 0) {
        return batch_invalid(bi);
    }
    if (adds + replaces > 0 && !dir_subdir_meta(d, &bi->subdir_off, &bi->depth))
        return batch_invalid(bi);
    bi->adds = adds;
    bi->removes = removes;
    bi->replaces = replaces;
    bi->new_count = new_count;
    bi->survivors = new_count - adds;
    bi->since = since;
    bi->before = before;
    return BATCH_APPLY;
}

/* 先改新增/替换（下标不挪），再一次性压缩删除项。 */
static void batch_apply_entries(afe_dir *d, const char *const *names,
                                const afe_child_stat *stats,
                                const afe_patch_plan *plans, int n,
                                const batch_info *bi) {
    for (int i = 0; i < n; i++) {
        afe_patch_status status = plans[i].status;
        if (status == AFE_PATCH_REPLACED) {
            int at = plans[i].item;
            afe_entry *old = &d->items[at];
            uint32_t name_off = old->name_off;
            if (old->is_dir) d->n_dirs--; else d->n_files--;
            if (old->is_link) d->n_links--;
            dir_fill_entry(d, old, names[i], &stats[i].st,
                           stats[i].target_valid ? &stats[i].target : NULL,
                           bi->subdir_off, bi->depth, name_off);
            d->read_bytes += (uint64_t)(strlen(names[i]) + 1);
        } else if (status == AFE_PATCH_ADDED) {
            afe_entry *e = dir_push(d);
            dir_fill_entry(d, e, names[i], &stats[i].st,
                           stats[i].target_valid ? &stats[i].target : NULL,
                           bi->subdir_off, bi->depth, UINT32_MAX);
            d->read_bytes += (uint64_t)(strlen(names[i]) + 1);
        }
    }
}

static void batch_compact_removes(afe_dir *d, const afe_patch_plan *plans, int n,
                                  const batch_info *bi, int *remap) {
    for (int i = 0; i < n; i++) {
        if (plans[i].status != AFE_PATCH_REMOVED) continue;
        afe_entry *e = &d->items[plans[i].item];
        if (e->is_dir) d->n_dirs--; else d->n_files--;
        if (e->is_link) d->n_links--;
    }
    int total = bi->old_count + bi->adds;
    int w = 0;
    for (int r = 0; r < total; r++) {
        if (r < bi->old_count && bi->kind[r] == 1) {
            remap[r] = -1;
            continue;
        }
        if (w != r) d->items[w] = d->items[r];
        if (r < bi->old_count) remap[r] = w;
        w++;
    }
    d->count = w;
}

/* 名字索引：删除一次重映射（不重新哈希），新增再逐项插入；需要扩容时重建一次，
 * 重建覆盖当前全部条目，所以不需要再逐项插入。 */
static void batch_remap_name_index(afe_dir *d, const afe_patch_plan *plans, int n,
                                   const batch_info *bi, const int *remap) {
    if (!d->name_index) {
        if (d->count >= 32) name_index_build(d);
        return;
    }
    if (bi->removes > 0) {
        for (int s = 0; s < d->name_index_cap; s++) {
            int v = d->name_index[s];
            if (v < 0 || v >= bi->old_count) continue;
            int nv = remap[v];
            if (nv < 0) {
                d->name_index[s] = NAME_INDEX_TOMB;
                d->name_index_tombs++;
            } else {
                d->name_index[s] = nv;
            }
        }
    }
    if (bi->adds > 0) {
        if ((uint64_t)(d->count + d->name_index_tombs + 1) * 2 >
            (uint64_t)d->name_index_cap) {
            name_index_build(d);
        } else {
            int item = bi->survivors;
            for (int i = 0; i < n; i++)
                if (plans[i].status == AFE_PATCH_ADDED)
                    name_index_insert(d, item++);
        }
    }
}

/* 大批量或含删除/多替换时：未变的条目保持原有相对顺序，只把被替换/新增的
 * 可见条目排好再归并；比较规则和整份 afe_dir_rebuild_view 一致（含降序时的
 * 名字次序和下标平手）。 */
static void batch_merge_view(afe_dir *d, const afe_patch_plan *plans, int n,
                             afe_sort_key key, bool desc, const char *query,
                             bool show_hidden, const afe_filter *filter,
                             const batch_info *bi, const int *remap) {
    int *old_rows = xrealloc(NULL, (size_t)(n ? n : 1) * sizeof *old_rows);
    for (int i = 0; i < n; i++) {
        if ((plans[i].status == AFE_PATCH_REMOVED || plans[i].status == AFE_PATCH_REPLACED) &&
            plans[i].item >= 0 && plans[i].item < d->row_of_cap)
            old_rows[i] = d->row_of[plans[i].item];
        else
            old_rows[i] = -1;
    }
    int fresh_cap = bi->adds + bi->replaces;
    int *fresh = xrealloc(NULL, (size_t)(fresh_cap ? fresh_cap : 1) * sizeof *fresh);
    int *fresh_tmp = xrealloc(NULL, (size_t)(fresh_cap ? fresh_cap : 1) * sizeof *fresh_tmp);
    int *new_items = xrealloc(NULL, (size_t)(n ? n : 1) * sizeof *new_items);
    int added_item = bi->survivors;
    for (int i = 0; i < n; i++) {
        if (plans[i].status == AFE_PATCH_REPLACED)
            new_items[i] = remap[plans[i].item];
        else if (plans[i].status == AFE_PATCH_ADDED)
            new_items[i] = added_item++;
        else
            new_items[i] = -1;
    }
    int old_view_count = d->view_count;
    int sv = 0;
    for (int r = 0; r < old_view_count; r++) {
        int old_item = d->view[r];
        if (bi->kind[old_item] != 0) continue;
        d->view[sv++] = remap[old_item];
    }
    view_query vq;
    view_query_init(&vq, query, show_hidden, filter, bi->since, bi->before);
    int fn = 0;
    for (int i = 0; i < n; i++) {
        if (new_items[i] < 0) continue;
        if (new_items[i] < d->count && view_entry_visible(d, new_items[i], &vq))
            fresh[fn++] = new_items[i];
    }
    if (fn > 1) sort_view_items(d, fresh, fresh_tmp, fn, key, desc, NULL);
    int i = 0, j = 0, k = 0;
    while (i < sv && j < fn) {
        if (view_less(d, fresh[j], d->view[i], key, desc)) d->view_tmp[k++] = fresh[j++];
        else d->view_tmp[k++] = d->view[i++];
    }
    while (i < sv) d->view_tmp[k++] = d->view[i++];
    while (j < fn) d->view_tmp[k++] = fresh[j++];
    int *old_view = d->view;
    d->view = d->view_tmp;
    d->view_tmp = old_view;
    d->view_count = k;
    /* 净删后超出新 d->count 的尾部槽位必须一起清掉，保持 row_of[k] == -1 (k >= count)；
     * 否则下一次小批量新增读到残留旧行号，会误删视图里的无关条目。 */
    view_rebuild_rows(d, bi->old_count + bi->adds);
    bool bump = false;
    for (int p = 0; p < n && !bump; p++) {
        afe_patch_status status = plans[p].status;
        if (status == AFE_PATCH_REMOVED) {
            if (old_rows[p] >= 0) bump = true;
        } else if (status == AFE_PATCH_ADDED) {
            if (afe_view_row_of_item(d, new_items[p]) >= 0) bump = true;
        } else if (status == AFE_PATCH_REPLACED) {
            int row = afe_view_row_of_item(d, new_items[p]);
            if (row != old_rows[p]) bump = true;
        }
    }
    if (bump) d->view_revision++;
    free(fresh_tmp); free(fresh); free(new_items); free(old_rows);
}

static bool batch_apply(afe_dir *d, const char *const *names,
                        const afe_child_stat *stats,
                        const afe_patch_plan *plans, int n,
                        afe_sort_key key, bool desc, const char *query,
                        bool show_hidden, const afe_filter *filter,
                        int *remap) {
    if (!d || !d->loaded || d->err || d->truncated || n < 0) return false;
    if (!afe_dir_patch_apply_begin(d)) return false;

    int old_count = d->count;
    if (remap)
        for (int i = 0; i < old_count; i++) remap[i] = i;
    if (n == 0) return true;
    if (!names || !stats || !plans || (old_count > 0 && !remap)) return false;

    const afe_filter empty = {0};
    if (!filter) filter = &empty;
    batch_info bi;
    batch_check check = batch_validate(d, names, plans, n, filter, &bi);
    if (check == BATCH_NOOP) return true;
    if (check == BATCH_INVALID) return false;

    /* 预分配视图槽位和 row_of；几何增长，避免逐项新增时反复搬整份数组。 */
    if (bi.new_count > 0) {
        view_ensure(d, bi.new_count);
        row_of_ensure_to(d, bi.new_count);
    }
    batch_apply_entries(d, names, stats, plans, n, &bi);
    if (bi.removes > 0) batch_compact_removes(d, plans, n, &bi, remap);
    batch_remap_name_index(d, plans, n, &bi, remap);
    d->cache_valid = false;

    /* 小批量且没有删除：纯新增直接追加；只有一个替换时先删旧行再插入，剩余视图仍有序。
     * 多个替换或新增与替换混合时，所有替换项的排序键都已提前改过，旧视图此时可能
     * 不再有序，不能继续用二分插入，交给下面的归并路径。 */
    if (bi.removes == 0 && bi.adds + bi.replaces <= 32 &&
        (bi.replaces == 0 || (bi.adds == 0 && bi.replaces == 1))) {
        int item = old_count;
        for (int i = 0; i < n; i++) {
            afe_patch_status status = plans[i].status;
            int at = -1;
            if (status == AFE_PATCH_ADDED) at = item++;
            else if (status == AFE_PATCH_REPLACED) at = plans[i].item;
            else continue;
            view_patch_item(d, status, at, key, desc, query, show_hidden, filter,
                            bi.since, bi.before);
        }
        free(bi.kind);
        return true;
    }

    batch_merge_view(d, plans, n, key, desc, query, show_hidden, filter, &bi, remap);
    free(bi.kind);
    return true;
}

bool afe_dir_patch_apply_batch_checked(afe_dir *d, const afe_patch_batch *batch,
                                       afe_sort_key key, bool desc, const char *query,
                                       bool show_hidden, const afe_filter *filter,
                                       int *remap) {
    if (!batch || batch->names_len < 0 || batch->stats_len < 0 || batch->plans_len < 0 ||
        batch->names_len != batch->stats_len || batch->stats_len != batch->plans_len)
        return false;
    return batch_apply(d, batch->names, batch->stats, batch->plans, batch->names_len,
                       key, desc, query, show_hidden, filter, remap);
}

bool afe_dir_patch_apply_batch(afe_dir *d, const char *const *names,
                               const afe_child_stat *stats,
                               const afe_patch_plan *plans, int n,
                               afe_sort_key key, bool desc, const char *query,
                               bool show_hidden, const afe_filter *filter,
                               int *remap) {
    afe_patch_batch batch = {
        .names = names, .stats = stats, .plans = plans,
        .names_len = n, .stats_len = n, .plans_len = n,
    };
    return afe_dir_patch_apply_batch_checked(d, &batch, key, desc, query, show_hidden,
                                             filter, remap);
}

int afe_view_row_of_item(const afe_dir *d, int item) {
    if (!d->row_of || item < 0 || item >= d->count || d->view_count <= 0) return -1;
    int row = d->row_of[item];
    return row >= 0 && row < d->view_count ? row : -1;
}

/* ------------------------------------------------------------------ */
/* 文本格式化                                                          */
/* ------------------------------------------------------------------ */

void afe_fmt_count(uint64_t v, char *out, size_t cap) {
    char digits[32];
    int n = snprintf(digits, sizeof digits, "%llu", (unsigned long long)v);
    size_t used = 0;
    for (int i = 0; i < n && used + 2 < cap; i++) {
        out[used++] = digits[i];
        if (i < n - 1 && (n - 1 - i) % 3 == 0) out[used++] = ',';   /* 每三位一个逗号 */
    }
    out[used] = 0;
}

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
