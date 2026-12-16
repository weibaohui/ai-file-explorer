/* 文件区视图分派、文件项交互与空白处菜单。 */
#include "internal.h"
#include "../platform/native.h"
#include "../ai/ai.h"

#include <errno.h>
#include <string.h>

void afe_ui_file_area(cui_ctx *ui, afe_app *a, afe_pane *p) {
    p->row_clicked = false;
    if (p->view == AFE_VIEW_LIST) afe_ui_list(ui, a, p);
    else if (p->view == AFE_VIEW_GRID) afe_ui_grid(ui, a, p);
    else if (p->view == AFE_VIEW_THUMB) afe_ui_thumb(ui, a, p);
    else if (p->view == AFE_VIEW_COLUMNS) afe_ui_columns(ui, a, p);
    else afe_ui_photos(ui, a, p);
}

/* 左键点了一下某个项目（列表行或卡片）：
 *   按着 ⌘ 或 ⌃ 点  加选，再点一下把它去掉（⌘ 是访达的规矩，⌃ 是 Windows 那边的，两个都认）
 *   按着 ⇧ 点      从原来选的那一项连选到点的这一项
 *   不按修饰键     只选它
 * 连着两下点的是同一个项目就是双击，打开它。加选的时候刚加上又点一下是把它去掉，不算双击。
 * ⌃ 点在 macOS 上通常算右键，native_mac.m 先把它截成了普通的左键，这里才收得到 */
static void afe_click_item(cui_ctx *ui, afe_app *a, afe_pane *p, int item) {
    if (p->loading) return;
    int mods = cui_key_mods(ui);
    bool toggle = (mods & (CUI_MOD_PRIMARY | CUI_MOD_CTRL)) != 0;
    bool shift = (mods & CUI_MOD_SHIFT) != 0;
    double now = cui_time(ui);
    bool again = !toggle && p->last_click_item == item && now - p->last_click_t < 0.4;
    p->last_click_item = item;
    p->last_click_t = now;
    bool columns_dir = p->view == AFE_VIEW_COLUMNS && p->dir.items[item].is_dir;
    if (again) {
        if (!columns_dir) afe_defer_open_item(a, item);
        return;
    }
    if (toggle) afe_select_toggle(a, item);
    else if (shift) afe_select_range(a, item);
    else afe_select_only(a, item);
    /* 多栏视图里文件夹单击就展开下一栏（同访达） */
    if (columns_dir && !toggle && !shift)
        afe_defer_open_item(a, item);
}

/* ------------------------------------------------------------------ */
/* 行内右键菜单                                                        */
/* ------------------------------------------------------------------ */

