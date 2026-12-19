/*
 * theme.c —— 外观：明暗、主题色、内置预设和扩展主题
 *
 * 明暗、主题色和预设存在 settings.conf，默认值省略：
 *   theme   system（跟着系统走，默认）/ light / dark
 *   accent  CUI 给主题色起的名字（blue 是默认的；还有 neutral、violet、green、amber、orange、coral、rose）
 *   theme_preset  应用配色的 id，省略时沿用 CUI 的主题色
 * 自定义颜色单独保存在 theme-colors.conf，按主题 id 与明暗分别记录。
 *
 * 扩展主题放在 ~/.FileExplorer/extensions/theme/（自测用 AFE_EXTENSIONS_DIR 指到沙盒）：
 *   - 原生 JSON：<id>.json，light / dark 两套 CUI token，缺省 token 回退到内置默认
 *   - iTerm2 .itermcolors
 *   - Ghostty 主题文本（palette = 0=#...、background = #... 等）
 * 扫描和解析在后台任务里做；不解析、也不执行任何提示符脚本。
 *
 * 启动的时候不给 CUI"换"主题：建窗口时就把明暗和主题色交给它（afe_theme_startup）。CUI 换主题带一段过渡，
 * 建好再换，窗口会先亮一下系统的明暗、再渐变成设置里的。
 *
 * "跟着系统走"用的是 CUI 的 cui_app_follow_system_theme：开着的时候，CUI 每次等输入回来都把系统
 * 此刻的明暗设上去，系统换了它就跟着换。所以选了浅色或深色要先把它关掉，不然刚设好又被系统盖回去；
 * 选回"跟着系统走"要先把应用自己的外观交还给系统（afe_native_appearance）再打开它——CUI 问系统
 * 现在是深是浅，看的是应用自己的外观，给它设过值就问不到系统了。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "extensions.h"
#include "platform/native.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yyjson.h>

#define THEME_FILE_MAX (256u << 10)
#define THEME_SCAN_NAMES_MAX 65536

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

static pthread_once_t k_base_once = PTHREAD_ONCE_INIT;
static cui_color k_builtin_base[2][CUI_TOKEN_COUNT];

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

/* 34 个 CUI token 在主题 JSON 里的名字。 */
static const char *const k_token_names[CUI_TOKEN_COUNT] = {
    NULL,
    "background", "surface", "surface_raised", "surface_muted",
    "foreground", "text_secondary", "text_muted",
    "border", "border_subtle", "border_strong",
    "accent", "accent_strong", "accent_subtle", "accent_foreground",
    "success", "warning", "danger", "info",
    "control_on", "control_glyph", "control_track", "control_track_hover",
    "control_thumb", "control_thumb_on",
    "hover", "active", "scrim", "focus_ring",
    "series_1", "series_2", "series_3", "series_4", "series_5", "series_6",
};

/* ------------------------------------------------------------------ */
/* 颜色工具                                                            */
/* ------------------------------------------------------------------ */

static bool parse_hex_color(const char *text, cui_color *out) {
    if (!text || !out) return false;
    while (isspace((unsigned char)*text)) text++;
    if (*text == '#') text++;
    size_t n = strspn(text, "0123456789abcdefABCDEF");
    if (n != 6) return false;
    if (text[n] && !isspace((unsigned char)text[n])) return false;
    char pair[3] = { text[0], text[1], 0 };
    out->r = (uint8_t)strtoul(pair, NULL, 16);
    pair[0] = text[2];
    pair[1] = text[3];
    out->g = (uint8_t)strtoul(pair, NULL, 16);
    pair[0] = text[4];
    pair[1] = text[5];
    out->b = (uint8_t)strtoul(pair, NULL, 16);
    out->a = 255;
    return true;
}

