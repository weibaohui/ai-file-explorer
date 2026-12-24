/*
 * ui_settings.c —— 设置对话框
 *
 * 改了马上生效、马上存盘，没有"确定"这一步：关掉对话框就是保存了。
 * 这里只管界面；值存在 afe_app.settings.items 里，怎么读写文件在 settings.c。外观（明暗、主题色）
 * 怎么用上去在 theme.c。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <sys/stat.h>
#include "platform/native.h"
#include "extensions.h"
#include "ai/ai.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 命令框里的内容存进设置：去掉两头的空白；清空了等于回到默认的终端 */
static void save_command(afe_app *a) {
    char cmd[AFE_SET_VALUE_MAX];
    snprintf(cmd, sizeof cmd, "%s", a->settings.cmd);
    size_t n = strlen(cmd);
    while (n && (cmd[n - 1] == ' ' || cmd[n - 1] == '\t')) cmd[--n] = 0;
    char *v = cmd;
    while (*v == ' ' || *v == '\t') v++;
    afe_settings_set(a, "terminal", v);
}

/* 命令框里当前这一行是哪个终端的默认命令；框空着时按默认的终端算 */
static int selected_terminal(const afe_app *a) {
    return afe_terminal_preset_of(a->settings.cmd[0] ? a->settings.cmd : afe_terminals[0].command);
}

/* ------------------------------------------------------------------ */
/* 外观：浅色还是深色、主题色（值、怎么用上、色块的颜色都在 theme.c）      */
/* ------------------------------------------------------------------ */

static const char *const k_accent_label[CUI_ACCENT_COUNT] = { "中性", "紫色", "蓝色", "绿色", "琥珀色", "橙色", "珊瑚色", "玫红色" };

typedef struct { cui_color color; bool selected; } afe_swatch;

/* 一个色块：实心的圆点；选中的那个外面多一圈描边 */
static void paint_swatch(cui_ctx *ui, cui_rect r, void *user) {
    const afe_swatch *d = user;
    cui_vec2 c = { r.x + r.w * 0.5f, r.y + r.h * 0.5f };
    float rad = r.w * 0.5f - 3.0f;
    if (d->selected) {
        cui_draw_circle(ui, c, rad, cui_color_of(ui, CUI_COLOR_FOREGROUND));
        cui_draw_circle(ui, c, rad - 1.5f, cui_color_of(ui, CUI_COLOR_BACKGROUND));
        rad -= 3.5f;
    }
    cui_draw_circle(ui, c, rad, d->color);
}

