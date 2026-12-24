/*
 * fonts.c —— 内嵌字体和本机字体选择（见 fonts.h）。
 *
 * 内嵌字体在 assets/fonts/（打包后在 Contents/Resources/fonts/），三个字重是
 * tools/fonts/subset-jetbrainsmono-nerd.sh 生成的 TrueType 子集。默认：
 *   CUI_FONT_MONO    -> JetBrainsMono Nerd Font Regular
 *   CUI_FONT_BODY    -> 原来的 Inter Regular，回退 JetBrains Regular + 中文字体
 *   CUI_FONT_MEDIUM  -> 原来的 Inter Medium，回退 JetBrains Medium + 中文字体
 *   CUI_FONT_DISPLAY -> 原来的 Geist Medium，回退 JetBrains Bold + 中文字体
 * 设置里的 font 是本机字体名；选中时四个文字角色都换成它，缺字按
 * 内嵌 Regular/Medium/Bold -> 中文字体 -> CUI 已加载字体的顺序回退。
 * 加载失败、找不到或选回内嵌时恢复内置角色，不会崩。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cui_internal.h"          /* 读/存内置角色下标：CUI 没有公开的查询接口 */
#include "app.h"
#include "fontfile.h"
#include "platform/native.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

static bool exe_path(const char *rel, char *out, size_t cap) {
#if defined(__APPLE__)
    char exe[PATH_MAX];
    uint32_t len = sizeof exe;
    if (_NSGetExecutablePath(exe, &len) != 0) return false;
    char *slash = strrchr(exe, '/');
    if (!slash) return false;
    *slash = 0;
    return snprintf(out, cap, "%s/%s", exe, rel) < (int)cap;
#else
    (void)rel;
    (void)out;
    (void)cap;
    return false;
#endif
}

static bool embedded_path(const char *weight, char *out, size_t cap) {
    const char *dir = getenv("AFE_FONT_DIR");
    if (dir && *dir)
        return snprintf(out, cap, "%s/JetBrainsMonoNerdFont-%s.ttf", dir, weight) < (int)cap;
    char cand[PATH_MAX], rel[128];
    snprintf(rel, sizeof rel, "../Resources/fonts/JetBrainsMonoNerdFont-%s.ttf", weight);
    if (exe_path(rel, cand, sizeof cand) && access(cand, R_OK) == 0)
        return snprintf(out, cap, "%s", cand) < (int)cap;
    snprintf(rel, sizeof rel, "../assets/fonts/JetBrainsMonoNerdFont-%s.ttf", weight);
    if (exe_path(rel, cand, sizeof cand) && access(cand, R_OK) == 0)
        return snprintf(out, cap, "%s", cand) < (int)cap;
    snprintf(out, cap, "assets/fonts/JetBrainsMonoNerdFont-%s.ttf", weight);
    if (access(out, R_OK) == 0) return true;
    snprintf(out, cap, "fonts/JetBrainsMonoNerdFont-%s.ttf", weight);
    return access(out, R_OK) == 0;
}

static cui_font load_cjk_font(cui_ctx *ui, afe_app *a) {
    afe_fonts_state *f = &a->fonts;
    const char *env = getenv("AFE_FONT");
    char bundle_path[PATH_MAX];
    const char *bundle_font = NULL;
    if (exe_path("../Resources/fonts/NotoSansSC-Regular.otf", bundle_path, sizeof bundle_path))
        bundle_font = bundle_path;
    const char *candidates[] = {
        env,
        bundle_font,
        "fonts/NotoSansSC-Regular.otf",
        "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
        "/Library/Fonts/Arial Unicode.ttf",
        NULL,
    };
    for (int i = 0; i < (int)(sizeof candidates / sizeof *candidates); i++) {
        const char *path = candidates[i];
        if (!path || !*path || access(path, R_OK) != 0) continue;
        cui_font loaded = cui_font_load_file(ui, path);
        if (loaded <= 0) continue;
        snprintf(f->cjk_path, sizeof f->cjk_path, "%s", path);
        fprintf(stderr, "afe: 中文字体 = %s\n", path);
        return loaded;
    }
    fprintf(stderr, "afe: 没找到可用的中文字体，中文会显示成方块。\n"
                    "     放一份 fonts/NotoSansSC-Regular.otf，或设 AFE_FONT 指向一个 TrueType 字体。\n");
    return -1;
}

static bool add_fb(cui_ctx *ui, cui_font font, cui_font fallback) {
    if (font < 0 || fallback <= 0) return false;
    cui_font_add_fallback(ui, font, fallback);
    return true;
}