static double srgb_linear(double c) {
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

static double rel_lum(cui_color c) {
    return 0.2126 * srgb_linear(c.r / 255.0) + 0.7152 * srgb_linear(c.g / 255.0) +
           0.0722 * srgb_linear(c.b / 255.0);
}

static double contrast_ratio(cui_color a, cui_color b) {
    double la = rel_lum(a), lb = rel_lum(b);
    return (fmax(la, lb) + 0.05) / (fmin(la, lb) + 0.05);
}

static cui_color mix_rgb(cui_color a, cui_color b, double t) {
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    return (cui_color){
        (uint8_t)(a.r + (b.r - a.r) * t + 0.5),
        (uint8_t)(a.g + (b.g - a.g) * t + 0.5),
        (uint8_t)(a.b + (b.b - a.b) * t + 0.5),
        255,
    };
}

static cui_color ensure_contrast(cui_color c, cui_color bg, double ratio) {
    if (contrast_ratio(c, bg) >= ratio) return c;
    cui_color target = rel_lum(bg) < 0.5 ? (cui_color){ 255, 255, 255, 255 } : (cui_color){ 0, 0, 0, 255 };
    for (int i = 0; i < 40 && contrast_ratio(c, bg) < ratio; i++)
        c = mix_rgb(c, target, 0.12);
    return c;
}

static cui_color best_on(cui_color bg) {
    cui_color white = { 255, 255, 255, 255 }, black = { 0, 0, 0, 255 };
    return contrast_ratio(white, bg) >= contrast_ratio(black, bg) ? white : black;
}

static cui_color flip_lightness(cui_color c) {
    double r = c.r / 255.0, g = c.g / 255.0, b = c.b / 255.0;
    double mx = fmax(r, fmax(g, b)), mn = fmin(r, fmin(g, b));
    double l = (mx + mn) * 0.5, h = 0, s = 0;
    if (mx != mn) {
        double d = mx - mn;
        s = l > 0.5 ? d / (2.0 - mx - mn) : d / (mx + mn);
        if (mx == r) h = (g - b) / d + (g < b ? 6.0 : 0.0);
        else if (mx == g) h = (b - r) / d + 2.0;
        else h = (r - g) / d + 4.0;
        h /= 6.0;
    }
    l = 1.0 - l;
    if (l < 0.06) l = 0.06;
    if (l > 0.94) l = 0.94;
    double q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
    double p = 2.0 * l - q;
    double rgb[3];
    if (s == 0) {
        rgb[0] = rgb[1] = rgb[2] = l;
    } else {
        const double t[3] = { h + 1.0 / 3.0, h, h - 1.0 / 3.0 };
        for (int i = 0; i < 3; i++) {
            double x = t[i];
            if (x < 0) x += 1.0;
            if (x > 1) x -= 1.0;
            if (x < 1.0 / 6.0) rgb[i] = p + (q - p) * 6.0 * x;
            else if (x < 0.5) rgb[i] = q;
            else if (x < 2.0 / 3.0) rgb[i] = p + (q - p) * (2.0 / 3.0 - x) * 6.0;
            else rgb[i] = p;
        }
    }
    return (cui_color){
        (uint8_t)(rgb[0] * 255.0 + 0.5),
        (uint8_t)(rgb[1] * 255.0 + 0.5),
        (uint8_t)(rgb[2] * 255.0 + 0.5),
        255,
    };
}

static void trim_in_place(char *s) {
    char *v = s;
    while (*v && isspace((unsigned char)*v)) v++;
    if (v != s) memmove(s, v, strlen(v) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

/* ------------------------------------------------------------------ */
/* 配色存储（theme-colors.conf）                                        */
/* ------------------------------------------------------------------ */

int afe_theme_color_count(void) { return COLOR_COUNT; }
const char *afe_theme_color_label(int slot) { return k_colors[slot].label; }
cui_color afe_theme_color(cui_ctx *ui, int slot) { return cui_token_color(ui, k_colors[slot].token); }

static afe_theme_palette_entry *palette_find(afe_theme_state *st, const char *id, bool create) {
    for (int i = 0; i < st->palette_n; i++)
        if (!strcmp(st->palettes[i].id, id)) return &st->palettes[i];
    if (!create || st->palette_n >= AFE_THEME_PALETTE_MAX || !afe_ext_valid_id(id, AFE_THEME_ID_MAX)) return NULL;
    afe_theme_palette_entry *e = &st->palettes[st->palette_n++];
    memset(e, 0, sizeof *e);
    snprintf(e->id, sizeof e->id, "%s", id);
    return e;
}

static void palette_add_entry(afe_theme_palette_entry entries[], int *n, const char *id, bool dark, const char *value) {
    if (!id || !*id || strlen(id) >= AFE_THEME_ID_MAX || *n >= AFE_THEME_PALETTE_MAX) return;
    afe_theme_palette_entry *e = NULL;
    for (int i = 0; i < *n; i++)
        if (!strcmp(entries[i].id, id)) { e = &entries[i]; break; }
    if (!e) {
        e = &entries[(*n)++];
        memset(e, 0, sizeof *e);
        snprintf(e->id, sizeof e->id, "%s", id);
    }
    snprintf(dark ? e->dark : e->light, AFE_SET_VALUE_MAX, "%s", value);
}

static const char *palette_get(const afe_app *a, const char *id, bool dark) {
    for (int i = 0; i < a->theme.palette_n; i++)
        if (!strcmp(a->theme.palettes[i].id, id)) return dark ? a->theme.palettes[i].dark : a->theme.palettes[i].light;
    return "";
}

static bool palette_save(afe_app *a, const char *id, bool dark, const char *value) {
    afe_theme_palette_entry *e = palette_find(&a->theme, id, false);
    bool is_new = !e;
    if (is_new) {
        if (a->theme.palette_n >= AFE_THEME_PALETTE_MAX || !afe_ext_valid_id(id, AFE_THEME_ID_MAX)) return false;
        e = &a->theme.palettes[a->theme.palette_n];
        memset(e, 0, sizeof *e);
        snprintf(e->id, sizeof e->id, "%s", id);
    }
    char previous[AFE_SET_VALUE_MAX];
    snprintf(previous, sizeof previous, "%s", dark ? e->dark : e->light);
    snprintf(dark ? e->dark : e->light, AFE_SET_VALUE_MAX, "%s", value);
    char path[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    afe_user_data_file("AFE_PALETTE_FILE", "theme-colors.conf", path, sizeof path);
    FILE *fp = afe_user_data_begin(path, tmp, sizeof tmp);
    if (!fp) {
        snprintf(dark ? e->dark : e->light, AFE_SET_VALUE_MAX, "%s", previous);
        return false;
    }
    fprintf(fp, "# FileExplorer 自定义配色，每个颜色角色占六位 RGB，------ 表示沿用预设\n");
    int count = a->theme.palette_n + (is_new ? 1 : 0);
    for (int i = 0; i < count; i++) {
        const afe_theme_palette_entry *item = &a->theme.palettes[i];
        if (item->light[0]) fprintf(fp, "palette.%s.light = %s\n", item->id, item->light);
        if (item->dark[0]) fprintf(fp, "palette.%s.dark = %s\n", item->id, item->dark);
    }
    bool ok = afe_user_data_end(fp, path, tmp);
    if (ok) {
        if (is_new) a->theme.palette_n++;
    } else {
        snprintf(dark ? e->dark : e->light, AFE_SET_VALUE_MAX, "%s", previous);
    }
    return ok;
}

void afe_theme_palette_load(afe_app *a) {
    char path[AFE_PATH_MAX];
    afe_user_data_file("AFE_PALETTE_FILE", "theme-colors.conf", path, sizeof path);
    a->theme.colors_loaded = false;
    a->theme.palette_n = 0;
    FILE *fp = fopen(path, "r");
    if (!fp) {
        if (errno != ENOENT) return;
        /* 兼容之前试用版本，首次保存会将已有覆盖一起写入独立文件。 */
        for (int preset = 0; preset < AFE_THEME_PRESET_COUNT; preset++) {
            const char *id = preset ? k_presets[preset].key : "default";
            for (int dark = 0; dark < 2; dark++) {
                char key[96];
                snprintf(key, sizeof key, "palette.%s.%s", id, dark ? "dark" : "light");
                const char *v = afe_settings_get(a, key);
                if (*v) palette_add_entry(a->theme.palettes, &a->theme.palette_n, id, dark, v);
            }
        }
        a->theme.colors_loaded = true;
        return;
    }
    afe_theme_palette_entry entries[AFE_THEME_PALETTE_MAX];
    int n = 0;
    memset(entries, 0, sizeof entries);
    char line[AFE_SET_VALUE_MAX + 128];
    while (fgets(line, sizeof line, fp)) {
        if (!strchr(line, '\n') && !feof(fp)) {
            int ch;
            while ((ch = fgetc(fp)) != EOF && ch != '\n') {}
            continue;
        }
        char key[96], value[AFE_SET_VALUE_MAX];
        if (sscanf(line, "%95s = %255s", key, value) != 2) continue;
        if (strncmp(key, "palette.", 8) != 0) continue;
        char *rest = key + 8;
        char *dot = strrchr(rest, '.');
        if (!dot) continue;
        bool dark;
        if (!strcmp(dot, ".light")) dark = false;
        else if (!strcmp(dot, ".dark")) dark = true;
        else continue;
        *dot = 0;
        palette_add_entry(entries, &n, rest, dark, value);
    }
    bool read_ok = !ferror(fp);
    if (fclose(fp) == 0 && read_ok) {
        memcpy(a->theme.palettes, entries, sizeof entries);
        a->theme.palette_n = n;
        a->theme.colors_loaded = true;
    }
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

/* ------------------------------------------------------------------ */
/* 内置默认调色板（回退和推导用）                                        */
/* ------------------------------------------------------------------ */

static void capture_builtin_defaults(void) {
    for (int dark = 0; dark < 2; dark++) {
        cui_ctx *preview = cui_create(&(cui_ctx_desc){
            .theme = dark ? CUI_THEME_DARK : CUI_THEME_LIGHT,
            .accent = AFE_ACCENT_DEFAULT,
            .no_default_fonts = true,
        });
        if (preview) {
            memcpy(k_builtin_base[dark], cui_theme_get(preview)->colors,
                   sizeof k_builtin_base[dark]);
            cui_destroy(preview);
        }
    }
}

static const cui_color (*builtin_defaults(void))[CUI_TOKEN_COUNT] {
    pthread_once(&k_base_once, capture_builtin_defaults);
    return k_builtin_base;
}

/* ------------------------------------------------------------------ */
/* 终端配色映射                                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    bool has_bg, has_fg;
    cui_color bg, fg;
    bool has_cursor, has_sel_bg, has_sel_fg;
    cui_color cursor, sel_bg, sel_fg;
    bool has_ansi[16];
    cui_color ansi[16];
} afe_term_theme;

typedef struct {
    bool has_bg, has_fg, has_cursor, has_sel_bg, has_sel_fg, has_muted, has_accent, has_scrim;
    cui_color bg, fg, cursor, sel_bg, sel_fg, muted, accent, scrim;
    bool has_status[4];
    cui_color status[4];
    bool has_series[6];
    cui_color series[6];
} afe_theme_inputs;

static bool plist_component(const char *s, const char *end, const char *key_name, double *out) {
    const char *p = s;
    while (p < end) {
        const char *k = strstr(p, "<key>");
        if (!k || k >= end) break;
        const char *ks = k + 5;
        const char *ke = strstr(ks, "</key>");
        if (!ke || ke > end) break;
        size_t len = (size_t)(ke - ks);
        char key[64];
        if (len >= sizeof key) len = sizeof key - 1;
        memcpy(key, ks, len);
        key[len] = 0;
        trim_in_place(key);
        if (!strcasecmp(key, key_name)) {
            const char *q = ke + 6;
            while (q < end && isspace((unsigned char)*q)) q++;
            if (q < end && *q == '<') {
                const char *gt = memchr(q, '>', (size_t)(end - q));
                if (!gt) return false;
                if (!strncasecmp(q, "<real", 5) || !strncasecmp(q, "<integer", 8)) {
                    char *ep = NULL;
                    double v = strtod(gt + 1, &ep);
                    if (ep != gt + 1) {
                        if (v > 1.0 && v <= 255.0) v /= 255.0;
                        *out = v;
                        return true;
                    }
                }
            }
        }
        p = ke + 6;
    }
    return false;
}

static bool plist_rgb(const char *start, const char *end, cui_color *out) {
    double comp[3] = { 0, 0, 0 };
    static const char *const names[3] = { "Red Component", "Green Component", "Blue Component" };
    for (int i = 0; i < 3; i++)
        if (!plist_component(start, end, names[i], &comp[i])) return false;
    for (int i = 0; i < 3; i++) {
        if (comp[i] < 0) comp[i] = 0;
        if (comp[i] > 1) comp[i] = 1;
    }
    *out = (cui_color){
        (uint8_t)(comp[0] * 255.0 + 0.5),
        (uint8_t)(comp[1] * 255.0 + 0.5),
        (uint8_t)(comp[2] * 255.0 + 0.5),
        255,
    };
    return true;
}

static bool parse_iterm(const char *text, afe_term_theme *t) {
    const char *p = text;
    while ((p = strstr(p, "<key>")) != NULL) {
        const char *ke = strstr(p + 5, "</key>");
        if (!ke) break;
        size_t len = (size_t)(ke - (p + 5));
        char key[64];
        if (len >= sizeof key) len = sizeof key - 1;
        memcpy(key, p + 5, len);
        key[len] = 0;
        trim_in_place(key);
        const char *after = ke + 6;
        while (isspace((unsigned char)*after)) after++;
        if (strncmp(after, "<dict>", 6) == 0) {
            const char *ds = after + 6;
            const char *de = strstr(ds, "</dict>");
            if (!de) break;
            cui_color c;
            if (plist_rgb(ds, de, &c)) {
                if (!strcasecmp(key, "Background Color")) { t->bg = c; t->has_bg = true; }
                else if (!strcasecmp(key, "Foreground Color")) { t->fg = c; t->has_fg = true; }
                else if (!strcasecmp(key, "Cursor Color")) { t->cursor = c; t->has_cursor = true; }
                else if (!strcasecmp(key, "Selection Color")) { t->sel_bg = c; t->has_sel_bg = true; }
                else if (!strcasecmp(key, "Selected Text Color") || !strcasecmp(key, "Selection Text Color")) {
                    t->sel_fg = c; t->has_sel_fg = true;
                } else if (!strncasecmp(key, "Ansi ", 5)) {
                    char *rest = NULL;
                    long idx = strtol(key + 5, &rest, 10);
                    if (rest && idx >= 0 && idx < 16) {
                        while (isspace((unsigned char)*rest)) rest++;
                        if (!strcasecmp(rest, "Color")) { t->ansi[idx] = c; t->has_ansi[idx] = true; }
                    }
                }
            }
            p = de + 7;
        } else {
            p = ke + 6;
        }
    }
    return t->has_bg && t->has_fg;
}

static bool parse_ghostty(char *text, afe_term_theme *t) {
    char *p = text;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = 0; p = nl + 1; }
        else p += strlen(p);
        trim_in_place(line);
        if (!*line || *line == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = line, *val = eq + 1;
        trim_in_place(key);
        trim_in_place(val);
        if (key[0] == '#') continue;
        cui_color c;
        if (!strcasecmp(key, "background") || !strcasecmp(key, "background-color")) {
            if (parse_hex_color(val, &c)) { t->bg = c; t->has_bg = true; }
        } else if (!strcasecmp(key, "foreground") || !strcasecmp(key, "foreground-color")) {
            if (parse_hex_color(val, &c)) { t->fg = c; t->has_fg = true; }
        } else if (!strcasecmp(key, "cursor-color") || !strcasecmp(key, "cursor")) {
            if (parse_hex_color(val, &c)) { t->cursor = c; t->has_cursor = true; }
        } else if (!strcasecmp(key, "selection-background") || !strcasecmp(key, "selection-background-color")) {
            if (parse_hex_color(val, &c)) { t->sel_bg = c; t->has_sel_bg = true; }
        } else if (!strcasecmp(key, "selection-foreground") || !strcasecmp(key, "selection-foreground-color")) {
            if (parse_hex_color(val, &c)) { t->sel_fg = c; t->has_sel_fg = true; }
        } else if (!strcasecmp(key, "palette")) {
            char *q = val;
            while (*q && isspace((unsigned char)*q)) q++;
            char *num_end = NULL;
            long idx = strtol(q, &num_end, 10);
            if (num_end == q || idx < 0 || idx > 15) continue;
            while (*num_end && isspace((unsigned char)*num_end)) num_end++;
            if (*num_end != '=') continue;
            num_end++;
            while (*num_end && isspace((unsigned char)*num_end)) num_end++;
            if (parse_hex_color(num_end, &c)) { t->ansi[idx] = c; t->has_ansi[idx] = true; }
        }
    }
    return t->has_bg && t->has_fg;
}

static cui_color ansi_pair(const afe_term_theme *t, int normal, int bright) {
    if (t->has_ansi[normal]) return t->ansi[normal];
    if (t->has_ansi[bright]) return t->ansi[bright];
    return (cui_color){ 0, 0, 0, 255 };
}

static void terminal_inputs(const afe_term_theme *t, afe_theme_inputs *in) {
    memset(in, 0, sizeof *in);
    in->has_bg = true;
    in->bg = t->bg;
    in->has_fg = true;
    in->fg = t->fg;
    if (t->has_cursor) { in->has_cursor = true; in->cursor = t->cursor; }
    if (t->has_sel_bg) { in->has_sel_bg = true; in->sel_bg = t->sel_bg; }
    if (t->has_sel_fg) { in->has_sel_fg = true; in->sel_fg = t->sel_fg; }
    if (t->has_ansi[8]) { in->has_muted = true; in->muted = t->ansi[8]; }
    if (t->has_ansi[0]) { in->has_scrim = true; in->scrim = t->ansi[0]; }
    if (t->has_ansi[4]) { in->has_accent = true; in->accent = t->ansi[4]; }
    else if (t->has_ansi[12]) { in->has_accent = true; in->accent = t->ansi[12]; }
    else if (t->has_cursor) { in->has_accent = true; in->accent = t->cursor; }
    static const int status_pairs[4][2] = { { 2, 10 }, { 3, 11 }, { 1, 9 }, { 6, 14 } };
    for (int i = 0; i < 4; i++) {
        if (!t->has_ansi[status_pairs[i][0]] && !t->has_ansi[status_pairs[i][1]]) continue;
        in->has_status[i] = true;
        in->status[i] = ansi_pair(t, status_pairs[i][0], status_pairs[i][1]);
    }
    static const int series_pairs[6][2] = { { 4, 12 }, { 6, 14 }, { 2, 10 }, { 3, 11 }, { 5, 13 }, { 1, 9 } };
    for (int i = 0; i < 6; i++) {
        if (!t->has_ansi[series_pairs[i][0]] && !t->has_ansi[series_pairs[i][1]]) continue;
        in->has_series[i] = true;
        in->series[i] = ansi_pair(t, series_pairs[i][0], series_pairs[i][1]);
    }
}

static void flip_inputs(afe_theme_inputs *in) {
    if (in->has_bg) in->bg = flip_lightness(in->bg);
    if (in->has_fg) in->fg = flip_lightness(in->fg);
    if (in->has_cursor) in->cursor = flip_lightness(in->cursor);
    if (in->has_sel_bg) in->sel_bg = flip_lightness(in->sel_bg);
    if (in->has_sel_fg) in->sel_fg = flip_lightness(in->sel_fg);
    if (in->has_muted) in->muted = flip_lightness(in->muted);
    if (in->has_accent) in->accent = flip_lightness(in->accent);
    for (int i = 0; i < 4; i++)
        if (in->has_status[i]) in->status[i] = flip_lightness(in->status[i]);
    for (int i = 0; i < 6; i++)
        if (in->has_series[i]) in->series[i] = flip_lightness(in->series[i]);
}

static void derive_palette(const afe_theme_inputs *in, bool dark, const cui_color base[CUI_TOKEN_COUNT],
                           cui_color out[CUI_TOKEN_COUNT]) {
    memset(out, 0, sizeof(cui_color) * CUI_TOKEN_COUNT);
    cui_color bg = in->has_bg ? in->bg : base[CUI_TOKEN_BACKGROUND];
    cui_color fg = ensure_contrast(in->has_fg ? in->fg : base[CUI_TOKEN_FOREGROUND], bg, 4.5);
    out[CUI_TOKEN_BACKGROUND] = bg;
    out[CUI_TOKEN_SURFACE] = mix_rgb(bg, fg, dark ? 0.06 : 0.03);
    out[CUI_TOKEN_SURFACE_RAISED] = mix_rgb(bg, fg, dark ? 0.11 : 0.055);
    out[CUI_TOKEN_SURFACE_MUTED] = in->has_sel_bg
        ? mix_rgb(bg, in->sel_bg, dark ? 0.42 : 0.28)
        : mix_rgb(bg, fg, dark ? 0.16 : 0.08);
    out[CUI_TOKEN_FOREGROUND] = fg;
    out[CUI_TOKEN_TEXT_SECONDARY] = ensure_contrast(mix_rgb(fg, bg, dark ? 0.28 : 0.32), bg, 3.5);
    cui_color muted = in->has_muted ? mix_rgb(in->muted, fg, 0.30) : mix_rgb(fg, bg, dark ? 0.45 : 0.50);
    out[CUI_TOKEN_TEXT_MUTED] = ensure_contrast(muted, bg, 3.0);
    out[CUI_TOKEN_BORDER] = mix_rgb(bg, fg, dark ? 0.18 : 0.14);
    out[CUI_TOKEN_BORDER_SUBTLE] = mix_rgb(bg, fg, dark ? 0.10 : 0.08);
    out[CUI_TOKEN_BORDER_STRONG] = ensure_contrast(mix_rgb(bg, fg, dark ? 0.34 : 0.30), bg, 1.8);

    cui_color accent = in->has_accent ? in->accent : base[CUI_TOKEN_ACCENT];
    accent = ensure_contrast(accent, bg, 3.0);
    out[CUI_TOKEN_ACCENT] = accent;
    out[CUI_TOKEN_ACCENT_STRONG] = ensure_contrast(
        mix_rgb(accent, dark ? (cui_color){ 255, 255, 255, 255 } : (cui_color){ 0, 0, 0, 255 }, 0.22), bg, 3.5);
    out[CUI_TOKEN_ACCENT_SUBTLE] = mix_rgb(bg, accent, dark ? 0.22 : 0.14);
    out[CUI_TOKEN_ACCENT_FOREGROUND] =
        in->has_sel_fg && contrast_ratio(in->sel_fg, accent) >= 4.0 ? in->sel_fg : best_on(accent);

    static const cui_token status_tokens[4] = {
        CUI_TOKEN_SUCCESS, CUI_TOKEN_WARNING, CUI_TOKEN_DANGER, CUI_TOKEN_INFO,
    };
    for (int i = 0; i < 4; i++) {
        cui_color c = in->has_status[i] ? in->status[i] : base[status_tokens[i]];
        out[status_tokens[i]] = ensure_contrast(c, bg, 3.0);
    }
    out[CUI_TOKEN_CONTROL_ON] = accent;
    out[CUI_TOKEN_CONTROL_GLYPH] = out[CUI_TOKEN_ACCENT_FOREGROUND];
    cui_color track = mix_rgb(bg, fg, dark ? 0.24 : 0.16);
    out[CUI_TOKEN_CONTROL_TRACK] = track;
    out[CUI_TOKEN_CONTROL_TRACK_HOVER] = mix_rgb(bg, fg, dark ? 0.30 : 0.22);
    out[CUI_TOKEN_CONTROL_THUMB] = best_on(track);
    out[CUI_TOKEN_CONTROL_THUMB_ON] = out[CUI_TOKEN_ACCENT_FOREGROUND];
    out[CUI_TOKEN_HOVER] = fg;
    out[CUI_TOKEN_ACTIVE] = fg;
    out[CUI_TOKEN_SCRIM] = (in->has_scrim && rel_lum(in->scrim) < 0.2)
        ? in->scrim
        : (dark ? (cui_color){ 0, 0, 0, 255 } : mix_rgb(bg, (cui_color){ 0, 0, 0, 255 }, 0.78));
    out[CUI_TOKEN_FOCUS_RING] = in->has_cursor ? ensure_contrast(in->cursor, bg, 3.0) : accent;
    for (int i = 0; i < 6; i++) {
        cui_token token = (cui_token)(CUI_TOKEN_SERIES_1 + i);
        cui_color c = in->has_series[i] ? in->series[i] : base[token];
        out[token] = ensure_contrast(c, bg, 3.0);
    }
}

static int token_from_name(const char *name) {
    if (!name) return 0;
    char norm[48];
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && n < sizeof norm - 1; p++) {
        if (*p == '_' || *p == '-' || *p == ' ') continue;
        norm[n++] = (char)tolower(*p);
    }
    norm[n] = 0;
    for (int token = 1; token < CUI_TOKEN_COUNT; token++) {
        const char *canon = k_token_names[token];
        if (!canon) continue;
        char cnorm[48];
        size_t cn = 0;
        for (const char *p = canon; *p && cn < sizeof cnorm - 1; p++)
            if (*p != '_') cnorm[cn++] = *p;
        cnorm[cn] = 0;
        if (!strcmp(norm, cnorm)) return token;
    }
    return 0;
}

static bool native_mode_colors(yyjson_val *obj, int mode, const cui_color base[CUI_TOKEN_COUNT],
                               cui_color out[CUI_TOKEN_COUNT]) {
    memcpy(out, base, sizeof(cui_color) * CUI_TOKEN_COUNT);
    (void)mode;
    int provided = 0;
    yyjson_obj_iter it = yyjson_obj_iter_with(obj);
    while (yyjson_obj_iter_has_next(&it)) {
        yyjson_val *key = yyjson_obj_iter_next(&it);
        yyjson_val *val = yyjson_obj_iter_get_val(key);
        int token = token_from_name(yyjson_get_str(key));
        if (token <= 0 || token >= CUI_TOKEN_COUNT) continue;
        if (!yyjson_is_str(val)) return false;
        cui_color c;
        if (!parse_hex_color(yyjson_get_str(val), &c)) return false;
        c.a = 255;
        out[token] = c;
        provided++;
    }
    return provided > 0;
}

enum { THEME_KIND_NONE = 0, THEME_KIND_JSON, THEME_KIND_ITERM, THEME_KIND_GHOSTTY };

static bool ends_with_ci(const char *s, const char *suffix) {
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && !strcasecmp(s + n - m, suffix);
}

static int theme_kind_from_name(const char *name) {
    if (!name || !*name) return THEME_KIND_NONE;
    if (ends_with_ci(name, ".zsh-theme") || ends_with_ci(name, ".zsh") || ends_with_ci(name, ".zshrc") ||
        ends_with_ci(name, ".sh") || ends_with_ci(name, ".bash") || ends_with_ci(name, ".bashrc") ||
        ends_with_ci(name, ".fish") || ends_with_ci(name, ".ps1") || ends_with_ci(name, ".toml") ||
        ends_with_ci(name, ".yaml") || ends_with_ci(name, ".yml") || ends_with_ci(name, ".omp.json"))
        return THEME_KIND_NONE;
    if (ends_with_ci(name, ".json")) return THEME_KIND_JSON;
    if (ends_with_ci(name, ".itermcolors")) return THEME_KIND_ITERM;
    if (ends_with_ci(name, ".ghostty") || ends_with_ci(name, ".theme") ||
        ends_with_ci(name, ".conf") || ends_with_ci(name, ".txt"))
        return THEME_KIND_GHOSTTY;
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return THEME_KIND_GHOSTTY;
    return THEME_KIND_NONE;
}

static bool theme_id_from_filename(const char *name, int kind, char out[AFE_THEME_ID_MAX]) {
    char base[AFE_NAME_MAX];
    if (snprintf(base, sizeof base, "%s", name) >= (int)sizeof base) return false;
    const char *suffix = kind == THEME_KIND_ITERM ? ".itermcolors" : kind == THEME_KIND_GHOSTTY ? NULL : ".json";
    if (suffix && ends_with_ci(base, suffix)) base[strlen(base) - strlen(suffix)] = 0;
    else if (kind == THEME_KIND_GHOSTTY) {
        static const char *const known[] = { ".ghostty", ".theme", ".conf", ".txt" };
        for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
            if (ends_with_ci(base, known[i])) { base[strlen(base) - strlen(known[i])] = 0; break; }
    }
    for (char *p = base; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == 127 || *p == '/' || *p == '\\' || *p == '=') *p = '-';
    if (!afe_ext_valid_id(base, AFE_THEME_ID_MAX)) return false;
    snprintf(out, AFE_THEME_ID_MAX, "%s", base);
    return true;
}

static void derive_other_mode(const cui_color src[CUI_TOKEN_COUNT], bool target_dark,
                              const cui_color base[CUI_TOKEN_COUNT], cui_color out[CUI_TOKEN_COUNT]) {
    afe_theme_inputs in;
    memset(&in, 0, sizeof in);
    in.has_bg = true;
    in.bg = flip_lightness(src[CUI_TOKEN_BACKGROUND]);
    in.has_fg = true;
    in.fg = flip_lightness(src[CUI_TOKEN_FOREGROUND]);
    in.has_cursor = true;
    in.cursor = flip_lightness(src[CUI_TOKEN_FOCUS_RING]);
    in.has_sel_bg = true;
    in.sel_bg = flip_lightness(src[CUI_TOKEN_SURFACE_MUTED]);
    in.has_sel_fg = true;
    in.sel_fg = flip_lightness(src[CUI_TOKEN_ACCENT_FOREGROUND]);
    in.has_muted = true;
    in.muted = flip_lightness(src[CUI_TOKEN_TEXT_MUTED]);
    in.has_accent = true;
    in.accent = flip_lightness(src[CUI_TOKEN_ACCENT]);
    static const cui_token status_tokens[4] = {
        CUI_TOKEN_SUCCESS, CUI_TOKEN_WARNING, CUI_TOKEN_DANGER, CUI_TOKEN_INFO,
    };
    for (int i = 0; i < 4; i++) {
        in.has_status[i] = true;
        in.status[i] = flip_lightness(src[status_tokens[i]]);
    }
    for (int i = 0; i < 6; i++) {
        in.has_series[i] = true;
        in.series[i] = flip_lightness(src[CUI_TOKEN_SERIES_1 + i]);
    }
    derive_palette(&in, target_dark, base, out);
}

static bool parse_native_theme(const char *json, size_t len, const cui_color base[2][CUI_TOKEN_COUNT],
                               afe_theme_extension *ext) {
    yyjson_doc *doc = yyjson_read(json, len, 0);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    if (!doc || !yyjson_is_obj(root)) {
        if (doc) yyjson_doc_free(doc);
        return false;
    }
    yyjson_val *vid = yyjson_obj_get(root, "id");
    char sanitized_id[AFE_THEME_ID_MAX];
    if (!yyjson_is_str(vid) || !afe_ext_sanitize_native_id(yyjson_get_str(vid), sanitized_id, AFE_THEME_ID_MAX)) {
        yyjson_doc_free(doc);
        return false;
    }
    snprintf(ext->id, sizeof ext->id, "%s", sanitized_id);
    yyjson_val *vname = yyjson_obj_get(root, "name");
    if (yyjson_is_str(vname) && yyjson_get_len(vname) > 0)
        snprintf(ext->name, sizeof ext->name, "%s", yyjson_get_str(vname));
    else
        snprintf(ext->name, sizeof ext->name, "%s", ext->id);
    yyjson_val *vver = yyjson_obj_get(root, "version");
    if (yyjson_is_str(vver)) snprintf(ext->version, sizeof ext->version, "%s", yyjson_get_str(vver));
    yyjson_val *vauth = yyjson_obj_get(root, "author");
    if (yyjson_is_str(vauth)) snprintf(ext->author, sizeof ext->author, "%s", yyjson_get_str(vauth));

    yyjson_val *light = yyjson_obj_get(root, "light");
    yyjson_val *dark = yyjson_obj_get(root, "dark");
    bool has_light = yyjson_is_obj(light), has_dark = yyjson_is_obj(dark);
    if (!has_light && !has_dark) {
        yyjson_doc_free(doc);
        return false;
    }
    if (has_light && !native_mode_colors(light, 0, base[0], ext->colors[0])) {
        yyjson_doc_free(doc);
        return false;
    }
    if (has_dark && !native_mode_colors(dark, 1, base[1], ext->colors[1])) {
        yyjson_doc_free(doc);
        return false;
    }
    if (has_light && !has_dark) derive_other_mode(ext->colors[0], true, base[1], ext->colors[1]);
    if (has_dark && !has_light) derive_other_mode(ext->colors[1], false, base[0], ext->colors[0]);
    yyjson_doc_free(doc);
    return true;
}


static bool parse_terminal_theme(int kind, char *text, const char *id, const cui_color base[2][CUI_TOKEN_COUNT],
                                 afe_theme_extension *ext) {
    afe_term_theme term;
    memset(&term, 0, sizeof term);
    bool ok = kind == THEME_KIND_ITERM ? parse_iterm(text, &term) : parse_ghostty(text, &term);
    if (!ok) return false;
    bool dark = rel_lum(term.bg) < 0.5;
    afe_theme_inputs inputs;
    terminal_inputs(&term, &inputs);
    derive_palette(&inputs, dark, base[dark], ext->colors[dark]);
    flip_inputs(&inputs);
    derive_palette(&inputs, !dark, base[!dark], ext->colors[!dark]);
    snprintf(ext->id, sizeof ext->id, "%s", id);
    snprintf(ext->name, sizeof ext->name, "%s", id);
    return true;
}

static bool theme_id_reserved(const char *id) {
    if (!strcmp(id, "default")) return true;
    for (int i = 1; i < AFE_THEME_PRESET_COUNT; i++)
        if (!strcmp(id, k_presets[i].key)) return true;
    return false;
}

typedef struct {
    afe_app *a;
    bool manual;
    afe_theme_extension items[AFE_THEME_EXT_MAX];
    int n;
    bool truncated;
    cui_color base[2][CUI_TOKEN_COUNT];
} theme_scan_req;

static int name_cmp(const void *left, const void *right) {
    return strcmp((const char *)left, (const char *)right);
}

static void theme_scan_into(afe_job *j, afe_theme_extension items[AFE_THEME_EXT_MAX], int *n,
                            const cui_color base[2][CUI_TOKEN_COUNT], bool *truncated) {
    *truncated = false;
    char dir[AFE_PATH_MAX];
    if (!afe_ext_theme_dir(dir, sizeof dir)) return;
    int rootfd = -1;
    if (!afe_ext_open_dir(dir, &rootfd)) return;
    int lsfd = dup(rootfd);
    DIR *dp = lsfd >= 0 ? fdopendir(lsfd) : NULL;
    if (!dp) {
        if (lsfd >= 0) close(lsfd);
        close(rootfd);
        return;
    }
    int cap = 64, nn = 0;
    char (*names)[AFE_NAME_MAX] = malloc((size_t)cap * sizeof *names);
    if (!names) {
        closedir(dp);
        close(rootfd);
        return;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        struct stat st;
        if (fstatat(rootfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(st.st_mode))
            continue;
        if (theme_kind_from_name(de->d_name) == THEME_KIND_NONE) continue;
        if (nn == cap) {
            if (cap >= THEME_SCAN_NAMES_MAX) {
                *truncated = true;
                break;
            }
            int next = cap * 2;
            if (next > THEME_SCAN_NAMES_MAX) next = THEME_SCAN_NAMES_MAX;
            char (*grown)[AFE_NAME_MAX] = realloc(names, (size_t)next * sizeof *names);
            if (!grown) {
                *truncated = true;
                break;
            }
            names = grown;
            cap = next;
        }
        snprintf(names[nn], AFE_NAME_MAX, "%s", de->d_name);
        nn++;
    }
    closedir(dp);
    qsort(names, (size_t)nn, sizeof names[0], name_cmp);
    char *buf = malloc(THEME_FILE_MAX + 1);
    for (int i = 0; buf && i < nn && !afe_job_cancelled(j); i++) {
        size_t len = 0;
        if (!afe_ext_read_at(rootfd, names[i], buf, THEME_FILE_MAX + 1, &len, THEME_FILE_MAX)) continue;
        int kind = theme_kind_from_name(names[i]);
        afe_theme_extension cand;
        memset(&cand, 0, sizeof cand);
        bool ok = false;
        if (kind == THEME_KIND_JSON) {
            ok = parse_native_theme(buf, len, base, &cand);
        } else {
            char id[AFE_THEME_ID_MAX];
            if (!theme_id_from_filename(names[i], kind, id)) continue;
            if (theme_id_reserved(id)) continue;
            ok = parse_terminal_theme(kind, buf, id, base, &cand);
        }
        if (!ok || !afe_ext_valid_id(cand.id, AFE_THEME_ID_MAX) || theme_id_reserved(cand.id)) continue;
        bool dup = false;
        for (int k = 0; k < *n; k++)
            if (!strcmp(items[k].id, cand.id)) { dup = true; break; }
        if (dup) continue;
        if (*n >= AFE_THEME_EXT_MAX) {
            *truncated = true;
            break;
        }
        items[(*n)++] = cand;
    }
    free(buf);
    free(names);
    close(rootfd);
}

static void theme_scan_work(afe_job *j) {
    if (!j) return;
    theme_scan_req *r = j->user;
    theme_scan_into(j, r->items, &r->n, r->base, &r->truncated);
}

static void theme_scan_done(afe_job *j) {
    theme_scan_req *r = j->user;
    afe_app *a = r->a;
    if (a->theme.scan_job == j) a->theme.scan_job = NULL;
    bool notify = a->theme.scan_notify;
    a->theme.scan_notify = false;
    if (!afe_job_cancelled(j)) {
        memcpy(a->theme.ext, r->items, sizeof r->items);
        a->theme.ext_n = r->n;
        a->theme.scan_truncated = r->truncated;
        if (a->ui) cui_request_redraw(a->ui);
        if (a->ui) cui_request_wakeup(a->ui, 0.001f);
        if (notify) {
            char msg[96];
            snprintf(msg, sizeof msg, "已识别 %d 个主题%s", r->n,
                     r->truncated ? "（达到上限）" : "");
            afe_note(a, msg, CUI_TONE_SUCCESS);
        }
    }
    if (a->ui) cui_request_wakeup(a->ui, 0.001f);
    free(r);
}

void afe_theme_refresh(afe_app *a, bool manual) {
    if (a->theme.scan_job) {
        a->theme.scan_notify |= manual;
        return;
    }
    theme_scan_req *r = calloc(1, sizeof *r);
    if (!r) {
        if (manual) afe_note(a, "无法扫描主题目录", CUI_TONE_WARNING);
        return;
    }
    r->a = a;
    r->manual = manual;
    memcpy(r->base, a->theme.base, sizeof r->base);
    a->theme.scan_notify = manual;
    a->theme.scan_job = afe_job_run(a, AFE_JOB_SCAN, theme_scan_work, theme_scan_done, r, "扫描主题");
    if (!a->theme.scan_job) {
        free(r);
        a->theme.scan_notify = false;
        if (manual) afe_note(a, "无法启动主题扫描", CUI_TONE_WARNING);
    }
}

void afe_theme_update(afe_app *a) { afe_ext_update_theme(a); }

void afe_theme_init(afe_app *a) {
    memcpy(a->theme.base, builtin_defaults(), sizeof a->theme.base);
    a->theme.ext_n = 0;
    afe_theme_refresh(a, false);
}

void afe_theme_release(afe_app *a) {
    afe_job_detach(&a->theme.scan_job);
}

/* ------------------------------------------------------------------ */
/* 预设                                                                */
/* ------------------------------------------------------------------ */

int afe_theme_preset_count(const afe_app *a) {
    return AFE_THEME_PRESET_COUNT + (a ? a->theme.ext_n : 0);
}

const char *afe_theme_preset_id(const afe_app *a, int preset) {
    if (preset == 0) return "default";
    if (preset > 0 && preset < AFE_THEME_PRESET_COUNT) return k_presets[preset].key;
    if (preset >= AFE_THEME_PRESET_COUNT && preset < afe_theme_preset_count(a))
        return a->theme.ext[preset - AFE_THEME_PRESET_COUNT].id;
    return "default";
}

const char *afe_theme_preset_label(const afe_app *a, int preset) {
    if (preset >= 0 && preset < AFE_THEME_PRESET_COUNT) return k_presets[preset].label;
    if (preset >= AFE_THEME_PRESET_COUNT && preset < afe_theme_preset_count(a)) {
        const afe_theme_extension *ext = &a->theme.ext[preset - AFE_THEME_PRESET_COUNT];
        return ext->name[0] ? ext->name : ext->id;
    }
    return k_presets[0].label;
}

int afe_theme_preset(const afe_app *a) {
    const char *key = afe_settings_get(a, "theme_preset");
    if (!*key) return 0;
    for (int i = 1; i < AFE_THEME_PRESET_COUNT; i++)
        if (!strcmp(key, k_presets[i].key)) return i;
    for (int i = 0; i < a->theme.ext_n; i++)
        if (!strcmp(key, a->theme.ext[i].id)) return AFE_THEME_PRESET_COUNT + i;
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
    if (preset >= AFE_THEME_PRESET_COUNT) return AFE_ACCENT_DEFAULT;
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
    const char *id = afe_theme_preset_id(a, preset);
    const char *custom = palette_get(a, id, dark);
    size_t len = strlen(custom);
    if (!preset && !len) return false;
    cui_theme *theme = cui_theme_get(ui);
    memcpy(base, theme->colors, sizeof theme->colors);
    if (preset > 0 && preset < AFE_THEME_PRESET_COUNT) {
        const uint32_t *colors = k_presets[preset].colors[dark];
        for (size_t i = 0; i < sizeof k_preset_tokens / sizeof k_preset_tokens[0]; i++)
            theme->colors[k_preset_tokens[i]] = CUI_RGB(colors[i]);
    } else if (preset >= AFE_THEME_PRESET_COUNT) {
        const afe_theme_extension *ext = &a->theme.ext[preset - AFE_THEME_PRESET_COUNT];
        for (int token = 1; token < CUI_TOKEN_COUNT; token++) {
            cui_color c = ext->colors[dark][token];
            c.a = theme->colors[token].a;        /* 悬停、遮罩这些保留原来的透明度 */
            theme->colors[token] = c;
        }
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
    if (preset < 0 || preset >= afe_theme_preset_count(a) || preset == afe_theme_preset(a)) return;
    const char *id = afe_theme_preset_id(a, preset);
    if (afe_settings_set_persistent(a, "theme_preset", preset == 0 ? "" : id)) {
        a->theme.pending = true;
        if (a->ui) cui_request_redraw(a->ui);
    } else {
        afe_note(a, "未能保存外观预设", CUI_TONE_WARNING);
    }
}

bool afe_theme_color_is_custom(const afe_app *a, int slot) {
    int preset = afe_theme_preset(a);
    const char *id = afe_theme_preset_id(a, preset);
    const char *value = palette_get(a, id, a->ui && cui_get_theme_mode(a->ui) == CUI_THEME_DARK);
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
    const char *id = afe_theme_preset_id(a, preset);
    bool dark = cui_get_theme_mode(a->ui) == CUI_THEME_DARK;
    const char *old = palette_get(a, id, dark);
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
    if (!palette_save(a, id, dark, value)) {
        afe_note(a, "未能保存自定义配色", CUI_TONE_WARNING);
        return false;
    }
    cui_request_redraw(a->ui);
    return true;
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
