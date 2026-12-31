/*
 * journal_view.c —— AI 操作记录的只读历史（~/.FileExplorer/ai-tasks 下的 JSON）
 *
 * 这里只读文件、只解析 JSON，不动任何磁盘上的项目，也不发请求。列表只留摘要（状态、
 * 各项计数），先解析候选记录，再按记录里的 time（相同再看文件 mtime、文件名）取最新 50 份；
 * 记录损坏或没有可用的 time 时退回文件 mtime。
 * 点开某一份才读它的 ops 明细。JSON 坏了或者格式不对的记录照样列出来，
 * 标成「损坏」，但不允许恢复。
 *
 * 恢复的处理在 recover.c；这里只判断一份记录能不能保守恢复，并把原因说清楚。
 */
#include "internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yyjson.h>

#define JHIST_FILE_MAX (16u << 20)      /* 一份操作记录最大 16 MB，再大当损坏 */

static int action_from_name(const char *s) {
    if (!s) return -1;
    if (!strcmp(s, "rename")) return AFE_AI_A_RENAME;
    if (!strcmp(s, "mkdir")) return AFE_AI_A_MKDIR;
    if (!strcmp(s, "move")) return AFE_AI_A_MOVE;
    if (!strcmp(s, "trash")) return AFE_AI_A_TRASH;
    return -1;
}

static int status_from_name(const char *s) {
    if (!s) return -1;
    if (!strcmp(s, "pending")) return AFE_AI_S_PENDING;
    if (!strcmp(s, "done")) return AFE_AI_S_DONE;
    if (!strcmp(s, "failed")) return AFE_AI_S_FAILED;
    if (!strcmp(s, "skipped")) return AFE_AI_S_SKIPPED;
    if (!strcmp(s, "undone")) return AFE_AI_S_UNDONE;
    if (!strcmp(s, "undo_failed")) return AFE_AI_S_UNDO_FAILED;
    return -1;
}

const char *afe_ai_jhist_state_label(const char *state) {
    if (!state) return "?";
    if (!strcmp(state, "done")) return "完成";
    if (!strcmp(state, "partial")) return "部分完成";
    if (!strcmp(state, "executing")) return "未完成";
    if (!strcmp(state, "undoing")) return "撤销中";
    if (!strcmp(state, "undone")) return "已撤销";
    if (!strcmp(state, "corrupt")) return "记录损坏";
    return state;
}

static bool jint(const yyjson_val *v) {
    return v && yyjson_is_int(v);
}

static bool str_has_nul(const yyjson_val *v) {
    return yyjson_is_str(v) && yyjson_get_len(v) != strlen(yyjson_get_str(v));
}

static void copy_str(char *dst, size_t cap, const char *src) {
    if (cap) snprintf(dst, cap, "%s", src ? src : "");
}

static bool parse_fp(const yyjson_val *obj, afe_ai_fp *fp) {
    if (!obj) return false;
    if (!yyjson_is_obj(obj)) return false;
    yyjson_val *dv = yyjson_obj_get(obj, "dev"), *iv = yyjson_obj_get(obj, "ino");
    if (!jint(dv) || !jint(iv)) return false;
    memset(fp, 0, sizeof *fp);
    fp->dev = (dev_t)yyjson_get_sint(dv);
    fp->ino = (ino_t)yyjson_get_uint(iv);
    yyjson_val *v;
    if ((v = yyjson_obj_get(obj, "size")) && jint(v)) fp->size = (off_t)yyjson_get_sint(v);
    if ((v = yyjson_obj_get(obj, "mtime_s")) && jint(v)) fp->mtime_s = yyjson_get_sint(v);
    if ((v = yyjson_obj_get(obj, "mtime_ns")) && jint(v)) fp->mtime_ns = yyjson_get_sint(v);
    return true;
}

