/*
 * ui_props.c —— 文件夹的「属性」面板
 *
 * 这里只管画。基本信息和大小都由 props.c 在后台线程上读、统计，结果回到界面线程以后才出现在这里；
 * 面板打开、点按钮、每帧重画，界面线程都不读盘。
 */
#include "app.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define LABEL_W 88.0f              /* 左边标签那一栏的宽度 */

static void with_commas(uint64_t v, char *out, size_t cap) {
    char digits[32];
    int n = snprintf(digits, sizeof digits, "%llu", (unsigned long long)v);
    size_t used = 0;
    for (int i = 0; i < n && used + 2 < cap; i++) {
        out[used++] = digits[i];
        if (i < n - 1 && (n - 1 - i) % 3 == 0) out[used++] = ',';   /* 每三位一个逗号 */
    }
    out[used] = 0;
}

/* 权限写成 ls -l 那一串在 fs.c（afe_mode_string），列表视图的提示也用它 */

/* 一类用户（所有者、群组、其他）能干什么，同访达的说法。bits 是 rwx 三位 */
static const char *access_word(unsigned bits) {
    bool r = (bits & 4) != 0, w = (bits & 2) != 0;
    if (r && w) return "读与写";
    if (r) return "只读";
    if (w) return "只写";
    return "无访问权限";
}

static void fmt_abs_time(int64_t t, char *out, size_t cap) {
    if (t <= 0) { snprintf(out, cap, "—"); return; }
    time_t tt = (time_t)t;
    struct tm lt;
    localtime_r(&tt, &lt);
    snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
             lt.tm_hour, lt.tm_min, lt.tm_sec);
}

