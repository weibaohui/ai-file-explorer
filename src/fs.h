/* 目录快照和视图索引。只依赖 C 和 POSIX，可单独编译。 */
#ifndef AFE_FS_H
#define AFE_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#define AFE_PATH_MAX     4096
#define AFE_MAX_ENTRIES 200000

typedef enum {
    AFE_PATCH_UNCHANGED = 0, AFE_PATCH_ADDED, AFE_PATCH_REPLACED,
    AFE_PATCH_REMOVED, AFE_PATCH_FALLBACK
} afe_patch_status;

typedef enum {
    AFE_KIND_FOLDER = 0, AFE_KIND_APP, AFE_KIND_IMAGE, AFE_KIND_AUDIO, AFE_KIND_VIDEO,
    AFE_KIND_ARCHIVE, AFE_KIND_CODE, AFE_KIND_DOC, AFE_KIND_PDF, AFE_KIND_SHEET,
    AFE_KIND_SLIDE, AFE_KIND_FONT, AFE_KIND_LINK, AFE_KIND_FILE, AFE_KIND_COUNT
} afe_kind;

typedef struct afe_entry {
    uint32_t name_off, name_len;   /* 名字在 dir->names 里的位置 */
    uint32_t subdir_off, subdir_len; /* 所在目录相对路径（在 dir->names 里，读目录时预计算）*/
    uint16_t depth;                /* 所在目录相对 $HOME（家目录外相对文件系统根）的层数 */
    uint32_t mtime_nsec;           /* 修改时间的纳秒部分，用于缩略图失效判断 */
    uint64_t size;
    int64_t  mtime;                /* 秒，UTC */
    uint8_t  kind;
    uint16_t mode;                 /* 权限位和类型（st_mode 的低 16 位）。替身记的是它指向的东西的；
                                      0 是读不到（指向的东西已经不在了）*/
    bool is_dir, is_link, is_hidden, is_exec;   /* is_exec：可执行文件，见 afe_dir_load 里的说明 */
} afe_entry;

typedef enum {
    AFE_SORT_NAME = 0, AFE_SORT_SIZE, AFE_SORT_MTIME, AFE_SORT_KIND, AFE_SORT_MODE,
    AFE_SORT_SUBDIR, AFE_SORT_COUNT
} afe_sort_key;

/* 筛选条件取交集，与文件名过滤一起作用于当前目录的视图索引。 */
typedef enum {
    AFE_TYPE_ANY, AFE_TYPE_FOLDER, AFE_TYPE_FILE, AFE_TYPE_DOCUMENT,
    AFE_TYPE_IMAGE, AFE_TYPE_AUDIO, AFE_TYPE_VIDEO, AFE_TYPE_ARCHIVE,
    AFE_TYPE_INSTALLER, AFE_TYPE_EXTENSION
} afe_filter_type;

typedef enum {
    AFE_SIZE_ANY, AFE_SIZE_UNDER_1MB, AFE_SIZE_1_TO_10MB, AFE_SIZE_10_TO_100MB,
    AFE_SIZE_100MB_TO_1GB, AFE_SIZE_1GB_UP, AFE_SIZE_CUSTOM
} afe_filter_size;

typedef enum {
    AFE_DATE_ANY, AFE_DATE_TODAY, AFE_DATE_YESTERDAY, AFE_DATE_WEEK,
    AFE_DATE_MONTH, AFE_DATE_YEAR, AFE_DATE_CUSTOM
} afe_filter_date;

typedef struct { int year, month, day; } afe_date;  /* 月份 1..12，零值表示未选择 */

typedef struct {
    afe_filter_type type;
    afe_filter_size size;
    afe_filter_date date;
    char extension[32];
    uint64_t min_bytes, max_bytes;    /* 自定义大小的闭区间 */
    afe_date start, end;              /* 自定义日期，首尾当天均包含 */
} afe_filter;