/* 只读普通文件，大小有上限，不跟随替身，也不会在 FIFO 上阻塞。返回的缓冲由调用方 free。 */
static char *read_journal(const char *path, size_t *len_out, char *why, size_t whycap) {
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { snprintf(why, whycap, "读不到：%s", strerror(errno)); return NULL; }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = errno;
        close(fd);
        snprintf(why, whycap, "读不到：%s", strerror(e));
        return NULL;
    }
    if (!S_ISREG(st.st_mode)) {
        close(fd);
        snprintf(why, whycap, "不是普通文件");
        return NULL;
    }
    if (st.st_size < 0 || st.st_size > (off_t)JHIST_FILE_MAX) {
        close(fd);
        snprintf(why, whycap, "记录太大");
        return NULL;
    }
    size_t size = (size_t)st.st_size;
    char *buf = malloc(size + 1);
    if (!buf) {
        close(fd);
        snprintf(why, whycap, "内存不够");
        return NULL;
    }
    size_t off = 0;
    while (off < size) {
        ssize_t n = read(fd, buf + off, size - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            free(buf);
            snprintf(why, whycap, "读不到：%s", strerror(e));
            return NULL;
        }
        if (n == 0) break;
        off += (size_t)n;
    }
    char extra;
    ssize_t more;
    do { more = read(fd, &extra, 1); } while (more < 0 && errno == EINTR);
    int read_err = more < 0 ? errno : 0;
    close(fd);
    if (more > 0) {
        free(buf);
        snprintf(why, whycap, "记录在读取时变大了");
        return NULL;
    }
    if (read_err) {
        free(buf);
        snprintf(why, whycap, "读不到：%s", strerror(read_err));
        return NULL;
    }
    buf[off] = 0;
    if (len_out) *len_out = off;
    return buf;
}

/* 读一份记录。返回 true 表示格式没问题；ops_out 不为 NULL 时同时把逐项明细填出来。
 * 无论成败都把摘要写进 sum；损坏时 sum->corrupt = true、state = "corrupt"、error 说明原因。 */
