/*
 * props.c —— 文件夹的「属性」：基本信息在后台线程上读，大小在后台线程上统计
 *
 * 面板一打开什么都不等：名字先画出来，种类、位置、权限、时间这些由后台线程 lstat 一次、
 * 查一下所有者和群组再送回来（查名字可能要问目录服务，慢的时候上百毫秒；文件夹在没挂上的
 * 网络卷上时 stat 能卡住几秒——所以这些都不能放在界面线程上做）。
 *
 * 大小不自动算，点了「计算大小」才算：把文件夹里面（连着各层子文件夹）的文件挨个看一遍，
 * 只累加几个数（字节数、磁盘占用、文件数、文件夹数），不建表，多大的目录都只占固定的内存。
 * 每看一项之前看一眼停的标志；面板一关（或者点了「停止」）标志就置上，工作线程最多再看一项
 * 就收手。叫停以后界面也不再等它（afe_job_unwatch）：它收尾的那一下不会把空闲的事件循环叫醒。
 *
 * 线程分工同 jobs.c：工作线程只碰磁盘和 j 上的计数；结果写进 r，回来以后才由界面线程读。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE            /* st_birthtime、st_flags 这些 BSD 才有的字段 */
#endif

#include "app.h"

#include <dirent.h>
#include <errno.h>
#include <grp.h>
#include <pthread.h>
#include <pwd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define INFO_WAKE_MS   40         /* 读基本信息的时候界面隔多久看一次（毫秒）*/
#define SIZE_WAKE_MS   120        /* 统计进行中界面隔多久更新一次进度：一秒八次够了 */
#define SIZE_MAX_DEPTH 128        /* 一次最多探进这么深；再深的算作没读到 */
#define PROGRESS_EVERY 256        /* 每看这么多项向界面报一次进度 */

/* 一个面板的后台任务：参数和结果都在这里，由 done 释放 */
typedef struct afe_props_req {
    afe_app *a;                   /* 回来时找得到家 */
    uint32_t gen;                 /* 是第几次打开的面板 */
    char path[AFE_PATH_MAX];
    afe_props_info info;          /* 基本信息（info_work 写）*/
    afe_props_size size;          /* 大小（size_work 写）*/
    int seen;                     /* 一共看了多少项（被叫停的话停在这一项）*/
    bool stopped;                 /* 看到了停的标志，没收完 */
    double end_ms;                /* 收手那一刻（毫秒，下面 now_ms 的时钟）*/
    int test_delay_us;            /* 自测：每看 128 项睡这么久，把统计拖慢，好在中途叫停 */
} afe_props_req;

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

/* ------------------------------------------------------------------ */
/* 工作线程                                                            */
/* ------------------------------------------------------------------ */

static bool is_dot(const char *name) { return name[0] == '.' && (name[1] == 0 || (name[1] == '.' && name[2] == 0)); }

static void info_work(afe_job *j) {
    afe_props_req *r = j->user;
    afe_props_info *in = &r->info;
    if (!afe_job_pause_point(j)) return;
    struct stat st;
    if (lstat(r->path, &st) != 0) { in->err = errno; return; }
    if (!afe_job_pause_point(j)) return;
    in->is_link = S_ISLNK(st.st_mode);
    if (in->is_link) {
        ssize_t n = readlink(r->path, in->target, sizeof in->target - 1);
        if (n > 0) in->target[n] = 0;
        if (stat(r->path, &st) != 0) { in->err = errno; return; }      /* 替身指着的东西读不到 */
    }
    in->is_dir = S_ISDIR(st.st_mode) != 0;
    in->kind = (uint8_t)afe_kind_of(afe_path_last(r->path), in->is_dir);

    in->mode = st.st_mode;
    in->uid = st.st_uid;
    in->gid = st.st_gid;
    in->mtime = st.st_mtime;
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    in->birth = (int64_t)st.st_birthtime;
#else
    in->birth = (int64_t)st.st_ctime;
#endif
    const char *name = afe_path_last(r->path);
    in->hidden = name[0] == '.';
#if defined(__APPLE__) || defined(__BSD__)
    if (st.st_flags & UF_HIDDEN) in->hidden = true;
    if (st.st_flags & (UF_IMMUTABLE | SF_IMMUTABLE)) in->locked = true;
#endif
    /* 文件的大小自己就有，不用算；文件夹的留在「计算大小」里慢慢数 */
    if (!in->is_dir) {
        in->size = (uint64_t)st.st_size;
        in->disk = (uint64_t)st.st_blocks * 512;
    }

    /* 所有者和群组：查得到名字就用名字，查不到（已经删掉的用户）就用编号 */
    struct passwd pw, *pw_res = NULL;
    struct group gr, *gr_res = NULL;
    char buf[4096];
    if (!afe_job_pause_point(j)) return;
    if (getpwuid_r(st.st_uid, &pw, buf, sizeof buf, &pw_res) == 0 && pw_res && pw.pw_name && *pw.pw_name)
        snprintf(in->owner, sizeof in->owner, "%s", pw.pw_name);
    else
        snprintf(in->owner, sizeof in->owner, "%u", (unsigned)st.st_uid);
    if (!afe_job_pause_point(j)) return;
    if (getgrgid_r(st.st_gid, &gr, buf, sizeof buf, &gr_res) == 0 && gr_res && gr.gr_name && *gr.gr_name)
        snprintf(in->group, sizeof in->group, "%s", gr.gr_name);
    else
        snprintf(in->group, sizeof in->group, "%u", (unsigned)st.st_gid);

    /* 文件夹直接包含几项：自己数一遍（子文件夹留给用户点了「计算大小」再数）*/
    in->direct = -1;
    if (in->is_dir) {
        DIR *dp = opendir(r->path);
        if (dp) {
            int n = 0;
            while (readdir(dp) != NULL) {
                if ((++n & 255) == 0 && !afe_job_pause_point(j)) { closedir(dp); return; }
            }
            closedir(dp);
            in->direct = n > 2 ? n - 2 : 0;
        }
    }
}

