/*
 * ui_openwith.c —— 右键菜单里的「打开方式 ›」，和设置框里的「打开方式」那一栏
 *
 * 级联菜单是拿弹出层拼的，做法同标签页右键菜单里的「跳转到收藏的文件夹」（ui_favorites.c）：
 *   - 弹出层挂在"上一个登记过的控件"上，菜单项不登记，所以在那一项前面放一个同名的零尺寸画布当锚点。
 *   - 鼠标停在别的菜单项上满两帧就收起（斜着往级联菜单里走时不会擦着就关）。
 *   - 点「打开方式」这一项本身不收起（同访达）。按 Esc 只收起级联菜单。
 *   - 弹出层不带键盘上下键，只能用鼠标点。
 *
 * 列表里：头一行是「打开」会用的那个应用（设过规则就是规则里的，打上勾；没设过是系统默认的），
 * 下面是系统说还能打开这个文件的别的应用。点一个：只用它打开这一次。按住 ⌥ 点：设成这类文件的默认
 * （只有带扩展名的文件才有；按着 ⌥ 时底下那行提示会变，每一行的文字不变——一变宽度就变，级联菜单会挪地方）。
 * 系统不认识的扩展名问不出应用，改列常见位置里装了的。
 *
 * 设置框那一栏：写上扩展名、从下拉框里挑一个应用、点「添加」，下面列出所有的规则，每条都能移除。
 * 应用的名字、还在不在，是打开设置框的时候一次算好的（afe_openwith_refresh），画的时候不碰磁盘。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cui_internal.h"
#include "app.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define OW_LABEL "打开方式"
#define OW_ROW_H  32.0f     /* CUI 的菜单项这么高 */
#define OW_ROWS   12        /* 列表最多露这么多行，再多了在里面滚动 */
#define OW_OTHER  "其他应用…"
#define OW_RESET  "恢复系统默认"
#define OW_EXT_MAX 27       /* 扩展名最长这么多字符（同 openwith.c）*/
#define OW_INSTALLED_CAP 256
#define AFE_DBG_OW 12       /* test.ow 有几格 */

static bool in_rect(cui_rect r, cui_vec2 m) {
    return r.w > 0 && r.h > 0 && m.x >= r.x && m.x < r.x + r.w && m.y >= r.y && m.y < r.y + r.h;
}

/* 自测的对照物：系统自带的「文本编辑」，哪台 Mac 上都有。只看路径的结尾 */
static bool ow_is_textedit(const char *path) {
    static const char tail[] = "/System/Applications/TextEdit.app";
    size_t n = strlen(path);
    return n >= sizeof tail - 1 && !strcmp(path + n - (sizeof tail - 1), tail);
}

/* 按路径找缓存里的图标贴图；查询本身会把没见过的应用排进后台队列 */
static cui_texture ow_icon(afe_app *a, const char *path, afe_ow_icon_status *state, const afe_ow_icon **entry) {
    *state = afe_ow_icon_query(a, path);
    if (entry) *entry = NULL;
    for (int i = 0; i < a->ow.icon_count; i++) {
        if (!strcmp(a->ow.icons[i].path, path)) {
            if (entry) *entry = &a->ow.icons[i];
            return *state == AFE_OW_ICON_READY ? a->ow.icons[i].tex : 0;
        }
    }
    return 0;
}

/* 真实图标画在菜单项里 CUI 自己分配的图标节点上：交互、键盘导航和高亮都照旧。
 * 贴图就绪以后才盖掉占位字形；节点本身仍是 16px 的图标位，菜单宽度不会变 */
typedef struct { cui_texture tex; } ow_item_paint;
static void ow_paint_item(cui_ctx *ui, struct cui_node *node, void *user) {
    ow_item_paint *paint = user;
    if (!paint || !paint->tex) return;
    cui_rect slot = node->rect;
    float x = slot.x + (slot.w - 16.0f) * 0.5f;
    float y = slot.y + (slot.h - 16.0f) * 0.5f;
    cui_draw_image(ui, paint->tex, (cui_rect){ x, y, 16, 16 },
                   (cui_rect){ 0, 0, 1, 1 }, CUI_CORNERS(3), CUI_TRANSPARENT);
    node->flags &= ~(uint32_t)CUI_NF_TEXT;    /* 图标到位了，别再画占位字形 */
}

