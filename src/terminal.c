/*
 * terminal.c —— "在终端中打开"到底打开哪个终端
 *
 * 认得的终端在 afe_terminals 表里，每一项是名字、bundle id 和启动它的命令。装没装
 * 按 bundle id 问 LaunchServices（只是查询，不会把它启动起来），所以应用放在哪个
 * 文件夹、叫什么名字都找得到。设置里选哪一个，存的就是那一行命令；也可以自己改，
 * 所以"设置里看到的"就是"实际执行的"。
 *
 * 命令不经过 shell：{path} 换成要打开的文件夹之后，由本文件拆成参数表直接启动。
 * 文件夹名字里有空格、引号、$ 都只是路径的一部分，拼进 shell 命令串才有的事这里没有。
 *
 * 启动放在后台任务里做，为的是等它退出：一是把子进程收掉，不留僵尸进程；二是它失败了
 * 能把输出拿回来，在提示条里说清楚原因。只等几秒——open 这类工具一两百毫秒就退出了，
 * 等这么久还没退出的只能是直接跑在前台的程序，那就当它成功了。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "monotonic.h"
#include "ops.h"

#include <CoreServices/CoreServices.h>

#include <errno.h>
#include <poll.h>
#include <dispatch/dispatch.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LAUNCH_WAIT_MS 3000.0    /* 命令这么久还没退出，就不再等它的结果 */

extern char **environ;           /* 传给子进程的环境（unistd.h 里要 _DARWIN_C_SOURCE 才声明）*/

/* 检测结果按位存在 unsigned 里，表里的项数不能超过它的位数 */
const afe_terminal_app afe_terminals[] = {
    {"终端（系统自带）", "com.apple.Terminal", "open -b com.apple.Terminal {path}"},
    {"iTerm2", "com.googlecode.iterm2", "open -b com.googlecode.iterm2 {path}"},
    {"iTermAI", "com.googlecode.iterm2.iTermAI", "open -b com.googlecode.iterm2.iTermAI {path}"},
    {"Warp", "dev.warp.Warp-Stable", "open -b dev.warp.Warp-Stable {path}"},
    {"Ghostty", "com.mitchellh.ghostty", "open -b com.mitchellh.ghostty {path}"},
    {"Hyper", "co.zeit.hyper", "open -b co.zeit.hyper {path}"},
    {"cmux", "com.cmuxterm.app", "open -b com.cmuxterm.app {path}"},
    {"Kaku", "fun.tw93.kaku", "open -b fun.tw93.kaku {path}"},
    {"kitty", "net.kovidgoyal.kitty",
     "open -n -b net.kovidgoyal.kitty --args --single-instance --instance-group 1 --directory {path}"},
    {"Alacritty", "io.alacritty", "open -n -b io.alacritty --args --working-directory {path}"},
    {"WezTerm", "com.github.wez.wezterm", "open -n -b com.github.wez.wezterm --args start --cwd {path}"},
    {"Tabby", "org.tabby", "open -n -b org.tabby --args --directory {path}"},
};
const int afe_terminal_count = (int)(sizeof afe_terminals / sizeof *afe_terminals);

int afe_terminal_preset_of(const char *command) {
    if (!command) return -1;
    for (int i = 0; i < afe_terminal_count; i++)
        if (!strcmp(afe_terminals[i].command, command)) return i;
    return -1;
}

const char *afe_terminal_command(const afe_app *a) {
    const char *cmd = afe_settings_get(a, "terminal");
    return *cmd ? cmd : afe_terminals[0].command;
}

/* ------------------------------------------------------------------ */
/* 检测：表里的终端装了哪些                                             */
/* ------------------------------------------------------------------ */

/* 按 bundle id 问 LaunchServices。只是查它的数据库，不会把应用启动起来 */
static bool bundle_installed(const char *bundle) {
    CFStringRef id = CFStringCreateWithCString(NULL, bundle, kCFStringEncodingUTF8);
    if (!id) return false;
    CFArrayRef urls = LSCopyApplicationURLsForBundleIdentifier(id, NULL);
    CFRelease(id);
    if (!urls) return false;
    bool found = CFArrayGetCount(urls) > 0;
    CFRelease(urls);
    return found;
}