typedef struct { DIR *dp; size_t len; } level;   /* 一个开着的文件夹，和它的路径在 path 里到第几个字符 */

/* 统计大小。不递归：开着的文件夹放在一个定长的栈上，路径只有一份，进去一层往后接，
 * 退出来一层让后面的覆盖。替身不跟进去（算它自己一个文件），免得绕成圈 */
static void size_work(afe_job *j) {
    afe_props_req *r = j->user;
    uint64_t bytes = 0, disk = 0, pend_bytes = 0;
    int files = 0, dirs = 0, unreadable = 0, seen = 0, pend = 0, slow = 0;
    char path[AFE_PATH_MAX];
    level stack[SIZE_MAX_DEPTH];
    int top = -1;
    bool stopped = false;

    size_t n = strlen(r->path);
    if (n == 0 || n >= sizeof path - 2) {
        unreadable = 1;
    } else {
        memcpy(path, r->path, n + 1);
        DIR *dp = opendir(path);
        if (!dp) unreadable = 1;
        else stack[++top] = (level){ dp, n };
    }

    while (top >= 0) {
        struct dirent *de = readdir(stack[top].dp);
        if (!de) {                                    /* 这一层的都看完了：关掉，回到上一层 */
            closedir(stack[top].dp);
            top--;
            continue;
        }
        if (is_dot(de->d_name)) continue;
        if (!afe_job_pause_point(j)) { stopped = true; break; }  /* 叫停或暂停：叫停就把还开着的关掉收工 */
        size_t len = stack[top].len, nl = strlen(de->d_name);
        if (len + 1 + nl >= sizeof path) { unreadable++; seen++; continue; }    /* 路径放不下：跳过 */
        path[len] = '/';
        memcpy(path + len + 1, de->d_name, nl + 1);
        seen++;

        struct stat st;
        bool have_st = false, is_dir = de->d_type == DT_DIR;
        if (de->d_type == DT_UNKNOWN && lstat(path, &st) == 0) { have_st = true; is_dir = S_ISDIR(st.st_mode); }
        if (is_dir) {                                 /* 文件夹：进去接着看，它自己不占字节 */
            dirs++;
            DIR *sub = opendir(path);
            if (!sub || top + 1 >= SIZE_MAX_DEPTH) {           /* 没权限进去，或者太深了：记一笔接着走 */
                if (sub) closedir(sub);
                unreadable++;
            } else {
                stack[++top] = (level){ sub, len + 1 + nl };
            }
            continue;
        }
        if (!have_st && lstat(path, &st) != 0) { unreadable++; continue; }   /* 刚好没了，或者没权限 */
        files++;
        bytes += (uint64_t)st.st_size;
        disk += (uint64_t)st.st_blocks * 512;
        pend_bytes += (uint64_t)st.st_size;

        if (r->test_delay_us > 0 && (++slow & 127) == 0) usleep((useconds_t)r->test_delay_us);
        if (++pend >= PROGRESS_EVERY) {
            afe_job_add(j, pend_bytes, pend);
            pend_bytes = 0;
            pend = 0;
        }
    }
    for (; top >= 0; top--) closedir(stack[top].dp);
    afe_job_add(j, pend_bytes, pend);                 /* 最后的零头 */

    r->size = (afe_props_size){ bytes, disk, files, dirs, unreadable };
    r->seen = seen;
    r->stopped = stopped;
    r->end_ms = now_ms();
}