/* ------------------------------------------------------------------ */
/* 右键菜单里的「打开方式 ›」                                             */
/* ------------------------------------------------------------------ */

/* 列表里的一行：一个应用。返回值不是 NULL：这一帧它被点中了，是那个应用的路径。
 * out（可以是 NULL）拿回它上一帧的矩形。文字不随 ⌥ 变：一变宽度就变，级联菜单会挪地方 */
static const char *app_item(cui_ctx *ui, afe_app *a, const char *label, const char *path, bool checked, int slot,
                            cui_rect *out) {
    cui_push_id_int(ui, slot);                     /* 编号按位置算：同名的应用（装了两份的）也各是各的 */
    afe_ow_icon_status st;
    const afe_ow_icon *entry = NULL;
    cui_texture tex = ow_icon(a, path, &st, &entry);
    /* CUI 的菜单项会把图标、文字和勾选图标依次建成子节点；节点编号记下来，
     * 菜单项返回后再从这次新建的节点里找到它自己的图标节点挂上绘制回调 */
    int before = ui->node_count;
    const char *pick = cui_menu_item(ui, label, .icon = CUI_ICON_BOX, .checked = checked) ? path : NULL;
    cui_id row_id = cui_make_id(ui, label);
    cui_rect r = cui_get_rect(ui, row_id);
    bool placed = false;
    if (tex) {
        int row = -1;
        for (int i = before; i < ui->node_count; i++) {
            if (ui->nodes[i].id == row_id) { row = i; break; }
        }
        for (int c = row >= 0 ? ui->nodes[row].first : -1; c >= 0; c = ui->nodes[c].next) {
            cui_node *node = &ui->nodes[c];
            if ((node->flags & CUI_NF_TEXT) && node->font == CUI_FONT_ICONS && node->text &&
                !strcmp(node->text, CUI_ICON_BOX)) {
                ow_item_paint *paint = cui_frame_alloc(ui, sizeof *paint);
                paint->tex = tex;
                node->paint = ow_paint_item;
                node->paint_data = paint;
                placed = true;
                break;
            }
        }
    }
    if (a->test.enabled) {
        if (slot < AFE_DBG_OW) {
            a->test.ow[slot].rect = r;
            snprintf(a->test.ow[slot].path, sizeof a->test.ow[slot].path, "%s", path);
        }
        if (slot == 0) a->test.ow_first_icon = (int)st;
        /* 文本编辑可能排在调试数组之外，图标状态按路径记录。 */
        if (ow_is_textedit(path)) {
            a->test.ow_textedit_icon = st == AFE_OW_ICON_READY;
            a->test.ow_textedit_paint = placed;
            a->test.ow_textedit_loads = entry ? (int)entry->loads : 0;
        }
    }
    cui_pop_id(ui);
    if (out) *out = r;
    return pick;
}

/* 几个矩形合起来的那一块（级联菜单上一帧占的地方）：鼠标在里面就不收起 */
static void box_add(cui_rect *b, cui_rect r) {
    if (r.w <= 0 || r.h <= 0) return;
    if (b->w <= 0 || b->h <= 0) { *b = r; return; }
    float x2 = AFE_MAX(b->x + b->w, r.x + r.w), y2 = AFE_MAX(b->y + b->h, r.y + r.h);
    b->x = AFE_MIN(b->x, r.x);
    b->y = AFE_MIN(b->y, r.y);
    b->w = x2 - b->x;
    b->h = y2 - b->y;
}

typedef struct {
    cui_ctx *ui;
    afe_app *a;
    const afe_ow_app *const *others;
    int n_other;
    const char *def_label, *def_path;     /* 头一行：「打开」会用的那个应用；都是 NULL 就没有这一行 */
    cui_rect box;                          /* 这一帧画出来的各行合起来占的地方（上一帧的矩形）*/
} ow_rows;

