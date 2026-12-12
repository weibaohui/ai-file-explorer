/*
 * theme.c —— 外观：明暗、主题色和应用预设
 *
 * 外观存在 settings.conf，默认的不存：
 *   theme   system（跟着系统走，默认）/ light / dark
 *   accent  CUI 给主题色起的名字（blue 是默认的；还有 neutral、violet、green、amber、orange、coral、rose）
 *   theme_preset  应用配色的名字，省略时沿用 CUI 的主题色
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

#include "afe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_modes[AFE_THEME_COUNT] = { "system", "light", "dark" };

/* 预设沿用 CUI accent 的控件配色，再给主要界面层级着色。 */
static const struct {
    const char *key, *label;
    cui_accent accent;
    uint32_t colors[2][5];
} k_presets[] = {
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
    int preset = afe_theme_preset(a);
    if (!preset) return false;
    cui_ctx *ui = a->ui;
    cui_theme *theme = cui_theme_get(ui);
    memcpy(base, theme->colors, sizeof theme->colors);
    const uint32_t *colors = k_presets[preset].colors[cui_get_theme_mode(ui) == CUI_THEME_DARK];
    for (size_t i = 0; i < sizeof k_preset_tokens / sizeof k_preset_tokens[0]; i++)
        theme->colors[k_preset_tokens[i]] = CUI_RGB(colors[i]);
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
    a->theme_pending = false;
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
        a->theme_pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        note_full(a, "明暗");
    }
}

void afe_theme_set_accent(afe_app *a, cui_accent accent) {
    if ((int)accent < 0 || accent >= CUI_ACCENT_COUNT) accent = AFE_ACCENT_DEFAULT;
    if (afe_settings_set(a, "accent", accent == AFE_ACCENT_DEFAULT ? "" : cui_accent_name(accent))) {
        a->theme_pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        note_full(a, "主题色");
    }
}

void afe_theme_set_preset(afe_app *a, int preset) {
    if (preset < 0 || preset >= afe_theme_preset_count() || preset == afe_theme_preset(a)) return;
    if (afe_settings_set_persistent(a, "theme_preset", k_presets[preset].key)) {
        a->theme_pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        afe_note(a, "未能保存外观预设", CUI_TONE_WARNING);
    }
}

/* 代表每种主题色的色块画成什么颜色：CUI 里那种主题色在那种明暗下的值，浅色一行、深色一行，下标是 cui_accent 减一
 * （中性色是灰的，CUI 按公式算，afe_theme_swatch 里也现算）。CUI 没有把这张表对外给出来，这里是照它的 cui__accents
 * 抄的——所以自测里把每种主题色、每种明暗各对了一遍：色块的颜色要同界面上实际用的那个颜色（CUI_TOKEN_ACCENT）
 * 一模一样，升级了 CUI 以后对不上会报出来 */
static const uint32_t k_accent_hex[2][CUI_ACCENT_COUNT - 1] = {
    { 0x7747ff, 0x0562ef, 0x00864b, 0xf3ad20, 0xc25300, 0xd1403a, 0xd23286 },   /* 浅色 */
    { 0xa78bff, 0x6ba3ff, 0x53dca6, 0xffcb62, 0xffad5e, 0xff9386, 0xff8bc5 },   /* 深色 */
};

cui_color afe_theme_swatch(cui_ctx *ui, cui_accent accent) {
    bool dark = cui_get_theme_mode(ui) == CUI_THEME_DARK;
    if (accent <= CUI_ACCENT_NEUTRAL || accent >= CUI_ACCENT_COUNT) return cui_oklch(dark ? 0.80f : 0.33f, 0, 0, 1);
    return CUI_RGB(k_accent_hex[dark][accent - 1]);
}
