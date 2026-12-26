/*
 * ai_journal.c —— 操作记录：改盘上的东西以前先落一笔
 *
 * 一次任务一份 JSON，放在 ~/.FileExplorer/ai-tasks/<任务编号>.json：每一项原来的名字、
 * 新的名字、模型的理由、文件的身份（设备号、inode、大小、修改时间）和做到了哪一步。
 * 动手以前先写一份全是「待办」的，之后每改一项再写一次，撤销也一样。这样改到一半断电、
 * 被强制退出，都能对着记录知道改到了哪一步、把改过的改回去（只读历史见 journal_view.c，
 * 保守恢复见 recover.c）。
 *
 * 写不下来就不动任何文件。写法是先写临时文件、fsync、再改名顶替，不会留下半份。
 * 文件里只有名字，没有密钥、没有正文。最多留 50 份，多的从最旧的删起。
 */
#include "../ai_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

bool afe_ai_journal_dir(char *out, size_t cap) {
    const char *e = getenv("AFE_AI_TASKS_DIR");         /* 自测把它指到沙盒里 */
    if (e && *e) { snprintf(out, cap, "%s", e); return true; }
    afe_user_data_dir(out, cap);
    size_t n = strlen(out);
    if (n && n + 9 < cap) { strcpy(out + n, "/ai-tasks"); return true; }
    return false;
}

const char *afe_ai_status_name(int s) {
    switch (s) {
    case AFE_AI_S_PENDING: return "pending";
    case AFE_AI_S_DONE: return "done";
    case AFE_AI_S_FAILED: return "failed";
    case AFE_AI_S_SKIPPED: return "skipped";
    case AFE_AI_S_UNDONE: return "undone";
    case AFE_AI_S_UNDO_FAILED: return "undo_failed";
    default: return "?";
    }
}

static int by_saved_time(const void *a, const void *b) {
    const struct { long t; char name[64]; } *ia = a, *ib = b;
    return ia->t != ib->t ? (ia->t < ib->t ? -1 : 1) : strcmp(ia->name, ib->name);
}

/* 记录太多时把最旧的删掉。按文件自己的修改时间排（「谁写得早删谁」），不按文件名排：
 * 名字里那段 unix 秒只在同一类前缀里递增，改名任务的 t- 和清理任务的 d- 各排各的，
 * 按名字排的话新写的 d- 会排在所有 t- 前面，一过上限就被删掉——刚写下的记录等于没有。
 * keep：这一次刚保存的那份，不许动 */
static void prune(const char *dir, const char *keep) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct { long t; char name[64]; } *names = calloc(1024, sizeof *names);
    int n = 0;
    struct dirent *e;
    if (names) {
        while ((e = readdir(d)) && n < 1024) {
            size_t l = strlen(e->d_name);
            if (l <= 5 || l >= 64 || strcmp(e->d_name + l - 5, ".json")) continue;
            if (keep && !strcmp(e->d_name, keep)) continue;   /* 本次刚写的这份不在裁剪之列 */
            char path[AFE_PATH_MAX];
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            struct stat st;
            names[n].t = stat(path, &st) == 0 ? (long)st.st_mtime : 0;
            snprintf(names[n].name, sizeof names[n].name, "%s", e->d_name);
            n++;
        }
    }
    closedir(d);
    if (!names || n <= AFE_AI_JOURNAL_MAX) { free(names); return; }
    qsort(names, (size_t)n, sizeof *names, by_saved_time);
    for (int i = 0; i < n - AFE_AI_JOURNAL_MAX; i++) {
        char path[AFE_PATH_MAX];
        snprintf(path, sizeof path, "%s/%s", dir, names[i].name);
        (void)unlink(path);
    }
    free(names);
}