static void info_done(afe_job *j);
static void size_done(afe_job *j);

/* ------------------------------------------------------------------ */
/* 界面线程                                                            */
/* ------------------------------------------------------------------ */

static afe_props_req *make_req(afe_app *a) {
    afe_props *ps = &a->props;
    afe_props_req *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->a = a;
    r->gen = ps->gen;
    snprintf(r->path, sizeof r->path, "%s", ps->path);
    return r;
}

static void info_done(afe_job *j) {
    afe_props_req *r = j->user;
    afe_app *a = r->a;
    afe_props *ps = &a->props;
    bool mine = ps->info_job == j;
    if (mine) ps->info_job = NULL;
    if (r->info.err) afe_job_fail(j);
    if (mine && r->gen == ps->gen) {                  /* 面板还开着才是要用的结果 */
        if (afe_job_cancelled(j)) {
            ps->state = AFE_PROPS_FAILED;
            ps->info.err = ECANCELED;
        } else {
            ps->info = r->info;
            ps->state = r->info.err ? AFE_PROPS_FAILED : AFE_PROPS_READY;
        }
        if (ps->auto_size) {
            ps->auto_size = false;
            /* 停止信息读取后不要再自动起统计；正常读完目录才接着算大小。*/
            if (!afe_job_cancelled(j) && ps->state == AFE_PROPS_READY && r->info.is_dir)
                afe_props_size_start(a);
        }
    }
    free(r);
}

static void size_done(afe_job *j) {
    afe_props_req *r = j->user;
    afe_app *a = r->a;
    afe_props *ps = &a->props;
    bool mine = ps->size_job == j;
    if (mine) ps->size_job = NULL;
    /* 自测的观测值：最近这一次是不是被叫停的、停在第几项、从叫停到收手隔了多久 */
    ps->dbg_stopped = r->stopped ? 1 : 0;
    ps->dbg_seen = r->seen;
    ps->dbg_stop_ms = r->stopped && a->test.props_cancel_ms > 0.0 ? r->end_ms - a->test.props_cancel_ms : -1.0;
    /* 这一趟统计用了多久、那段时间界面出了多少帧、最慢的一帧。关了面板才收手的那次不等这个：
     * 它的收尾哪一帧才被处理不一定，这几个数要的是「统计进行中」的那一段 */
    if (mine && a->test.props_scan_start_ms > 0.0) {
        a->test.props_scan_ms = r->end_ms - a->test.props_scan_start_ms;
        a->test.props_scan_frames = (int)a->status.frames - a->test.props_scan_frames;
        a->test.props_scan_peak_ms = AFE_MAX(a->test.props_scan_peak_ms, a->status.frame_ms_max_steady);
        a->test.props_scan_start_ms = 0.0;
    }
    if (mine && r->gen == ps->gen && !r->stopped && ps->size_state == AFE_SIZE_RUNNING) {
        ps->size = r->size;
        ps->size_state = AFE_SIZE_DONE;
    }
    free(r);
}

void afe_props_show(afe_app *a, const char *path) {
    afe_props *ps = &a->props;
    afe_props_close(a);                               /* 上一个面板还开着的话先收掉，它的后台任务一并叫停 */
    ps->gen++;
    snprintf(ps->path, sizeof ps->path, "%s", path);
    ps->state = AFE_PROPS_LOADING;
    memset(&ps->info, 0, sizeof ps->info);
    ps->size_state = AFE_SIZE_NONE;
    memset(&ps->size, 0, sizeof ps->size);
    ps->dbg_stopped = ps->dbg_seen = 0;
    ps->dbg_stop_ms = -1.0;
    ps->auto_size = false;
    a->test.props_cancel_ms = 0.0;
    a->dialogs.props = true;

    afe_props_req *r = make_req(a);
    if (!r) { ps->state = AFE_PROPS_FAILED; ps->info.err = ENOMEM; return; }
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "读取「%s」的属性", afe_path_last(ps->path));
    ps->info_job = afe_job_run(a, AFE_JOB_PROPS, info_work, info_done, r, title);   /* 起不了线程也不在界面线程上读 */
    if (!ps->info_job) { free(r); ps->state = AFE_PROPS_FAILED; ps->info.err = EAGAIN; return; }
    ps->info_job->wake_ms = INFO_WAKE_MS;
    afe_job_set_detail(ps->info_job, ps->path);
    afe_job_set_target(ps->info_job, 0, ps->path);
}

