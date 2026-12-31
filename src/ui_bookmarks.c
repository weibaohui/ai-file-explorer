/*
 * ui_bookmarks.c —— 「收藏夹」的管理窗口：收藏了哪些文件夹一览，能加、能删、能改名字和路径、能挪顺序
 *
 * 清单还是 afe_app.bookmarks.items 那一份（侧栏、菜单里列的是它），这里只管改：
 *   查  搜索框只列名字或路径里有这些字的；文件夹已经不在了的，那一行右边标出来
 *   增  「添加…」用系统的选择框挑一个文件夹；同一个文件夹不收藏两回
 *   删  「移除」，或者按 delete
 *   改  选中一项，下面的名字、路径两栏跟着改：名字一敲就存；路径回车才存（敲到一半多半是不对的），
 *        「更改…」重新挑一个文件夹；「上移」「下移」挪顺序（侧栏和菜单里跟着变）
 * 点两下一行就进那个文件夹。
 *
 * 哪些文件夹还在，是后台看的：窗口打开的时候、清单变了的时候各看一回，平时不看。看的结果按位记着，
 * 挪顺序、删一项的时候跟着挪，不用重看。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/native.h"
#include "test_hooks.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define LIST_ROWS    4.5f    /* 列表最多露这么多行，再多了在里面滚动 */
#define ROW_H_GUESS  56.0f   /* 还没量到一行多高的时候先按这个算 */
#define DOUBLE_CLICK 30      /* 两下点在同一行上、隔了不到这么多帧：进那个文件夹 */
#define PICK_SEP     '|'     /* 自测：AFE_SELFTEST_PICK 里几个路径拿它隔开，挑一回用一个；- 是这一回取消了 */

/* 后台看一遍：每个收藏的文件夹还在不在。路径抄一份带过去，工作线程不碰界面上的清单 */
typedef struct afe_bmgr_check { afe_app *a; uint64_t gen, exists; int n; char (*paths)[AFE_PATH_MAX]; } afe_bmgr_check;

static void check_work(afe_job *j) {
    afe_bmgr_check *c = j->user;
    for (int i = 0; i < c->n; i++) {
        struct stat st;
        if (afe_job_cancelled(j)) break;
        if (stat(c->paths[i], &st) == 0 && S_ISDIR(st.st_mode)) c->exists |= 1ull << i;
    }
}

static void check_done(afe_job *j) {
    afe_bmgr_check *c = j->user;
    afe_bmgr *m = &c->a->bookmarks.manager;
    if (m->check == j) m->check = NULL;
    if (c->gen == m->check_gen && !afe_job_cancelled(j)) {   /* 清单变了或被用户停止：这一份不要了 */
        m->exists = c->exists;
        m->checked = c->n >= AFE_BOOKMARKS_MAX ? ~0ull : ((1ull << c->n) - 1);
    }
    free(c->paths);
    free(c);
}

static void check_start(afe_app *a) {
    afe_bmgr *m = &a->bookmarks.manager;
    if (!m->open || m->check || !m->recheck) return;
    m->recheck = false;
    m->checks++;
    afe_bmgr_check *c = calloc(1, sizeof *c);
    if (!c) return;
    c->a = a;
    c->gen = m->check_gen;
    c->n = a->bookmarks.count;
    c->paths = calloc(c->n ? (size_t)c->n : 1, AFE_PATH_MAX);
    if (!c->paths) { free(c); return; }
    for (int i = 0; i < c->n; i++) snprintf(c->paths[i], AFE_PATH_MAX, "%s", a->bookmarks.items[i].path);
    m->check = afe_job_run(a, AFE_JOB_SCAN, check_work, check_done, c, "收藏夹");
    if (!m->check) {
        free(c->paths);
        free(c);
    }
}

/* 清单里多了一项、换了一个路径：新来的那几项还不知道在不在，得再看 */
static void changed(afe_app *a, int index) {
    afe_bmgr *m = &a->bookmarks.manager;
    m->check_gen++;
    m->checked &= ~(1ull << index);
    m->exists &= ~(1ull << index);
    m->recheck = true;
}

static uint64_t bit(uint64_t v, int i) { return (v >> i) & 1u; }

