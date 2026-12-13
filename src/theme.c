/*
 * theme.c —— 外观：明暗、主题色和应用预设
 *
 * 明暗、主题色和预设存在 settings.conf，默认值省略：
 *   theme   system（跟着系统走，默认）/ light / dark
 *   accent  CUI 给主题色起的名字（blue 是默认的；还有 neutral、violet、green、amber、orange、coral、rose）
 *   theme_preset  应用配色的名字，省略时沿用 CUI 的主题色
 * 自定义颜色单独保存在 theme-colors.conf。
 *
 * 启动的时候不给 CUI"换"主题：建窗口时就把明暗和主题色交给它（afe_theme_startup）。CUI 换主题带一段过渡，
 * 建好再换，窗口会先亮一下系统的明暗、再渐变成设置里的。
 *
 * "跟着系统走"用的是 CUI 的 cui_app_follow_system_theme：开着的时候，CUI 每次等输入回来都把系统
 * 此刻的明暗设上去，系统换了它就跟着换。所以选了浅色或深色要先把它关掉，不然刚设好又被系统盖回去；
 * 选回"跟着系统走"要先把应用自己的外观交还给系统（afe_native_appearance）再打开它——CUI 问系统
 * 现在是深是浅，看的是应用自己的外观，给它设过值就问不到系统了。
 *
 * 这里只管值、怎么用上，和色块的颜色；设置框里那一节画在 ui_settings.c。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_modes[AFE_THEME_COUNT] = { "system", "light", "dark" };

/* 预设沿用 CUI accent 的控件配色，再给主要界面层级着色。 */
static const struct {
    const char *key, *label;
    cui_accent accent;
    uint32_t colors[2][5];
} k_presets[AFE_THEME_PRESET_COUNT] = {
    { "", "默认", AFE_ACCENT_DEFAULT, {{0}} },
    { "sea-mist", "海雾", CUI_ACCENT_GREEN,
      {{0xeaf4f2, 0xf7fbfa, 0xffffff, 0xe1edea, 0xc5d9d4},
       {0x141e1d, 0x1b2726, 0x253432, 0x182221, 0x3a504c}} },
    { "sand", "暖砂", CUI_ACCENT_ORANGE,
      {{0xf6eee4, 0xfffaf3, 0xfffdf9, 0xefe4d5, 0xddccba},
       {0x211b17, 0x2b231c, 0x382d24, 0x261e19, 0x554438}} },
    { "dusk", "暮紫", CUI_ACCENT_VIOLET,
      {{0xf1eef8, 0xfcfaff, 0xffffff, 0xeae4f3, 0xd4cbe3},
       {0x1b1823, 0x241f30, 0x312a40, 0x1f1a2a, 0x4b405d}} },
};

static const cui_token k_preset_tokens[] = {
    CUI_TOKEN_BACKGROUND, CUI_TOKEN_SURFACE, CUI_TOKEN_SURFACE_RAISED,
    CUI_TOKEN_SURFACE_MUTED, CUI_TOKEN_BORDER,
};

/* 配色文件按这张表的顺序存 RGB，每项六个字符。新增角色放在末尾，已有位置保持不变。 */
static const struct {
    cui_token token;
    const char *label;
} k_colors[] = {
    { CUI_TOKEN_BACKGROUND, "窗口背景" },
    { CUI_TOKEN_SURFACE, "内容背景" },
    { CUI_TOKEN_SURFACE_RAISED, "浮层背景" },
    { CUI_TOKEN_SURFACE_MUTED, "弱化背景" },
    { CUI_TOKEN_FOREGROUND, "主要文字" },
    { CUI_TOKEN_TEXT_SECONDARY, "次要文字" },
    { CUI_TOKEN_TEXT_MUTED, "弱化文字" },
    { CUI_TOKEN_BORDER, "边框" },
    { CUI_TOKEN_BORDER_SUBTLE, "弱化边框" },
    { CUI_TOKEN_BORDER_STRONG, "强化边框" },
    { CUI_TOKEN_ACCENT, "强调色" },
    { CUI_TOKEN_ACCENT_STRONG, "强化强调色" },
    { CUI_TOKEN_ACCENT_SUBTLE, "浅强调底色" },
    { CUI_TOKEN_ACCENT_FOREGROUND, "强调色上的文字" },
    { CUI_TOKEN_SUCCESS, "成功" },
    { CUI_TOKEN_WARNING, "警告" },
    { CUI_TOKEN_DANGER, "危险" },
    { CUI_TOKEN_INFO, "信息" },
    { CUI_TOKEN_CONTROL_ON, "控件打开背景" },
    { CUI_TOKEN_CONTROL_GLYPH, "控件符号" },
    { CUI_TOKEN_CONTROL_TRACK, "控件轨道" },
    { CUI_TOKEN_CONTROL_TRACK_HOVER, "控件轨道悬停" },
    { CUI_TOKEN_CONTROL_THUMB, "控件滑块" },
    { CUI_TOKEN_CONTROL_THUMB_ON, "控件打开滑块" },
    { CUI_TOKEN_HOVER, "悬停底色" },
    { CUI_TOKEN_ACTIVE, "按下底色" },
    { CUI_TOKEN_SCRIM, "模态遮罩" },
    { CUI_TOKEN_FOCUS_RING, "键盘焦点框" },
    { CUI_TOKEN_SERIES_1, "图表系列 1" },
    { CUI_TOKEN_SERIES_2, "图表系列 2" },
    { CUI_TOKEN_SERIES_3, "图表系列 3" },
    { CUI_TOKEN_SERIES_4, "图表系列 4" },
    { CUI_TOKEN_SERIES_5, "图表系列 5" },
    { CUI_TOKEN_SERIES_6, "图表系列 6" },
};