static void accent_section(cui_ctx *ui, afe_app *a, int preset) {
    cui_accent cur = afe_theme_accent(a);
    cui_row(ui, .width = CUI_FILL, .gap = 6, .align = CUI_ALIGN_CENTER) {
        cui_label(ui, "主题色");
        if (preset) {
            afe_swatch applied = { cui_token_color(ui, CUI_TOKEN_ACCENT), false };
            cui_canvas(ui, "preset-accent", CUI_PX(28), CUI_PX(28), paint_swatch, &applied, sizeof applied);
        }
        for (int i = 0; !preset && i < CUI_ACCENT_COUNT; i++) {
            afe_swatch d = { afe_theme_swatch(ui, (cui_accent)i), i == (int)cur };
            char id[16];
            snprintf(id, sizeof id, "accent%d", i);
            /* focusable：Tab 能走到色块上，回车或空格选它 */
            cui_canvas_result r = cui_canvas_ex(ui, id, CUI_PX(28), CUI_PX(28), paint_swatch, &d, sizeof d,
                                                &(cui_canvas_opts){ .focusable = true });
            cui_tooltip(ui, k_accent_label[i]);
            if (a->test.enabled) a->test.accent[i] = cui_get_rect(ui, cui_last_id(ui));
            if (r.clicked) afe_theme_set_accent(a, (cui_accent)i);
        }
        cui_text(ui, k_accent_label[cur], .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
    }
}

static void paint_palette_preview(cui_ctx *ui, cui_rect rect, void *user) {
    (void)user;
    cui_draw_rect_border(ui, rect, CUI_CORNERS(4), cui_token_color(ui, CUI_TOKEN_BACKGROUND),
                         cui_token_color(ui, CUI_TOKEN_BORDER), 1);
    cui_rect accent = { rect.x + rect.w * 0.55f, rect.y + 4, rect.w * 0.45f - 4, rect.h - 8 };
    cui_draw_rect(ui, accent, CUI_CORNERS(2), cui_token_color(ui, CUI_TOKEN_ACCENT));
}

typedef struct {
    int slot, preset;
    cui_accent accent;
    cui_theme_mode mode;
    uint64_t frame;
    cui_color draft;
    bool editing;
} afe_palette_editor;

static void palette_editor(cui_ctx *ui, afe_app *a, int preset) {
    afe_palette_editor *edit = cui_state(ui, cui_make_id(ui, "palette-editor"), sizeof *edit);
    cui_theme_mode mode = cui_get_theme_mode(ui);
    cui_accent accent = cui_get_accent(ui);
    uint64_t frame = cui_frame_count(ui);
    if (edit->preset != preset || edit->mode != mode || edit->accent != accent || edit->frame + 1 != frame)
        edit->editing = false;
    edit->preset = preset;
    edit->mode = mode;
    edit->accent = accent;
    edit->frame = frame;

    int count = afe_theme_color_count();
    const char *labels[count];
    for (int i = 0; i < count; i++) labels[i] = afe_theme_color_label(i);
    cui_separator(ui);
    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_label(ui, "颜色角色");
        if (cui_select(ui, "theme-color-role", labels, count, &edit->slot, .width = CUI_PX(180), .searchable = true))
            edit->editing = false;
    }

    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_color color = edit->editing ? edit->draft : afe_theme_color(ui, edit->slot);
        cui_push_id_int(ui, edit->slot);
        if (cui_color_picker(ui, "theme-color", &color)) {
            edit->draft = color;
            edit->editing = true;
        }
        if (a->test.enabled) a->test.palette_picker = cui_get_rect(ui, cui_make_id(ui, "theme-color"));
        cui_pop_id(ui);
        if (cui_button(ui, "保存颜色", .disabled = !edit->editing) && afe_theme_set_color(a, edit->slot, &color))
            edit->editing = false;
        if (a->test.enabled) a->test.palette_save = cui_last_rect(ui);
        if (cui_button(ui, "恢复此项", .disabled = !afe_theme_color_is_custom(a, edit->slot)) &&
            afe_theme_set_color(a, edit->slot, NULL))
            edit->editing = false;
        if (a->test.enabled) a->test.palette_reset = cui_last_rect(ui);
    }
}

static void appearance_extension_row(cui_ctx *ui, afe_app *a) {
    bool confirming = a->ext_update && afe_ext_update_awaiting_confirm(a->ext_update);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (cui_button(ui, "打开目录", .icon = CUI_ICON_FOLDER_OPEN, .size = CUI_SIZE_SM)) {
            char dir[AFE_PATH_MAX];
            if (afe_ext_theme_dir(dir, sizeof dir)) {
                afe_ext_ensure_dir(dir);
                afe_reveal_path(a, dir);
            }
        }
        if (a->test.enabled) a->test.theme_open = cui_last_rect(ui);
        if (cui_button(ui, "重新扫描", .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM))
            afe_theme_refresh(a, true);
        if (a->test.enabled) a->test.theme_rescan = cui_last_rect(ui);
        bool any_updating = a->ext_update && afe_ext_update_running(a->ext_update);
        bool theme_updating = any_updating && afe_ext_update_is_theme(a->ext_update);
        if (cui_button(ui, "更新主题", .icon = CUI_ICON_DOWNLOAD, .size = CUI_SIZE_SM,
                       .loading = theme_updating, .disabled = any_updating || confirming))
            afe_theme_update(a);
        if (a->test.enabled) a->test.theme_download = cui_last_rect(ui);
    }
}

static void appearance_section_body(cui_ctx *ui, afe_app *a);