/* 挪顺序以后，看过的结果也跟着对调 */
static void bits_swap(afe_bmgr *m, int i, int j) {
    uint64_t mask = (1ull << i) | (1ull << j), x = m->checked, e = m->exists;
    m->checked = (x & ~mask) | (bit(x, i) << j) | (bit(x, j) << i);
    m->exists = (e & ~mask) | (bit(e, i) << j) | (bit(e, j) << i);
}

static bool gone(const afe_app *a, int index) {
    const afe_bmgr *m = &a->bookmarks.manager;
    return bit(m->checked, index) && !bit(m->exists, index);
}

/* 大小写不分地找（只认英文字母的大小写；汉字没有大小写）。needle 是空串就算找到 */
static bool ci_has(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    for (const char *p = hay; *p; ) {
        size_t k = 0;
        while (k < n && p[k]) {
            char a = p[k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            k++;
        }
        if (k == n) return true;
        p++;                                       /* 没找到：往后挪一个字节再试（挪到字中间也试不出错来）*/
    }
    return false;
}

/* 列出来的那几行。选中的那一项被筛掉了就改选筛出来的第一个 */
static void refill(afe_app *a) {
    afe_bmgr *m = &a->bookmarks.manager;
    m->shown_n = 0;
    bool keep = false;
    if (m->sel >= a->bookmarks.count) m->sel = -1;     /* 别处删掉了（⌘B、侧栏的右键菜单）*/
    for (int i = 0; i < a->bookmarks.count; i++) {
        char label[AFE_NAME_MAX + 96];
        afe_bookmark_label(a, i, label, sizeof label);
        if (!ci_has(label, m->search) && !ci_has(a->bookmarks.items[i].path, m->search)) continue;
        if (i == m->sel) keep = true;
        m->shown[m->shown_n++] = i;
    }
    if (!keep) m->sel = m->shown_n ? m->shown[0] : -1;
}

static void sync_edit(afe_app *a) {
    afe_bmgr *m = &a->bookmarks.manager;
    if (m->editing == m->sel) return;
    m->editing = m->sel;
    m->path_err[0] = 0;
    m->edit_name[0] = m->edit_path[0] = 0;
    if (m->sel >= 0 && m->sel < a->bookmarks.count) {
        snprintf(m->edit_name, sizeof m->edit_name, "%s", a->bookmarks.items[m->sel].name);
        snprintf(m->edit_path, sizeof m->edit_path, "%s", a->bookmarks.items[m->sel].path);
    }
}

static void pretty(char *out, size_t cap, const char *path) {
    const char *home = getenv("HOME");
    size_t n = home ? strlen(home) : 0;
    if (n && !strncmp(path, home, n) && (path[n] == '/' || !path[n])) snprintf(out, cap, "~%s", path + n);
    else snprintf(out, cap, "%s", path);
}

/* 这条路径是不是侧栏里本来就有的（内置的那几项：个人、桌面……挂着的卷）。是的话把要说的话写好 */
static bool in_sidebar(afe_app *a, const char *norm, char *msg, size_t cap) {
    for (int i = 0; i < a->sidebar.place_count; i++) {
        if (strcmp(a->sidebar.places[i].path, norm)) continue;
        snprintf(msg, cap, "「%s」已经在侧栏里了", afe_path_last(norm));
        return true;
    }
    return false;
}

static void remove_one(afe_app *a, int index) {
    afe_bmgr *m = &a->bookmarks.manager;
    /* 看过的结果跟着挪：后面的都往前挪一格 */
    uint64_t checked = 0, exists = 0;
    for (int i = 0, k = 0; i < a->bookmarks.count; i++)
        if (i != index) { checked |= bit(m->checked, i) << k; exists |= bit(m->exists, i) << k; k++; }
    m->checked = checked;
    m->exists = exists;
    afe_bookmarks_remove(a, index);
    m->check_gen++;                                   /* 正在看的那一趟是照老清单看的，结果不要了 */
    m->recheck = true;
    if (m->sel == index) m->sel = index < a->bookmarks.count ? index : a->bookmarks.count - 1;
    else if (m->sel > index) m->sel--;
    m->editing = -1;
    afe_note(a, "已移除", CUI_TONE_INFO);
}

static void open_folder(afe_app *a, int index) {
    a->bookmarks.manager.open = false;                             /* 进那个文件夹：窗口让开 */
    afe_defer_go(a, a->bookmarks.items[index].path);
}

static void picked_apply(afe_app *a) {
    afe_bmgr *m = &a->bookmarks.manager;
    char path[AFE_PATH_MAX], norm[AFE_PATH_MAX];
    snprintf(path, sizeof path, "%s", m->picked);
    m->picked[0] = 0;
    int for_i = m->picking_for, index;
    if (for_i >= a->bookmarks.count) for_i = -1;       /* 挑着挑着那一项没了：当新加的算 */
    afe_path_normalize(path, norm, sizeof norm);
    if (norm[0] != '/') return;
    index = afe_bookmark_index(a, norm);
    if (for_i < 0) {                                  /* 加一个新的 */
        char msg[160];
        if (index >= 0) {
            m->sel = index;
            m->reveal = true;
            afe_note(a, "这个文件夹已经收藏过了", CUI_TONE_INFO);
            return;
        }
        if (in_sidebar(a, norm, msg, sizeof msg)) { afe_note(a, msg, CUI_TONE_INFO); return; }
        index = afe_bookmarks_add_path(a, path);
        if (index < 0) {
            if (index == -2) snprintf(msg, sizeof msg, "收藏夹已满（最多 %d 项）", AFE_BOOKMARKS_MAX);
            else snprintf(msg, sizeof msg, "这个文件夹加不进去");
            afe_note(a, msg, CUI_TONE_WARNING);
            return;
        }
        changed(a, index);
        m->sel = index;
        m->reveal = true;
        return;
    }
    /* 改选中的那一项的路径 */
    if (index >= 0 && index != for_i) {
        m->sel = for_i;
        snprintf(m->path_err, sizeof m->path_err, "这个文件夹已经收藏过了");
        return;
    }
    if (strcmp(norm, a->bookmarks.items[for_i].path) && in_sidebar(a, norm, m->path_err, sizeof m->path_err)) {
        m->sel = for_i;                                /* 侧栏里本来就有的不收：同一个文件夹在侧栏里列两遍 */
        return;
    }
    if (afe_bookmarks_set_path(a, for_i, path)) {
        changed(a, for_i);
        m->sel = for_i;
        m->editing = -1;
    }
}

/* 系统的选择框挑回来了（native_mac.m 在界面线程上调）*/
static void picked(afe_app *a, const char *path) {
    if (!path || !*path) return;
    snprintf(a->bookmarks.manager.picked, sizeof a->bookmarks.manager.picked, "%s", path);
}

static void pick_start(afe_app *a, int for_index) {
    afe_bmgr *m = &a->bookmarks.manager;
    m->picking_for = for_index;                       /* 小于 0 是加一个新的；不然是改第几项的路径 */
    const char *t = a->test.enabled ? afe_test_pick() : NULL;
    if (t) {                                          /* 自测：不开真的选择框，照着给的来 */
        const char *bar = strchr(t, PICK_SEP);
        char one[AFE_PATH_MAX];
        snprintf(one, sizeof one, "%.*s", bar ? (int)(bar - t) : (int)strlen(t), t);
        const char *rest = bar ? bar + 1 : "";
        int left = 0;
        for (const char *p = rest; *p; p++) left += *p == PICK_SEP;
        m->dbg_pick_todo = *rest ? left + 1 : 0;
        setenv("AFE_SELFTEST_PICK", rest, 1);
        if (strcmp(one, "-")) picked(a, one);         /* - 是这一回取消了 */
        return;
    }
#if defined(__APPLE__)
    afe_native_pick_folder(a, picked);
#endif
}

void afe_bmgr_open(afe_app *a, int index) {
    afe_bmgr *m = &a->bookmarks.manager;
    if (m->open && index < 0) return;
    if (!m->open) {
        m->search[0] = 0;
        m->path_err[0] = 0;
        m->picked[0] = 0;
        m->recheck = true;
        m->del_held = false;
    }
    if (index >= 0 && index < a->bookmarks.count) m->sel = index;
    else if (m->sel >= a->bookmarks.count) m->sel = a->bookmarks.count - 1;
    m->reveal = m->sel >= 0;
    m->editing = -1;
    m->open = true;
}

void afe_bmgr_release(afe_app *a) {
    afe_job_cancel(a->bookmarks.manager.check);
    afe_job_unwatch(a->bookmarks.manager.check);
}

void afe_ui_bookmarks(cui_ctx *ui, afe_app *a) {
    afe_bmgr *m = &a->bookmarks.manager;
    int i;
    if (!m->open) return;

    if (m->picked[0]) picked_apply(a);
    check_start(a);
    refill(a);
    sync_edit(a);

    /* 把选中的那一行滚进可见范围：按上一帧的布局来，所以选中了一帧以后、这一行真画出来了才滚得到 */
    if (m->reveal && m->row_id_for == m->sel && cui_get_rect(ui, m->row_id).h > 0) {
        cui_scroll_reveal(ui, "bmlist", m->row_id);
        m->reveal = false;
    }

    /* 键盘：焦点不在输入框上的时候，上下换选中的，delete 删掉（按着不松只删一个）*/
    if (!cui_wants_keyboard(ui)) {
        int pos = -1;
        for (i = 0; i < m->shown_n; i++) if (m->shown[i] == m->sel) pos = i;
        if (cui_key_pressed(ui, CUI_KEY_DOWN) && pos + 1 < m->shown_n) { m->sel = m->shown[pos + 1]; m->reveal = true; }
        if (cui_key_pressed(ui, CUI_KEY_UP) && pos > 0) { m->sel = m->shown[pos - 1]; m->reveal = true; }
        bool del = cui_key_down(ui, CUI_KEY_DELETE) || cui_key_down(ui, CUI_KEY_BACKSPACE);
        if (!del) m->del_held = false;
        if (del && !m->del_held && m->sel >= 0) { m->del_held = true; remove_one(a, m->sel); }
        sync_edit(a);
    }

    cui_dialog(ui, "收藏夹", &m->open, .width = 680) {
        /* 上面一行：找，加 */
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            (void)cui_search(ui, "bmsearch", m->search, sizeof m->search, .placeholder = "搜索", .width = CUI_FILL);
            if (a->test.enabled) m->dbg_search = cui_get_rect(ui, cui_last_id(ui));
            if (cui_button(ui, "添加…", .icon = CUI_ICON_PLUS)) pick_start(a, -1);
            if (a->test.enabled) m->dbg_add = cui_get_rect(ui, cui_last_id(ui));
        }

        /* 清单 */
        if (a->test.enabled) for (i = 0; i < AFE_BOOKMARKS_MAX; i++) m->dbg_rows[i] = (cui_rect){ 0, 0, 0, 0 };
        if (m->shown_n > 0) {
            float h = AFE_MIN(LIST_ROWS, (float)m->shown_n) * (m->row_h > 0 ? m->row_h : ROW_H_GUESS);
            cui_scroll(ui, .id = "bmlist", .width = CUI_FILL, .height = CUI_PX(h), .pad = 0) {
                for (i = 0; i < m->shown_n; i++) {
                    int k = m->shown[i];
                    const afe_bookmark *b = &a->bookmarks.items[k];
                    char label[AFE_NAME_MAX + 96], sub[AFE_PATH_MAX + 8];
                    afe_bookmark_label(a, k, label, sizeof label);
                    pretty(sub, sizeof sub, b->path);
                    bool missing = gone(a, k);
                    uint64_t now = cui_frame_count(ui);
                    cui_push_id_int(ui, k);
                    if (cui_list_item_ex(ui, label, &(cui_list_item_opts){
                            .icon = missing ? CUI_ICON_CIRCLE_ALERT : afe_bookmark_icon(b->path), .subtitle = sub,
                            .trailing = missing ? "不在了" : NULL, .selected = k == m->sel })) {
                        /* 点两下同一行：进那个文件夹 */
                        if (m->sel == k && m->clicked_row == k && now - m->clicked <= DOUBLE_CLICK) open_folder(a, k);
                        else {
                            m->sel = k;
                            m->reveal = false;
                        }
                        m->clicked = now;
                        m->clicked_row = k;
                    }
                    if (a->test.enabled) m->dbg_rows[k] = cui_get_rect(ui, cui_last_id(ui));
                    if (i == 0 && m->row_h <= 0) m->row_h = cui_get_rect(ui, cui_last_id(ui)).h;
                    if (k == m->sel) {
                        m->row_id = cui_last_id(ui);
                        m->row_id_for = k;
                    }
                    cui_pop_id(ui);
                }
            }
        } else {
            cui_text(ui, a->bookmarks.count ? "没有相符的" : "还没有收藏的文件夹", .size = 13, .color = CUI_COLOR_TEXT_MUTED);
        }

        /* 选中的那一项的名字：一敲就存 */
        bool none = m->sel < 0;
        const char *folder = !none ? afe_path_last(a->bookmarks.items[m->sel].path) : NULL;
        int flags = cui_input(ui, "bmname", m->edit_name, sizeof m->edit_name, .label = "名字", .placeholder = folder,
                              .clearable = !none, .disabled = none);
        if ((flags & CUI_CHANGED) && !none) afe_bookmarks_set_name(a, m->sel, m->edit_name);
        if (a->test.enabled) m->dbg_name = cui_get_rect(ui, cui_last_id(ui));

        /* 路径：回车才存（敲到一半多半是不对的）；「更改…」重新挑一个文件夹 */
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_END) {
            flags = cui_input(ui, "bmpath", m->edit_path, sizeof m->edit_path, .label = "路径", .disabled = none,
                              .placeholder = "/Users/…", .error = m->path_err[0] ? m->path_err : NULL);
            if (flags & CUI_CHANGED) m->path_err[0] = 0;
            if ((flags & CUI_SUBMITTED) && !none) {
                char norm[AFE_PATH_MAX];
                afe_path_normalize(m->edit_path, norm, sizeof norm);
                int other = afe_bookmark_index(a, norm);
                if (norm[0] != '/') snprintf(m->path_err, sizeof m->path_err, "路径要从 / 或者 ~ 写起");
                else if (other >= 0 && other != m->sel) snprintf(m->path_err, sizeof m->path_err, "这个文件夹已经收藏过了");
                else if (strcmp(norm, a->bookmarks.items[m->sel].path) && in_sidebar(a, norm, m->path_err, sizeof m->path_err)) {}
                else {
                    if (afe_bookmarks_set_path(a, m->sel, norm)) changed(a, m->sel);
                    snprintf(m->edit_path, sizeof m->edit_path, "%s", norm);   /* 没变的话只把写的样子规范一下 */
                }
            }
            if (a->test.enabled) m->dbg_path = cui_get_rect(ui, cui_last_id(ui));
            if (cui_button(ui, "更改…", .icon = CUI_ICON_FOLDER_OPEN, .disabled = none)) pick_start(a, m->sel);
            if (a->test.enabled) m->dbg_pick = cui_get_rect(ui, cui_last_id(ui));
        }

        /* 下面一行：删、挪顺序、关 */
        cui_separator(ui);
        cui_row(ui, .width = CUI_FILL, .gap = 8, .align = CUI_ALIGN_CENTER) {
            if (cui_button(ui, "移除", .icon = CUI_ICON_MINUS, .variant = CUI_BUTTON_GHOST, .disabled = none)) remove_one(a, m->sel);
            if (a->test.enabled) m->dbg_remove = cui_get_rect(ui, cui_last_id(ui));
            bool top = none || m->sel == 0, bottom = none || m->sel == a->bookmarks.count - 1;
            if (cui_button(ui, "上移", .icon = CUI_ICON_ARROW_UP, .variant = CUI_BUTTON_GHOST, .disabled = top)) {
                if (afe_bookmarks_move(a, m->sel, -1)) { bits_swap(m, m->sel, m->sel - 1); m->sel--; }
            }
            if (a->test.enabled) m->dbg_up = cui_get_rect(ui, cui_last_id(ui));
            if (cui_button(ui, "下移", .icon = CUI_ICON_ARROW_DOWN, .variant = CUI_BUTTON_GHOST, .disabled = bottom)) {
                if (afe_bookmarks_move(a, m->sel, 1)) { bits_swap(m, m->sel, m->sel + 1); m->sel++; }
            }
            if (a->test.enabled) m->dbg_down = cui_get_rect(ui, cui_last_id(ui));
            cui_spacer(ui);
            if (cui_button(ui, "完成", .variant = CUI_BUTTON_PRIMARY)) m->open = false;
            if (a->test.enabled) m->dbg_close = cui_get_rect(ui, cui_last_id(ui));
        }
    }
    if (!m->open) m->picked[0] = 0;                   /* 关上了：这以后才挑回来的不要了 */
}