enum { COLOR_DIGITS = 6, COLOR_COUNT = sizeof k_colors / sizeof k_colors[0] };

int afe_theme_color_count(void) { return COLOR_COUNT; }

const char *afe_theme_color_label(int slot) { return k_colors[slot].label; }

cui_color afe_theme_color(cui_ctx *ui, int slot) {
    return cui_token_color(ui, k_colors[slot].token);
}

static void palette_key(char key[32], int preset, bool dark) {
    snprintf(key, 32, "palette.%s.%s", preset ? k_presets[preset].key : "default", dark ? "dark" : "light");
}

void afe_theme_palette_load(afe_app *a) {
    char path[AFE_PATH_MAX];
    afe_user_data_file("AFE_PALETTE_FILE", "theme-colors.conf", path, sizeof path);
    a->theme.colors_loaded = false;
    FILE *fp = fopen(path, "r");
    if (!fp) {
        if (errno != ENOENT) return;
        /* 兼容之前试用版本，首次保存会将已有覆盖一起写入独立文件。 */
        for (int preset = 0; preset < AFE_THEME_PRESET_COUNT; preset++) {
            for (int dark = 0; dark < 2; dark++) {
                char key[32];
                palette_key(key, preset, dark);
                snprintf(a->theme.colors[preset][dark], AFE_SET_VALUE_MAX, "%s", afe_settings_get(a, key));
            }
        }
        a->theme.colors_loaded = true;
        return;
    }
    char colors[AFE_THEME_PRESET_COUNT][2][AFE_SET_VALUE_MAX] = {{{0}}};
    char line[AFE_SET_VALUE_MAX + 64];
    while (fgets(line, sizeof line, fp)) {
        if (!strchr(line, '\n') && !feof(fp)) {
            int ch;
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
            continue;
        }
        char key[32], value[AFE_SET_VALUE_MAX];
        if (sscanf(line, "%31s = %255s", key, value) != 2) continue;
        for (int preset = 0; preset < AFE_THEME_PRESET_COUNT; preset++) {
            for (int dark = 0; dark < 2; dark++) {
                char expected[32];
                palette_key(expected, preset, dark);
                if (!strcmp(key, expected))
                    snprintf(colors[preset][dark], AFE_SET_VALUE_MAX, "%s", value);
            }
        }
    }
    bool read_ok = !ferror(fp);
    if (fclose(fp) == 0 && read_ok) {
        memcpy(a->theme.colors, colors, sizeof colors);
        a->theme.colors_loaded = true;
    }
}