static void appearance_section(cui_ctx *ui, afe_app *a) {
    appearance_extension_row(ui, a);
    if (a->ext_update && afe_ext_update_is_theme(a->ext_update)) {
        afe_ext_update *u = a->ext_update;
        bool running = afe_ext_update_running(u);
        bool confirming = afe_ext_update_awaiting_confirm(u);
        if (running) {
            cui_text(ui, "正在更新主题…", .size = 11, .color = CUI_COLOR_TEXT_MUTED);
        } else if (confirming) {
            char dir[AFE_PATH_MAX];
            if (!afe_ext_theme_dir(dir, sizeof dir)) dir[0] = 0;
            char line[AFE_PATH_MAX + 128];
            snprintf(line, sizeof line, "当前 %s → 目标 %s", afe_ext_update_current_version(u),
                     afe_ext_update_target_version(u));
            cui_text(ui, line, .size = 11, .nowrap = true);
            snprintf(line, sizeof line, "来源 %s", afe_ext_update_source(u));
            cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            snprintf(line, sizeof line, "资产 %s", afe_ext_update_asset(u));
            cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            snprintf(line, sizeof line, "替换 %s", dir);
            cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            if (afe_ext_update_backup(u)[0]) {
                snprintf(line, sizeof line, "备份 %s", afe_ext_update_backup(u));
                cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
            bool verified = afe_ext_update_verified(u);
            snprintf(line, sizeof line, "SHA-256 %s", verified ? afe_ext_update_sha256(u) : "无法验证");
            cui_text(ui, line, .size = 11,
                     .color = verified ? CUI_COLOR_TEXT_MUTED : CUI_COLOR_DANGER, .nowrap = true);
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                if (cui_button(ui, "取消", .variant = CUI_BUTTON_GHOST, .size = CUI_SIZE_SM))
                    afe_ext_update_cancel(a);
                if (a->test.enabled) a->test.theme_cancel = cui_last_rect(ui);
                if (cui_button(ui, "更新", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM,
                               .disabled = !verified))
                    afe_ext_update_confirm(a);
                if (a->test.enabled) a->test.theme_confirm = cui_last_rect(ui);
            }
        } else {
            const char *message = afe_ext_update_error(u);
            if (message && *message)
                cui_text(ui, message, .size = 11, .color = CUI_COLOR_DANGER);
            if (afe_ext_update_backup(u)[0]) {
                char line[AFE_PATH_MAX + 32];
                snprintf(line, sizeof line, "备份 %s", afe_ext_update_backup(u));
                cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
        }
    }
    appearance_section_body(ui, a);
}

static void appearance_section_body(cui_ctx *ui, afe_app *a) {
    cui_label(ui, "外观");
    static const char *const modes[] = { "跟随系统", "浅色", "深色" };
    static const char *const mode_icons[] = { CUI_ICON_MONITOR, CUI_ICON_SUN, CUI_ICON_MOON };
    int mode = afe_theme_mode(a);
    if (cui_segmented(ui, "thememode", modes, 3, &mode, .icons = mode_icons)) afe_theme_set(a, mode);
    if (a->test.enabled) a->test.theme_seg = cui_get_rect(ui, cui_last_id(ui));

    int preset = afe_theme_preset(a);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        int count = afe_theme_preset_count(a);
        const char *labels[count];
        for (int i = 0; i < count; i++) labels[i] = afe_theme_preset_label(a, i);
        cui_label(ui, "配色预设");
        if (cui_select(ui, "theme-preset", labels, count, &preset, .width = CUI_PX(160)))
            afe_theme_set_preset(a, preset);
        if (a->test.enabled) a->test.palette_preset = cui_get_rect(ui, cui_make_id(ui, "theme-preset"));
        cui_push_disabled(ui, true);
        cui_canvas(ui, "theme-preset-preview", CUI_PX(34), CUI_PX(22), paint_palette_preview, NULL, 0);
        cui_pop_disabled(ui);
    }
    preset = afe_theme_preset(a);
    accent_section(ui, a, preset);
    palette_editor(ui, a, preset);

    {
        int font_index = afe_fonts_selected_index(a);
        int font_count = afe_fonts_installed_count(a) + 1;
        const char *font_labels[font_count];
        font_labels[0] = "JetBrainsMono Nerd Font（内嵌）";
        for (int i = 1; i < font_count; i++) font_labels[i] = afe_fonts_installed_name(a, i - 1);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_label(ui, "字体");
            if (cui_select(ui, "font-select", font_labels, font_count, &font_index,
                           .width = CUI_PX(220), .searchable = true))
                afe_fonts_set(a, font_index);
            if (a->test.enabled) a->test.font_select = cui_get_rect(ui, cui_make_id(ui, "font-select"));
        }
    }

    int icons = afe_icons_selected(a) + 1;
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        int count = afe_icons_count(a) + 1;
        const char *labels[count];
        for (int i = 0; i < count; i++)
            labels[i] = i == 0 ? "默认" : afe_icons_name(a, i - 1);
        cui_label(ui, "文件图标");
        if (cui_select(ui, "icon-pack", labels, count, &icons, .width = CUI_PX(160)))
            afe_icons_set(a, icons);
        if (a->test.enabled) a->test.icon_pack = cui_get_rect(ui, cui_make_id(ui, "icon-pack"));
        cui_push_disabled(ui, true);
        cui_row(ui, .gap = 4, .align = CUI_ALIGN_CENTER) {
            int samples[3] = { AFE_KIND_FOLDER, AFE_KIND_DOC, AFE_KIND_IMAGE };
            for (int i = 0; i < 3; i++) {
                afe_kind kind = (afe_kind)samples[i];
                cui_texture tex = afe_kind_pack_texture(a, kind);
                if (tex) cui_image(ui, tex, .width = CUI_PX(20), .height = CUI_PX(20));
                else cui_icon(ui, afe_kind_icon(kind), 20, afe_kind_color(ui, kind));
            }
        }
        cui_pop_disabled(ui);
    }
    const char *selected_id = afe_settings_get(a, "icon_pack");
    if (*selected_id && afe_icons_selected(a) < 0)
        cui_text(ui, selected_id, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        char dir[AFE_PATH_MAX];
        bool has_dir = afe_icons_dir_path(dir, sizeof dir);
        if (has_dir) cui_text(ui, dir, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
        cui_spacer(ui);
        if (cui_button(ui, "打开目录", .icon = CUI_ICON_FOLDER_OPEN, .size = CUI_SIZE_SM,
                       .disabled = !has_dir)) {
            char buf[AFE_PATH_MAX];
            snprintf(buf, sizeof buf, "%s", dir);
            for (char *path = buf + 1; *path; path++)
                if (*path == '/') { *path = 0; mkdir(buf, 0755); *path = '/'; }
            mkdir(buf, 0755);
            afe_reveal_path(a, dir);
        }
        if (cui_button(ui, "重新扫描", .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM))
            afe_icons_refresh(a, true);
    }
}