typedef struct afe_dir {
    char path[AFE_PATH_MAX];
    unsigned *entry_refs;  /* 只共享加载完成的条目和名字，视图索引独立 */
    afe_entry *items;  int count, cap;
    char *names;       size_t names_len, names_cap;
    char *fold_names;  size_t fold_names_len, fold_names_cap;
    int *view;         int view_count, view_cap;   /* 过滤+排序后的条目下标 */
    int *view_tmp;                                    /* 归并排序用的暂存区 */
    int *row_of;                                      /* 条目下标 -> 视图行（不在视图里是 -1），view 的反查 */
    int row_of_cap;
    int *name_index;                                  /* 名字 -> 条目下标（开放寻址，增量补条目时用）；NULL 还没建 */
    int name_index_cap;
    int name_index_tombs;                             /* 名字索引里的墓碑数：太密就重建 */
    unsigned view_revision;                           /* 视图每重建成功一次加一：框选等增量状态据此判断视图换过 */
    int n_dirs, n_files, n_links;
    int err;                                          /* 读取失败时的 errno */
    bool loaded;
    bool truncated;                                   /* 超过 AFE_MAX_ENTRIES 被截断 */
    char cache_query[128];                            /* 上次查询；新查询是它的延长时可增量过滤 */
    int cache_count;
    int64_t cache_since, cache_before;
    afe_sort_key cache_sort; bool cache_desc, cache_hidden, cache_valid;
    afe_filter cache_filter;
    double load_ms;                                   /* 读盘耗时 */
    uint64_t read_bytes;                              /* 本快照读到的文件名字节数 */
    uint64_t stat_calls;                              /* 目录快照逐项 fstatat 次数（批量属性覆盖的条目不增加） */
    uint64_t free_bytes, total_bytes; bool have_space;/* statvfs 缓存，读目录时取一次 */
    uint64_t root_dev, root_inode;
} afe_dir;

/* 在提交任务前由所有者创建只读快照。out 必须为空，之后用 afe_dir_free 释放。 */
void afe_dir_share_entries(afe_dir *out, afe_dir *source);
void afe_dir_free(afe_dir *d);
/* 删除文件、符号链接或整棵目录树；已不存在的路径算成功。 */
bool afe_remove_tree(const char *path);
typedef enum { AFE_LOAD_OK = 0, AFE_LOAD_ERROR = -1, AFE_LOAD_SLOW = 1, AFE_LOAD_CANCELLED = 2 } afe_load_status;
/* 读入目录全部条目（含隐藏项）；隐藏项的过滤在 rebuild_view 里做。
 * budget_ms >= 0 时在调用线程上最多花这么久：超时就丢掉已读的，把 *d 清空到只剩 path，
 * 返回 AFE_LOAD_SLOW，由调用方转给后台线程；budget_ms < 0 表示不限时。
 * 可以在任意线程上调用：排序不用全局状态，两个线程各排各的目录互不影响 */
afe_load_status afe_dir_load(afe_dir *d, const char *path, double budget_ms);
/* 目录遍历：macOS 上普通目录用 getattrlistbulk 批量取属性；文件系统不支持或目录特别大时
 * 回退到 readdir + fstatat。调用方拿到的是条目自身的属性（符号链接不跟随；目录的 size 是 0）。 */