static void load_embedded(cui_ctx *ui, afe_app *a) {
    afe_fonts_state *f = &a->fonts;
    char path[AFE_FONT_PATH_MAX];
    if (embedded_path("Regular", path, sizeof path)) {
        f->embedded_regular = cui_font_load_file(ui, path);
        if (f->embedded_regular > 0) {
            f->embedded_loaded++;
            snprintf(f->embedded_regular_path, sizeof f->embedded_regular_path, "%s", path);
            fprintf(stderr, "afe: 等宽字体 = %s\n", path);
        }
    }
    if (embedded_path("Medium", path, sizeof path)) {
        f->embedded_medium = cui_font_load_file(ui, path);
        if (f->embedded_medium > 0) {
            f->embedded_loaded++;
            snprintf(f->embedded_medium_path, sizeof f->embedded_medium_path, "%s", path);
        }
    }
    if (embedded_path("Bold", path, sizeof path)) {
        f->embedded_bold = cui_font_load_file(ui, path);
        if (f->embedded_bold > 0) {
            f->embedded_loaded++;
            snprintf(f->embedded_bold_path, sizeof f->embedded_bold_path, "%s", path);
        }
    }
    if (f->embedded_loaded == 0)
        fprintf(stderr, "afe: 内嵌 JetBrainsMono Nerd Font 加载失败，沿用现有字体。\n");
    f->cjk = load_cjk_font(ui, a);
    f->cjk_ok = f->cjk > 0;

    /* 内置角色上的回退只挂一次；切走再切回来时它们还在 */
    bool body_embedded = add_fb(ui, CUI_FONT_BODY, f->embedded_regular);
    add_fb(ui, CUI_FONT_MEDIUM, f->embedded_medium);
    add_fb(ui, CUI_FONT_DISPLAY, f->embedded_bold);
    add_fb(ui, f->embedded_regular, f->cjk);
    bool body_cjk = add_fb(ui, CUI_FONT_BODY, f->cjk);
    f->body_fallbacks_attached = body_embedded || body_cjk;
    add_fb(ui, CUI_FONT_MEDIUM, f->cjk);
    add_fb(ui, CUI_FONT_DISPLAY, f->cjk);
    if (f->embedded_regular <= 0) add_fb(ui, CUI_FONT_MONO, f->cjk);
    f->default_fallbacks_attached = true;
}

static void restore_builtin_roles(cui_ctx *ui, afe_app *a) {
    for (int i = 0; i < 4; i++) {
        int role = a->fonts.original_roles[i];
        if (role >= 0 && role < ui->font_count) ui->roles[i] = role;
    }
}

static void apply_embedded(cui_ctx *ui, afe_app *a) {
    restore_builtin_roles(ui, a);
    afe_fonts_state *f = &a->fonts;
    f->local_active = false;
    f->local_has_icon = false;
    f->local_fallback_missing = false;
    f->local_fallback_load = false;
    if (f->embedded_regular > 0) {
        cui_font_set_role(ui, CUI_FONT_MONO, f->embedded_regular);
        snprintf(f->effective, sizeof f->effective, "embedded");
        snprintf(f->source, sizeof f->source, "embedded");
    } else {
        snprintf(f->effective, sizeof f->effective, "builtin");
        snprintf(f->source, sizeof f->source, "builtin");
    }
}

static void attach_local_fallbacks(cui_ctx *ui, afe_app *a, cui_font font) {
    if (font <= 0) return;
    add_fb(ui, font, a->fonts.embedded_regular);
    add_fb(ui, font, a->fonts.embedded_medium);
    add_fb(ui, font, a->fonts.embedded_bold);
    add_fb(ui, font, a->fonts.cjk);
    a->fonts.local_fallbacks_attached = true;
}

static void apply_local(cui_ctx *ui, afe_app *a, const afe_font_entry *entry, cui_font font) {
    afe_fonts_state *f = &a->fonts;
    cui_font_set_role(ui, CUI_FONT_BODY, font);
    cui_font_set_role(ui, CUI_FONT_MEDIUM, font);
    cui_font_set_role(ui, CUI_FONT_DISPLAY, font);
    cui_font_set_role(ui, CUI_FONT_MONO, font);
    snprintf(f->effective, sizeof f->effective, "%s", entry->name);
    snprintf(f->source, sizeof f->source, "local");
    f->local_active = true;
    f->local_has_icon = afe_fontfile_has_codepoint(entry->path, 0xE0A0);
    f->local_fallback_missing = false;
    f->local_fallback_load = false;
}

