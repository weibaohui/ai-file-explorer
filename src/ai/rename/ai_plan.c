/*
 * ai_plan.c —— 读模型的方案，逐条核对
 *
 * 模型回来的只有编号和名字。什么算一份合格的方案，在这里定：
 *
 *   读（afe_ai_plan_parse）：整段回答必须是一个 JSON 对象（前后多几句客套话、包在 ``` 里不要紧），
 *   只有 operations 一项有用。它是数组，
 *   每一项是 {action, file_id, target_name, reason}：前三个都得是字符串（reason 可以没有）；
 *   动作只认 rename；编号必须是这次清单里的；同一个编号不能出现两次。
 *   有一条不合格，整份方案都不要——不猜它的意思，也不挑着用：半份方案比没有方案更危险。
 *   它多写出来的字段不去读，不认识的值不消费。
 *
 *   核对（afe_ai_plan_validate）：名字合不合法、扩展名是不是原来的、会不会和别的项目撞名
 *   （清单里的、盘上已有的）、文件还是不是分析时的那一个。有问题的那一条标出来，不让勾选。
 *   就算哪一条漏了，真正改名的那一步（execute.c）还是不覆盖任何已有的项目。
 */
#include "../ai_internal.h"

#include <ctype.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yyjson.h>
#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#endif

#define KEY_MAX 2048              /* 比较名字用的键最长这么多字节 */

/* 整份方案不要了：err 里说原因。返回值直接当 afe_ai_plan_parse 的返回值 */
static int reject(char *err, size_t cap, const char *fmt, ...) {
    if (err && cap) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

/* s 是不是一段完整的 UTF-8 */
static bool utf8_ok(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        size_t k = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
        if (!k || i + k > n) return false;
        for (size_t j = 1; j < k; j++)
            if ((s[i + j] & 0xc0) != 0x80) return false;
        i += k;
    }
    return true;
}

bool afe_ai_name_ok(const char *s, char *why, size_t cap) {
    if (why && cap) why[0] = 0;
#define NO(...) do { if (why && cap) snprintf(why, cap, __VA_ARGS__); return false; } while (0)
    if (!s || !*s) NO("名字是空的");
    size_t n = strlen(s);
    if (n > 255) NO("名字太长（最多 255 字节）");
    if (!utf8_ok((const unsigned char *)s, n)) NO("名字里有认不出的字符");
    if (strchr(s, '/')) NO("名字里不能有 /");
    if (!strcmp(s, ".") || !strcmp(s, "..")) NO("这个名字不能用");
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] == 0x7f) NO("名字里不能有控制字符");
    if (s[0] == '.') NO("不能以点开头");
    if (s[n - 1] == '.' || s[n - 1] == ' ') NO("不能以点或者空格结尾");
    if (s[0] == ' ') NO("不能以空格开头");
#undef NO
    return true;
}

bool afe_ai_component_ok(const char *s) {
    if (!s || !*s) return false;
    if (!strcmp(s, ".") || !strcmp(s, "..") || strchr(s, '/')) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (*p < 0x20 || *p == 0x7f) return false;
    return true;
}

/* move 的 to 是「一层文件夹名/原名」：拆开并各自校验，不能带别的斜杠、不能是 . 或 .. */
bool afe_ai_split_move_to(const char *to, char *dir, size_t dircap, char *name, size_t namecap) {
    if (!to || !dir || !dircap || !name || !namecap) return false;
    const char *slash = strchr(to, '/');
    if (!slash || strchr(slash + 1, '/')) return false;
    size_t dl = (size_t)(slash - to), nl = strlen(slash + 1);
    if (!dl || !nl || dl >= dircap || nl >= namecap) return false;
    memcpy(dir, to, dl); dir[dl] = 0;
    memcpy(name, slash + 1, nl + 1);
    return afe_ai_component_ok(dir) && afe_ai_component_ok(name);
}