static const char *draw_rows(ow_rows *d) {
    const char *pick = NULL, *k;
    cui_rect r;
    int slot = 0;
    if (d->def_path) {
        k = app_item(d->ui, d->a, d->def_label, d->def_path, true, slot++, &r);
        box_add(&d->box, r);
        if (k) pick = k;
    }
    if (d->n_other) {
        if (slot) cui_menu_separator(d->ui);
        for (int i = 0; i < d->n_other; i++, slot++) {
            k = app_item(d->ui, d->a, d->others[i]->name, d->others[i]->path, false,
                         slot < AFE_DBG_OW ? slot : 1000 + slot, &r);
            box_add(&d->box, r);
            if (k) pick = k;
        }
    }
    return pick;
}

/* 用这个应用打开右键点的这一项。连别的项目一起选着的时候，同类的一起打开：
 * 文件看扩展名一样不一样（ext 是 NULL 就是右键点的那一项），文件夹都算一类 */
void afe_open_with_targets(afe_app *a, afe_pane *p, int item, const char *app, const char *ext) {
    static char paths[AFE_OPEN_MAX][AFE_PATH_MAX];    /* UI 线程上才会用到；afe_launch_argv 会把参数拷走 */
    const char *list[AFE_OPEN_MAX];
    int n = 0;
    char denied_path[AFE_PATH_MAX] = "";
    int denied_error = 0;
    bool many = p->sel.count > 1 && p->sel.flags[item];
    for (int r = 0; r < p->dir.view_count && n < AFE_OPEN_MAX; r++) {
        int i = p->dir.view[r];
        if (many ? !p->sel.flags[i] : i != item) continue;
        if (p->dir.items[i].is_dir != p->dir.items[item].is_dir) continue;
        if (!p->dir.items[item].is_dir) {
            char e2[40];
            if (afe_open_ext(afe_entry_name(&p->dir, i), e2, sizeof e2) != (ext != NULL)) continue;
            if (ext && strcmp(e2, ext)) continue;
        }
        char full[AFE_PATH_MAX];
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
        if (!p->dir.items[item].is_dir) {
            int error = afe_disk_access_probe(full);
            if (error == EACCES || error == EPERM) {
                if (!denied_path[0]) {
                    snprintf(denied_path, sizeof denied_path, "%s", full);
                    denied_error = error;
                }
                continue;
            }
        }
        snprintf(paths[n], AFE_PATH_MAX, "%s", full);
        list[n] = paths[n];
        n++;
    }
    if (denied_path[0])
        afe_disk_access_request_app(a, denied_path, denied_error, AFE_DISK_AUTH_FILE, app);
    if (n > 0) afe_open_with(a, app, list, n);
}

/* 规则里应用的名字。设置框里画的那几行（afe_openwith_refresh）里有现成的：画菜单的每帧不用再去问系统 */
static void rule_app_label(afe_app *a, const char *ext, const char *rule, char *out, size_t cap) {
    if (a->ow.rows_n != afe_open_rule_count(a)) afe_openwith_refresh(a);   /* 规则在别处改过了 */
    for (int i = 0; i < a->ow.rows_n; i++)
        if (!strcmp(a->ow.rows[i].ext, ext)) { snprintf(out, cap, "%s", a->ow.rows[i].label); return; }
    afe_open_app_label(rule, out, cap);
}