static void general_section(cui_ctx *ui, afe_app *a) {
    cui_label(ui, "通用");
    bool resident = afe_resident_on(a);
    if (cui_checkbox(ui, "常驻系统状态栏", &resident)) afe_set_resident(a, resident);
    if (a->test.enabled) { a->test.resident = cui_get_rect(ui, cui_last_id(ui)); a->test.resident_id = cui_last_id(ui); }

    bool anim = afe_anim_on(a);
    if (cui_checkbox(ui, "动画效果", &anim)) afe_set_anim(a, anim);

    cui_box(ui, .height = CUI_PX(8));
    cui_label(ui, "状态栏");
    if (cui_checkbox(ui, "显示内存占用", &a->status.show_perf)) afe_set_show_perf(a, a->status.show_perf);

    cui_box(ui, .height = CUI_PX(8));
    cui_label(ui, "标签页");
    bool restore = afe_session_restore_on(a);
    if (cui_checkbox(ui, "启动时恢复上次的标签页", &restore))
        afe_settings_set(a, "session_restore", restore ? "1" : "0");
    if (a->test.enabled) a->test.row[4] = cui_get_rect(ui, cui_last_id(ui));   /* 自测要去点它 */

    /* 系统级的「打开文件夹」默认处理人：设了之后，open 命令、别的应用的「打开文件夹」这类
     * 走 LaunchServices 的入口就把路径发进来（原生层用 odoc Apple Event 接住开标签页）。
     * 访达自己的窗口不归它管，macOS 也改不了那个——所以名字里说的是「打开文件夹」 */
    cui_box(ui, .height = CUI_PX(8));
    cui_label(ui, "默认文件夹应用");
    bool ours = afe_native_default_folder_app();
    if (cui_button(ui, ours ? "恢复访达" : "设为默认应用…")) afe_native_set_default_folder_app(!ours);
    if (a->test.enabled) a->test.set_defaultbtn = cui_get_rect(ui, cui_last_id(ui));
}