typedef struct afe_term_scan { afe_app *a; unsigned found; } afe_term_scan;

static void scan_work(afe_job *j) {
    afe_term_scan *s = j->user;
    for (int i = 0; i < afe_terminal_count && i < 32; i++) {
        if (afe_job_cancelled(j)) break;
        if (bundle_installed(afe_terminals[i].bundle)) s->found |= 1u << i;
    }
}

static void scan_done(afe_job *j) {
    afe_term_scan *s = j->user;
    if (!afe_job_cancelled(j)) s->a->terminal.found = s->found;
    s->a->terminal.scanning = false;
    free(s);
}

void afe_terminal_scan(afe_app *a) {
    if (a->terminal.scanning) return;               /* 已经在查了，让它查完 */
    afe_term_scan *s = calloc(1, sizeof *s);
    if (!s) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    s->a = a;
    a->terminal.scanning = true;
    if (!afe_job_run(a, AFE_JOB_SCAN, scan_work, scan_done, s, "检测终端")) { a->terminal.scanning = false; free(s); }
}

/* ------------------------------------------------------------------ */
/* 拆命令                                                              */
/* ------------------------------------------------------------------ */

/* 把一行命令拆成参数表：按空白分开，单双引号括起来的算一段，反斜杠转义下一个字符。
 * 参数里的 {path} 换成 path；整个命令里没有 {path} 时，把 path 当最后一个参数
 * （这样写"open -b xxx"也行）。参数都落在 buf 里，以 '\0' 分隔，argv 末尾是 NULL。
 * 返回参数个数；命令是空的返回 0，引号没成对或者拆出来放不下返回 -1 */
static int split_command(const char *command, const char *path, char **argv, int max, char *buf, size_t cap) {
    int argc = 0;
    size_t used = 0, start = 0;                 /* start：当前参数在 buf 里的起点 */
    bool token = false, used_path = false;
    const char *p = command ? command : "";

    /* 往当前参数的末尾放一个字符；放不下就报错 */
    #define PUT(ch) do { if (used + 1 >= cap) return -1; buf[used++] = (ch); } while (0)
    /* {path}：不管在不在引号里都换掉 */
    #define IS_PATH(at) ((at)[0] == '{' && !strncmp((at), "{path}", 6))
    #define PUT_PATH() do { for (const char *q_ = path; *q_; q_++) PUT(*q_); used_path = true; } while (0)
    /* 一个参数读完了：收尾，记进 argv */
    #define END_TOKEN() do { \
        if (token) { PUT('\0'); if (argc >= max - 1) return -1; argv[argc++] = buf + start; token = false; } \
    } while (0)

    while (*p) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { END_TOKEN(); p++; continue; }
        if (!token) { token = true; start = used; }
        if (IS_PATH(p)) { p += 6; PUT_PATH(); continue; }
        char c = *p;
        if (c == '\'' || c == '"') {            /* 引号本身不算内容 */
            p++;
            while (*p && *p != c) {
                if (IS_PATH(p)) { p += 6; PUT_PATH(); continue; }
                if (c == '"' && *p == '\\' && p[1]) p++;    /* 双引号里 \ 转义下一个字符 */
                PUT(*p);
                p++;
            }
            if (*p != c) return -1;             /* 引号没成对 */
            p++;
            continue;
        }
        if (c == '\\' && p[1]) p++;             /* 反斜杠转义下一个字符 */
        PUT(*p);
        p++;
    }
    END_TOKEN();
    if (argc == 0) return 0;
    if (!used_path) {                           /* 命令里没写 {path}：路径放在最后 */
        start = used;
        PUT_PATH();
        PUT('\0');
        if (argc >= max - 1) return -1;
        argv[argc++] = buf + start;
    }
    argv[argc] = NULL;
    #undef PUT
    #undef IS_PATH
    #undef PUT_PATH
    #undef END_TOKEN
    return argc;
}

bool afe_command_check(const char *command, char *err, size_t errcap) {
    char buf[2048], *argv[64];
    int n = split_command(command, "/x", argv, 64, buf, sizeof buf);
    if (n > 0) return true;
    if (errcap) snprintf(err, errcap, "%s", n == 0 ? "命令是空的" : "引号没有成对，或者命令太长");
    return false;
}

