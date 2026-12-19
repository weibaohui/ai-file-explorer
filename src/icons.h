#ifndef AFE_ICONS_H
#define AFE_ICONS_H

#include "base.h"
#include <cui/cui.h>

/* 文件身份图标套餐。目录扫描、manifest 校验和图片尺寸检查在后台线程；
 * 解码结果回到界面线程后上传纹理。控件图标不使用这里的资源。 */
#define AFE_ICON_MAX_PIXELS 512
#define AFE_ICON_FILE_MAX (2u << 20)
#define AFE_ICON_BYTES_MAX (16u << 20)
#define AFE_ICON_PACK_MAX 16
#define AFE_ICON_ID_MAX 64

/* afe_kind 后面追加的可执行文件专用图标；MVP 固定按扩展名分类映射。 */
#define AFE_ICON_EXECUTABLE 14
#define AFE_ICON_KIND_COUNT 15

typedef struct {
    char id[AFE_ICON_ID_MAX];
    char name[64];
    char version[24];
    char author[48];
    char description[160];
    char root[AFE_PATH_MAX];
    char error[96];
    bool valid;
} afe_icon_pack;

typedef struct {
    cui_texture tex;
    int w, h;
} afe_icon_image;

typedef struct {
    afe_icon_pack packs[AFE_ICON_PACK_MAX];
    int pack_n;
    int valid_n;
    uint64_t catalog_gen;
    char selection[AFE_ICON_ID_MAX];
    char root[AFE_PATH_MAX];          /* 当前套餐根目录的私有副本；扫描发布后旧指针不能再用 */
    afe_icon_image images[AFE_ICON_KIND_COUNT][2];
    int image_count;
    size_t image_bytes;
    char active_id[AFE_ICON_ID_MAX];
    char active_name[64];
    bool active_default;
    bool active_missing;
    bool active_ready;
    uint64_t loaded_gen;
    afe_job *scan_job;
    afe_job *load_job;
    bool scan_notify;
    bool scan_truncated;
} afe_icons_state;

void afe_icons_init(afe_app *a);
void afe_icons_tick(cui_ctx *ui, afe_app *a);
void afe_icons_release(afe_app *a);
void afe_icons_refresh(afe_app *a, bool manual);
bool afe_icons_dir_path(char *out, size_t cap);
int afe_icons_count(const afe_app *a);
/* UI 序号只数有效套餐；返回值是内部目录里的下标，无效时是 -1。 */
int afe_icons_entry(const afe_app *a, int selection);
const char *afe_icons_id(const afe_app *a, int i);
const char *afe_icons_name(const afe_app *a, int i);
const char *afe_icons_meta(const afe_app *a, int i);
int afe_icons_active_ready(const afe_app *a);
/* 设置下拉里的序号：0 是默认；扩展包按 id 排序后从 1 开始。 */
int afe_icons_selected(const afe_app *a);
bool afe_icons_set(afe_app *a, int i);
/* 当前主题模式对应的文件身份纹理；默认套餐和缺失 kind 返回 0，调用方继续画 CUI 图标。 */
cui_texture afe_kind_texture(afe_app *a, afe_kind kind);
cui_texture afe_entry_texture(afe_app *a, const afe_entry *e);

#endif /* AFE_ICONS_H */
