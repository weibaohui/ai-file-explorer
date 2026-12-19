#ifndef AFE_THEME_H
#define AFE_THEME_H

#include "settings.h"
#include <cui/cui.h>

#define AFE_THEME_PRESET_COUNT 4
#define AFE_THEME_EXT_MAX 32
#define AFE_THEME_ID_MAX 64
#define AFE_THEME_PALETTE_MAX 64

typedef struct {
    char id[AFE_THEME_ID_MAX];
    char name[64];
    char version[24];
    char author[48];
    cui_color colors[2][CUI_TOKEN_COUNT];   /* [0] 浅色、[1] 深色 */
} afe_theme_extension;

typedef struct {
    char id[AFE_THEME_ID_MAX];
    char light[AFE_SET_VALUE_MAX];
    char dark[AFE_SET_VALUE_MAX];
} afe_theme_palette_entry;

typedef struct {
    bool pending;             /* 本帧绘制后应用明暗和基础主题色 */
    bool colors_loaded;       /* 配色文件读取成功或尚未创建时，才允许写入 */
    afe_theme_palette_entry palettes[AFE_THEME_PALETTE_MAX];
    int palette_n;
    cui_color base[2][CUI_TOKEN_COUNT];     /* 内置默认主题的明暗两套，缺省 token 回退用 */
    afe_theme_extension ext[AFE_THEME_EXT_MAX];
    int ext_n;
    afe_job *scan_job;
    bool scan_notify;
    bool scan_truncated;
} afe_theme_state;

/* ------------------------------------------------------------------ */
/* theme.c —— 外观：浅色还是深色、用哪种主题色                           */
/* ------------------------------------------------------------------ */
/* 明暗有三种选法。AFE_THEME_SYSTEM 跟着系统走，没设置过的也是它 */
enum { AFE_THEME_SYSTEM = 0, AFE_THEME_LIGHT, AFE_THEME_DARK, AFE_THEME_COUNT };
#define AFE_ACCENT_DEFAULT CUI_ACCENT_BLUE    /* 没设置过的主题色 */
int  afe_theme_mode(const afe_app *a);            /* 设置里选的是哪一种（AFE_THEME_*）*/
const char *afe_theme_mode_name(int mode);        /* 设置文件里的写法：system / light / dark */
cui_accent afe_theme_accent(const afe_app *a);    /* 设置里的主题色，没设置过就是 AFE_ACCENT_DEFAULT */
/* 启动时建窗口用的：明暗，和要不要跟着系统走（main.c 把它们交给 cui_app_create）。
 * 自测、截图用的 AFE_THEME=light|dark 比设置优先：固定成那一种，也不跟着系统走 */
cui_theme_mode afe_theme_startup(const afe_app *a, bool *follow_system);
/* 按设置把外观用上（改了设置以后调）。要在界面画着的时候调：用到的 cui_ctx、cui_app 是 main.c 记在 a->ui、a->ca 上的 */
void afe_theme_apply(afe_app *a);
bool afe_theme_begin_palette(afe_app *a, cui_color base[CUI_TOKEN_COUNT]);
void afe_theme_palette_load(afe_app *a);
void afe_theme_end_palette(afe_app *a, const cui_color base[CUI_TOKEN_COUNT]);
/* 主题扩展：启动时扫描 ~/.FileExplorer/extensions/theme（后台任务） */
void afe_theme_init(afe_app *a);
void afe_theme_release(afe_app *a);
void afe_theme_refresh(afe_app *a, bool manual);
void afe_theme_update(afe_app *a);
int afe_theme_preset(const afe_app *a);
int afe_theme_preset_count(const afe_app *a);
const char *afe_theme_preset_id(const afe_app *a, int preset);
const char *afe_theme_preset_label(const afe_app *a, int preset);
void afe_theme_set_preset(afe_app *a, int preset);
int afe_theme_color_count(void);
const char *afe_theme_color_label(int slot);
cui_color afe_theme_color(cui_ctx *ui, int slot);
bool afe_theme_color_is_custom(const afe_app *a, int slot);
bool afe_theme_set_color(afe_app *a, int slot, const cui_color *color); /* NULL 恢复此项 */
void afe_theme_set(afe_app *a, int mode);         /* 换明暗：马上生效，并且存盘 */
void afe_theme_set_accent(afe_app *a, cui_accent accent);   /* 换主题色：同上 */
/* 设置里代表某种主题色的那个色块该画成什么颜色（当前明暗下的）*/
cui_color afe_theme_swatch(cui_ctx *ui, cui_accent accent);

#endif /* AFE_THEME_H */