/* ------------------------------------------------------------------ */
/* 启动                                                                */
/* ------------------------------------------------------------------ */

typedef struct afe_launch {
    afe_app *a;
    char command[AFE_SET_VALUE_MAX];
    char path[AFE_PATH_MAX];
    const char *what;              /* 在做什么，失败时提示用 */
    const char *hint;              /* 失败时附带的下一句（静态字符串）*/
    bool success_msg;
    /* 以下是工作线程写的 */
    char prog[64];                 /* 程序名 */
    int status;                    /* 退出码；-1 被信号结束，-2 命令本身有问题，-3 没启动起来，-4 表里的那个应用不在了 */
    int spawn_err;                 /* posix_spawnp 的错误码，0 表示启动起来了 */
    int missing;                   /* status 为 -4 时：afe_terminals 里的序号 */
    char output[512];              /* 它写到输出上的头一段 */
    bool terminal;
    char *args[63];                /* afe_launch_argv 给的参数表：最多 62 个参数 + 末尾的 NULL（每个都是拷贝，launch_done 里放掉）；args[0] 为 NULL 时走上面的 command */
} afe_launch;

/* 长驻程序改由系统事件收尾，避免 waitpid 长期占用有限的工作线程。 */
static void reap_later(pid_t pid, int fd) {
    dispatch_queue_t queue = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
    dispatch_source_t child = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, pid, DISPATCH_PROC_EXIT, queue);
    dispatch_source_set_event_handler(child, ^{
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        dispatch_source_cancel(child);
        dispatch_release(child);
    });
    dispatch_resume(child);
    if (fd < 0) return;
    dispatch_source_t pipe_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, fd, 0, queue);
    dispatch_source_set_event_handler(pipe_source, ^{
        char buf[4096];
        ssize_t n = read(fd, buf, sizeof buf);
        if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
            dispatch_source_cancel(pipe_source);
            dispatch_release(pipe_source);
        }
    });
    dispatch_source_set_cancel_handler(pipe_source, ^{ close(fd); });
    dispatch_resume(pipe_source);
}

/* 把 l->args 拷进 argv 并补 NULL 结尾；最多 max - 1 个，绝不超过参数表本身能放下的个数。
 * launch_work 和自测记录共用这一份，自测才能回归参数表容量和 NULL 结尾 */
static int launch_args_into(const afe_launch *l, char **argv, int max) {
    int n = 0;
    while (n < max - 1 && n < (int)(sizeof l->args / sizeof *l->args) - 1 && l->args[n]) {
        argv[n] = l->args[n];
        n++;
    }
    argv[n] = NULL;
    return n;
}

