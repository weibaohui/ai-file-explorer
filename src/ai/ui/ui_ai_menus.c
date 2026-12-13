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

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static void ensure_dir_p(const char *path) {
    char buf[AFE_PATH_MAX];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(buf, 0755);
            *p = '/';
        }
    }
    (void)mkdir(buf, 0755);
}

static void build_pack_menu_summary(const afe_ai *ai, int pack_idx, char *out, size_t cap) {
    out[0] = '\0';
    size_t pos = 0;
    int shown = 0;
    for (int i = 0; i < ai->skill_n; i++) {
        if (ai->skills[i].pack_idx != pack_idx) continue;
        const char *prefix = shown == 0 ? "包含菜单：" : "、";
        int n = snprintf(out + pos, cap - pos, "%s%s", prefix, ai->skills[i].name);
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
    cui_text(ui, "将包含 meta.json 和 skills/ 目录的技能包放入扩展目录，即可自动识别并加入右键「AI 智能操作」菜单。",
             .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);

    char dir[AFE_PATH_MAX] = "";
    bool has_dir = afe_skills_dir_path(dir, sizeof dir);

    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        if (has_dir) cui_text(ui, dir, .size = 11, .color = CUI_COLOR_TEXT_MUTED);
        cui_spacer(ui);
        if (cui_button(ui, "打开目录", .icon = CUI_ICON_FOLDER_OPEN, .size = CUI_SIZE_SM, .disabled = !has_dir)) {
            ensure_dir_p(dir);
            afe_reveal_path(a, dir);
        }
        if (cui_button(ui, "重新扫描", .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM)) {
            afe_skills_rescan(a);
            int standalone = 0;
            for (int i = 0; i < ai->skill_n; i++)
                if (ai->skills[i].pack_idx < 0) standalone++;
            char msg[128];
            snprintf(msg, sizeof msg, "已识别 %d 个技能包，%d 个独立技能", ai->pack_n, standalone);
            afe_note(a, msg, CUI_TONE_SUCCESS);
        }
    }

    int standalone_n = 0;
    for (int i = 0; i < ai->skill_n; i++)
        if (ai->skills[i].pack_idx < 0) standalone_n++;

    if (ai->pack_n == 0 && standalone_n == 0) {
        cui_box(ui, .width = CUI_FILL, .pad = 12, .gap = 4, .radius = 6,
                .bg = cui_color_of(ui, CUI_COLOR_SURFACE),
                .border = 1, .border_color = CUI_COLOR_BORDER_SUBTLE) {
            cui_text(ui, "还没有安装 AI 菜单包", .font = CUI_FONT_MEDIUM);
            cui_text(ui, "按以下目录结构放置后点「重新扫描」即可生效：", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
            cui_text(ui, "  <扩展目录>/<包名>/meta.json\n  <扩展目录>/<包名>/skills/<技能名>/manifest.json + SKILL.md",
                     .size = 11, .color = CUI_COLOR_TEXT_MUTED);
        }
        return;
    }

    if (ai->pack_n > 0) {
        cui_box(ui, .height = CUI_PX(4));
        for (int i = 0; i < ai->pack_n; i++) {
            afe_ai_pack *pk = &ai->packs[i];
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
        for (int i = 0; i < ai->skill_n; i++) {
            if (ai->skills[i].pack_idx >= 0) continue;
            afe_ai_skill *sk = &ai->skills[i];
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
