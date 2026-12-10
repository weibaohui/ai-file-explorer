/*
 * ui_props.c —— 文件夹的「属性」面板
 *
 * 这里只管画。基本信息和大小都由 props.c 在后台线程上读、统计，结果回到界面线程以后才出现在这里；
 * 面板打开、点按钮、每帧重画，界面线程都不读盘。
 */
#include "afe.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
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

/* 权限位写成 ls -l 那一串：drwxr-xr-x。setuid、setgid、sticky 写成 s / S / t / T */
static void mode_string(mode_t mode, char out[12]) {
    char type = '-';
    if (S_ISDIR(mode)) type = 'd';
    else if (S_ISLNK(mode)) type = 'l';
    else if (S_ISBLK(mode)) type = 'b';
    else if (S_ISCHR(mode)) type = 'c';
    else if (S_ISFIFO(mode)) type = 'p';
    else if (S_ISSOCK(mode)) type = 's';
    out[0] = type;
    for (int i = 0; i < 9; i++) out[1 + i] = (mode & (0400 >> i)) ? "rwx"[i % 3] : '-';
    if (mode & S_ISUID) out[3] = (mode & S_IXUSR) ? 's' : 'S';
    if (mode & S_ISGID) out[6] = (mode & S_IXGRP) ? 's' : 'S';
    if (mode & S_ISVTX) out[9] = (mode & S_IXOTH) ? 't' : 'T';
    out[10] = 0;
}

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
        cui_text(ui, value, .size = 13, .font = mono ? CUI_FONT_MONO : CUI_FONT_BODY);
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
                cui_textf(ui, "正在统计…已经看了 %s 项，%s", cnt, sz);
                cui_text(ui, "文件夹很大，或者在网络盘上时，要多等一会儿。关掉这个面板就不统计了",
                         .size = 12, .color = CUI_COLOR_TEXT_MUTED);
            } else if (done) {
                char sz[32], disk[32], bytes[32], files[32], dirs[32];
                afe_fmt_size(ps->size.bytes, sz, sizeof sz);
                afe_fmt_size(ps->size.disk, disk, sizeof disk);
                with_commas((uint64_t)ps->size.files, files, sizeof files);
                with_commas((uint64_t)ps->size.dirs, dirs, sizeof dirs);
                if (ps->size.bytes < 1024) cui_textf(ui, "%s（磁盘占用 %s）", sz, disk);
                else {
                    with_commas(ps->size.bytes, bytes, sizeof bytes);
                    cui_textf(ui, "%s（%s 字节，磁盘占用 %s）", sz, bytes, disk);
                }
                cui_textf(ui, "共 %s 个文件、%s 个文件夹，连各层子文件夹都算在内", files, dirs);
                if (ps->size.unreadable > 0) {
                    snprintf(buf2, sizeof buf2, "有 %d 项没读到（没有权限，或者统计的时候它变了），没算在内",
                             ps->size.unreadable);
                    cui_text(ui, buf2, .size = 12, .color = CUI_COLOR_WARNING);
                }
            } else {
                cui_text(ui, "还没有统计。点右边的按钮，把里面所有的文件（连各层子文件夹）加起来",
                         .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            }
        }
        if (a->selftest) ps->dbg_btn = cui_get_rect(ui, cui_make_id(ui, label));   /* 上一帧的矩形 */
        if (running) {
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
    cui_dialog(ui, "属性", &a->dlg_props, .width = 600) {
        cui_column(ui, .width = CUI_FILL, .gap = 10) {
            cui_row(ui, .width = CUI_FILL, .gap = 12, .align = CUI_ALIGN_CENTER) {
                cui_icon(ui, afe_kind_icon(AFE_KIND_FOLDER), 34, afe_kind_color(ui, AFE_KIND_FOLDER));
                cui_column(ui, .width = CUI_FILL, .gap = 2) {
                    cui_label(ui, afe_path_last(ps->path));
                    cui_text(ui, "文件夹", .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
                }
            }
            cui_separator(ui);

            if (ps->state == AFE_PROPS_LOADING) {
                cui_text(ui, "正在读取…", .size = 13, .color = CUI_COLOR_TEXT_SECONDARY);
            } else if (ps->state == AFE_PROPS_FAILED) {
                const char *why = in->err == ENOENT ? "它已经不在了"
                                : in->err == EACCES ? "没有权限"
                                : in->err == ENOTDIR ? "它现在不是一个文件夹"
                                : in->err == EAGAIN ? "系统这会儿起不了新的线程" : strerror(in->err);
                char msg[256];
                snprintf(msg, sizeof msg, "读不到这个文件夹：%s", why);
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
                if (in->direct < 0) snprintf(buf, sizeof buf, "没有权限数");
                else {
                    char n[24];
                    with_commas((uint64_t)in->direct, n, sizeof n);
                    snprintf(buf, sizeof buf, "直接包含 %s 项", n);
                }
                prop_row(ui, "包含", buf, false);
                char mode[12];
                mode_string(in->mode, mode);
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
                size_section(ui, a);
            }
        }
        cui_dialog_footer(ui) {
            if (cui_button(ui, "好", .variant = a->props.size_state == AFE_SIZE_RUNNING ? CUI_BUTTON_SECONDARY
                                                                                          : CUI_BUTTON_PRIMARY))
                afe_props_close(a);
        }
    }
}