static bool parse_file(const char *path, afe_ai_jsum *sum, afe_ai_joprec **ops_out, int *op_n_out) {
    if (ops_out) *ops_out = NULL;
    if (op_n_out) *op_n_out = 0;
    sum->corrupt = false;
    sum->error[0] = 0;
    sum->op_n = sum->done = sum->failed = sum->skipped = sum->undone = sum->undo_failed = sum->pending = 0;
    sum->recoverable = false;
#define CORRUPT(...) do { sum->corrupt = true; copy_str(sum->state, sizeof sum->state, "corrupt"); \
                          snprintf(sum->error, sizeof sum->error, __VA_ARGS__); } while (0)
    afe_ai_joprec *arr = NULL;
    yyjson_doc *doc = NULL;
    size_t dlen = 0;
    char why[160] = "";
    char *data = read_journal(path, &dlen, why, sizeof why);
    if (!data) { CORRUPT("%s", why); return false; }
    yyjson_read_err jerr;
    doc = yyjson_read_opts(data, dlen, 0, NULL, &jerr);
    if (!doc) {
        CORRUPT("JSON 损坏：%.120s", jerr.msg ? jerr.msg : "读不出来");
        free(data);
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) { CORRUPT("JSON 顶层不是对象"); goto fail; }
    yyjson_val *v = yyjson_obj_get(root, "v");
    if (v && (!jint(v) || yyjson_get_sint(v) != 1)) {
        CORRUPT("记录版本不认识"); goto fail;
    }
    yyjson_val *rv = yyjson_obj_get(root, "root");
    if (!yyjson_is_str(rv) || !*yyjson_get_str(rv)) {
        CORRUPT("缺少根文件夹"); goto fail;
    }
    if (str_has_nul(rv)) { CORRUPT("根文件夹含空字符"); goto fail; }
    copy_str(sum->root, sizeof sum->root, yyjson_get_str(rv));
    yyjson_val *sv = yyjson_obj_get(root, "state");
    if (!yyjson_is_str(sv) || !*yyjson_get_str(sv)) {
        CORRUPT("缺少任务状态"); goto fail;
    }
    if (str_has_nul(sv)) { CORRUPT("任务状态含空字符"); goto fail; }
    copy_str(sum->state, sizeof sum->state, yyjson_get_str(sv));
    yyjson_val *idv = yyjson_obj_get(root, "id");
    if (idv) {
        if (!yyjson_is_str(idv)) { CORRUPT("id 不是字符串"); goto fail; }
        if (str_has_nul(idv)) { CORRUPT("id 含空字符"); goto fail; }
        copy_str(sum->id, sizeof sum->id, yyjson_get_str(idv));
    }
    yyjson_val *tv = yyjson_obj_get(root, "time");
    if (jint(tv)) sum->time = yyjson_get_sint(tv);
    yyjson_val *ops = yyjson_obj_get(root, "ops");
    if (!yyjson_is_arr(ops)) { CORRUPT("缺少操作列表"); goto fail; }
    size_t n = yyjson_arr_size(ops);
    if (n > 4096) { CORRUPT("操作项太多"); goto fail; }
    if (ops_out && n) {
        arr = calloc(n, sizeof *arr);
        if (!arr) { CORRUPT("内存不够"); goto fail; }
    }
    bool any_rec = false;
    size_t idx, max;
    yyjson_val *o;
    yyjson_arr_foreach(ops, idx, max, o) {
        int k = (int)idx;
        if (!yyjson_is_obj(o)) { CORRUPT("第 %d 项不是对象", k + 1); goto fail; }
        yyjson_val *av = yyjson_obj_get(o, "action"), *fv = yyjson_obj_get(o, "from");
        yyjson_val *tv2 = yyjson_obj_get(o, "to"), *stv = yyjson_obj_get(o, "status");
        if (!yyjson_is_str(av) || !yyjson_is_str(fv) || !yyjson_is_str(tv2) || !yyjson_is_str(stv)) {
            CORRUPT("第 %d 项缺少字段", k + 1); goto fail;
        }
        if (str_has_nul(av) || str_has_nul(fv) || str_has_nul(tv2) || str_has_nul(stv)) {
            CORRUPT("第 %d 项字段含空字符", k + 1); goto fail;
        }
        const char *act = yyjson_get_str(av), *from = yyjson_get_str(fv);
        const char *to = yyjson_get_str(tv2), *status = yyjson_get_str(stv);
        int ai = action_from_name(act), si = status_from_name(status);
        if (ai < 0) { CORRUPT("第 %d 项动作不认识：%.24s", k + 1, act); goto fail; }
        if (si < 0) { CORRUPT("第 %d 项状态不认识：%.24s", k + 1, status); goto fail; }
        if (ai == AFE_AI_A_TRASH) {
            if (!*from) { CORRUPT("第 %d 项缺少原路径", k + 1); goto fail; }
        } else if (ai == AFE_AI_A_MKDIR) {
            if (!*to) { CORRUPT("第 %d 项缺少目标文件夹", k + 1); goto fail; }
        } else if (!*from || !*to) {
            CORRUPT("第 %d 项缺少路径", k + 1); goto fail;
        }
        yyjson_val *ev = yyjson_obj_get(o, "error");
        if (ev && !yyjson_is_str(ev)) { CORRUPT("第 %d 项 error 不是字符串", k + 1); goto fail; }
        if (ev && str_has_nul(ev)) { CORRUPT("第 %d 项 error 含空字符", k + 1); goto fail; }
        yyjson_val *rs = yyjson_obj_get(o, "reason");
        if (rs && !yyjson_is_str(rs)) { CORRUPT("第 %d 项 reason 不是字符串", k + 1); goto fail; }
        if (rs && str_has_nul(rs)) { CORRUPT("第 %d 项 reason 含空字符", k + 1); goto fail; }
        yyjson_val *fpv = yyjson_obj_get(o, "fp");
        afe_ai_fp fp; bool have_fp = false;
        if (fpv) {
            if (!parse_fp(fpv, &fp)) { CORRUPT("第 %d 项指纹不合法", k + 1); goto fail; }
            have_fp = true;
        }
        yyjson_val *mkv = yyjson_obj_get(o, "mk");
        bool have_mk = false; dev_t mk_dev = 0; ino_t mk_ino = 0;
        if (mkv) {
            if (!yyjson_is_obj(mkv) || !jint(yyjson_obj_get(mkv, "dev")) || !jint(yyjson_obj_get(mkv, "ino"))) {
                CORRUPT("第 %d 项目录身份不合法", k + 1); goto fail;
            }
            have_mk = true;
            mk_dev = (dev_t)yyjson_get_sint(yyjson_obj_get(mkv, "dev"));
            mk_ino = (ino_t)yyjson_get_uint(yyjson_obj_get(mkv, "ino"));
        }
        if (arr) {
            afe_ai_joprec *r = &arr[k];
            r->action = ai;
            copy_str(r->from, sizeof r->from, from);
            copy_str(r->to, sizeof r->to, to);
            copy_str(r->reason, sizeof r->reason, rs ? yyjson_get_str(rs) : "");
            r->status = si;
            copy_str(r->error, sizeof r->error, ev ? yyjson_get_str(ev) : "");
            r->fp = fp;
            r->have_fp = have_fp;
            r->have_mk = have_mk;
            r->mk_dev = mk_dev;
            r->mk_ino = mk_ino;
        }
        switch (si) {
        case AFE_AI_S_DONE:
            sum->done++;
            if (ai == AFE_AI_A_RENAME || ai == AFE_AI_A_MOVE || (ai == AFE_AI_A_MKDIR && have_mk)) any_rec = true;
            break;
        case AFE_AI_S_FAILED: sum->failed++; break;
        case AFE_AI_S_SKIPPED: sum->skipped++; break;
        case AFE_AI_S_UNDONE: sum->undone++; break;
        case AFE_AI_S_UNDO_FAILED: sum->undo_failed++; break;
        default: sum->pending++; break;
        }
    }
    sum->op_n = (int)n;
    sum->recoverable = any_rec && (!strcmp(sum->state, "done") || !strcmp(sum->state, "partial"));
    yyjson_doc_free(doc);
    free(data);
    if (ops_out) *ops_out = arr;
    if (op_n_out) *op_n_out = 0;
    if (ops_out) *op_n_out = (int)n;
    return true;
