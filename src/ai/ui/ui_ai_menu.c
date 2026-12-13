/*
 * ui_ai_menu.c —— 右键菜单里的「AI 智能操作 ›」
 *
 * 级联菜单的做法同「打开方式 ›」（ui_openwith.c）：弹出层挂在那一项前面一个零尺寸的画布上，
 * 鼠标停上去就展开，挪到别的项上满两帧才收起，按 Esc 只收起它。
 *
 * 第一版只有一件事：「智能重命名…」。现在它是 skills 文件夹里 kind="rename" 的任务型技能
 * （SKILL.md 就是发给模型的 system 契约），和一段话的普通技能混在同一个级联菜单里；
 * 别的 AI 功能以后也照这个样子往这里加。
 *
 * AI 没启用、没填密钥、选中里没有能改名的项：这一项灰着就够了，不另写解释。
 */
#include "../ai_internal.h"

#include <stdio.h>
#include <string.h>

#define AI_LABEL    "AI 智能操作"
#define AI_SETTINGS "AI 设置…"

static bool in_rect(cui_rect r, cui_vec2 m) {
    return r.w > 0 && r.h > 0 && m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
}

/* 选中的里面有几项能改名：文件和文件夹都算（替身不改名）*/
static int selected_files(const afe_pane *p) {
    int n = 0;
    if (!p->sel.flags) return 0;
    for (int r = 0; r < p->dir.view_count; r++) {
        int i = p->dir.view[r];
        if (i < 0 || i >= p->dir.count) continue;
        if (p->sel.flags[i] && !p->dir.items[i].is_link) n++;
    }
    return n;
}

