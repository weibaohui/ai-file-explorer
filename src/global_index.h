/*
 * global_index.h —— 可选的全局文件名索引（只存名字，不读文件内容）
 *
 * 方案：按根目录一份紧凑的目录记录文件。每条记录是一个目录的“直接子项名字表”，
 * 文件名搜索在所有记录的 child 上做 ASCII 不区分大小写的子串匹配。目录记录按目录
 * 一条、后写的覆盖先写的，增量更新只追加变化的目录记录；墓碑记录用来删掉整棵子树。
 * 这样不需要 SQLite / FTS 依赖，和仓库现有的“纯 C + POSIX、模块可单独编译”一致。
 *
 * 文件格式（全部小端）：
 *   头 72 字节 + 根路径：
 *     u32 magic 'FIDX'、u32 version、u32 header_size、u32 flags
 *     u64 root_dev、u64 root_ino
 *     i64 last_full_sec、i64 last_update_sec
 *     u64 record_count（写到文件里的记录数，含墓碑）
 *     u64 entry_count（最近一次完整/压缩后活着的文件名数）
 *     u16 root_len、u8 incomplete、u8 reserved
 *     u32 header_crc（前 68 字节的 FNV-1a）
 *     char root[root_len]（不保证 NUL 结尾，另有长度；最长 AFE_PATH_MAX）
 *   记录：
 *     u32 magic 'FIDR'、u32 body_len、u32 body_crc
 *     body:
 *       u32 rel_len、u64 mtime_ns、u32 child_count、u8 flags、u8 reserved[3]
 *       char rel[rel_len]（相对根目录，根自己就是空串；不以 / 开头）
 *       child_count * { u8 flags（bit0 是目录）、u16 name_len、char name[name_len] }
 *
 * 版本/恢复策略：
 *   - magic/version/header_crc 对不上：AFE_INDEX_ERR_VERSION 或 AFE_INDEX_ERR_CORRUPT，调用方把文件
 *     改名成 .corrupt 后重建，不尝试猜测旧格式。
 *   - 文件尾部被截断（例如写盘时掉电）：忽略残缺的尾记录，标记索引不完整，下一次保存
 *     整份重写；中间记录校验失败：整份判为损坏，按上面重建。
 *   - 每条记录带 FNV-1a 校验；写临时文件、fsync、rename 原子替换。追加更新先追加记录
 *     再回写提交条数。提交点之后的字节只触发文件重写。
 *   - 同一个目录出现多条记录时后写的覆盖先写的；墓碑记录（rel 对应整棵子树）删除
 *     已有记录。搜索/加载都按这个顺序解释。
 *
 * 隐私边界：索引只保存路径和文件名（以及目录修改时间/类型），不读文件内容、不保存
 * 权限位、所有者、扩展属性或文件大小。根目录必须由用户显式授权。
 */
#ifndef AFE_GLOBAL_INDEX_H
#define AFE_GLOBAL_INDEX_H

#include "base.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AFE_INDEX_RESULTS_MAX   200
#define AFE_INDEX_VERSION        1u
#define AFE_INDEX_MAX_RECORD     (32u * 1024u * 1024u)
#define AFE_INDEX_MAX_DEPTH      128
#define AFE_INDEX_DEFAULT_ENTRIES 2000000u

typedef struct afe_index_db afe_index_db;

typedef enum {
    AFE_INDEX_OK = 0,
    AFE_INDEX_ERR_MISSING,
    AFE_INDEX_ERR_CORRUPT,
    AFE_INDEX_ERR_VERSION,
    AFE_INDEX_ERR_IO,
    AFE_INDEX_ERR_DENIED,
    AFE_INDEX_ERR_CANCELLED,
    AFE_INDEX_ERR_NOMEM
} afe_index_status;

typedef struct {
    bool present;
    bool incomplete;
    bool corrupt;
    bool version_mismatch;
    bool needs_rebuild;               /* 加载发现记录缺失/尾部残缺/条目数不符：整根重扫 */
    bool needs_rewrite;               /* 只需整份压缩重写（例如未提交的追加残留） */
    uint64_t root_dev, root_ino;
    int64_t last_full_sec, last_update_sec;
    uint64_t records, entries;
    char root[AFE_PATH_MAX];
} afe_index_meta;