fail:
    free(arr);
    yyjson_doc_free(doc);
    free(data);
    return false;
#undef CORRUPT
}

static int by_time_desc(const void *pa, const void *pb) {
    const afe_ai_jsum *a = pa, *b = pb;
    if (a->time != b->time) return a->time < b->time ? 1 : -1;
    if (a->mtime != b->mtime) return a->mtime < b->mtime ? 1 : -1;
    int c = strcmp(a->name, b->name);
    return c > 0 ? -1 : c < 0 ? 1 : 0;
}

static void free_list(afe_ai *ai) {
    free(ai->jlist);
    ai->jlist = NULL;
    ai->jlist_n = 0;
    ai->jlist_parsed = 0;
}

typedef struct jhist_cand {
    char file[AFE_PATH_MAX];
    char name[64];
    long mtime;
} jhist_cand;

void afe_ai_jhist_list_reload(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return;
    free_list(ai);
    char dir[AFE_PATH_MAX];
    if (!afe_ai_journal_dir(dir, sizeof dir)) { ai->jlist_loaded = true; ai->jlist_dirty = false; return; }
    DIR *d = opendir(dir);
    if (!d) { ai->jlist_loaded = true; ai->jlist_dirty = false; return; }
    jhist_cand *cand = NULL;
    int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l <= 5 || l >= 64 || strcmp(e->d_name + l - 5, ".json")) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 16;
            if (nc > 512) break;
            jhist_cand *nt = realloc(cand, (size_t)nc * sizeof *nt);
            if (!nt) break;
            cand = nt;
            cap = nc;
        }
        jhist_cand *c = &cand[n];
        snprintf(c->file, sizeof c->file, "%s/%s", dir, e->d_name);
        snprintf(c->name, sizeof c->name, "%s", e->d_name);
        c->mtime = 0;
        struct stat st;
        if (lstat(c->file, &st) == 0) c->mtime = (long)st.st_mtime;
        n++;
    }
    closedir(d);
    /* 列表最终按记录里的 time 倒序排（time 相同再看文件 mtime、最后按文件名）。预筛和最终
     * 排序必须用同一把尺子：先把候选都解析出来再排序截断，不能先按文件 mtime 丢掉一批——
     * 时钟调整、拷贝或恢复过的记录，mtime 和内容里的 time 可能对不上。损坏或缺少 time 的
     * 记录退回文件 mtime 参与排序，别因为 time 是 0 被挤出 50 份之外；格式不对的记录里即使
     * 读到了正数 time 也不算数，统一按 mtime 排。 */
    afe_ai_jsum *list = n ? calloc((size_t)n, sizeof *list) : NULL;
    int parsed = 0;
    for (int i = 0; i < n && list; i++) {
        afe_ai_jsum *s = &list[i];
        snprintf(s->file, sizeof s->file, "%s", cand[i].file);
        snprintf(s->name, sizeof s->name, "%s", cand[i].name);
        size_t l = strlen(cand[i].name);
        size_t idlen = l > 5 ? l - 5 : 0;
        if (idlen >= sizeof s->id) idlen = sizeof s->id - 1;
        memcpy(s->id, cand[i].name, idlen);
        s->id[idlen] = 0;
        s->mtime = cand[i].mtime;
        s->time = cand[i].mtime;
        bool ok = parse_file(s->file, s, NULL, NULL);
        if (!ok || s->time <= 0) s->time = s->mtime;
        parsed++;
    }
    free(cand);
    if (list && parsed > 1) qsort(list, (size_t)parsed, sizeof *list, by_time_desc);
    int keep = parsed > AFE_AI_JHIST_MAX ? AFE_AI_JHIST_MAX : parsed;
    if (list && keep > 0 && keep < parsed) {
        afe_ai_jsum *trimmed = realloc(list, (size_t)keep * sizeof *list);
        if (trimmed) list = trimmed;
    }
    ai->jlist = list;
    ai->jlist_n = keep;
    ai->jlist_parsed = parsed;
    ai->jlist_loaded = true;
    ai->jlist_dirty = false;
}