static int entry_cmp(const void *left, const void *right) {
    const afe_font_entry *a = left, *b = right;
    int c = strcasecmp(a->name, b->name);
    return c ? c : strcmp(a->name, b->name);
}

static bool add_entry(afe_app *a, const char *name, const char *path) {
    if (!name || !*name || !path || !*path) return false;
    if (strlen(name) >= AFE_FONT_NAME_MAX || strlen(path) >= AFE_FONT_PATH_MAX) return false;
    afe_fonts_state *f = &a->fonts;
    for (int i = 0; i < f->installed_count; i++)
        if (!strcmp(f->installed[i].name, name)) return false;
    if (f->installed_count >= f->installed_cap) {
        int cap = f->installed_cap ? f->installed_cap * 2 : 64;
        if (cap > AFE_FONT_INSTALLED_MAX) cap = AFE_FONT_INSTALLED_MAX;
        if (cap <= f->installed_count) return false;
        afe_font_entry *grown = realloc(f->installed, (size_t)cap * sizeof *grown);
        if (!grown) return false;
        f->installed = grown;
        f->installed_cap = cap;
    }
    afe_font_entry *entry = &f->installed[f->installed_count++];
    snprintf(entry->name, sizeof entry->name, "%s", name);
    snprintf(entry->path, sizeof entry->path, "%s", path);
    return true;
}

static void scan_installed(afe_app *a) {
    afe_fonts_state *f = &a->fonts;
    if (f->installed_scanned) return;
    f->installed_scanned = true;
    const char *file = getenv("AFE_FONT_LIST_FILE");
    if (file && *file) {
        FILE *fp = fopen(file, "r");
        if (fp) {
            char line[AFE_FONT_NAME_MAX + AFE_FONT_PATH_MAX + 8];
            while (fgets(line, sizeof line, fp)) {
                size_t n = strlen(line);
                while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
                char *tab = strchr(line, '\t');
                if (!tab) continue;
                *tab = 0;
                char *name = line, *path = tab + 1;
                bool glyf = false;
                char family[AFE_FONT_NAME_MAX] = "";
                if (!afe_fontfile_loadable(path, family, sizeof family, &glyf) || !glyf) continue;
                add_entry(a, *name ? name : family, path);
            }
            fclose(fp);
        }
    } else {
        afe_native_font *list = calloc(AFE_FONT_INSTALLED_MAX, sizeof *list);
        if (list) {
            int n = afe_native_fonts_installed(list, AFE_FONT_INSTALLED_MAX);
            for (int i = 0; i < n; i++) add_entry(a, list[i].name, list[i].path);
            free(list);
        }
    }
    if (f->installed_count > 1) qsort(f->installed, (size_t)f->installed_count, sizeof *f->installed, entry_cmp);
}

static const afe_font_entry *find_entry(afe_app *a, const char *name) {
    afe_fonts_state *f = &a->fonts;
    for (int i = 0; i < f->installed_count; i++)
        if (!strcmp(f->installed[i].name, name)) return &f->installed[i];
    return NULL;
}

static cui_font load_local(cui_ctx *ui, afe_app *a, const afe_font_entry *entry) {
    afe_fonts_state *f = &a->fonts;
    for (int i = 0; i < f->cache_count; i++)
        if (!strcmp(f->cache[i].path, entry->path)) return f->cache[i].font;
    cui_font font = cui_font_load_file(ui, entry->path);
    if (font <= 0) return -1;
    attach_local_fallbacks(ui, a, font);
    if (f->cache_count < AFE_FONT_CACHE_MAX) {
        int at = f->cache_count++;
        snprintf(f->cache[at].path, sizeof f->cache[at].path, "%s", entry->path);
        f->cache[at].font = font;
    }
    return font;
}

void afe_fonts_apply(cui_ctx *ui, afe_app *a) {
    if (!ui || !a) return;
    afe_fonts_state *f = &a->fonts;
    if (!f->roles_saved) {
        for (int i = 0; i < 4; i++) f->original_roles[i] = ui->roles[i];
        f->roles_saved = true;
    }
    if (!f->embedded_tried) {
        f->embedded_tried = true;
        load_embedded(ui, a);
    }
    const char *selected = afe_settings_get(a, "font");
    snprintf(f->selected, sizeof f->selected, "%s", selected && *selected ? selected : "embedded");
    if (!selected || !*selected || !strcmp(selected, "embedded")) {
        apply_embedded(ui, a);
        return;
    }
    scan_installed(a);
    const afe_font_entry *entry = find_entry(a, selected);
    if (!entry) {
        apply_embedded(ui, a);
        snprintf(f->source, sizeof f->source, "fallback-missing");
        f->local_fallback_missing = true;
        return;
    }
    cui_font font = load_local(ui, a, entry);
    if (font <= 0) {
        apply_embedded(ui, a);
        snprintf(f->source, sizeof f->source, "fallback-load");
        f->local_fallback_load = true;
        return;
    }
    apply_local(ui, a, entry, font);
}

