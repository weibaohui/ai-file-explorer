#ifndef AFE_EXTENSIONS_H
#define AFE_EXTENSIONS_H

#include "base.h"

struct afe_app;

/* 扩展目录：~/.FileExplorer/extensions/{theme,skills}（自测用 AFE_EXTENSIONS_DIR 指到沙盒）。
 * 扫描只读这里面的普通文件和目录；不跟随符号链接，不让路径跑出根目录。 */

bool afe_extensions_root(char *out, size_t cap);
bool afe_ext_theme_dir(char *out, size_t cap);
bool afe_ext_skills_dir(char *out, size_t cap);
bool afe_ext_ensure_dir(const char *path);
bool afe_ext_valid_id(const char *id, size_t max);
bool afe_ext_sanitize_native_id(const char *id, char *out, size_t cap);

/* 打开一个目录（目录本身可以是符号链接，但打开后不跟随里面的符号链接）。 */
bool afe_ext_open_dir(const char *path, int *fd);

/* 从已经打开的目录里按名称读一个普通文件：符号链接、非普通文件、超过 max_size 的都拒绝。
 * 文件比 out 大时最多读到 cap - 1 字节；返回时 *len 是实际读到的字节数。 */
bool afe_ext_read_at(int dirfd, const char *name, char *out, size_t cap, size_t *len, size_t max_size);

/* 扩展更新：下载 Release 资产、安全解压和整体替换。失败时 err 里有用户可读的一句话。 */
typedef enum {
    AFE_EXT_UPDATE_IDLE = 0,
    AFE_EXT_UPDATE_RUNNING,
    AFE_EXT_UPDATE_SUCCESS,
    AFE_EXT_UPDATE_FAILED,
    AFE_EXT_UPDATE_CONFIRM
} afe_ext_update_state;

typedef struct afe_ext_update afe_ext_update;
bool afe_ext_update_is_theme(afe_ext_update *update);
bool afe_ext_update_running(afe_ext_update *update);
bool afe_ext_update_awaiting_confirm(afe_ext_update *update);
double afe_ext_update_started_at(afe_ext_update *update);
afe_ext_update_state afe_ext_update_state_of(const afe_ext_update *update);
const char *afe_ext_update_error(afe_ext_update *update);
const char *afe_ext_update_current_version(afe_ext_update *update);
const char *afe_ext_update_target_version(afe_ext_update *update);
const char *afe_ext_update_source(afe_ext_update *update);
const char *afe_ext_update_asset(afe_ext_update *update);
const char *afe_ext_update_sha256(afe_ext_update *update);
const char *afe_ext_update_backup(afe_ext_update *update);
bool afe_ext_update_verified(afe_ext_update *update);
void afe_ext_update_theme(afe_app *a);
void afe_ext_update_skills(afe_app *a);
void afe_ext_update_confirm(afe_app *a);
void afe_ext_update_cancel(afe_app *a);
void afe_ext_update_release(afe_ext_update **update);

/* 把已经下载好的 zip 安全解压，再整体替换主题/技能扩展目录。
 * zip 顶层必须是 theme/ 或 skills/；失败时原有目录保持不变。 */
bool afe_ext_install_zip(const char *zip_path, bool theme, char *error, size_t error_cap);
bool afe_ext_install_zip_ex(const char *zip_path, bool theme, char *backup, size_t backup_cap,
                            char *error, size_t error_cap);

#endif /* AFE_EXTENSIONS_H */