void afe_ai_jhist_list_ensure(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return;
    if (!ai->jlist_loaded || ai->jlist_dirty) afe_ai_jhist_list_reload(a);
}

bool afe_ai_jhist_open(afe_app *a, int index) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return false;
    afe_ai_jhist_list_ensure(a);
    if (index < 0 || index >= ai->jlist_n) return false;
    free(ai->jview.ops);
    memset(&ai->jview, 0, sizeof ai->jview);
    ai->jview.open = true;
    ai->jview.loaded = true;
    ai->jview.index = index;
    ai->jview.sum = ai->jlist[index];
    (void)parse_file(ai->jview.sum.file, &ai->jview.sum, &ai->jview.ops, &ai->jview.op_n);
    return true;
}

void afe_ai_jhist_close(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return;
    free(ai->jview.ops);
    memset(&ai->jview, 0, sizeof ai->jview);
    ai->jlist_dirty = true;
}

void afe_ai_jhist_release(afe_app *a) {
    afe_ai *ai = a ? a->ai : NULL;
    if (!ai) return;
    afe_job_detach(&ai->jhist_job);
    free(ai->jview.ops);
    memset(&ai->jview, 0, sizeof ai->jview);
    free_list(ai);
    ai->jlist_loaded = false;
    ai->jlist_dirty = true;
}

bool afe_ai_jhist_can_recover(const afe_ai_jview *v, char *why, size_t whycap) {
    if (why && whycap) why[0] = 0;
#define NO_REC(...) do { if (why && whycap) snprintf(why, whycap, __VA_ARGS__); return false; } while (0)
    if (!v || !v->open) NO_REC("没有打开记录");
    if (v->sum.corrupt) NO_REC("记录损坏，不能恢复");
    const char *st = v->sum.state;
    if (strcmp(st, "done") && strcmp(st, "partial")) {
        if (!strcmp(st, "executing")) NO_REC("上次没有正常结束（executing），不能恢复");
        if (!strcmp(st, "undoing")) NO_REC("上次撤销没有结束（undoing），不能恢复");
        if (!strcmp(st, "undone")) NO_REC("已经撤销过了");
        NO_REC("状态「%.24s」不能恢复", st);
    }
    bool any = false, trash = false, old_mkdir = false;
    for (int i = 0; i < v->op_n; i++) {
        const afe_ai_joprec *op = &v->ops[i];
        if (op->status != AFE_AI_S_DONE) continue;
        if (op->action == AFE_AI_A_RENAME || op->action == AFE_AI_A_MOVE) any = true;
        else if (op->action == AFE_AI_A_MKDIR) {
            if (op->have_mk) any = true;
            else old_mkdir = true;
        }
        else if (op->action == AFE_AI_A_TRASH) trash = true;
    }
    if (!any) {
        if (old_mkdir) NO_REC("旧版 mkdir 记录没有目录身份，不能确认是建出来的那个文件夹");
        NO_REC("%s", trash ? "没有可自动恢复的操作（重复文件清理不支持自动恢复）" : "没有可以恢复的操作");
    }
    return true;
#undef NO_REC
}