void afe_ai_op_fix_ext(afe_ai_op *op, uint8_t kind) {
    if (kind == AFE_KIND_FOLDER) return;                  /* 文件夹：名字整个换，不补扩展名 */
    const char *fe = afe_name_ext(op->from);
    if (!fe || afe_name_ext(op->to)) return;              /* 原来就没有，或者新名字带着 */
    size_t n = strlen(op->to);
    if (n + strlen(fe) >= sizeof op->to) return;
    snprintf(op->to + n, sizeof op->to - n, "%s", fe);
}

/* 比较名字用的键：规范成同一种写法、不分大小写。盘上的名字默认就是不分大小写的，
 * 「报告.PDF」和「报告.pdf」是同一个名字 */
static void fold_key(const char *s, char *out, size_t cap) {
    bool ok = false;
#if defined(__APPLE__)
    CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8 *)s, (CFIndex)strlen(s),
                                              kCFStringEncodingUTF8, false);
    CFMutableStringRef m = str ? CFStringCreateMutableCopy(kCFAllocatorDefault, 0, str) : NULL;
    if (m) {
        CFStringNormalize(m, kCFStringNormalizationFormC);
        CFStringFold(m, kCFCompareCaseInsensitive, NULL);
        CFRange all = CFRangeMake(0, CFStringGetLength(m));
        CFIndex need = 0;
        CFStringGetBytes(m, all, kCFStringEncodingUTF8, 0, false, NULL, 0, &need);
        if (need > 0 && (size_t)need < cap) {
            CFStringGetBytes(m, all, kCFStringEncodingUTF8, 0, false, (UInt8 *)out, cap, NULL);
            out[need] = 0;
            ok = true;
        }
        CFRelease(m);
    }
    if (str) CFRelease(str);
#endif
    if (!ok) {                                            /* 用不上系统的写法（或者名字不是 UTF-8）：只不分大小写 */
        size_t n = strlen(s);
        if (n >= cap) n = cap - 1;
        for (size_t i = 0; i < n; i++) out[i] = (char)tolower((unsigned char)s[i]);
        out[n] = 0;
    }
}

/* 改名前对一遍的「指纹」。文件夹只认是哪一个（设备号、inode）：它的大小和修改时间跟着里面的东西变，
 * 分析以后里面多一个文件少一个文件，都不影响改它的名字，不算「变了」 */
void afe_ai_fp_of(const struct stat *st, afe_ai_fp *fp) {
    memset(fp, 0, sizeof *fp);
    fp->dev = st->st_dev;
    fp->ino = st->st_ino;
    if (S_ISDIR(st->st_mode)) return;
    fp->size = st->st_size;
#if defined(__APPLE__)
    fp->mtime_s = (int64_t)st->st_mtimespec.tv_sec;
    fp->mtime_ns = st->st_mtimespec.tv_nsec;
#else
    fp->mtime_s = (int64_t)st->st_mtim.tv_sec;
    fp->mtime_ns = st->st_mtim.tv_nsec;
#endif
}

bool afe_ai_fp_same(const afe_ai_fp *a, const afe_ai_fp *b) {
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
           a->mtime_s == b->mtime_s && a->mtime_ns == b->mtime_ns;
}

bool afe_ai_fp_matches(const struct stat *st, const afe_ai_fp *fp) {
    if (S_ISDIR(st->st_mode)) return st->st_dev == fp->dev && st->st_ino == fp->ino;
    return st->st_dev == fp->dev && st->st_ino == fp->ino && st->st_size == fp->size &&
           st->st_mtime == fp->mtime_s &&
#if defined(__APPLE__)
           st->st_mtimespec.tv_nsec == fp->mtime_ns;
#else
           st->st_mtim.tv_nsec == fp->mtime_ns;
#endif
}

/* 一条方案和磁盘对一遍。和手工重命名共用 conflict.c 的检查，exec 决定用动手前那套提示语。 */
static bool ai_dir_writable(int dfd) {
    return faccessat(dfd, ".", W_OK, AT_EACCESS) == 0;
}