static bool save_palette(const afe_app *a, int changed_preset, bool changed_dark, const char *value) {
    char path[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    afe_user_data_file("AFE_PALETTE_FILE", "theme-colors.conf", path, sizeof path);
    FILE *fp = afe_user_data_begin_private(path, tmp, sizeof tmp);
    if (!fp) return false;
    fprintf(fp, "# FileExplorer 自定义配色，每个颜色角色占六位 RGB，------ 表示沿用预设\n");
    for (int preset = 0; preset < AFE_THEME_PRESET_COUNT; preset++) {
        for (int dark = 0; dark < 2; dark++) {
            const char *entry = preset == changed_preset && dark == changed_dark
                              ? value : a->theme.colors[preset][dark];
            if (!*entry) continue;
            char key[32];
            palette_key(key, preset, dark);
            fprintf(fp, "%s = %s\n", key, entry);
        }
    }
    return afe_user_data_end(fp, path, tmp);
}

static bool read_color(const char *value, size_t len, int slot, uint32_t *rgb) {
    if (slot < 0 || slot >= COLOR_COUNT || (size_t)(slot + 1) * COLOR_DIGITS > len) return false;
    char hex[COLOR_DIGITS + 1];
    memcpy(hex, value + slot * COLOR_DIGITS, COLOR_DIGITS);
    hex[COLOR_DIGITS] = 0;
    if (strspn(hex, "0123456789abcdefABCDEF") != COLOR_DIGITS) return false;
    *rgb = (uint32_t)strtoul(hex, NULL, 16);
    return true;
}

bool afe_theme_color_is_custom(const afe_app *a, int slot) {
    const char *value = a->theme.colors[afe_theme_preset(a)][cui_get_theme_mode(a->ui) == CUI_THEME_DARK];
    uint32_t rgb;
    return read_color(value, strlen(value), slot, &rgb);
}

bool afe_theme_set_color(afe_app *a, int slot, const cui_color *color) {
    if (slot < 0 || slot >= COLOR_COUNT || !a->ui) return false;
    if (!a->theme.colors_loaded) {
        afe_theme_palette_load(a);
        if (!a->theme.colors_loaded) {
            afe_note(a, "无法读取原有配色，颜色未保存", CUI_TONE_WARNING);
            return false;
        }
    }
    int preset = afe_theme_preset(a);
    bool dark = cui_get_theme_mode(a->ui) == CUI_THEME_DARK;
    char *old = a->theme.colors[preset][dark];
    char value[COLOR_COUNT * COLOR_DIGITS + 1];
    memset(value, '-', sizeof value - 1);
    size_t old_len = strlen(old);
    size_t len = 0;
    for (int i = 0; i < COLOR_COUNT; i++) {
        size_t offset = i * COLOR_DIGITS;
        uint32_t rgb;
        if (i == slot) {
            if (!color) continue;
            rgb = (uint32_t)color->r << 16 | (uint32_t)color->g << 8 | color->b;
        } else if (!read_color(old, old_len, i, &rgb)) {
            continue;
        }
        char hex[COLOR_DIGITS + 1];
        snprintf(hex, sizeof hex, "%06x", rgb);
        memcpy(value + offset, hex, COLOR_DIGITS);
        len = offset + COLOR_DIGITS;
    }
    value[len] = 0;
    if (!save_palette(a, preset, dark, value)) {
        afe_note(a, "未能保存自定义配色", CUI_TONE_WARNING);
        return false;
    }
    memcpy(old, value, len + 1);
    cui_request_redraw(a->ui);
    return true;
}

int afe_theme_preset_count(void) {
    return sizeof k_presets / sizeof k_presets[0];
}

const char *afe_theme_preset_label(int preset) {
    return k_presets[preset].label;
}

int afe_theme_preset(const afe_app *a) {
    const char *key = afe_settings_get(a, "theme_preset");
    for (int i = 1; i < afe_theme_preset_count(); i++)
        if (!strcmp(key, k_presets[i].key)) return i;
    return 0;
}

int afe_theme_mode(const afe_app *a) {
    const char *v = afe_settings_get(a, "theme");
    for (int i = 1; i < AFE_THEME_COUNT; i++)
        if (!strcmp(v, k_modes[i])) return i;
    return AFE_THEME_SYSTEM;            /* 没设置过，或者写的不是这三种：跟着系统走 */
}

const char *afe_theme_mode_name(int mode) {
    return mode > 0 && mode < AFE_THEME_COUNT ? k_modes[mode] : k_modes[AFE_THEME_SYSTEM];
}

cui_accent afe_theme_accent(const afe_app *a) {
    int preset = afe_theme_preset(a);
    if (preset) return k_presets[preset].accent;
    const char *v = afe_settings_get(a, "accent");
    if (*v)
        for (int i = 0; i < CUI_ACCENT_COUNT; i++)
            if (!strcmp(v, cui_accent_name((cui_accent)i))) return (cui_accent)i;
    return AFE_ACCENT_DEFAULT;          /* 没设置过，或者写得不认识：蓝色 */
}

cui_theme_mode afe_theme_startup(const afe_app *a, bool *follow_system) {
    const char *env = getenv("AFE_THEME");           /* 自测、截图用：AFE_THEME=light|dark 固定成某一种 */
    if (env) {
        *follow_system = false;
        return !strcmp(env, "light") ? CUI_THEME_LIGHT : CUI_THEME_DARK;
    }
    *follow_system = afe_theme_mode(a) == AFE_THEME_SYSTEM;
    return afe_theme_mode(a) == AFE_THEME_DARK ? CUI_THEME_DARK : CUI_THEME_LIGHT;
}

bool afe_theme_begin_palette(afe_app *a, cui_color base[CUI_TOKEN_COUNT]) {
    cui_ctx *ui = a->ui;
    if (!ui) return false;
    int preset = afe_theme_preset(a);
    bool dark = cui_get_theme_mode(ui) == CUI_THEME_DARK;
    const char *custom = a->theme.colors[preset][dark];
    size_t len = strlen(custom);
    if (!preset && !len) return false;
    cui_theme *theme = cui_theme_get(ui);
    memcpy(base, theme->colors, sizeof theme->colors);
    if (preset) {
        const uint32_t *colors = k_presets[preset].colors[dark];
        for (size_t i = 0; i < sizeof k_preset_tokens / sizeof k_preset_tokens[0]; i++)
            theme->colors[k_preset_tokens[i]] = CUI_RGB(colors[i]);
    }
    for (int i = 0; i < COLOR_COUNT; i++) {
        uint32_t rgb;
        if (!read_color(custom, len, i, &rgb)) continue;
        cui_token token = k_colors[i].token;
        cui_color color = CUI_RGB(rgb);
        color.a = theme->colors[token].a;
        theme->colors[token] = color;
    }
    return true;
}

void afe_theme_end_palette(afe_app *a, const cui_color base[CUI_TOKEN_COUNT]) {
    /* 画布、弹出层在 end_frame 才绘制。绘制后还原 CUI 的颜色，下一次明暗变化就有干净的过渡起点。 */
    cui_end_frame(a->ui);
    cui_theme *theme = cui_theme_get(a->ui);
    memcpy(theme->colors, base, sizeof theme->colors);
}

void afe_theme_apply(afe_app *a) {
    if (!a->ui || !a->ca) return;
    a->theme.pending = false;
    cui_set_accent(a->ui, afe_theme_accent(a));
    int mode = afe_theme_mode(a);
    cui_app_follow_system_theme(a->ca, false);      /* 选了浅色、深色要先把它关掉，不然刚设好又被系统盖回去 */
    afe_native_appearance(mode == AFE_THEME_SYSTEM, mode == AFE_THEME_DARK);
    if (mode == AFE_THEME_SYSTEM) {
        cui_app_follow_system_theme(a->ca, true);   /* 交还给系统以后再打开：它一打开就把系统此刻的明暗设上 */
    } else {
        cui_set_theme(a->ui, mode == AFE_THEME_DARK ? CUI_THEME_DARK : CUI_THEME_LIGHT);
    }
}

/* 存不进去时说一声。设置里的项数有上限（afe_settings_set 返回 false）：新加的一项存不下来，
 * 已经在的项照常能改、能删 */
static void note_full(afe_app *a, const char *what) {
    char msg[128];
    snprintf(msg, sizeof msg, "设置里的项数到上限了，%s存不下来：删掉几条不用的设置再试", what);
    afe_note(a, msg, CUI_TONE_WARNING);
}

void afe_theme_set(afe_app *a, int mode) {
    if (mode < 0 || mode >= AFE_THEME_COUNT) mode = AFE_THEME_SYSTEM;
    /* 存不进去就不换：换了就和存着的不一样，设置框里标的、下次启动用的都还是原来那种 */
    if (afe_settings_set(a, "theme", mode == AFE_THEME_SYSTEM ? "" : k_modes[mode])) { /* 默认的不存 */
        a->theme.pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        note_full(a, "明暗");
    }
}

void afe_theme_set_accent(afe_app *a, cui_accent accent) {
    if ((int)accent < 0 || accent >= CUI_ACCENT_COUNT) accent = AFE_ACCENT_DEFAULT;
    if (afe_settings_set(a, "accent", accent == AFE_ACCENT_DEFAULT ? "" : cui_accent_name(accent))) {
        a->theme.pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        note_full(a, "主题色");
    }
}

void afe_theme_set_preset(afe_app *a, int preset) {
    if (preset < 0 || preset >= afe_theme_preset_count() || preset == afe_theme_preset(a)) return;
    if (afe_settings_set_persistent(a, "theme_preset", k_presets[preset].key)) {
        a->theme.pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        afe_note(a, "未能保存外观预设", CUI_TONE_WARNING);
    }
}

cui_color afe_theme_swatch(cui_ctx *ui, cui_accent accent) {
    static cui_color swatches[2][CUI_ACCENT_COUNT];
    cui_theme_mode mode = cui_get_theme_mode(ui);
    if ((int)accent < 0 || accent >= CUI_ACCENT_COUNT) accent = AFE_ACCENT_DEFAULT;
    cui_color *swatch = &swatches[mode == CUI_THEME_DARK][accent];
    if (!swatch->a) {
        cui_ctx *preview = cui_create(&(cui_ctx_desc){ .theme = mode, .accent = accent, .no_default_fonts = true });
        if (!preview) return cui_token_color(ui, CUI_TOKEN_ACCENT);
        *swatch = cui_token_color(preview, CUI_TOKEN_ACCENT);
        cui_destroy(preview);
    }
    return *swatch;
}
