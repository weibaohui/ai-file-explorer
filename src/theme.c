/*
 * theme.c —— 外观：浅色还是深色、用哪种主题色
 *
 * 两项都存在设置里（settings.conf），改了马上生效、马上存盘；默认的不存：
 *   theme   system（跟着系统走，默认）/ light / dark
 *   accent  CUI 给主题色起的名字（blue 是默认的；还有 neutral、violet、green、amber、orange、coral、rose）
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

void afe_theme_apply(afe_app *a) {
    if (!a->ui || !a->ca) return;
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
    if (afe_settings_set(a, "theme", mode == AFE_THEME_SYSTEM ? "" : k_modes[mode]))   /* 默认的不存 */
        afe_theme_apply(a);
    else
        note_full(a, "明暗");
}

void afe_theme_set_accent(afe_app *a, cui_accent accent) {
    if ((int)accent < 0 || accent >= CUI_ACCENT_COUNT) accent = AFE_ACCENT_DEFAULT;
    if (afe_settings_set(a, "accent", accent == AFE_ACCENT_DEFAULT ? "" : cui_accent_name(accent))) {
        if (a->ui) cui_set_accent(a->ui, accent);
    } else {
        note_full(a, "主题色");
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