int afe_ai_disk_check(int dfd, int action, const char *from, const char *to,
                      const char *target_dir, bool planned_dir,
                      const afe_ai_fp *fp, bool have_fp, bool exec, const char **why) {
    *why = "";
    if (action == AFE_AI_A_MKDIR) {
        struct stat st;
        if (fstatat(dfd, to, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            *why = "已经有同名的项目了";
            return AFE_AI_C_TAKEN;
        }
        if (errno != ENOENT) {
            *why = "无法检查目标";
            return AFE_AI_C_GONE;
        }
        if (!ai_dir_writable(dfd)) {
            *why = "目标文件夹不能写入";
            return AFE_AI_C_GONE;
        }
        return AFE_AI_C_NONE;
    }

    bool move = action == AFE_AI_A_MOVE;
    struct stat st;
    bool loose_dir = fstatat(dfd, from, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
    if (have_fp && loose_dir && !afe_ai_fp_matches(&st, fp)) {
        *why = "分析之后变过了";
        return AFE_AI_C_GONE;
    }
    afe_fp approved, *ap = NULL;
    if (have_fp && !loose_dir) {
        approved = (afe_fp){ fp->dev, fp->ino, fp->size, { fp->mtime_s, fp->mtime_ns } };
        ap = &approved;
    }

    afe_check c = afe_conflict_check_at(dfd, from, to, move ? target_dir : NULL, move, move, ap);
    switch (c.kind) {
    case AFE_CHECK_NONE:
        return AFE_AI_C_NONE;
    case AFE_CHECK_TARGET_EXISTS:
        if (!c.replaceable) return AFE_AI_C_NONE;    /* 只差大小写：排他改名自己会处理 */
        *why = move ? "目标里面已经有同名的项目了" : "已经有同名的项目了";
        return AFE_AI_C_TAKEN;
    case AFE_CHECK_SOURCE_MISSING:
        *why = "分析之后不在了";
        return AFE_AI_C_GONE;
    case AFE_CHECK_SOURCE_SYMLINK:
    case AFE_CHECK_SOURCE_INVALID:
        *why = "它已经不是普通的文件或文件夹了";
        return AFE_AI_C_GONE;
    case AFE_CHECK_SOURCE_CHANGED:
        *why = "分析之后变过了";
        return AFE_AI_C_GONE;
    case AFE_CHECK_TARGET_UNWRITABLE:
        *why = "目标文件夹不能写入";
        return AFE_AI_C_GONE;
    case AFE_CHECK_CROSS_VOLUME:
        *why = exec ? "目标文件夹在别的卷上：不挪" : "目标文件夹在别的卷上，不往里挪";
        return exec ? AFE_AI_C_GONE : AFE_AI_C_NOSUCH;
    case AFE_CHECK_TARGET_DIR_SYMLINK:
        *why = exec ? "目标文件夹变成了替身：不往替身里挪" : "目标文件夹是替身，不往替身里挪";
        return exec ? AFE_AI_C_GONE : AFE_AI_C_NOSUCH;
    case AFE_CHECK_TARGET_DIR_NOT_DIR:
        *why = exec ? "目标文件夹已经不是文件夹了" : "目标文件夹不是文件夹";
        return exec ? AFE_AI_C_GONE : AFE_AI_C_NOSUCH;
    case AFE_CHECK_TARGET_DIR_MISSING:
        if (planned_dir) {
            if (!ai_dir_writable(dfd)) {
                *why = "目标文件夹不能写入";
                return AFE_AI_C_GONE;
            }
            return AFE_AI_C_NONE;
        }
        *why = exec ? "要挪进去的文件夹不存在（要建它的那一条没勾上，或者它被删了）"
                    : "目标文件夹不存在，方案里也没有要建它";
        return AFE_AI_C_NOSUCH;
    case AFE_CHECK_ERROR:
    default:
        *why = "无法检查目标";
        return AFE_AI_C_GONE;
    }
}

/* s 里头一个括号配平、读得出来的 JSON 对象（回答前后带着几句客套话的时候用）。字符串里的括号不算数。
 * 从每一个 { 起挨个试，最多试 64 个（每试一回都要把后面的话扫到头，不给一段满是花括号的胡话拖住）。
 * 都读不出来返回 NULL */
#define FIRST_OBJECT_TRIES 64
static char *first_object(const char *s) {
    int tries = 0;
    for (const char *start = strchr(s, '{'); start && tries < FIRST_OBJECT_TRIES; start = strchr(start + 1, '{')) {
        tries++;
        int depth = 0;
        bool in_str = false;
        for (const char *q = start; *q; q++) {
            if (in_str) {
                if (*q == '\\') { if (!q[1]) break; q++; continue; }
                if (*q == '"') in_str = false;
                continue;
            }
            if (*q == '"') in_str = true;
            else if (*q == '{') depth++;
            else if (*q == '}' && --depth == 0) {
                size_t len = (size_t)(q - start) + 1;
                char *obj = malloc(len + 1);
                if (!obj) return NULL;
                memcpy(obj, start, len);
                obj[len] = 0;
                yyjson_doc *doc = yyjson_read(obj, len, 0);
                if (doc) { yyjson_doc_free(doc); return obj; }
                free(obj);
                break;
            }
        }
    }
    return NULL;
}

/* 把模型的回答剥掉最外面的一层再读成 JSON：<think> … </think> 那段思考不要；包在 ``` 代码块里的取块内；
 * 前后带客套话的从头一个 { 起取一段括号配平、读得出来的对象。读不出来返回 NULL。
 * 改名和组织两份解析器共用，保证对模型各种不听话的写法处理一致 */
static yyjson_doc *extract_json(const char *text) {
    const char *p = text;
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    if (!strncmp(p, "<think>", 7)) {
        const char *end = strstr(p + 7, "</think>");       /* 没有收尾的那一半：思考还没写完，后面当什么都没有 */
        if (end) p = end + 8;
    }
    char *buf = NULL;
    const char *fence = strstr(p, "```");
    if (fence) {
        const char *start = strchr(fence, '\n');         /* ``` 后面可能还跟着 json 这几个字母，跳过这一行 */
        const char *end = start ? strstr(start, "```") : NULL;
        if (start && end > start) {
            size_t len = (size_t)(end - start - 1);
            buf = malloc(len + 1);
            if (buf) { memcpy(buf, start + 1, len); buf[len] = 0; }
        }
    }
    while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') p++;
    const char *json = buf ? buf : p;
    yyjson_doc *doc = yyjson_read(json, strlen(json), 0);
    if (!doc && !buf) {
        char *obj = first_object(p);                       /* 前后带着客套话：把中间那个对象取出来 */
        if (obj) {
            doc = yyjson_read(obj, strlen(obj), 0);
            free(obj);
        }
    }
    free(buf);
    return doc;
}

/* files 是这一批文件的清单（n 个），base 是 files[0] 在整份清单里的下标 */
int afe_ai_plan_parse(const char *text, const afe_ai_file *files, int n, int base,
                      afe_ai_sugg *out, int max, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!text || !*text) return reject(err, errcap, "模型没有回答");
    if (max <= 0) return reject(err, errcap, "内存不够，放不下模型的建议");

    /* 模型爱不听话：把思考过程包在 <think> … </think> 里放在回答前头（MiniMax 的 M 系列就这样）、
     * 前后带几句客套话、JSON 包在 ```json … ``` 里。只把最外面这一层剥掉，里面照旧严格地读——
     * 剥不剥都不影响安全，影响的只是用户看不看得到一句「不是 JSON」*/
    yyjson_doc *doc = extract_json(text);
    if (!doc) return reject(err, errcap, "模型的回答不是一段完整的 JSON，这份方案不要了");

    int count = -1;
    yyjson_val *root = yyjson_doc_get_root(doc), *ops = yyjson_obj_get(root, "operations");
    if (!yyjson_is_obj(root)) { reject(err, errcap, "模型的回答不是一个 JSON 对象"); goto out; }
    if (!yyjson_is_arr(ops)) { reject(err, errcap, "模型的回答里没有 operations 这一项"); goto out; }
    size_t total = yyjson_arr_size(ops);
    if ((int)total > n) { reject(err, errcap, "模型给的条数比文件还多"); goto out; }
    if ((int)total > max) { reject(err, errcap, "模型的建议太多，放不下"); goto out; }

    count = 0;
    size_t idx, max_idx;
    yyjson_val *v;
    yyjson_arr_foreach(ops, idx, max_idx, v) {
        static const struct { const char *key; bool opt; } fields[] = { {"action", false}, {"file_id", false}, {"target_name", false}, {"reason", true} };
        if (!yyjson_is_obj(v)) { reject(err, errcap, "第 %lu 条不是一个对象", (unsigned long)(idx + 1)); count = -1; break; }
        yyjson_val *f[4];
        for (int k = 0; k < 4; k++) {
            f[k] = yyjson_obj_get(v, fields[k].key);
            if (!yyjson_is_str(f[k]) && !(fields[k].opt && !f[k])) {
                reject(err, errcap, "第 %lu 条里 %s 不是字符串", (unsigned long)(idx + 1), fields[k].key);
                count = -1;
                break;
            }
        }
        if (count < 0) break;
        const char *action = yyjson_get_str(f[0]), *id = yyjson_get_str(f[1]), *to = yyjson_get_str(f[2]);
        if (strcmp(action, "rename")) { reject(err, errcap, "模型做了一个不认识的动作「%.32s」", action); count = -1; break; }
        int file = -1;
        for (int i = 0; i < n; i++)
            if (!strcmp(files[i].id, id)) { file = i; break; }
        if (file < 0) { reject(err, errcap, "模型用了一个不在清单里的编号「%.32s」", id); count = -1; break; }
        for (int k = 0; k < count; k++)
            if (out[k].file == file) { reject(err, errcap, "清单里的 %s 出现了两次", id); count = -1; break; }
        if (count < 0) break;
        if (strlen(to) >= AFE_NAME_MAX) { reject(err, errcap, "模型给 %s 起的名字太长了", id); count = -1; break; }
        out[count].file = base + file;
        snprintf(out[count].to, sizeof out[count].to, "%s", to);
        snprintf(out[count].reason, sizeof out[count].reason, "%s", yyjson_is_str(f[3]) ? yyjson_get_str(f[3]) : "");
        afe_ai_cut_utf8(out[count].reason, sizeof out[count].reason);
        count++;
    }
out:
    yyjson_doc_free(doc);
    return count;
}

/* 整理任务的方案：动作只有 mkdir（target_name）和 move（file_id + target_dir）。
 * 严格程度和改名那份一样：一条不合格整份拒绝。mkdir 没有 file_id（它不挪东西），
 * move 的 target_dir 必须是一个名字（带 / 的路径、绝对路径一律整份拒绝）*/
int afe_ai_plan_parse_organize(const char *text, const afe_ai_file *files, int n, int base,
                               afe_ai_sugg *out, int max, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    if (!text || !*text) return reject(err, errcap, "模型没有回答");
    if (max <= 0) return reject(err, errcap, "内存不够，放不下模型的建议");

    /* 模型爱不听话：把思考过程包在 <think> … </think> 里放在回答前头（MiniMax 的 M 系列就这样）、
     * 前后带几句客套话、JSON 包在 ```json … ``` 里。只把最外面这一层剥掉，里面照旧严格地读——
     * 剥不剥都不影响安全，影响的只是用户看不看得到一句「不是 JSON」*/
    yyjson_doc *doc = extract_json(text);
    if (!doc) return reject(err, errcap, "模型的回答不是一段完整的 JSON，这份方案不要了");

    int count = -1;
    yyjson_val *root = yyjson_doc_get_root(doc), *ops = yyjson_obj_get(root, "operations");
    if (!yyjson_is_obj(root)) { reject(err, errcap, "模型的回答不是一个 JSON 对象"); goto out; }
    if (!yyjson_is_arr(ops)) { reject(err, errcap, "模型的回答里没有 operations 这一项"); goto out; }
    size_t total = yyjson_arr_size(ops);
    if ((int)total > n * 2) { reject(err, errcap, "模型给的条数比文件还多"); goto out; }
    if ((int)total > max) { reject(err, errcap, "模型的建议太多，放不下"); goto out; }

    count = 0;
    size_t idx, max_idx;
    yyjson_val *v;
    yyjson_arr_foreach(ops, idx, max_idx, v) {
        if (!yyjson_is_obj(v)) { reject(err, errcap, "第 %lu 条不是一个对象", (unsigned long)(idx + 1)); count = -1; break; }
        yyjson_val *act = yyjson_obj_get(v, "action");
        yyjson_val *reason = yyjson_obj_get(v, "reason");
        if (!yyjson_is_str(act)) { reject(err, errcap, "第 %lu 条里 action 不是字符串", (unsigned long)(idx + 1)); count = -1; break; }
        const char *action = yyjson_get_str(act);
        bool is_mkdir = !strcmp(action, "mkdir"), is_move = !strcmp(action, "move");
        if (!is_mkdir && !is_move) { reject(err, errcap, "模型做了一个不认识的动作「%.32s」", action); count = -1; break; }
        /* reason 每一条都可有可无，但得是字符串 */
        if (reason && !yyjson_is_str(reason)) { reject(err, errcap, "第 %lu 条里 reason 不是字符串", (unsigned long)(idx + 1)); count = -1; break; }

        if (is_mkdir) {
            yyjson_val *tn = yyjson_obj_get(v, "target_name");
            if (!yyjson_is_str(tn)) { reject(err, errcap, "第 %lu 条里 target_name 不是字符串", (unsigned long)(idx + 1)); count = -1; break; }
            const char *nm = yyjson_get_str(tn);
            if (strchr(nm, '/')) { reject(err, errcap, "mkdir 的目标带着路径「%.32s」", nm); count = -1; break; }
            if (strlen(nm) >= AFE_NAME_MAX) { reject(err, errcap, "mkdir 的名字太长了"); count = -1; break; }
            for (int k = 0; k < count; k++)                 /* 同一个文件夹建两次：整份不要 */
                if (out[k].action == AFE_AI_A_MKDIR && !strcmp(out[k].to, nm)) {
                    reject(err, errcap, "mkdir 里「%.32s」出现了两次", nm); count = -1; break;
                }
            if (count < 0) break;
            out[count].file = -1;
            out[count].action = AFE_AI_A_MKDIR;
            snprintf(out[count].to, sizeof out[count].to, "%s", nm);
        } else {
            yyjson_val *idv = yyjson_obj_get(v, "file_id"), *td = yyjson_obj_get(v, "target_dir");
            if (!yyjson_is_str(idv)) { reject(err, errcap, "第 %lu 条里 file_id 不是字符串", (unsigned long)(idx + 1)); count = -1; break; }
            if (!yyjson_is_str(td)) { reject(err, errcap, "第 %lu 条里 target_dir 不是字符串", (unsigned long)(idx + 1)); count = -1; break; }
            const char *id = yyjson_get_str(idv), *dir = yyjson_get_str(td);
            if (strchr(dir, '/')) { reject(err, errcap, "move 的目标带着路径「%.32s」", dir); count = -1; break; }
            if (strlen(dir) >= AFE_NAME_MAX) { reject(err, errcap, "move 的目标文件夹名字太长了"); count = -1; break; }
            int file = -1;
            for (int i = 0; i < n; i++)
                if (!strcmp(files[i].id, id)) { file = i; break; }
            if (file < 0) { reject(err, errcap, "模型用了一个不在清单里的编号「%.32s」", id); count = -1; break; }
            for (int k = 0; k < count; k++)
                if (out[k].action == AFE_AI_A_MOVE && out[k].file == base + file) {
                    reject(err, errcap, "清单里的 %s 出现了两次", id); count = -1; break;
                }
            if (count < 0) break;
            out[count].file = base + file;
            out[count].action = AFE_AI_A_MOVE;
            snprintf(out[count].target_dir, sizeof out[count].target_dir, "%s", dir);
        }
        snprintf(out[count].reason, sizeof out[count].reason, "%s", yyjson_is_str(reason) ? yyjson_get_str(reason) : "");
        afe_ai_cut_utf8(out[count].reason, sizeof out[count].reason);
        count++;
    }
out:
    yyjson_doc_free(doc);
    return count;
}

void afe_ai_plan_validate(afe_ai_task *t, int dfd) {
    int n = t->op_n, fn = t->n;
    /* 键只比到结尾的空字符为止（strcmp）：键后面剩下的格子是内存里原来的字节，整块比会时对时错 */
    char (*fk)[KEY_MAX] = fn ? calloc((size_t)fn, KEY_MAX) : NULL;
    char (*ok)[KEY_MAX] = n ? calloc((size_t)n, KEY_MAX) : NULL;
    if ((fn && !fk) || (n && !ok)) { free(fk); free(ok); return; }
    for (int i = 0; i < fn; i++) fold_key(t->files[i].name, fk[i], KEY_MAX);
    for (int i = 0; i < n; i++) fold_key(t->ops[i].to, ok[i], KEY_MAX);

    for (int i = 0; i < n; i++) {
        afe_ai_op *op = &t->ops[i];
        int c = 0;
        char why[128];
        why[0] = 0;
        const char *fe = afe_name_ext(op->from), *te = afe_name_ext(op->to);
        bool is_dir = op->file >= 0 && op->file < fn && t->files[op->file].kind == AFE_KIND_FOLDER;
        if (op->action == AFE_AI_A_MKDIR) {
            if (!afe_ai_name_ok(op->to, why, sizeof why)) c = AFE_AI_C_ILLEGAL;
            else {                                       /* 和前面某条 mkdir 建的是同一个文件夹 */
                for (int j = 0; j < i; j++)
                    if (t->ops[j].action == AFE_AI_A_MKDIR && !strcmp(ok[j], ok[i])) {
                        c = AFE_AI_C_DUP;
                        snprintf(why, sizeof why, "第 %d 条已经要建这个文件夹了", j + 1);
                        break;
                    }
            }
        } else if (op->action == AFE_AI_A_MOVE) {
            if (!afe_ai_name_ok(op->target_dir, why, sizeof why)) c = AFE_AI_C_ILLEGAL;
            else if (is_dir && !strcmp(op->target_dir, op->from)) {
                c = AFE_AI_C_ILLEGAL;
                snprintf(why, sizeof why, "不能把文件夹移进它自己");
            } else {                                     /* 目标文件夹自己也在被挪走：挪完它路径就断了 */
                bool moved_dir = false;
                for (int j = 0; j < n && !moved_dir; j++)
                    moved_dir = j != i && t->ops[j].action == AFE_AI_A_MOVE && !strcmp(t->ops[j].from, op->target_dir);
                if (moved_dir) {
                    c = AFE_AI_C_ILLEGAL;
                    snprintf(why, sizeof why, "目标文件夹自己也在被挪走");
                }
            }
        } else if (!afe_ai_name_ok(op->to, why, sizeof why)) c = AFE_AI_C_ILLEGAL;
        else if (op->action == AFE_AI_A_RENAME && !strcmp(op->to, op->from)) { c = AFE_AI_C_SAME; snprintf(why, sizeof why, "名字不变"); }
        else if (op->action == AFE_AI_A_RENAME && is_dir) { }   /* 文件夹没有扩展名的说法，名字整个换 */
        else if (op->action == AFE_AI_A_RENAME && fe && !te) { c = AFE_AI_C_EXT; snprintf(why, sizeof why, "少了扩展名 %s", fe); }
        else if (op->action == AFE_AI_A_RENAME && fe && strcasecmp(fe, te)) { c = AFE_AI_C_EXT; snprintf(why, sizeof why, "扩展名变了（原来是 %s）", fe); }
        else if (op->action == AFE_AI_A_RENAME && !fe && te) { c = AFE_AI_C_EXT; snprintf(why, sizeof why, "原来没有扩展名，新名字不要加"); }
        else if (op->action == AFE_AI_A_RENAME) {
            /* 撞名只算在后面那一条头上：排在前面的留着它的名字（模型给的方案是这样，用户改出来的也是这样）*/
            for (int j = 0; j < i; j++) {
                if (!strcmp(t->ops[j].to, t->ops[j].from) || strcmp(ok[j], ok[i])) continue;
                c = AFE_AI_C_DUP;
                snprintf(why, sizeof why, "和第 %d 项的新名字一样", j + 1);
                break;
            }
            for (int k = 0; k < fn && !c; k++)
                if (k != op->file && !strcmp(fk[k], ok[i])) {
                    char name[48];
                    snprintf(name, sizeof name, "%s", t->files[k].name);
                    afe_ai_cut_utf8(name, sizeof name);
                    c = AFE_AI_C_TAKEN;
                    snprintf(why, sizeof why, "和清单里的「%s」重名", name);
                }
        }

        if (dfd >= 0) {
            /* 连磁盘一起看。只在后台线程上做 */
            bool planned = false;
            if (op->action == AFE_AI_A_MOVE)
                for (int j = 0; j < n && !planned; j++)
                    planned = t->ops[j].action == AFE_AI_A_MKDIR && !strcmp(t->ops[j].to, op->target_dir);
            op->disk = 0;
            op->disk_why[0] = 0;
            const char *disk_why = "";
            op->disk = afe_ai_disk_check(dfd, op->action, op->from, op->to, op->target_dir, planned,
                                         &op->fp, op->have_fp, false, &disk_why);
            if (op->disk) snprintf(op->disk_why, sizeof op->disk_why, "%s", disk_why);
        }
        if (!c && op->disk) { c = op->disk; snprintf(why, sizeof why, "%s", op->disk_why); }
        op->conflict = c;
        snprintf(op->why, sizeof op->why, "%s", why);
        if (c) op->selected = false;
    }
    free(fk);
    free(ok);
}

const char *afe_ai_conflict_name(int c) {
    switch (c) {
    case AFE_AI_C_NONE: return "none";
    case AFE_AI_C_ILLEGAL: return "illegal";
    case AFE_AI_C_SAME: return "same";
    case AFE_AI_C_TAKEN: return "taken";
    case AFE_AI_C_DUP: return "dup";
    case AFE_AI_C_EXT: return "ext";
    case AFE_AI_C_GONE: return "gone";
    case AFE_AI_C_NOSUCH: return "nosuch";
    default: return "?";
    }
}

const char *afe_ai_op_action_name(int a) {
    switch (a) {
    case AFE_AI_A_RENAME: return "rename";
    case AFE_AI_A_MKDIR: return "mkdir";
    case AFE_AI_A_MOVE: return "move";
    case AFE_AI_A_TRASH: return "trash";
    default: return "?";
    }
}

const char *afe_ai_state_name(int state) {
    static const char *const names[] = { "created", "analyzing", "reviewing", "executing", "done", "partial",
                                         "failed", "cancelled", "recovery" };
    return state >= 0 && state < (int)(sizeof names / sizeof names[0]) ? names[state] : "?";
}