void afe_ui_openwith_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item) {
    const afe_entry *e = &p->dir.items[item];
    const char *name = afe_entry_name(&p->dir, item);
    char ext[40], rule_label[AFE_OW_NAME_MAX], msg[160];
    bool has_ext = !e->is_dir && afe_open_ext(name, ext, sizeof ext);
    const char *rule = has_ext ? afe_open_rule(a, ext) : NULL;
    rule_label[0] = 0;
    if (rule) rule_app_label(a, ext, rule, rule_label, sizeof rule_label);

    /* 每帧问一遍：头一帧是发起后台查询，之后直接拿记着的结果 */
    const afe_ow_list *list = afe_openwith_list(a, p->dir.path, name, e->is_dir);

    /* 除了头一行，还能用哪些应用。系统不认识这种文件（问回来的什么都没有）就列装了的应用 */
    static const afe_ow_app *others[OW_INSTALLED_CAP + 1];
    int n_other = 0;
    bool known = list->stamp && (list->count > 0 || list->def.path[0]);
    if (known) {
        if (rule && list->def.path[0] && strcmp(list->def.path, rule)) others[n_other++] = &list->def;
        for (int i = 0; i < list->count && n_other < (int)(sizeof others / sizeof *others); i++)
            if (!rule || strcmp(list->apps[i].path, rule)) others[n_other++] = &list->apps[i];
    } else if (list->stamp) {
        int n = 0;
        const afe_ow_app *apps = afe_openwith_installed(a, &n);
        for (int i = 0; i < n && n_other < (int)(sizeof others / sizeof *others); i++)
            if (!rule || strcmp(apps[i].path, rule)) others[n_other++] = &apps[i];
    }
    const char *def_path = rule ? rule : known ? list->def.path : NULL;
    const char *def_label = rule ? rule_label : known ? list->def.name : NULL;

    /* 菜单是刚打开的（或者隔了几帧才又画到这一项）：上次留下的状态都不要 */
    uint64_t frame = cui_frame_count(ui);
    if (frame > a->ow.last_frame + 1) { a->ow.open = false; a->ow.dismiss = false; a->ow.btn = false; a->ow.box = (cui_rect){ 0, 0, 0, 0 }; }
    a->ow.last_frame = frame;

    cui_vec2 m = cui_mouse_pos(ui);
    cui_rect row = cui_get_rect(ui, cui_make_id(ui, OW_LABEL));    /* 这一帧它还没画：先拿到的是上一帧的 */
    /* 鼠标停在「打开方式」这一项上，或者（级联菜单开着的时候）在它里面：级联菜单开着。
     * 挪到右键菜单的别的项上满两帧才收起，斜着往级联菜单里走、走得快也不会擦着就关。
     * 收起以后那一块地方就是普通的空白了，鼠标再挪过去也不算 */
    bool on_row = in_rect(row, m);
    bool on = on_row || (a->ow.open && in_rect(a->ow.box, m));
    if (!on) a->ow.dismiss = false;
    if (on && !a->ow.dismiss) { a->ow.open = true; a->ow.wait = 0; }
    else if (a->ow.open) a->ow.wait++;
    if (a->ow.wait >= 2) a->ow.open = false;
    if (a->ow.open && cui_key_pressed(ui, CUI_KEY_ESCAPE)) { a->ow.open = false; a->ow.dismiss = true; }

    /* 在这一项上面松开左键：换个编号，让它这一下点不着（菜单不收起）*/
    bool down = cui_mouse_down(ui, CUI_MOUSE_LEFT);
    bool swallow = !down && a->ow.btn && on_row;
    a->ow.btn = down;
    if (swallow) cui_push_id_int(ui, 1);
    cui_canvas(ui, OW_LABEL, CUI_PX(0), CUI_PX(0), NULL, NULL, 0);    /* 级联菜单的锚点，见文件头 */
    (void)cui_menu_item(ui, OW_LABEL, .icon = CUI_ICON_BOX, .shortcut = "›");
    if (swallow) cui_pop_id(ui);
    if (a->test.enabled) {
        a->test.ow_row = row;
        a->test.ow_count = 0;
        a->test.ow_textedit = false;          /* 自测拿系统自带的「文本编辑」当对照：列表里有没有它 */
        a->test.ow_textedit_icon = false;
        a->test.ow_textedit_paint = false;
        a->test.ow_first_icon = -1;
        if (list->stamp) {
            for (int i = 0; i < n_other && !a->test.ow_textedit; i++) a->test.ow_textedit = ow_is_textedit(others[i]->path);
            if (def_path && ow_is_textedit(def_path)) a->test.ow_textedit = true;
        }
        a->test.ow_other = a->test.ow_reset = (cui_rect){ 0, 0, 0, 0 };
        for (int i = 0; i < AFE_DBG_OW; i++) a->test.ow[i].rect = (cui_rect){ 0, 0, 0, 0 };
    }

    /* 级联菜单本身：弹出层的开和关都跟着 a->ow.open。
     * 宽度不用指定：CUI 会保证它至少有锚点（也就是这一项）那么宽 */
    if (a->ow.open && !cui_popover_is_open(ui, "openwith")) cui_popover_open(ui, "openwith");
    if (!a->ow.open && cui_popover_is_open(ui, "openwith")) cui_popover_close(ui, "openwith");
    /* 刚打开和正在收起的那几帧弹出层是有的、还没画满：照常把内容画出来，淡入淡出才连得上 */
    if (!cui_popover_is_open(ui, "openwith") ||
        !cui_popover_begin(ui, "openwith", &(cui_popover_opts){ .placement = CUI_PLACE_RIGHT_START, .pad = 6, .gap = 0 }))
        return;

    bool alt = has_ext && (cui_key_mods(ui) & CUI_MOD_ALT) != 0;   /* 按住 ⌥：选一个设成这类文件的默认 */
    ow_rows d = { ui, a, others, n_other, def_label, def_path, { 0, 0, 0, 0 } };
    const char *pick = NULL;
    if (!list->stamp) {
        cui_menu_item(ui, "正在读取…", .disabled = true);
    } else if (n_other + (def_path ? 1 : 0) > OW_ROWS) {
        /* 应用多了弹出层放不下（它最高只有 420 像素）：包一层，在里面滚动 */
        cui_scroll(ui, .id = "owlist", .width = CUI_FILL, .height = CUI_PX(OW_ROWS * OW_ROW_H), .pad = 0) {
            pick = draw_rows(&d);
        }
    } else {
        pick = draw_rows(&d);
    }

    if (list->stamp) cui_menu_separator(ui);
    bool other = cui_menu_item(ui, OW_OTHER, .icon = CUI_ICON_SETTINGS);
    box_add(&d.box, cui_get_rect(ui, cui_make_id(ui, OW_OTHER)));
    if (a->test.enabled) a->test.ow_other = cui_get_rect(ui, cui_make_id(ui, OW_OTHER));
    bool reset = false;
    if (rule) {
        reset = cui_menu_item(ui, OW_RESET, .icon = CUI_ICON_UNDO_2);
        box_add(&d.box, cui_get_rect(ui, cui_make_id(ui, OW_RESET)));
        if (a->test.enabled) a->test.ow_reset = cui_get_rect(ui, cui_make_id(ui, OW_RESET));
    }
    cui_popover_end(ui);
    /* 四周各放宽一点：菜单项之间挨着，鼠标贴着边走也算在里面 */
    a->ow.box = d.box.w > 0 ? (cui_rect){ d.box.x - 8, d.box.y - 6, d.box.w + 16, d.box.h + 12 }
                            : (cui_rect){ 0, 0, 0, 0 };

    if (a->test.enabled) a->test.ow_count = n_other + (def_path ? 1 : 0);
    if (other) {
        a->ow.open = false;
        afe_defer_openwith_settings(a, has_ext ? ext : NULL);
    } else if (reset) {
        a->ow.open = false;
        afe_open_rule_set(a, ext, NULL);
        snprintf(msg, sizeof msg, ".%s 改回按系统默认的打开了", ext);
        afe_note(a, msg, CUI_TONE_SUCCESS);
    } else if (pick) {
        if (alt) {
            afe_open_rule_set(a, ext, pick);
            afe_open_app_label(pick, rule_label, sizeof rule_label);
            snprintf(msg, sizeof msg, "以后 .%s 都用「%s」打开", ext, rule_label[0] ? rule_label : pick);
            afe_note(a, msg, CUI_TONE_SUCCESS);
        } else {
            afe_open_with_targets(a, p, item, pick, has_ext ? ext : NULL);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 设置框里的「打开方式」那一栏                                          */
/* ------------------------------------------------------------------ */

/* 输入框里的扩展名整理成规则里的写法：两头的空白去掉、开头的点去掉、换成小写。什么都没剩返回 false */
static bool clean_ext(const char *in, char *out, size_t cap) {
    char buf[64];
    snprintf(buf, sizeof buf, "%s", in ? in : "");
    char *s = buf;
    while (*s == ' ' || *s == '\t' || *s == '.') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = 0;
    if (!n || n >= cap) { out[0] = 0; return false; }
    for (size_t i = 0; i <= n; i++) out[i] = (char)tolower((unsigned char)s[i]);
    return true;
}

static void add_rule(afe_app *a, const char *ext, char const *const *names, char const *const *paths, int n) {
    char label[AFE_OW_NAME_MAX], msg[160];
    a->ow.err[0] = 0;
    if (!ext[0]) { snprintf(a->ow.err, sizeof a->ow.err, "先写上扩展名，比如 txt"); return; }
    if (strlen(ext) > OW_EXT_MAX) { snprintf(a->ow.err, sizeof a->ow.err, "扩展名太长了（最多 %d 个字符）", OW_EXT_MAX); return; }
    if (strpbrk(ext, "/\\ =:")) { snprintf(a->ow.err, sizeof a->ow.err, "扩展名里不能有空格，也不能有 / = : 这些符号"); return; }
    if (a->ow.sel < 0 || a->ow.sel >= n) { snprintf(a->ow.err, sizeof a->ow.err, "先从右边选一个应用"); return; }
    if (!afe_open_rule_set(a, ext, paths[a->ow.sel])) {
        snprintf(a->ow.err, sizeof a->ow.err, "设置已经存满了，这条加不进去");
        return;
    }
    snprintf(label, sizeof label, "%s", names[a->ow.sel]);
    snprintf(msg, sizeof msg, "以后 .%s 都用「%s」打开", ext, label);
    afe_note(a, msg, CUI_TONE_SUCCESS);
    a->ow.ext[0] = 0;                 /* 加完清空，接着可以写下一条 */
    a->ow.sel = -1;
    afe_openwith_refresh(a);
}

void afe_ui_openwith_settings(cui_ctx *ui, afe_app *a) {
    if (a->ow.rows_n != afe_open_rule_count(a)) afe_openwith_refresh(a);   /* 规则是在别处改的（右键菜单里）*/
    cui_box(ui, .height = CUI_PX(8));
    cui_label(ui, "打开方式");

    /* 下拉框的选项：常见位置里装了的应用。正要改的这条规则的应用不在其中时（装在别处，或者已经不在了），
     * 把它排在最前面，照样选得中 */
    int count = 0;
    const afe_ow_app *apps = afe_openwith_installed(a, &count);
    static const char *names[OW_INSTALLED_CAP + 1], *paths[OW_INSTALLED_CAP + 1];
    int n = 0, listed = -1;
    char ext[40] = "", rule_label[AFE_OW_NAME_MAX] = "";
    bool typed = clean_ext(a->ow.ext, ext, sizeof ext);
    const char *rule = typed ? afe_open_rule(a, ext) : NULL;
    if (rule) {
        snprintf(rule_label, sizeof rule_label, "%s", rule);
        for (int i = 0; i < a->ow.rows_n; i++)
            if (!strcmp(a->ow.rows[i].ext, ext)) { snprintf(rule_label, sizeof rule_label, "%s", a->ow.rows[i].label); break; }
    }
    for (int i = 0; i < count && n < (int)(sizeof names / sizeof *names); i++) {
        names[n] = apps[i].name;
        paths[n] = apps[i].path;
        if (rule && !strcmp(apps[i].path, rule)) listed = n;
        n++;
    }
    if (rule && listed < 0 && n < (int)(sizeof names / sizeof *names)) {
        memmove(names + 1, names, (size_t)n * sizeof *names);
        memmove(paths + 1, paths, (size_t)n * sizeof *paths);
        names[0] = rule_label;
        paths[0] = rule;
        listed = 0;
        n++;
    }
    /* 扩展名变了：这种文件已经有规则，下拉框就对到规则里现在的应用上（改起来方便）；没有规则，
     * 用户刚才挑的应用不动（只是把扩展名改了个写法，不用重新挑）。应用列表刚问回来时同理 */
    bool ruled = false;
    for (int i = 0; i < a->ow.rows_n; i++) if (!strcmp(a->ow.rows[i].ext, ext)) ruled = true;
    if (strcmp(a->ow.last_ext, ext) || a->ow.last_count != count) {
        snprintf(a->ow.last_ext, sizeof a->ow.last_ext, "%s", ext);
        a->ow.last_count = count;
        if (ruled) a->ow.sel = listed;
        else if (a->ow.sel >= n) a->ow.sel = -1;
    }
    if (a->test.enabled) {                              /* 自测要知道下拉框选的是哪个应用、头一个应用是哪个 */
        if (a->ow.sel >= 0 && a->ow.sel < n) snprintf(a->test.ow_sel_path, sizeof a->test.ow_sel_path, "%s", paths[a->ow.sel]);
        else a->test.ow_sel_path[0] = 0;
        snprintf(a->test.ow_first_path, sizeof a->test.ow_first_path, "%s", n > 0 ? paths[0] : "");
        for (int i = 0; i < 2; i++) a->test.ow_rm[i] = (cui_rect){ 0, 0, 0, 0 };
    }

    /* 两个控件都不带标签，用占位文字：CUI 的输入框和下拉框自带的标签和控件隔得不一样远，放在一起对不齐 */
    cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
        (void)cui_input(ui, "owext", a->ow.ext, sizeof a->ow.ext,
                        .placeholder = "扩展名，比如 txt", .width = CUI_PX(150), .clearable = true);
        if (a->test.enabled) a->test.ow_add[0] = cui_get_rect(ui, cui_last_id(ui));
        if (n > 0) {
            (void)cui_select(ui, "owapp", names, n, &a->ow.sel,
                             .searchable = true, .placeholder = "选一个应用（可以打字找）", .width = CUI_FILL);
            if (a->test.enabled) a->test.ow_add[1] = cui_get_rect(ui, cui_last_id(ui));
        } else {
            cui_text(ui, a->ow.installed_loading ? "正在找装了哪些应用…" : "没有找到应用", .size = 12, .color = CUI_COLOR_TEXT_MUTED);
        }
        if (cui_button(ui, "添加", .icon = CUI_ICON_PLUS)) add_rule(a, ext, names, paths, n);
        if (a->test.enabled) a->test.ow_add[2] = cui_get_rect(ui, cui_last_id(ui));
    }
    if (a->ow.err[0]) cui_text(ui, a->ow.err, .size = 12, .color = CUI_COLOR_DANGER);

    /* 已经有的规则，每条一行，右边是「移除」*/
    bool removed = false;
    for (int i = 0; i < a->ow.rows_n; i++) {
        char dot_ext[48];
        snprintf(dot_ext, sizeof dot_ext, ".%s", a->ow.rows[i].ext);
        cui_push_id(ui, a->ow.rows[i].ext);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_text(ui, dot_ext, .nowrap = true, .font = CUI_FONT_MEDIUM);
            cui_text(ui, a->ow.rows[i].label, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true, .width = CUI_FILL);
            if (a->ow.rows[i].missing) cui_text(ui, "找不到这个应用", .size = 12, .color = CUI_COLOR_WARNING, .nowrap = true);
            if (cui_button(ui, "移除", .variant = CUI_BUTTON_GHOST, .icon = CUI_ICON_TRASH_2)) {
                afe_open_rule_set(a, a->ow.rows[i].ext, NULL);
                removed = true;
            }
            if (a->test.enabled && i < 2) a->test.ow_rm[i] = cui_get_rect(ui, cui_make_id(ui, "移除"));
        }
        cui_pop_id(ui);
    }
    if (removed) {
        afe_openwith_refresh(a);
        a->ow.last_count = -1;          /* 刚删掉的可能正是输入框里这个扩展名的规则：下一帧重新对下拉框 */
    }
}