void afe_ai_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    (void)item;
    int files = selected_files(p);
    const char *why = NULL;
    if (afe_ai_busy(a)) why = "AI 正在改名字";
    else if (!afe_ai_ready(a)) why = "还没有启用 AI";
    ai->menu_drawn = true;
    /* 「智能重命名」现在是 kind=rename 的技能：能点 = 全局没拦、且选中里真有能改名的项 */
    ai->ready = why == NULL && files > 0;
    snprintf(ai->hint, sizeof ai->hint, "%s", why ? why : files > 0 ? "" : "没有能改名的项目");

    /* 菜单是刚打开的（或者隔了几帧才又画到这一项）：上次留下的状态都不要 */
    uint64_t frame = cui_frame_count(ui);
    if (frame > ai->last_frame + 1) {
        ai->open = ai->dismiss = ai->btn = false;
        ai->box = (cui_rect){ 0, 0, 0, 0 };
    }
    ai->last_frame = frame;

    cui_vec2 m = cui_mouse_pos(ui);
    cui_rect row = cui_get_rect(ui, cui_make_id(ui, AI_LABEL));    /* 这一帧它还没画：先拿到的是上一帧的 */
    bool on_row = in_rect(row, m);
    bool on = on_row || (ai->open && in_rect(ai->box, m));
    if (!on) ai->dismiss = false;
    if (on && !ai->dismiss) { ai->open = true; ai->wait = 0; }
    else if (ai->open) ai->wait++;
    if (ai->wait >= 2) ai->open = false;                   /* 挪到别的项上满两帧才收起 */
    if (ai->open && cui_key_pressed(ui, CUI_KEY_ESCAPE)) { ai->open = false; ai->dismiss = true; }

    /* 在这一项上面松开左键：换个编号，让它这一下点不着（菜单不收起）*/
    bool down = cui_mouse_down(ui, CUI_MOUSE_LEFT);
    bool swallow = !down && ai->btn && on_row;
    ai->btn = down;
    if (swallow) cui_push_id_int(ui, 1);
    cui_canvas(ui, AI_LABEL, CUI_PX(0), CUI_PX(0), NULL, NULL, 0);    /* 级联菜单的锚点，见文件头 */
    (void)cui_menu_item(ui, AI_LABEL, .icon = CUI_ICON_SPARKLES, .shortcut = "›");
    if (swallow) cui_pop_id(ui);
    ai->dbg_row = row;
    ai->dbg_item = ai->dbg_item2 = (cui_rect){ 0, 0, 0, 0 };

    /* 级联菜单本身：弹出层的开和关都跟着 ai->open。打开的那一帧扫一遍 skills 文件夹
     * （整个弹出层只扫这一次，关掉清掉标志，下次打开再扫），放进去新技能菜单立刻就有 */
    if (ai->open && !cui_popover_is_open(ui, "aimenu")) {
        cui_popover_open(ui, "aimenu");
        afe_skills_rescan(a);
        ai->skills_scanned = true;
    }
    if (!ai->open && cui_popover_is_open(ui, "aimenu")) { cui_popover_close(ui, "aimenu"); ai->skills_scanned = false; }
    /* 刚打开和正在收起的那几帧弹出层是有的、还没画满：照常把内容画出来，淡入淡出才连得上 */
    if (!cui_popover_is_open(ui, "aimenu") ||
        !cui_popover_begin(ui, "aimenu", &(cui_popover_opts){ .placement = CUI_PLACE_RIGHT_START, .pad = 6, .gap = 0 }))
        return;

    /* 声明式技能：skills 文件夹里每个技能一个菜单项（manifest 的 name/accept/position）。
     * 级联刚打开时重扫一遍 skills 文件夹：放进去新技能，菜单立刻就有。只对选中的单个文件
     * 显示（按扩展名适用）；AI 没就绪时跟「智能重命名」一样灰着 */
    afe_skills_rescan(a);
    bool one_file = p->sel.count == 1 && !p->dir.items[item].is_dir && !p->dir.items[item].is_link;
    const char *iname = afe_entry_name(&p->dir, item);
    bool seen = false;                            /* 这一帧画没画过「智能重命名」这一项（转储 ai.menuitem）*/
    int shown = 0;
    cui_rect first = { 0, 0, 0, 0 };                 /* 这一帧显示的第一个菜单项（顶技能排最前时是它）*/
    ai->dbg_skill_n = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < afe_skills_count(a); i++) {
            if (!afe_skills_enabled(a, i)) continue;
            if (afe_skills_top(a, i) != (pass == 0)) continue;
            cui_rect r = { 0, 0, 0, 0 };
            if (ai->skills[i].is_rename) {
                /* 任务型的（智能重命名）：对「选中 ≥1」显示（替身不算），不按扩展名过滤 */
                if (files == 0) continue;
                char rlabel[72];
                snprintf(rlabel, sizeof rlabel, "%s…", afe_skills_name(a, i));
                bool rp = cui_menu_item(ui, rlabel, .icon = CUI_ICON_PENCIL, .disabled = why != NULL);
                r = cui_get_rect(ui, cui_make_id(ui, rlabel));
                if (!seen) { ai->dbg_item = r; seen = true; }
                if (rp) { ai->open = false; afe_skill_run(a, i); }
            } else {
                /* 一段话的技能：只对选中的单个文件显示（按扩展名适用）。设置里关了图片
                 * 识别（ai.vision）的话，input=image 的技能整个不出现 */
                if (!one_file || !afe_skills_accept_name(a, i, iname)) continue;
                if (ai->skills[i].in_image && !afe_ai_vision(a)) continue;
                bool sk_pick = cui_menu_item(ui, afe_skills_name(a, i), .icon = CUI_ICON_SPARKLES, .disabled = why != NULL);
                r = cui_get_rect(ui, cui_make_id(ui, afe_skills_name(a, i)));
                if (sk_pick) { ai->open = false; afe_skill_run(a, i); }
            }
            if (first.w <= 0) first = r;
            if (shown < 4) ai->dbg_skill[shown] = r;
            if (shown < 4) ai->dbg_skill_n = shown + 1;
            shown++;
        }
    }
    cui_menu_separator(ui);
    bool setup = cui_menu_item(ui, AI_SETTINGS, .icon = CUI_ICON_SETTINGS);
    cui_rect s = cui_get_rect(ui, cui_make_id(ui, AI_SETTINGS));   /* 要在弹出层的作用域里查 */
    ai->dbg_item2 = s;
    cui_popover_end(ui);
    if (first.w <= 0) first = s;                                 /* 没有可用技能时，菜单里仍有「AI 设置…」 */
    if (first.w > 0 && s.w > 0)                                  /* 第一个菜单项到「AI 设置」：鼠标在里面就不收起 */
        ai->box = (cui_rect){ first.x - 8, first.y - 6, first.w + 16, (s.y + s.h) - first.y + 12 };

    if (setup) {
        ai->open = false;
        a->pending.kind = AFE_PEND_AI_SETTINGS;   /* 菜单收起的这几帧里设置框还没画：留到下一帧开头 */
    }
}