/* 一行「标签：值」。值太长会折行，标签留在第一行 */
static void prop_row(cui_ctx *ui, const char *label, const char *value, bool mono) {
    cui_row(ui, .width = CUI_FILL, .gap = 16) {
        cui_box(ui, .width = CUI_PX(LABEL_W)) {
            cui_text(ui, label, .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }
        /* 值带宽度约束才会折行——长路径（mono，没有空格）不给宽度的话按自然宽度
         * 一行画出去，超出面板右缘 */
        cui_text(ui, value, .size = 13, .font = CUI_FONT_BODY, .width = CUI_PX(320));
    }
}

static void size_section(cui_ctx *ui, afe_app *a) {
    afe_props *ps = &a->props;
    char buf2[160];
    bool running = ps->size_state == AFE_SIZE_RUNNING, done = ps->size_state == AFE_SIZE_DONE;
    const char *label = running ? "停止" : done ? "重新计算" : "计算大小";

    cui_row(ui, .width = CUI_FILL, .gap = 16, .align = CUI_ALIGN_START) {    /* 值有好几行：标签和按钮都顶着 */
        cui_box(ui, .width = CUI_PX(LABEL_W)) {
            cui_text(ui, "大小", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }
        cui_column(ui, .width = CUI_FILL, .gap = 4) {
            if (running) {
                /* 进度是工作线程每看 256 项报一次的数（j 上的原子计数），读它不上锁、不等线程 */
                uint64_t bytes = 0;
                int items = 0;
                afe_job_read(ps->size_job, &bytes, NULL, &items, NULL, NULL);
                char sz[32], cnt[32];
                afe_fmt_size(bytes, sz, sizeof sz);
                with_commas((uint64_t)items, cnt, sizeof cnt);
                snprintf(buf2, sizeof buf2, "正在统计…已经看了 %s 项，%s", cnt, sz);
                cui_text(ui, buf2, .size = 13, .width = CUI_FILL);
            } else if (done) {
                char sz[32], disk[32], bytes[32], files[32], dirs[32];
                afe_fmt_size(ps->size.bytes, sz, sizeof sz);
                afe_fmt_size(ps->size.disk, disk, sizeof disk);
                with_commas((uint64_t)ps->size.files, files, sizeof files);
                with_commas((uint64_t)ps->size.dirs, dirs, sizeof dirs);
                if (ps->size.bytes < 1024) snprintf(buf2, sizeof buf2, "%s（磁盘占用 %s）", sz, disk);
                else {
                    with_commas(ps->size.bytes, bytes, sizeof bytes);
                    snprintf(buf2, sizeof buf2, "%s（%s 字节，磁盘占用 %s）", sz, bytes, disk);
                }
                cui_text(ui, buf2, .size = 13, .width = CUI_FILL);
                snprintf(buf2, sizeof buf2, "共 %s 个文件、%s 个文件夹", files, dirs);
                cui_text(ui, buf2, .size = 13, .width = CUI_FILL);
                if (ps->size.unreadable > 0) {
                    snprintf(buf2, sizeof buf2, "%d 项没读到，没算在内", ps->size.unreadable);
                    cui_text(ui, buf2, .size = 12, .color = CUI_COLOR_WARNING);
                }
            } else {
                cui_text(ui, "还没有统计", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY, .width = CUI_FILL);
            }
        }
        if (a->test.enabled) ps->dbg_btn = cui_get_rect(ui, cui_make_id(ui, label));   /* 上一帧的矩形 */
        if (running) {
            bool paused = ps->size_job && afe_job_paused(ps->size_job);
            if (ps->size_job && cui_button(ui, paused ? "继续" : "暂停", .variant = CUI_BUTTON_GHOST,
                                           .icon = paused ? CUI_ICON_PLAY : CUI_ICON_PAUSE)) {
                if (paused) afe_tasks_resume(a, ps->size_job);
                else if (!afe_tasks_pause(a, ps->size_job))
                    afe_note(a, "该队列已有暂停任务，先继续或停止它再暂停这个", CUI_TONE_WARNING);
            }
            if (cui_button(ui, label, .variant = CUI_BUTTON_GHOST)) afe_props_size_stop(a);
        } else if (done) {
            if (cui_button(ui, label)) afe_props_size_start(a);
        } else {
            if (cui_button(ui, label, .variant = CUI_BUTTON_PRIMARY)) afe_props_size_start(a);
        }
    }
}

void afe_ui_props_dialog(cui_ctx *ui, afe_app *a) {
    afe_props *ps = &a->props;
    const afe_props_info *in = &ps->info;
    char buf[AFE_PATH_MAX + 64];
    cui_dialog(ui, "属性", &a->dialogs.props, .width = 600) {
        /* 正文包在滚动容器里（同设置框的正文）：窗口矮的时候对话框被压到只剩屏幕减 48，
         * 行数多的属性装不下，不滚的话底下的行和「计算大小」按钮会画到面板外面去 */
        cui_scroll(ui, .id = "propsbody", .width = CUI_FILL, .height = CUI_FILL, .pad = 0, .fade_edges = true) {
            cui_column(ui, .width = CUI_FILL, .gap = 10) {
                cui_row(ui, .width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_CENTER) {
                    cui_icon(ui, afe_kind_icon((afe_kind)in->kind), 34, afe_kind_color(ui, (afe_kind)in->kind));
                    cui_column(ui, .width = CUI_FILL, .gap = 2) {
                        cui_label(ui, afe_path_last(ps->path));
                        cui_text(ui, afe_kind_label((afe_kind)in->kind), .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                    }
                }
                cui_separator(ui);

                if (ps->state == AFE_PROPS_LOADING) {
                    cui_text(ui, "正在读取…", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
                } else if (ps->state == AFE_PROPS_FAILED) {
                    const char *why = in->err == ENOENT ? "它已经不在了"
                                    : in->err == EACCES ? "没有权限"
                                    : in->err == ECANCELED ? "已停止"
                                    : in->err == EAGAIN ? "系统这会儿起不了新的线程" : strerror(in->err);
                    char msg[256];
                    snprintf(msg, sizeof msg, "读不到它：%s", why);
                    cui_text(ui, msg, .size = 13, .color = CUI_COLOR_DANGER);
                } else {
                    if (in->is_link) {
                        snprintf(buf, sizeof buf, "替身（指向 %s）", in->target[0] ? in->target : "?");
                        prop_row(ui, "种类", buf, true);
                    }
                    afe_path_parent(ps->path, buf, sizeof buf);
                    prop_row(ui, "位置", buf, true);
                    fmt_abs_time(in->birth, buf, sizeof buf);
                    prop_row(ui, "创建时间", buf, false);
                    fmt_abs_time(in->mtime, buf, sizeof buf);
                    prop_row(ui, "修改时间", buf, false);
                    if (in->is_dir) {                /* 文件夹才数包含几项；文件的大小自己就有 */
                        if (in->direct < 0) snprintf(buf, sizeof buf, "没有权限数");
                        else {
                            char n[24];
                            with_commas((uint64_t)in->direct, n, sizeof n);
                            snprintf(buf, sizeof buf, "直接包含 %s 项", n);
                        }
                        prop_row(ui, "包含", buf, false);
                    }
                    char mode[12];
                    afe_mode_string(in->mode, mode);
                    snprintf(buf, sizeof buf, "%s（%o）", mode, (unsigned)(in->mode & 07777));
                    prop_row(ui, "权限", buf, true);
                    snprintf(buf, sizeof buf, "%s（%s）", in->owner, access_word((unsigned)(in->mode >> 6) & 7));
                    prop_row(ui, "所有者", buf, false);
                    snprintf(buf, sizeof buf, "%s（%s）", in->group, access_word((unsigned)(in->mode >> 3) & 7));
                    prop_row(ui, "群组", buf, false);
                    prop_row(ui, "其他用户", access_word((unsigned)in->mode & 7), false);
                    if (in->hidden || in->locked) {
                        snprintf(buf, sizeof buf, "%s%s%s", in->hidden ? "隐藏项目" : "", in->hidden && in->locked ? "、" : "",
                                 in->locked ? "已锁定（改不了、删不掉）" : "");
                        prop_row(ui, "标记", buf, false);
                    }
                    cui_separator(ui);
                    if (in->is_dir) {
                        size_section(ui, a);
                    } else {
                        char sz[32], dk[32];
                        afe_fmt_size(in->size, sz, sizeof sz);
                        afe_fmt_size(in->disk, dk, sizeof dk);
                        if (in->size < 1024) snprintf(buf, sizeof buf, "%s（磁盘占用 %s）", sz, dk);
                        else {
                            char by[32];
                            with_commas(in->size, by, sizeof by);
                            snprintf(buf, sizeof buf, "%s（%s 字节，磁盘占用 %s）", sz, by, dk);
                        }
                        prop_row(ui, "大小", buf, false);
                    }
                }
            }
            }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = a->props.size_state == AFE_SIZE_RUNNING ? CUI_BUTTON_SECONDARY
                                                                                          : CUI_BUTTON_PRIMARY))
                afe_props_close(a);
        }
    }
}