static void afe_ui_item_menu(cui_ctx *ui, afe_app *a, afe_pane *p, int item) {
    if (p->view == AFE_VIEW_LIST || p->view == AFE_VIEW_COLUMNS) {
        /* CUI 的弹出层把"锚点上一帧的宽度"当作菜单的最小宽度。列表行的点击面是整行宽的
         * 隐形按钮，直接挂上去菜单会被撑满一行；紧跟着放一个同 id 的 1×1 占位，记录下来的
         * 锚点宽度就成了 1，菜单才会按内容宽度弹在鼠标处 */
        cui_box(ui, .id = "", .width = CUI_PX(1), .height = CUI_PX(1));
    }
    if (!cui_context_menu_begin(ui, "ctx")) return;
    /* 菜单项包在一个滚动容器里：弹出层最高 420 像素，项数多的菜单（文件夹上右键有十四项）
     * 不够放，超出面板的部分会画到背景外面去；装进滚动容器后出滚动条，滚一滚都够得着。
     * 项数少的菜单容器就是内容自己的高度，看不出差别（同「打开方式 ›」的应用列表、设置框的正文）*/
    cui_scroll(ui, .id = "ctxbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0) {
        /* 右键时这一行已经选中。只选了它一个，「打开」开的就是它；连别的项目一起选着，「打开」和
         * 后面那些动作都作用在全部选中项上 */
        bool one = p->sel.count <= 1;
        if (cui_menu_item(ui, "打开", .icon = CUI_ICON_EXTERNAL_LINK, .shortcut = K_CMD "↓")) {
            if (one) afe_defer_open_item(a, item);
            else afe_defer_open_selected(a);       /* 要进文件夹，得等这一帧画完 */
        }
        afe_ui_openwith_menu(ui, a, p, item);      /* 「打开方式 ›」：鼠标停上去，右边展开能打开它的应用 */
        if (p->dir.items[item].is_dir && cui_menu_item(ui, "在终端中打开", .icon = CUI_ICON_TERMINAL)) {
            char full[AFE_PATH_MAX];
            afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, item));
            afe_terminal_open(a, full);
        }
        if (cui_menu_item(ui, "在访达中显示", .icon = CUI_ICON_EXTERNAL_LINK)) afe_reveal(a);
        /* 属性：文件和文件夹都有（只选了一个的时候）。文件的大小自己就有，文件夹的要点了
         * 「计算大小」在后台数 */
        if (one && cui_menu_item(ui, "属性", .icon = CUI_ICON_INFO)) afe_properties(a);
        cui_menu_separator(ui);
        /* 右键时这一行已经选中，下面的动作都作用在选中项上 */
        if (cui_menu_item(ui, "拷贝", .icon = CUI_ICON_COPY, .shortcut = K_CMD "C")) afe_clip_copy(a, false);
        if (cui_menu_item(ui, "剪切", .icon = CUI_ICON_SCISSORS, .shortcut = K_CMD "X")) afe_clip_copy(a, true);
        if (cui_menu_item(ui, "制作副本", .icon = CUI_ICON_LAYERS, .shortcut = K_CMD "D")) afe_duplicate(a);
        if (cui_menu_item(ui, "拷贝路径", .icon = CUI_ICON_LINK, .shortcut = K_OPT K_CMD "C")) afe_copy_path(a);
        cui_menu_separator(ui);
        /* 选了好几项时重命名是灰的：一次只能改一个名字 */
        if (cui_menu_item(ui, "重命名", .icon = CUI_ICON_PENCIL, .shortcut = "Return", .disabled = !one)) afe_rename(a);
        afe_ai_menu(ui, a, p, item);        /* 「AI 智能操作 ›」：鼠标停上去，右边展开能做的事（不带 AI 的构建里什么都不画）*/
        if (cui_menu_item(ui, "移到废纸篓", .icon = CUI_ICON_TRASH_2, .shortcut = K_CMD "⌫", .danger = true)) afe_trash(a);
        if (cui_menu_item(ui, "彻底删除…", .icon = CUI_ICON_CIRCLE_X, .shortcut = K_OPT K_CMD "⌫", .danger = true)) afe_delete(a);
    }
    if (a->test.enabled) {
        a->test.ctx[0] = cui_get_rect(ui, cui_make_id(ui, "打开"));
        a->test.ctx[1] = cui_get_rect(ui, cui_make_id(ui, "在访达中显示"));
        a->test.ctx[2] = cui_get_rect(ui, cui_make_id(ui, "重命名"));
        a->test.ctx[3] = cui_get_rect(ui, cui_make_id(ui, "彻底删除…"));
        a->test.ctx[4] = cui_get_rect(ui, cui_make_id(ui, "属性"));
    }
    cui_context_menu_end(ui);
    a->menu.open_frame = cui_frame_count(ui);
}

bool afe_ui_item_input(cui_ctx *ui, afe_app *a, afe_pane *p, int view_row, bool clicked, cui_rect item_rect) {
    int item = p->dir.view[view_row];
    bool selected = p->sel.flags[item];
    bool hovered = cui_last_hovered(ui);
    bool rclick = hovered && cui_mouse_clicked(ui, CUI_MOUSE_RIGHT);
    if (clicked) {
        p->row_clicked = true;
        afe_click_item(ui, a, p, item);
    }
    if (rclick) {
        p->ctx_row = view_row;
        if (!selected) afe_select_only(a, item);  /* 右击选中项保留多选 */
    }
    if (hovered && !clicked && cui_mouse_clicked(ui, CUI_MOUSE_LEFT) && !afe_any_dialog(a))
        afe_drag_press(ui, a, item, item_rect);
    if (p->ctx_row == view_row) afe_ui_item_menu(ui, a, p, item);
    return hovered;
}

/* ------------------------------------------------------------------ */
/* 文件区域的空白处                                                    */
/* ------------------------------------------------------------------ */