static void terminal_section(cui_ctx *ui, afe_app *a, afe_pane *p) {
    cui_label(ui, "在终端中打开");
    /* 列的是检测到已经装了的终端。点一个，就是把它的默认命令填到下面的命令框里；
     * 没装的只有"当前选的正是它"时才列出来，免得选了个不存在的却不知道 */
    int sel = selected_terminal(a);
    int picked = -1;
    if (a->terminal.scanning && !a->terminal.found)
        cui_text(ui, "正在找装了哪些终端…", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
    for (int i = 0; i < afe_terminal_count; i++) {
        bool installed = (a->terminal.found & (1u << i)) != 0;
        if (installed) {
            if (cui_radio(ui, afe_terminals[i].label, &sel, i)) picked = i;
            /* 自测用：记下第一个可选的第三方终端的位置，好让合成输入去点它。
             * 控件的矩形要等下一帧才查得到，所以每帧都更新（test.pick 存的是序号加一）*/
            if (a->test.enabled && i > 0 && (a->test.pick == 0 || a->test.pick == i + 1)) {
                a->test.pick = i + 1;
                a->test.row[2] = cui_get_rect(ui, cui_last_id(ui));
            }
        } else if (i == sel) {
            if (cui_radio(ui, afe_terminals[i].label, &sel, i,
                          .description = "没有找到这个应用，可能已经被移走或删掉了")) picked = i;
        }
    }
    if (picked >= 0) {
        snprintf(a->settings.cmd, sizeof a->settings.cmd, "%s", afe_terminals[picked].command);
        save_command(a);
    }

    /* 命令可以自己改：换成别的程序、加参数都行。改完和哪个终端的默认命令都不一样，
     * 就是自定义命令，上面的小圆点全部空着 */
    char err[128];
    const char *error = afe_command_check(a->settings.cmd, err, sizeof err) ? NULL : err;
    int flags = cui_input(ui, "termcmd", a->settings.cmd, sizeof a->settings.cmd,
                          .label = "命令", .error = error);
    if (flags & (CUI_CHANGED | CUI_SUBMITTED)) save_command(a);

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_spacer(ui);
        if (cui_button(ui, "用当前文件夹试一下", .icon = CUI_ICON_PLAY)) {
            save_command(a);
            afe_launch_command(a, a->settings.cmd, p->dir.path, "打开终端", NULL, true);
        }
    }
}

static void sidebar_section(cui_ctx *ui, afe_app *a) {
    cui_label(ui, "侧栏的「个人收藏」");
    /* 只列这个机器上有的文件夹（和侧栏里出现的条件一样），勾掉的不进侧栏。排成四列，对话框不至于太高 */
    cui_box(ui, .dir = CUI_GRID, .columns = 4, .width = CUI_FILL, .gap = 2) {
        for (int i = 0; i < afe_favorite_count; i++) {
            if (!(a->sidebar.favorite_exists & (1u << i))) continue;
            bool on = afe_favorite_shown(a, i);
            if (cui_checkbox(ui, afe_favorites[i].label, &on)) afe_set_place_hidden(a, i, !on);
            if (a->test.enabled && i == AFE_DBG_FAVORITE) a->test.row[5] = cui_get_rect(ui, cui_last_id(ui));
        }
    }
}

static void usage_section(cui_ctx *ui, afe_app *a) {
    bool enabled = afe_usage_enabled(a);
    if (cui_checkbox(ui, "闲时统计磁盘占用", &enabled)) afe_usage_set_enabled(a, enabled);

    cui_box(ui, .height = CUI_PX(6));
    int start = 90, end = 300;
    if (!afe_usage_window_times(a, &start, &end)) { start = 90; end = 300; }
    int sh = start / 60, sm = start % 60, eh = end / 60, em = end % 60;
    bool window_changed = false;
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
        window_changed |= cui_time_picker(ui, "usage-start", &sh, &sm,
                                         .label = "开始", .minute_step = 1, .width = CUI_PX(150));
        window_changed |= cui_time_picker(ui, "usage-end", &eh, &em,
                                         .label = "结束", .minute_step = 1, .width = CUI_PX(150));
    }
    if (window_changed) {
        char text[32];
        snprintf(text, sizeof text, "%02d:%02d-%02d:%02d", sh, sm, eh, em);
        afe_usage_set_window(a, text);
    }

    cui_box(ui, .height = CUI_PX(6));
    double days = afe_usage_stale_days(a);
    if (cui_number(ui, "usage-stale", &days, 1, 3650,
                   .label = "过期天数", .step = 1, .decimals = 0, .width = CUI_PX(160)))
        afe_usage_set_stale_days(a, (int)(days + 0.5));
}