static int write_all(int fd, const char *s, size_t n) {
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

#define SAY(...) do { if (err && errcap) snprintf(err, errcap, __VA_ARGS__); } while (0)

_Atomic int afe_ai_journal_save_calls = 0;

bool afe_ai_journal_save(const char *id, const char *root, const char *state, const afe_ai_row *rows, int n,
                         char *file_out, size_t cap, char *err, size_t errcap) {
    afe_ai_journal_save_calls++;
    if (err && errcap) err[0] = 0;
    char dir[AFE_PATH_MAX];
    if (!afe_ai_journal_dir(dir, sizeof dir)) { SAY("找不到个人文件夹，操作记录没地方放"); return false; }
    if (mkdir(dir, 0700) != 0 && errno != EEXIST) { SAY("建不了放操作记录的文件夹（%s）", strerror(errno)); return false; }

    yyjson_mut_doc *md = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *jroot = yyjson_mut_obj(md), *ops = yyjson_mut_arr(md);
    yyjson_mut_doc_set_root(md, jroot);
    yyjson_mut_obj_add_int(md, jroot, "v", 1);            /* 记录格式的版本：以后加字段好认 */
    yyjson_mut_obj_add_str(md, jroot, "id", id);
    yyjson_mut_obj_add_str(md, jroot, "root", root);
    yyjson_mut_obj_add_str(md, jroot, "state", state);
    yyjson_mut_obj_add_int(md, jroot, "time", (int64_t)time(NULL));
    bool whole = true;                                   /* 每一行都得整个记上：少一行的记录等于那一项没有记录，
                                                          * 拿它去核对磁盘就是错的 */
    for (int i = 0; i < n && whole && md && jroot && ops; i++) {
        const afe_ai_row *r = &rows[i];
        yyjson_mut_val *o = yyjson_mut_obj(md);
        if (!o) { whole = false; break; }
        yyjson_mut_obj_add_str(md, o, "action", afe_ai_op_action_name(r->action));
        yyjson_mut_obj_add_str(md, o, "from", r->from);
        yyjson_mut_obj_add_str(md, o, "to", r->to);
        yyjson_mut_obj_add_str(md, o, "reason", r->reason ? r->reason : "");
        if (r->have_fp) {
            yyjson_mut_val *fp = yyjson_mut_obj(md);
            if (fp) {
                yyjson_mut_obj_add_int(md, fp, "dev", (int64_t)r->fp.dev);
                yyjson_mut_obj_add_uint(md, fp, "ino", (uint64_t)r->fp.ino);
                yyjson_mut_obj_add_int(md, fp, "size", (int64_t)r->fp.size);
                yyjson_mut_obj_add_int(md, fp, "mtime_s", r->fp.mtime_s);
                yyjson_mut_obj_add_int(md, fp, "mtime_ns", (int64_t)r->fp.mtime_ns);
                yyjson_mut_obj_add_val(md, o, "fp", fp);
            }
        }
        if (r->have_mk) {
            yyjson_mut_val *mk = yyjson_mut_obj(md);
            if (mk) {
                yyjson_mut_obj_add_int(md, mk, "dev", (int64_t)r->mk_dev);
                yyjson_mut_obj_add_uint(md, mk, "ino", (uint64_t)r->mk_ino);
                yyjson_mut_obj_add_val(md, o, "mk", mk);
            }
        }
        yyjson_mut_obj_add_str(md, o, "status", afe_ai_status_name(r->status));
        yyjson_mut_obj_add_str(md, o, "error", r->error ? r->error : "");
        if (!yyjson_mut_arr_append(ops, o)) whole = false;
    }
    if (md && jroot && ops && whole) yyjson_mut_obj_add_val(md, jroot, "ops", ops);
    char *json = md && whole ? yyjson_mut_write(md, YYJSON_WRITE_PRETTY, NULL) : NULL;
    yyjson_mut_doc_free(md);
    if (!json) { SAY("内存不够，写不出完整的操作记录"); return false; }

    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    snprintf(file, sizeof file, "%s/%s.json", dir, id);
    snprintf(tmp, sizeof tmp, "%s.tmp", file);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    if (ok) {
        ok = write_all(fd, json, strlen(json)) == 0 && fsync(fd) == 0;
        if (close(fd) != 0) ok = false;
    }
    if (ok && rename(tmp, file) != 0) ok = false;
    free(json);
    if (!ok) {
        int e = errno;
        (void)unlink(tmp);
        SAY("操作记录写不进 %s（%s）", dir, strerror(e));
        return false;
    }
    prune(dir, afe_path_last(file));
    if (file_out && cap) snprintf(file_out, cap, "%s", file);
    return true;
}