static void launch_work(afe_job *j) {
    afe_launch *l = j->user;
    char buf[16384];
    char *argv[64];
    int argc;
    if (l->args[0]) {
        argc = launch_args_into(l, argv, 64);
    } else {
        char parent[AFE_PATH_MAX];
        const char *path = l->path;
        if (l->terminal && !afe_op_is_dir(path) && afe_path_parent(path, parent, sizeof parent)) path = parent;
        argc = split_command(l->command, path, argv, 64, buf, sizeof buf);
    }
    if (argc <= 0) { l->status = -2; return; }
    argv[argc] = NULL;
    snprintf(l->prog, sizeof l->prog, "%s", argv[0]);

    /* 是表里某个终端的默认命令：先看那个应用还在不在。不在就不用去启动了，
     * 提示也能说得明白（不然只能把 open 的那串技术报错原样转给用户）*/
    l->missing = afe_terminal_preset_of(l->command);
    if (l->missing >= 0 && !bundle_installed(afe_terminals[l->missing].bundle)) { l->status = -4; return; }

    /* 它的输出接到一根管道上，等它退出的时候读进来：失败了拿去给用户看。
     * 标准输出也接上，不然程序打印的东西会跑到本程序的输出里去 */
    int fds[2];
    bool piped = pipe(fds) == 0;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    if (piped) {
        posix_spawn_file_actions_adddup2(&fa, fds[1], STDOUT_FILENO);
        posix_spawn_file_actions_adddup2(&fa, fds[1], STDERR_FILENO);
        posix_spawn_file_actions_addclose(&fa, fds[0]);
    }
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (piped) close(fds[1]);
    if (rc != 0) {
        l->status = -3;
        l->spawn_err = rc;
        if (piped) close(fds[0]);
        return;
    }

    /* 等它退出。管道要一直读到完为止：读到一半不读了，写得多的程序会卡在写上 */
    size_t n = 0;
    bool eof = false;
    double deadline = afe_now_ms() + LAUNCH_WAIT_MS;
    for (;;) {
        if (piped && !eof) {
            struct pollfd pf = { fds[0], POLLIN, 0 };
            if (poll(&pf, 1, 20) > 0) {
                char scratch[4096];             /* output 装满以后读到这儿丢掉 */
                char *dst = n < sizeof l->output - 1 ? l->output + n : scratch;
                size_t room = dst == scratch ? sizeof scratch : sizeof l->output - 1 - n;
                ssize_t r = read(fds[0], dst, room);
                if (r <= 0) eof = true;
                else if (dst != scratch) n += (size_t)r;
            }
        } else {
            usleep(20 * 1000);
        }
        if (afe_now_ms() > deadline) {
            afe_job_unwatch(j);
            reap_later(pid, piped ? fds[0] : -1);
            return;
        }
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            l->status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            break;
        }
        if (r < 0 && errno != EINTR) { l->status = -1; break; }
    }
    if (piped) close(fds[0]);
    l->output[n] = 0;
}

/* 输出只留头一行，按整个字符截断（不截在 UTF-8 字符中间），太长了结尾加省略号 */
static void first_line(char *out, size_t cap, const char *s) {
    size_t n = 0;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;   /* 开头的空行不要 */
    bool cut = false;
    while (*s && *s != '\n' && *s != '\r') {
        unsigned char c0 = (unsigned char)*s;
        size_t len = c0 < 0x80 ? 1 : (c0 & 0xE0) == 0xC0 ? 2 : (c0 & 0xF0) == 0xE0 ? 3
                   : (c0 & 0xF8) == 0xF0 ? 4 : 1;                      /* 不合法的字节当一个算 */
        size_t avail = strnlen(s, len);
        if (avail < len) len = avail;
        if (n + len + 3 >= cap) { cut = true; break; }                 /* 留出放省略号的位置 */
        for (size_t k = 0; k < len; k++) out[n++] = s[k];
        s += len;
    }
    while (n && (out[n - 1] == ' ' || out[n - 1] == '\t')) n--;        /* 行尾的空白 */
    if (cut && n + 3 < cap) { out[n++] = (char)0xE2; out[n++] = (char)0x80; out[n++] = (char)0xA6; }
    out[n] = 0;
}

static void launch_free(afe_launch *l) {
    for (int i = 0; i < (int)(sizeof l->args / sizeof *l->args); i++) free(l->args[i]);
    free(l);
}

static void launch_done(afe_job *j) {
    afe_launch *l = j->user;
    afe_app *a = l->a;
    if (!j->unwatched) {                        /* 等过头的任务不报结果（见 launch_work）*/
        if (l->status == 0) {
            if (l->success_msg) afe_note(a, "命令执行成功", CUI_TONE_SUCCESS);
        } else {
            /* 提示条一共放得下 255 字节：这里的原因最多 160 字节，加上前缀和后面那句也不会被截在半个字中间 */
            char why[192], msg[400];
            if (l->status == -2)
                snprintf(why, sizeof why, "命令是空的，或者引号没有成对");
            else if (l->status == -4)
                snprintf(why, sizeof why, "找不到「%s」，它可能已经被移走或删掉了", afe_terminals[l->missing].label);
            else if (l->status == -3)
                snprintf(why, sizeof why, "运行不了「%s」：%s", l->prog, strerror(l->spawn_err));
            else if (l->output[0])
                first_line(why, 160, l->output);  /* 程序自己怎么说 */
            else
                snprintf(why, sizeof why, "「%s」没有正常结束（代码 %d）", l->prog, l->status);
            /* 程序跑起来了却没成功，或者应用已经不在了：给一句下一步 */
            const char *hint = (l->status > 0 || l->status == -4) && l->hint ? l->hint : "";
            snprintf(msg, sizeof msg, "%s失败：%s%s", l->what, why, hint);
            afe_note(a, msg, CUI_TONE_DANGER);
        }
    }
    launch_free(l);
}