static void index_section(cui_ctx *ui, afe_app *a) {
    bool enabled = afe_global_search_enabled(a);
    if (cui_checkbox(ui, "全局索引", &enabled)) afe_global_search_set_enabled(a, enabled);
    bool auto_rebuild = afe_global_search_auto(a);
    if (cui_checkbox(ui, "空闲时维护", &auto_rebuild)) afe_global_search_set_auto(a, auto_rebuild);
    cui_box(ui, .height = CUI_PX(6));
    double idle = afe_global_search_idle_sec(a);
    if (cui_number(ui, "index-idle", &idle, 5, 3600,
                   .label = "空闲秒数", .step = 5, .decimals = 0, .width = CUI_PX(160)))
        afe_global_search_set_idle_sec(a, (int)(idle + 0.5));
    double stale = afe_global_search_stale_days(a);
    if (cui_number(ui, "index-stale", &stale, 1, 3650,
                   .label = "过期天数", .step = 1, .decimals = 0, .width = CUI_PX(160)))
        afe_global_search_set_stale_days(a, (int)(stale + 0.5));
    if (cui_button(ui, "全局搜索…", .size = CUI_SIZE_SM)) afe_global_search_open(a);
}

static const char *perm_status_icon(afe_perm_status status) {
    switch (status) {
    case AFE_PERM_GRANTED:      return CUI_ICON_CIRCLE_CHECK;
    case AFE_PERM_DENIED:       return CUI_ICON_CIRCLE_X;
    case AFE_PERM_NOT_DETECTED: return CUI_ICON_MINUS;
    case AFE_PERM_ERROR:        return CUI_ICON_CIRCLE_ALERT;
    default:                    return CUI_ICON_CIRCLE_DOT;
    }
}

static cui_color perm_status_color(cui_ctx *ui, afe_perm_status status) {
    switch (status) {
    case AFE_PERM_GRANTED:      return cui_color_of(ui, CUI_COLOR_SUCCESS);
    case AFE_PERM_DENIED:       return cui_color_of(ui, CUI_COLOR_WARNING);
    case AFE_PERM_ERROR:        return cui_color_of(ui, CUI_COLOR_DANGER);
    case AFE_PERM_NOT_DETECTED: return cui_color_of(ui, CUI_COLOR_TEXT_MUTED);
    default:                    return cui_color_of(ui, CUI_COLOR_TEXT_SECONDARY);
    }
}

static void permissions_section(cui_ctx *ui, afe_app *a) {
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_label(ui, "权限");
        cui_spacer(ui);
        if (cui_button(ui, "重新检测", .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM,
                       .loading = a->permissions.job != NULL))
            afe_permissions_probe(a);
        if (a->test.enabled) a->test.perm_recheck = cui_get_rect(ui, cui_last_id(ui));
    }
    for (int i = 0; i < AFE_PERM_COUNT; i++) {
        afe_perm_status status = a->permissions.status[i];
        cui_push_id_int(ui, i);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, perm_status_icon(status), 14, perm_status_color(ui, status));
            cui_text(ui, afe_perm_label(i), .size = 13, .width = CUI_FILL, .nowrap = true);
            cui_text(ui, afe_perm_status_label(status), .size = 12,
                     .color = perm_status_color(ui, status), .nowrap = true);
            if (status == AFE_PERM_DENIED) {
                if (cui_button(ui, "打开设置", .size = CUI_SIZE_SM))
                    afe_permissions_open_settings(a, (afe_perm_kind)i);
                if (a->test.enabled) a->test.perm_btn[i] = cui_get_rect(ui, cui_last_id(ui));
            }
        }
        cui_pop_id(ui);
    }
}

static void nav_tab(cui_ctx *ui, afe_app *a, int *next_tab, int tab, const char *label, const char *icon) {
    if (cui_list_item(ui, label, .icon = icon, .selected = a->settings.tab == tab))
        *next_tab = tab;
    if (a->test.enabled && tab >= 0 && tab < (int)(sizeof a->test.set_tab / sizeof a->test.set_tab[0]))
        a->test.set_tab[tab] = cui_get_rect(ui, cui_last_id(ui));
}