void afe_props_show_size(afe_app *a, const char *path) {
    afe_props_show(a, path);
    a->props.auto_size = true;
}

void afe_props_close(afe_app *a) {
    afe_props *ps = &a->props;
    /* 叫停以后界面不再等它们：收尾那一下不占用空闲时的事件循环 */
    afe_job_detach(&ps->info_job);
    if (ps->size_job) {
        a->test.props_cancel_ms = now_ms();
        afe_job_detach(&ps->size_job);
        ps->size_state = AFE_SIZE_NONE;
    }
    ps->gen++;                                        /* 已经在路上回来的结果是过期的 */
    a->dialogs.props = false;
}

void afe_props_frame(cui_ctx *ui, afe_app *a) {
    (void)ui;
    if (a->dialogs.props) return;
    /* 面板关了：叉、Esc、点外面、点「好」都一样，这一帧里正在跑的后台任务全部叫停 */
    afe_props *ps = &a->props;
    if (ps->info_job || ps->size_job) afe_props_close(a);
}

void afe_props_size_start(afe_app *a) {
    afe_props *ps = &a->props;
    if (!a->dialogs.props || ps->state != AFE_PROPS_READY) return;
    if (ps->size_job) {                              /* 上一趟刚叫停、线程还在收手：不等它，它回来时自己认不是自己 */
        afe_job_cancel(ps->size_job);
        ps->size_job = NULL;
    }
    afe_props_req *r = make_req(a);
    if (!r) return;
    r->test_delay_us = a->test.enabled ? a->test.props_delay_us : 0;
    ps->size_state = AFE_SIZE_RUNNING;
    memset(&ps->size, 0, sizeof ps->size);
    ps->dbg_stopped = ps->dbg_seen = 0;
    ps->dbg_stop_ms = -1.0;
    a->test.props_cancel_ms = 0.0;
    a->test.props_scan_start_ms = now_ms();
    a->test.props_scan_frames = (int)a->status.frames;
    a->test.props_scan_peak_ms = a->status.frame_ms_max_steady;
    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "统计「%s」的大小", afe_path_last(ps->path));
    ps->size_job = afe_job_run(a, AFE_JOB_PROPS, size_work, size_done, r, title);   /* 起不了线程就明说，不当场跑 */
    if (!ps->size_job) {
        free(r);
        ps->size_state = AFE_SIZE_NONE;
        a->test.props_scan_start_ms = 0.0;
        afe_note(a, "系统这会儿起不了新的线程，没法统计大小。过一会儿再试", CUI_TONE_WARNING);
        return;
    }
    ps->size_job->wake_ms = SIZE_WAKE_MS;
    afe_job_set_detail(ps->size_job, ps->path);
    afe_job_set_target(ps->size_job, 0, ps->path);
}

void afe_props_size_stop(afe_app *a) {
    afe_props *ps = &a->props;
    if (!ps->size_job) return;
    a->test.props_cancel_ms = now_ms();
    afe_job_cancel(ps->size_job);
    /* 面板不关：这一趟的结果不要了，按钮变回「计算大小」。线程收手那一下还等着收（最多再看一项），
     * 收完了就不再为它唤醒 */
    ps->size_state = AFE_SIZE_NONE;
    memset(&ps->size, 0, sizeof ps->size);
}

void afe_properties(afe_app *a) {
    afe_pane *p = afe_active(a);
    if (p->sel.count != 1) return;
    for (int i = 0; i < p->dir.count; i++) {
        if (!p->sel.flags[i]) continue;
        char full[AFE_PATH_MAX];
        afe_path_join(full, sizeof full, p->dir.path, afe_entry_name(&p->dir, i));
        afe_props_show(a, full);                  /* 文件和文件夹都有属性 */
        return;
    }
}

void afe_props_release(afe_app *a) {
    afe_props *ps = &a->props;
    afe_job_cancel(ps->info_job);
    afe_job_cancel(ps->size_job);
    ps->info_job = ps->size_job = NULL;
}