void afe_ui_file_area_begin(cui_ctx *ui, afe_app *a) {
    a->filearea = cui_get_rect(ui, cui_make_id(ui, "filearea"));                   /* 上一帧的矩形（native_mac.m 要问）*/
    if (a->test.enabled) a->test.list = a->filearea;                                     /* 自测也要用 */
    cui_box_begin(ui, &(cui_box){ .id = "filearea", .dir = CUI_STACK, .width = CUI_FILL, .height = CUI_FILL });
    /* 叠层的最底层：不画任何东西，只求有个控件接住空白处的鼠标。有行、有格子的地方
     * 都被后面画的内容盖着，只有空白处才轮到它成为"鼠标底下的控件" */
    /* 鼠标底下是不是这块空白（点着滚动条的时候不是）：从空白处按下左键才开始框选（marquee.c）*/
    a->blank_hover = cui_canvas(ui, "blank", CUI_FILL, CUI_FILL, NULL, NULL, 0).hovered;
}

void afe_ui_file_area_end(cui_ctx *ui, afe_app *a, afe_pane *p) {
    /* 同编号的零尺寸画布。右键按下的那一帧，底下那块画布正被鼠标压着（ui->hot 就是它），
     * 这个成了"上一个交互控件"，cui_context_menu_begin 一比对，菜单就弹在鼠标处。
     * 平时它当菜单的锚点：同一个编号记下的矩形以最后画的为准，宽度是 0，
     * 菜单不会被撑成整块区域那么宽 */
    cui_canvas(ui, "blank", CUI_PX(0), CUI_PX(0), NULL, NULL, 0);
    afe_marquee_draw(ui, a);                     /* 框选的矩形，盖在行的上面 */
    if (cui_context_menu_begin(ui, "blankctx")) {
        /* 空白处的菜单说的是"当前这个文件夹"：新建、粘贴都落在这里，不动已经选中的项目。
         * 菜单项同样包在滚动容器里（理由同行内的那个菜单）*/
        cui_scroll(ui, .id = "blankbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0) {
            if (cui_menu_item(ui, "新建文件夹", .icon = CUI_ICON_FOLDER, .shortcut = K_S K_CMD "N")) afe_new_folder(a);
            if (cui_menu_item(ui, "新建文件", .icon = CUI_ICON_FILE, .shortcut = K_OPT K_CMD "N")) afe_new_file(a);
            cui_menu_separator(ui);
            /* AI 整理说的是"这个文件夹"：和新建、粘贴一样落在空白处的菜单里 */
            if (cui_menu_item(ui, "AI 整理此文件夹…", .icon = CUI_ICON_SPARKLES,
                              .disabled = !afe_ai_ready(a) || afe_ai_busy(a)))
                afe_ai_organize_begin(a, p);
            if (!afe_ai_ready(a) || afe_ai_busy(a))
                cui_tooltip(ui, afe_ai_ready(a) ? "AI 正在改文件，等它做完" : "在设置里启用 AI 功能以后可用");
            /* 找重复是本地扫描，不用模型：AI 没启用也能用。改名/整理正在动手的时候不开（面板是同一个）。
             * 不带 AI 编译的版本里它根本没有实现：整个收起来，别留一个点了没反应的项 */
#ifdef AFE_ENABLE_AI
            if (cui_menu_item(ui, "查找重复文件…", .icon = CUI_ICON_COPY, .disabled = afe_ai_busy(a)))
                afe_ai_dupe_begin(a, p);
            if (afe_ai_busy(a)) cui_tooltip(ui, "AI 正在改文件，等它做完");
#endif
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "粘贴", .icon = CUI_ICON_CLIPBOARD, .shortcut = K_CMD "V",
                              .disabled = !a->transfers.clip.valid || a->transfers.clip.count == 0)) afe_paste(a);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "在终端中打开", .icon = CUI_ICON_TERMINAL)) afe_terminal_open(a, p->dir.path);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "刷新", .icon = CUI_ICON_REFRESH_CW, .shortcut = K_CMD "R")) afe_reload(a);
            if (cui_menu_item(ui, "显示隐藏文件", .icon = CUI_ICON_EYE, .shortcut = K_S K_CMD ".", .checked = p->show_hidden))
                afe_toggle_hidden(a);
            if (a->test.enabled) {
                a->test.menu[0] = cui_get_rect(ui, cui_make_id(ui, "新建文件夹"));
                a->test.menu[1] = cui_get_rect(ui, cui_make_id(ui, "新建文件"));
                a->test.menu[2] = cui_get_rect(ui, cui_make_id(ui, "粘贴"));
            }
        }
        cui_context_menu_end(ui);
        a->menu.open_frame = cui_frame_count(ui);
    }
    cui_box_end(ui);
}