void afe_ui_settings_dialog(cui_ctx *ui, afe_app *a) {
    if (!a->dialogs.settings) return;
    afe_pane *p = afe_active(a);

    if (!a->ai && (a->settings.tab == AFE_SET_TAB_AI || a->settings.tab == AFE_SET_TAB_AI_MENUS))
        a->settings.tab = AFE_SET_TAB_GENERAL;

    int next_tab = a->settings.tab;
    cui_dialog(ui, "设置", &a->dialogs.settings, .width = 660) {
        /* 500：AI 那一栏（接口 + 参数 + 测试连接）比 350 高出一大截，挤不下的部分
         * 在窗口上根本看不见、也点不到 */
        cui_row(ui, .width = CUI_FILL, .height = CUI_PX(500), .gap = 12) {
            /* 左侧竖向 Tabs 导航栏 */
            cui_column(ui, .width = CUI_PX(144), .height = CUI_FILL, .gap = 2) {
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_GENERAL,    "通用",     CUI_ICON_SLIDERS_HORIZONTAL);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_APPEARANCE, "外观",     CUI_ICON_SUN);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_TERMINAL,   "终端",     CUI_ICON_TERMINAL);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_OPENWITH,   "打开方式", CUI_ICON_EXTERNAL_LINK);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_SIDEBAR,    "侧栏",     CUI_ICON_PANEL_LEFT);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_PERMISSIONS,"权限",     CUI_ICON_SHIELD);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_INDEX,      "全局搜索", CUI_ICON_SEARCH);
                nav_tab(ui, a, &next_tab, AFE_SET_TAB_USAGE,      "空间分析", CUI_ICON_CHART_BAR);
                if (a->ai) {
                    cui_box(ui, .height = CUI_PX(4));
                    cui_separator(ui);
                    cui_box(ui, .height = CUI_PX(4));
                    nav_tab(ui, a, &next_tab, AFE_SET_TAB_AI,       "AI 接口",  CUI_ICON_SPARKLES);
                    nav_tab(ui, a, &next_tab, AFE_SET_TAB_AI_MENUS, "AI 菜单",  CUI_ICON_PACKAGE);
                }
            }

            /* 中间竖向分割线 */
            cui_box(ui, .width = CUI_PX(1), .height = CUI_FILL, .bg = cui_color_of(ui, CUI_COLOR_BORDER));

            if (a->settings.scroll_tab != a->settings.tab) {
                cui_scroll_to(ui, "setbody", 0);
                a->settings.scroll_tab = a->settings.tab;
            }
            /* 右侧当前 Tab 内容区（可滚动） */
            cui_scroll(ui, .id = "setbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 4, .fade_edges = true) {
                cui_column(ui, .width = CUI_FILL, .gap = 6) {
                    switch (a->settings.tab) {
                    case AFE_SET_TAB_GENERAL:    general_section(ui, a); break;
                    case AFE_SET_TAB_APPEARANCE: appearance_section(ui, a); break;
                    case AFE_SET_TAB_TERMINAL:   terminal_section(ui, a, p); break;
                    case AFE_SET_TAB_OPENWITH:   afe_ui_openwith_settings(ui, a); break;
                    case AFE_SET_TAB_SIDEBAR:    sidebar_section(ui, a); break;
                    case AFE_SET_TAB_PERMISSIONS:permissions_section(ui, a); break;
                    case AFE_SET_TAB_INDEX:      index_section(ui, a); break;
                    case AFE_SET_TAB_USAGE:      usage_section(ui, a); break;
                    case AFE_SET_TAB_AI:         afe_ai_settings(ui, a); break;
                    case AFE_SET_TAB_AI_MENUS:   afe_ai_menus_settings(ui, a); break;
                    default:                     general_section(ui, a); break;
                    }
                }
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = CUI_BUTTON_PRIMARY)) a->dialogs.settings = false;
        }
    }

    /* 当前帧的导航和内容共用同一个页签，点击结果留给下一帧。 */
    if (next_tab != a->settings.tab) {
        a->settings.tab = next_tab;
        if (next_tab == AFE_SET_TAB_PERMISSIONS) afe_permissions_probe(a);
        cui_request_redraw(ui);
    }
}
