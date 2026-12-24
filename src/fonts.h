#ifndef AFE_FONTS_H
#define AFE_FONTS_H

#include "base.h"
#include <cui/cui.h>
#include <stdbool.h>

#define AFE_FONT_NAME_MAX      128
#define AFE_FONT_PATH_MAX      1024
#define AFE_FONT_INSTALLED_MAX 512
#define AFE_FONT_CACHE_MAX     8

typedef struct {
    char name[AFE_FONT_NAME_MAX];
    char path[AFE_FONT_PATH_MAX];
} afe_font_entry;

/* 字体：内嵌 JetBrainsMono Nerd Font 三个字重（子集）作为 CUI_FONT_MONO，
 * 并给 body / medium / display 挂上回退；设置里也可以选本机已安装的 TrueType 字体。
 * 选本机字体时 CUI 的四个文字角色临时指向它，缺字回退内嵌字体和中文回退字体；
 * 不可用、加载失败或选回内嵌时恢复原来的字形。 */
typedef struct {
    bool embedded_tried;
    bool roles_saved;
    int original_roles[4];           /* CUI 内置 Inter / Geist / Geist Mono 的角色下标 */
    int embedded_loaded;             /* 加载成功的内嵌字重数（0–3）*/
    bool cjk_ok;
    bool local_active;
    bool local_has_icon;             /* 当前本机字体自己有没有 Nerd 图标字形 */
    bool local_fallback_missing;     /* 设置里的本机字体没找到，已回退内嵌 */
    bool local_fallback_load;        /* 设置里的本机字体加载失败，已回退内嵌 */
    char selected[AFE_FONT_NAME_MAX];    /* 设置里的名字；空用 embedded */
    char effective[AFE_FONT_NAME_MAX];   /* 实际生效的字体名：embedded / builtin / 本机名 */
    char source[24];                     /* embedded / local / builtin / fallback-missing / fallback-load */
    char embedded_regular_path[AFE_FONT_PATH_MAX];
    char embedded_medium_path[AFE_FONT_PATH_MAX];
    char embedded_bold_path[AFE_FONT_PATH_MAX];
    char cjk_path[AFE_FONT_PATH_MAX];
    bool default_fallbacks_attached;
    bool body_fallbacks_attached;
    bool local_fallbacks_attached;
    cui_font embedded_regular, embedded_medium, embedded_bold;
    cui_font cjk;
    afe_font_entry *installed;
    int installed_count;
    int installed_cap;
    bool installed_scanned;
    struct {
        char path[AFE_FONT_PATH_MAX];
        cui_font font;
    } cache[AFE_FONT_CACHE_MAX];
    int cache_count;
} afe_fonts_state;

/* 第一帧建好 CUI 上下文后调一次；之后在设置里换字体时由 afe_fonts_set 负责重画 */
void afe_fonts_apply(cui_ctx *ui, afe_app *a);
void afe_fonts_free(afe_app *a);

/* 设置框里的本机字体列表。第一次调用时才去问系统；按名字排好、去重 */
int afe_fonts_installed_count(afe_app *a);
const char *afe_fonts_installed_name(const afe_app *a, int i);
/* 下拉框当前选中的是第几项：0 = 内嵌，i + 1 = 本机列表第 i 个；
 * 设置里的字体不可用时回退内嵌，这里也返回 0 */
int afe_fonts_selected_index(const afe_app *a);
/* 选第 index 项（0 = 内嵌）。存盘失败时保持原样并返回 false */
bool afe_fonts_set(afe_app *a, int index);

/* 自测转储用：按当前字体链检查这个 Unicode 码点有没有真实字形 */
bool afe_fonts_glyph_visible(const struct afe_app *a, cui_font role, const char *utf8);

#endif /* AFE_FONTS_H */