static bool afe_ui_directory_error(cui_ctx *ui, afe_app *a, int error) {
#ifdef __APPLE__
    if (error == EPERM) {
        cui_empty_state(ui, "系统拒绝访问这个文件夹", .icon = CUI_ICON_TRIANGLE_ALERT,
                        .description = "可在系统设置中检查此目录的访问权限。");
        bool retry = false;
        cui_row(ui, .gap = 8) {
            retry = cui_button(ui, "重试");
            if (cui_button(ui, "打开权限设置…", .variant = CUI_BUTTON_PRIMARY) &&
                !afe_native_open_disk_access())
                afe_note(a, "请在系统设置的「隐私与安全性」中检查文件访问权限", CUI_TONE_WARNING);
        }
        return retry;
    }
#else
    (void)a;
#endif
    return cui_empty_state(ui, "这个文件夹打不开", .icon = CUI_ICON_TRIANGLE_ALERT,
                           .description = strerror(error), .action = "重试");
}

/* 按 UTF-8 字符边界取前缀：%.*s 的精度数的是字节，别把一个汉字切成两半 */
static size_t utf8_prefix_bytes(const char *s, size_t max) {
    size_t n = strlen(s);
    if (n <= max) return n;
    n = max;
    while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    return n;
}

void afe_ui_placeholder_resolve(afe_app *a, int action) {
    if (action & 1) afe_set_query(a, "");
    if (action & 2) afe_set_filter(a, &(afe_filter){0});
    if (action & 4) afe_toggle_hidden(a);
}

void afe_ui_directory_placeholder_content(cui_ctx *ui, afe_app *a, afe_pane *p, bool *retry, int *action) {
    bool retry_now = false;
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL, .align = CUI_ALIGN_CENTER,
               .justify = CUI_JUSTIFY_CENTER) {
        if (p->dir.err)
            retry_now = afe_ui_directory_error(ui, a, p->dir.err);
        else if (p->loading)
            cui_empty_state(ui, "正在读取这个文件夹…", .icon = CUI_ICON_FOLDER);
        else if (p->query[0] || afe_filter_active(&p->filter)) {
            bool has_query = p->query[0] != 0;
            bool has_filter = afe_filter_active(&p->filter);
            const char *clear_label = has_query && has_filter ? "全部清除" : has_query ? "清除搜索" : "清除筛选";
            if (cui_empty_state(ui, "没有匹配的项目", .icon = CUI_ICON_SEARCH, .action = clear_label))
                *action |= (has_query ? 1 : 0) | (has_filter ? 2 : 0);
            cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
                if (has_query) {
                    char label[64];
                    bool selected = true;
                    size_t qn = utf8_prefix_bytes(p->query, 28);
                    snprintf(label, sizeof label, "搜索：%.*s", (int)qn, p->query);
                    if (cui_chip(ui, label, &selected, .icon = CUI_ICON_SEARCH)) *action |= 1;
                }
                if (has_filter) {
                    bool selected = true;
                    if (cui_chip(ui, "筛选", &selected, .icon = CUI_ICON_FILTER)) *action |= 2;
                }
            }
        } else if ((p->view == AFE_VIEW_LIST || p->view == AFE_VIEW_COLUMNS) && !p->show_hidden) {
            if (cui_empty_state(ui, "这个文件夹是空的", .icon = CUI_ICON_FOLDER,
                                .action = "显示隐藏文件"))
                *action |= 4;
        } else {
            cui_empty_state(ui, "这个文件夹是空的", .icon = CUI_ICON_FOLDER);
        }
    }
    if (retry) *retry = retry_now;
}

/* 加载中、出错或没有可见项时，仍保留空白处菜单。退出布局后再处理重试。 */
bool afe_ui_directory_placeholder(cui_ctx *ui, afe_app *a, afe_pane *p) {
    if (!p->dir.err && !p->loading && p->dir.view_count) return false;
    bool retry = false;
    int action = 0;
    afe_ui_file_area_begin(ui, a);
    afe_ui_directory_placeholder_content(ui, a, p, &retry, &action);
    afe_ui_file_area_end(ui, a, p);
    if (retry) afe_reload(a);
    else if (action) afe_ui_placeholder_resolve(a, action);
    return true;
}