int afe_fonts_installed_count(afe_app *a) {
    scan_installed(a);
    return a->fonts.installed_count;
}

const char *afe_fonts_installed_name(const afe_app *a, int i) {
    if (!a || i < 0 || i >= a->fonts.installed_count) return "";
    return a->fonts.installed[i].name;
}

int afe_fonts_selected_index(const afe_app *a) {
    if (!a || !a->fonts.local_active) return 0;
    for (int i = 0; i < a->fonts.installed_count; i++)
        if (!strcmp(a->fonts.installed[i].name, a->fonts.effective)) return i + 1;
    return 0;
}

bool afe_fonts_set(afe_app *a, int index) {
    if (!a || index < 0) return false;
    const char *name = "";
    if (index > 0) {
        scan_installed(a);
        if (index > a->fonts.installed_count) return false;
        name = a->fonts.installed[index - 1].name;
    }
    if (!afe_settings_set_persistent(a, "font", name)) {
        afe_note(a, "未能保存字体", CUI_TONE_WARNING);
        return false;
    }
    if (a->ui) {
        afe_fonts_apply(a->ui, a);
        cui_request_redraw(a->ui);
    }
    return true;
}

static bool path_has_codepoint(const char *path, uint32_t cp) {
    return path && *path && afe_fontfile_has_codepoint(path, cp);
}

static bool chain_visible(const afe_app *a, cui_font role, uint32_t cp) {
    const afe_fonts_state *f = &a->fonts;
    bool local = f->local_active;
    const char *weight = role == CUI_FONT_MEDIUM ? f->embedded_medium_path :
                         role == CUI_FONT_DISPLAY ? f->embedded_bold_path : f->embedded_regular_path;
    if (local) {
        const afe_font_entry *entry = NULL;
        for (int i = 0; i < f->installed_count; i++)
            if (!strcmp(f->installed[i].name, f->effective)) { entry = &f->installed[i]; break; }
        if (entry && path_has_codepoint(entry->path, cp)) return true;
        if (f->local_fallbacks_attached) {
            if (path_has_codepoint(weight, cp)) return true;
            if (cp != 0xE0A0 && path_has_codepoint(f->cjk_path, cp)) return true;
        }
        return cp < 0x80;
    }
    if (path_has_codepoint(weight, cp)) return true;
    if (f->default_fallbacks_attached) {
        if (role == CUI_FONT_BODY && path_has_codepoint(f->embedded_regular_path, cp)) return true;
        if (role == CUI_FONT_MEDIUM && path_has_codepoint(f->embedded_medium_path, cp)) return true;
        if (role == CUI_FONT_DISPLAY && path_has_codepoint(f->embedded_bold_path, cp)) return true;
        if (path_has_codepoint(f->cjk_path, cp)) return true;
    }
    return cp < 0x80;
}

bool afe_fonts_glyph_visible(const afe_app *a, cui_font role, const char *utf8) {
    if (!a || !a->ui || !utf8) return false;
    uint32_t cp = 0;
    const unsigned char *bytes = (const unsigned char *)utf8;
    uint8_t first = bytes[0];
    int len = first < 0x80 ? 1 : first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
    if (len == 1) cp = first;
    else {
        if (len == 2) cp = (uint32_t)(first & 0x1f) << 6;
        else if (len == 3) cp = (uint32_t)(first & 0x0f) << 12;
        else cp = (uint32_t)(first & 0x07) << 18;
        for (int i = 1; i < len; i++) {
            if ((bytes[i] & 0xc0) != 0x80 || !bytes[i]) return false;
            cp |= (uint32_t)(bytes[i] & 0x3f) << (6 * (len - 1 - i));
        }
    }
    return chain_visible(a, role, cp);
}

void afe_fonts_free(afe_app *a) {
    if (!a) return;
    free(a->fonts.installed);
    a->fonts.installed = NULL;
    a->fonts.installed_count = 0;
    a->fonts.installed_cap = 0;
}