typedef struct afe_dir_iter afe_dir_iter;
/* objtype 取值与 macOS vnode 类型一致（VREG=1 … VFIFO=7），其他平台按同样编号填 */
enum {
    AFE_OBJ_NONE = 0,
    AFE_OBJ_REG  = 1,
    AFE_OBJ_DIR  = 2,
    AFE_OBJ_BLK  = 3,
    AFE_OBJ_CHR  = 4,
    AFE_OBJ_LNK  = 5,
    AFE_OBJ_SOCK = 6,
    AFE_OBJ_FIFO = 7,
};
typedef struct {
    const char *name;          /* 不归调用方所有，下次取下一项前有效；已跳过 . 和 .. */
    uint32_t name_len;
    uint16_t mode;             /* S_IF* | 权限位；元数据不全时可能是按 d_type 推的类型 */
    uint32_t objtype;          /* macOS vnode 类型，0 未知 */
    uint32_t flags;            /* st_flags */
    uint32_t nlink;
    uint64_t dev, ino;
    uint64_t size;             /* 文件逻辑大小；目录为 0 */
    uint64_t alloc;            /* 占用磁盘字节（同 st_blocks * 512） */
    int64_t mtime_sec, mtime_nsec;
    int err;                   /* 元数据不完整时的 errno，0 表示没有逐项错误 */
    bool valid;                /* 类型、权限、修改时间齐全 */
    bool has_size, has_alloc, has_nlink, has_flags, has_identity;
    bool from_bulk;
} afe_dirent_meta;
typedef enum { AFE_ITER_END = 0, AFE_ITER_ENTRY = 1, AFE_ITER_ERROR = -1 } afe_iter_status;
afe_dir_iter *afe_dir_iter_open(const char *path);
/* 已打开的目录描述符：调用后 fd 归迭代器所有。 */
afe_dir_iter *afe_dir_iter_open_fd(int fd);
afe_iter_status afe_dir_iter_next(afe_dir_iter *it, afe_dirent_meta *out);
int afe_dir_iter_dirfd(const afe_dir_iter *it);
bool afe_dir_iter_error(const afe_dir_iter *it);
int afe_dir_iter_errno(const afe_dir_iter *it);
void afe_dir_iter_close(afe_dir_iter *it);

void afe_dir_rebuild_view(afe_dir *d, afe_sort_key key, bool desc, const char *query, bool show_hidden, const afe_filter *filter);
/* 后台版本以原子方式读取取消标志。取消后不发布部分目录或视图。 */
afe_load_status afe_dir_load_cancelable(afe_dir *d, const char *path, double budget_ms, const volatile int *cancel);
bool afe_dir_rebuild_cancelable(afe_dir *d, afe_sort_key key, bool desc, const char *query,
                                bool show_hidden, const afe_filter *filter, const volatile int *cancel);
afe_patch_status afe_dir_patch_child(afe_dir *d, const char *name, bool removed_hint, int *item,
                                     uint64_t *old_size);
/* 后台线程已经 lstat 好的直接子项属性；exists=false 时 err 是失败原因。 */
typedef struct {
    bool exists;
    int err;
    struct stat st;
    bool target_valid;
    struct stat target;
} afe_child_stat;
/* 只用取好的属性改条目表（不开目录、不读盘），界面线程收尾用。 */
bool afe_dir_patch_apply_begin(afe_dir *d);
afe_patch_status afe_dir_patch_child_stat(afe_dir *d, const char *name,
                                          const afe_child_stat *cs, bool removed_hint,
                                          int *item, uint64_t *old_size);
/* 批次补条目分两步：先只查快照出计划，再按计划改（改的顺序由调用方定）。 */
typedef struct {
    afe_patch_status status;
    int item;                  /* REMOVED/REPLACED 时是快照里的下标；ADDED 是 -1 */
    uint64_t old_size;
} afe_patch_plan;
afe_patch_status afe_dir_patch_plan_child(afe_dir *d, const char *name,
                                          const afe_child_stat *cs, bool removed_hint,
                                          afe_patch_plan *plan);
afe_patch_status afe_dir_patch_apply_plan(afe_dir *d, const char *name,
                                          const afe_child_stat *cs, const afe_patch_plan *plan);
/* 批量补丁的平行数组输入：names[i]、stats[i]、plans[i] 描述同一项变化，三者长度必须
 * 一致。checked 入口在入口处核对长度，不一致（或有负长度）直接返回 false，不改目录状态。
 * 调用方分开维护三份缓冲区长度时用 checked 入口核验；只有单一批次长度 n 的调用方继续用
 * afe_dir_patch_apply_batch(..., n, ...)（它用同一个 n 约束三者，现有调用方不用改）。 */
typedef struct {
    const char *const *names; int names_len;
    const afe_child_stat *stats; int stats_len;
    const afe_patch_plan *plans; int plans_len;
} afe_patch_batch;
bool afe_dir_patch_apply_batch_checked(afe_dir *d, const afe_patch_batch *batch,
                                       afe_sort_key key, bool desc, const char *query,
                                       bool show_hidden, const afe_filter *filter,
                                       int *remap);
