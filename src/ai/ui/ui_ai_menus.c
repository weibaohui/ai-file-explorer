/*
 * ui_ai_menus.c —— 设置框里的「AI 菜单」那一栏
 *
 * 管理通过技能包（meta.json + skills/ 目录）或独立技能（manifest.json + SKILL.md）扩展的
 * 右键「AI 智能操作」菜单项：自动扫描识别、展示元信息与包含的菜单、单独启用/禁用、打开扩展目录。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../ai_internal.h"
#include "../../extensions.h"

#include <stdio.h>

static void build_pack_menu_summary(const afe_ai *ai, int pack_idx, char *out, size_t cap) {
    out[0] = '\0';
    size_t pos = 0;
    int shown = 0;
    for (int i = 0; i < ai->catalog.skill_n; i++) {
        if (ai->catalog.skills[i].pack_idx != pack_idx) continue;
        const char *prefix = shown == 0 ? "包含菜单：" : "、";
        int n = snprintf(out + pos, cap - pos, "%s%s", prefix, ai->catalog.skills[i].name);
        if (n < 0 || (size_t)n >= cap - pos) break;
        pos += (size_t)n;
        shown++;
    }
    if (shown == 0) snprintf(out, cap, "skills 目录下暂无有效技能（需包含 manifest.json 与 SKILL.md）");
}

void afe_ai_menus_settings(cui_ctx *ui, afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    for (int i = 0; i < 4; i++) ai->dbg_pack_sw[i] = (cui_rect){ 0, 0, 0, 0 };

    cui_label(ui, "AI 菜单");
    char dir[AFE_PATH_MAX] = "";
    bool has_dir = afe_skills_extension_dir_path(dir, sizeof dir);
    bool confirming = a->ext_update && afe_ext_update_awaiting_confirm(a->ext_update);

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (has_dir) cui_text(ui, dir, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
        cui_spacer(ui);
        if (cui_button(ui, "打开目录", .icon = CUI_ICON_FOLDER_OPEN, .size = CUI_SIZE_SM, .disabled = !has_dir)) {
            afe_ext_ensure_dir(dir);
            afe_reveal_path(a, dir);
        }
        if (a->test.enabled) a->test.ai_skills_open = cui_last_rect(ui);
        if (cui_button(ui, "重新扫描", .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM)) {
            afe_skills_refresh(a, true);
        }
        if (a->test.enabled) a->test.ai_skills_rescan = cui_last_rect(ui);
        bool any_updating = a->ext_update && afe_ext_update_running(a->ext_update);
        bool skills_updating = any_updating && !afe_ext_update_is_theme(a->ext_update);
        if (cui_button(ui, "更新技能", .icon = CUI_ICON_DOWNLOAD, .size = CUI_SIZE_SM,
                       .loading = skills_updating, .disabled = any_updating || confirming))
            afe_ext_update_skills(a);
        if (a->test.enabled) a->test.ai_skills_download = cui_last_rect(ui);
    }

    if (a->ext_update && !afe_ext_update_is_theme(a->ext_update)) {
        afe_ext_update *u = a->ext_update;
        bool running = afe_ext_update_running(u);
        if (running) {
            cui_text(ui, "正在更新技能…", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        } else if (afe_ext_update_awaiting_confirm(u)) {
            char path[AFE_PATH_MAX];
            if (!afe_skills_extension_dir_path(path, sizeof path)) path[0] = 0;
            char line[AFE_PATH_MAX + 128];
            snprintf(line, sizeof line, "当前 %s → 目标 %s", afe_ext_update_current_version(u),
                     afe_ext_update_target_version(u));
            cui_text(ui, line, .size = 12, .nowrap = true);
            snprintf(line, sizeof line, "来源 %s", afe_ext_update_source(u));
            cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            snprintf(line, sizeof line, "资产 %s", afe_ext_update_asset(u));
            cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            snprintf(line, sizeof line, "替换 %s", path);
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
                if (a->test.enabled) a->test.ai_skills_cancel = cui_last_rect(ui);
                if (cui_button(ui, "更新", .variant = CUI_BUTTON_PRIMARY, .size = CUI_SIZE_SM,
                               .disabled = !verified))
                    afe_ext_update_confirm(a);
                if (a->test.enabled) a->test.ai_skills_confirm = cui_last_rect(ui);
            }
        } else {
            const char *message = afe_ext_update_error(u);
            if (message && *message)
                cui_text(ui, message, .size = 12, .color = CUI_COLOR_DANGER);
            if (afe_ext_update_backup(u)[0]) {
                char line[AFE_PATH_MAX + 32];
                snprintf(line, sizeof line, "备份 %s", afe_ext_update_backup(u));
                cui_text(ui, line, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
            }
        }
    }

    int standalone_n = 0;
    for (int i = 0; i < ai->catalog.skill_n; i++)
        if (ai->catalog.skills[i].pack_idx < 0) standalone_n++;

    if (ai->catalog.pack_n == 0 && standalone_n == 0) {
        cui_box(ui, .width = CUI_FILL, .pad = 12, .gap = 4, .radius = 6,
                .bg = cui_color_of(ui, CUI_COLOR_SURFACE),
                .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE) {
            cui_text(ui, "还没有安装 AI 菜单包", .font = CUI_FONT_MEDIUM);
        }
        return;
    }

    if (ai->catalog.pack_n > 0) {
        cui_box(ui, .height = CUI_PX(4));
        for (int i = 0; i < ai->catalog.pack_n; i++) {
            afe_ai_pack *pk = &ai->catalog.packs[i];
            cui_push_id_int(ui, i);
            cui_box(ui, .width = CUI_FILL, .pad = 10, .gap = 4, .radius = 6,
                    .bg = cui_color_of(ui, CUI_COLOR_SURFACE),
                    .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_text(ui, pk->name, .font = CUI_FONT_MEDIUM);
                    if (pk->version[0] || pk->author[0]) {
                        char meta[96];
                        if (pk->version[0] && pk->author[0])
                            snprintf(meta, sizeof meta, "v%s · %s", pk->version, pk->author);
                        else if (pk->version[0])
                            snprintf(meta, sizeof meta, "v%s", pk->version);
                        else
                            snprintf(meta, sizeof meta, "%s", pk->author);
                        cui_text(ui, meta, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
                    }
                    cui_spacer(ui);
                    if (pk->valid) {
                        char cnt[32];
                        snprintf(cnt, sizeof cnt, "%d 个菜单", pk->skill_count);
                        cui_text(ui, cnt, .size = 11, .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                    bool on = pk->enabled;
                    if (cui_switch(ui, "##pack_on", &on, .disabled = !pk->valid) && !afe_pack_set_enabled(a, i, on))
                        afe_note(a, "无法保存 AI 菜单设置，请检查配置文件是否可写或已满", CUI_TONE_WARNING);
                    if (a->test.enabled && i < 4)
                        ai->dbg_pack_sw[i] = cui_get_rect(ui, cui_last_id(ui));
                }
                if (!pk->valid) {
                    cui_text(ui, pk->err[0] ? pk->err : "技能包配置无效", .size = 12, .color = CUI_COLOR_DANGER);
                } else {
                    if (pk->desc[0])
                        cui_text(ui, pk->desc, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                    char summary[256];
                    build_pack_menu_summary(ai, i, summary, sizeof summary);
                    cui_text(ui, summary, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
                }
            }
            cui_pop_id(ui);
        }
    }

    if (standalone_n > 0) {
        cui_box(ui, .height = CUI_PX(6));
        cui_text(ui, "独立技能（直接放在扩展目录下的单技能）", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        for (int i = 0; i < ai->catalog.skill_n; i++) {
            if (ai->catalog.skills[i].pack_idx >= 0) continue;
            afe_ai_skill *sk = &ai->catalog.skills[i];
            cui_push_id_int(ui, 1000 + i);
            cui_box(ui, .width = CUI_FILL, .pad = 8, .radius = 6,
                    .bg = cui_color_of(ui, CUI_COLOR_SURFACE),
                    .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE) {
                cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
                    cui_text(ui, sk->name, .font = CUI_FONT_MEDIUM);
                    cui_text(ui, sk->slug, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
                    cui_spacer(ui);
                    bool on = sk->enabled;
                    if (cui_switch(ui, "##skill_on", &on) && !afe_standalone_skill_set_enabled(a, i, on))
                        afe_note(a, "无法保存 AI 菜单设置，请检查配置文件是否可写或已满", CUI_TONE_WARNING);
                }
            }
            cui_pop_id(ui);
        }
    }
}