typedef struct {
    const volatile int *cancel;       /* 工作线程读；非空时每个目录/每 256 项检查一次 */
    const char *const *excludes;      /* 绝对路径前缀，或相对根目录的段（见 afe_index_excluded）*/
    int exclude_count;
    unsigned max_depth;
    uint64_t max_entries;
    void (*progress)(void *user, uint64_t dirs, uint64_t files, bool incomplete);
    void *progress_user;
} afe_index_opts;

typedef struct {
    char path[AFE_PATH_MAX];          /* 完整路径，根 + 相对路径 */
    uint16_t name_off;                /* 文件名在 path 中的偏移，复制结果时仍有效 */
    int match;                        /* 0 精确、1 前缀、2 普通子串；跨根合并时按它排序 */
    bool is_dir;
} afe_index_result;

static inline const char *afe_index_result_name(const afe_index_result *r) {
    return r->path + r->name_off;
}

afe_index_db *afe_index_new(const char *root);
void afe_index_free(afe_index_db *db);
const char *afe_index_db_root(const afe_index_db *db);
uint64_t afe_index_entry_count(const afe_index_db *db);
uint64_t afe_index_dir_count(const afe_index_db *db);
bool afe_index_incomplete(const afe_index_db *db);
void afe_index_set_incomplete(afe_index_db *db, bool incomplete);
void afe_index_set_identity(afe_index_db *db, uint64_t dev, uint64_t ino);
void afe_index_set_times(afe_index_db *db, int64_t last_full_sec, int64_t last_update_sec);
int64_t afe_index_last_full_sec(const afe_index_db *db);
int64_t afe_index_last_update_sec(const afe_index_db *db);
uint64_t afe_index_record_count(const afe_index_db *db);
/* 根目录还在、而且还是建索引时那个卷/目录（卷被卸载、换挂载点、目录被重建都算不在了）。 */
bool afe_index_root_available(const afe_index_db *db, bool *identity_changed);

/* 从磁盘清空并重新遍历。root 必须已经由用户授权。 */
afe_index_status afe_index_build(afe_index_db *db, const afe_index_opts *opts);
/* 增量：刷新这些相对目录的直接子项；subtrees 为 NULL 表示全部浅刷新，标记为 true 的目录重走子树。 */
afe_index_status afe_index_refresh(afe_index_db *db, const char *const *rel_dirs,
                                   const bool *subtrees, int count, const afe_index_opts *opts);
/* 删除相对目录（含自己）下面的所有记录，写墓碑，并同步移除父记录里的该目录项。 */
bool afe_index_remove_subtree(afe_index_db *db, const char *rel_dir);

/* opts 只用到 excludes（用 NULL 也行）。true 表示这个相对/绝对路径应跳过。 */
bool afe_index_excluded(const afe_index_db *db, const char *rel, const afe_index_opts *opts);

/* 读头（不动整份索引）；用于界面显示根是否存在、是否不完整。 */
afe_index_status afe_index_read_meta(const char *file, afe_index_meta *meta);
/* 只改头里的“不完整”标记：事件丢失/权限变化时界面不必等一次完整保存。 */
afe_index_status afe_index_mark_file_incomplete(const char *file, bool incomplete);
/* 只接受与 db 根路径相同的文件；成功时替换快照，失败保留原库。 */
afe_index_status afe_index_load(afe_index_db *db, const char *file, afe_index_meta *meta);
/* append=true 时只追加新记录并回头改头；否则整份重写（自动压缩）。 */
afe_index_status afe_index_save(afe_index_db *db, const char *file, bool append);

/* 不区分大小写的文件名子串搜索；精确/前缀命中排在普通子串命中前面。 */
int afe_index_search(const afe_index_db *db, const char *query,
                     afe_index_result *results, int max);

/* 两页已按 match 升序、各自去重的结果，等分时保留先前根的顺序。 */
int afe_index_merge_results(afe_index_result *page, int count, const afe_index_result *next, int n);

#endif /* AFE_GLOBAL_INDEX_H */