/* 批量应用已经规划好的子项变化：新增按 plans 顺序追加，替换原地改，删除一次压缩条目表，
 * 名字索引和视图索引各扫一遍。names/stats/plans 必须是长度 n 的平行数组；remap 至少
 * old_count 个元素，返回每个旧条目的新下标（删除的是 -1）。视图维护和单条
 * afe_dir_view_patch 用同一套规则：排序含降序名字与下标平手，过滤视图中不可见的变化
 * 不进视图，row_of 在 count 之后的尾部槽位保持 -1，有可见变化才递增 view_revision。
 * 返回 false 表示不能安全增量应用（例如相对日期跨午夜、缺少视图或计划非法），
 * 调用方要整目录重读；返回 false 时条目表和视图索引保持原样，名字索引仍是原条目的
 * 有效映射（调用 begin 时可能按原条目重建过）。 */
bool afe_dir_patch_apply_batch(afe_dir *d, const char *const *names,
                               const afe_child_stat *stats,
                               const afe_patch_plan *plans, int n,
                               afe_sort_key key, bool desc, const char *query,
                               bool show_hidden, const afe_filter *filter,
                               int *remap);
void afe_dir_name_index_drop(afe_dir *d);
/* 一次事件批次共用同一个目录句柄：begin 核对目录身份，之后逐个补，最后 end。 */
typedef struct { int fd; } afe_patch_ctx;
bool afe_dir_patch_begin(afe_dir *d, afe_patch_ctx *ctx);
afe_patch_status afe_dir_patch_child_at(afe_dir *d, afe_patch_ctx *ctx, const char *name,
                                        bool removed_hint, int *item, uint64_t *old_size);
void afe_dir_patch_end(afe_patch_ctx *ctx);
/* 条目表已经被 afe_dir_patch_child 改过之后，按同一次操作把视图索引跟着挪一格。
 * item 是新增/替换后的条目下标，删除时是被删掉的那一项原来的下标。
 * key/desc/query/show_hidden/filter 是当前视图的排序和筛选条件。 */
/* 返回 false 表示这次变化没法只靠增量保证一致（例如相对日期跨了午夜），调用方要整目录重读。 */
bool afe_dir_view_patch(afe_dir *d, afe_patch_status status, int item,
                        afe_sort_key key, bool desc, const char *query,
                        bool show_hidden, const afe_filter *filter);
const char *afe_entry_name(const afe_dir *d, int i);
/* 所在目录的相对路径（相对 $HOME，家目录外相对文件系统根）和层数。
 * 两者都在 afe_dir 快照阶段算好；界面线程只读，不做拼接。 */
const char *afe_entry_subdir(const afe_dir *d, int i);
int afe_entry_depth(const afe_dir *d, int i);
afe_kind afe_kind_of(const char *name, bool is_dir);   /* 按扩展名认种类（fs.c 列表行用的同一个）*/
const char *afe_kind_label(afe_kind k);
bool afe_filter_active(const afe_filter *filter);
/* 权限写成 chmod 的写法：755、644；带 setuid / setgid / sticky 的是四位，4755。
 * mode 是 0（读不到）写 "—" */
void afe_fmt_mode(uint16_t mode, char *out, size_t cap);
/* 权限写成 ls -l 那一串：drwxr-xr-x。setuid、setgid、sticky 写成 s / S / t / T。out 至少 12 个字节 */
void afe_mode_string(mode_t mode, char out[12]);
void afe_fmt_size(uint64_t bytes, char *out, size_t cap);
/* 千分位逗号：1234567 -> "1,234,567"（属性面板、空间分析共用）*/
void afe_fmt_count(uint64_t v, char *out, size_t cap);
/* "." 和 ".." 这两个目录项的名字 */
static inline bool afe_is_dot_name(const char *name) {
    return name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0));
}
void afe_fmt_time(int64_t t, char *out, size_t cap);
int  afe_view_row_of_item(const afe_dir *d, int item);

#endif