static void launch_submit(afe_app *a, afe_launch *l) {
    if (!afe_job_run(a, AFE_JOB_LAUNCH, launch_work, launch_done, l, l->what)) {
        afe_note(a, "无法启动后台命令", CUI_TONE_DANGER);
        launch_free(l);
    }
}

static void launch_command(afe_app *a, const char *command, const char *path, bool terminal,
                        const char *what, const char *hint, bool success_msg) {
    if (!command || !path || !afe_command_check(command, NULL, 0)) {
        afe_note(a, "命令是空的，或者引号没有成对", CUI_TONE_DANGER);
        return;
    }
    if (strlen(command) >= sizeof((afe_launch *)0)->command || strlen(path) >= sizeof((afe_launch *)0)->path) {
        afe_note(a, "命令或路径太长了", CUI_TONE_DANGER);   /* 不悄悄截断：截出来的可能是别的命令 */
        return;
    }
    afe_launch *l = calloc(1, sizeof *l);
    if (!l) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    l->a = a;
    l->terminal = terminal;
    snprintf(l->command, sizeof l->command, "%s", command);
    snprintf(l->path, sizeof l->path, "%s", path);
    l->what = what ? what : "启动程序";
    l->hint = hint;
    l->success_msg = success_msg;
    launch_submit(a, l);
}

void afe_launch_command(afe_app *a, const char *command, const char *path,
                        const char *what, const char *hint, bool success_msg) {
    launch_command(a, command, path, false, what, hint, success_msg);
}

void afe_launch_argv(afe_app *a, const char *const *argv, int argc, const char *what,
                     const char *hint, bool success_msg) {
    if (!argv || argc < 1 || argc > 62 || !argv[0]) {
        afe_note(a, "命令是空的，或者引号没有成对", CUI_TONE_DANGER);
        return;
    }
    afe_launch *l = calloc(1, sizeof *l);
    if (!l) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    for (int i = 0; i < argc; i++) {
        l->args[i] = strdup(argv[i] ? argv[i] : "");
        if (!l->args[i]) { fprintf(stderr, "afe: out of memory\n"); abort(); }
    }
    l->a = a;
    l->what = what ? what : "启动程序";
    l->hint = hint;
    l->success_msg = success_msg;
    /* 自测只记下参数，不真的去启动（开访达、开应用都会在用户屏幕上弹出窗口）。启动和等待那一套
     * 同 afe_launch_command，那边有专门的自测 */
    if (a->test.enabled) {
        /* 走 launch_work 同一个拷贝/NULL 结尾函数，再走 launch_free 释放：参数表容量回归在这里能测到 */
        char *parsed[64];
        int n_arg = launch_args_into(l, parsed, 64);
        char text[sizeof a->test.args[0]];
        size_t used = 0;
        text[0] = 0;
        for (int i = 0; i < n_arg; i++) {            /* 参数之间用 | 隔开；放不下的就不要了 */
            int n = snprintf(text + used, sizeof text - used, "%s%s", i ? "|" : "", parsed[i]);
            if (n < 0 || (size_t)n >= sizeof text - used) break;
            used += (size_t)n;
        }
        a->test.argv = n_arg;
        a->test.launches++;
        if (a->test.launches == 1) memcpy(a->test.args[0], text, sizeof text);
        memcpy(a->test.args[1], text, sizeof text);
        launch_free(l);
        return;
    }
    launch_submit(a, l);
}

void afe_open_releases(afe_app *a) {
    const char *argv[] = { "/usr/bin/open", "https://github.com/weibaohui/ai-file-explorer/releases", NULL };
    afe_launch_argv(a, argv, 2, "打开扩展下载页", NULL, false);
}

void afe_terminal_open(afe_app *a, const char *path) {
    if (!path) return;
    launch_command(a, afe_terminal_command(a), path, true, "打开终端",
                       "。这个终端打不开的话，按 " K_CMD ", 打开设置换一个", false);
}
