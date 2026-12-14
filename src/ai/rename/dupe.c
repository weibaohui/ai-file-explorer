/*
 * dupe.c —— 重复文件清理：找完全重复的、建议保留哪份、勾选后移到废纸篓
 *
 * 找重复完全在本地做，不花一个 token：子树遍历（替身不跟进、隐藏项不要、dev+ino 相同的
 * 硬链接算同一个文件）→ 按大小分段 → 同体积的算 SHA-256 → 哈希相同的逐字节核对。
 * AI 只做最后一步「每组建议保留哪份」：建议不过是建议——解析不合格就当它没说，每组默认
 * 保留最旧的一份，用户在面板上随时能换。
 *
 * 执行 = 操作记录先行（action=trash），逐份对指纹、afe_op_trash（废纸篓里自动起不重名）、
 * 对不上的标出来。没有「撤销」这一步：找回要手动移回原处（访达的「放回原处」靠它自己移入时
 * 留下的记录，程序移进去的不一定有），程序不再倒腾一遍。
 * 扫描有条目和哈希的上限，超出的明说（结果不完整），不悄悄漏报。
 *
 * 放在重命名这一组里：执行和改名走同一条流水线——操作记录行、指纹、带「在跑的线程」计数的
 * afe_rename_run（退出时 afe_ai_workers_wait 等的就是这个计数，记录才不会写到一半被扔下）。
 */
#include "internal.h"
#include "../../ops.h"
#include <CommonCrypto/CommonDigest.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

#define DUPE_SCAN_MAX_ITEMS 100000      /* 子树里最多看这么多条目，超出记 partial */
#define DUPE_SCAN_MAX_HASH  20000       /* 最多给这么多文件算哈希，超出记 partial */
#define DUPE_MAX_DEPTH      128         /* 一次最多探进这么深（同 props.c 的 size_walk）*/
#define DUPE_PROGRESS_EVERY 256
#define DUPE_HASH_BLOCK     (256u << 10)
#define DUPE_COMPARE_BLOCK  (1u << 20)
#define DUPE_WAKE_MS        120

static uint64_t g_dupe_seq;           /* 每建一个清理任务加一 */
static int dupe_count_selected(const afe_ai_dupe *d);   /* 往后定义，前面要用 */

/* ------------------------------------------------------------------ */
/* 扫描                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char path[1024];               /* 相对 root */
    uint64_t size;
    dev_t dev;  ino_t ino;
    int64_t mtime;                 /* 秒（「保留最旧的」用它）*/
    long mtime_ns;                 /* 纳秒：指纹要整的（成员的 fp 同盘上 stat 的比）*/
} scan_item;

typedef struct {
    afe_app *a;
    uint64_t seq;                  /* 回来时对一下号 */
    char root[AFE_PATH_MAX];
    scan_item *items;  int n, cap;
    int walked, hashed;
    int unverified;                /* 有几份没能核对（扫描后被换掉、读不出来）：结果不算完整，明说 */
    bool partial, stopped, failed;
    char error[256];
    afe_ai_dupe *res;              /* 分组结果在这里攒（后台线程写它自己的这份），收尾并回任务 */
} scan_ctx;

static void scan_free(scan_ctx *x) {
    if (!x) return;
    free(x->items);
    free(x->res);
    free(x);
}

/* 迭代下潜（同 props.c 的 size_walk 一个套路）：开着的文件夹放在定长栈上，路径只有一份 */
static void scan_walk(scan_ctx *x, afe_job *j) {
    char path[AFE_PATH_MAX];
    struct { DIR *dp; size_t len; } stack[DUPE_MAX_DEPTH];
    int top = -1;
    int pend = 0;
    bool stopped = false;

    size_t n = strlen(x->root);
    memcpy(path, x->root, n + 1);
    /* 不跟替身地打开根：它要是在扫描以前被换成了替身，opendir 会跟着走进别的文件夹 */
    int rdfd = open(x->root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *dp = rdfd >= 0 ? fdopendir(rdfd) : NULL;
    if (!dp) {
        if (rdfd >= 0) close(rdfd);
        x->failed = true;
        snprintf(x->error, sizeof x->error, "打不开这个文件夹（%s）", strerror(errno));
        return;
    }
    stack[++top] = (typeof(stack[0])){ dp, n };

    while (top >= 0) {
        struct dirent *de = readdir(stack[top].dp);
        if (!de) { closedir(stack[top].dp); top--; continue; }
        if (de->d_name[0] == '.') continue;                   /* 隐藏项不要（. 和 .. 也在里头）：.git 这类文件夹整棵跳过 */
        if (!afe_job_pause_point(j)) { stopped = true; break; }
        size_t len = stack[top].len, nl = strlen(de->d_name);
        if (len + 1 + nl >= sizeof path) { x->partial = true; continue; }   /* 路径放不下：这一项（连它里面的）没看，结果不算完整 */
        path[len] = '/';
        memcpy(path + len + 1, de->d_name, nl + 1);
        if (++x->walked > DUPE_SCAN_MAX_ITEMS) { x->partial = true; break; }

        struct stat st;
        bool is_dir = de->d_type == DT_DIR;
        if (de->d_type == DT_UNKNOWN && lstat(path, &st) == 0) is_dir = S_ISDIR(st.st_mode);
        if (is_dir) {                                         /* 文件夹：进去接着看 */
            if (top + 1 >= DUPE_MAX_DEPTH) { x->partial = true; continue; }   /* 太深了：这一棵没看 */
            DIR *sub = opendir(path);
            if (!sub) { x->partial = true; continue; }       /* 进不去（没权限、刚被删了……）：这一棵没看 */
            stack[++top] = (typeof(stack[0])){ sub, len + 1 + nl };
            continue;
        }
        if (lstat(path, &st) != 0) continue;
        if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) continue;   /* 替身不算、不跟进；只收普通文件 */

        /* 相对路径放不进条目里就跳过：截断了的名字可能正好是另一个文件 */
        size_t rl = strlen(path + n + 1);
        if (rl >= sizeof x->items[0].path) { x->partial = true; continue; }

        if (x->n == x->cap) {
            int nc = x->cap ? x->cap * 2 : 4096;
            scan_item *ni = realloc(x->items, (size_t)nc * sizeof *ni);
            if (!ni) { x->partial = true; break; }
            x->items = ni;
            x->cap = nc;
        }
        scan_item *it = &x->items[x->n++];
        memcpy(it->path, path + n + 1, rl + 1);             /* 去掉 root 和那道斜线 */
        it->size = (uint64_t)st.st_size;
        it->dev = st.st_dev;
        it->ino = st.st_ino;
#if defined(__APPLE__)
        it->mtime = (int64_t)st.st_mtimespec.tv_sec;
        it->mtime_ns = st.st_mtimespec.tv_nsec;
#else
        it->mtime = (int64_t)st.st_mtim.tv_sec;
        it->mtime_ns = 0;
#endif
        if (++pend >= DUPE_PROGRESS_EVERY) { afe_job_add(j, 0, pend); pend = 0; }
    }
    for (; top >= 0; top--) closedir(stack[top].dp);
    afe_job_add(j, 0, pend);
    x->stopped = stopped;
}

static int scan_by_size(const void *a, const void *b) {
    const scan_item *ia = a, *ib = b;
    if (ia->size != ib->size) return ia->size < ib->size ? -1 : 1;
    return strcmp(ia->path, ib->path);
}

/* 工作线程里拼一个临时全路径。缓冲由调用方给：逐字节核对要同时拿两份，不能共用一块 */
static const char *scan_full_path(const scan_ctx *x, const char *rel, char *buf, size_t cap) {
    snprintf(buf, cap, "%s/%s", x->root, rel);
    return buf;
}

/* 打开的这一份是不是扫描时记下的那一份。按路径核对过、再按路径打开，中间它可能被换成了别的文件
 * （同步程序、别的进程）：所以对着打开了的描述符再核一遍指纹，核得上的才读——哈希和逐字节核对
 * 读的必须是记在清单里的那一份，不然分组对不上指纹 */
static bool fd_is_item(int fd, const scan_item *it) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    afe_ai_fp now;
    afe_ai_fp_of(&st, &now);
    return now.dev == it->dev && now.ino == it->ino && now.size == (off_t)it->size &&
           now.mtime_s == it->mtime && now.mtime_ns == it->mtime_ns;
}

/* 流式算一个文件的 SHA-256。打不开、打开的不是记下的那一份、读不了、读到的比记下的多或少，都返回 false */
static bool file_sha256(const char *path, unsigned char md[CC_SHA256_DIGEST_LENGTH], afe_job *job,
                        const scan_item *it) {
    /* O_NONBLOCK：路径要是被换成了管道，开着普通方式 open 会一直等对面写过来，取消检查就到不了；
     * 普通文件不受 O_NONBLOCK 影响。开出来的对指纹核不上就跳过（fd_is_item 里的类型检查）*/
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    if (!fd_is_item(fd, it)) { close(fd); return false; }
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    static __thread unsigned char buf[DUPE_HASH_BLOCK];
    bool ok = true;
    uint64_t total = 0;
    for (;;) {
        if (job && !afe_job_pause_point(job)) { ok = false; break; }
        ssize_t k = read(fd, buf, sizeof buf);
        if (k < 0) { if (errno == EINTR) continue; ok = false; break; }
        if (k == 0) break;
        total += (uint64_t)k;                                /* 读的工夫里它被改长、改短了：哈希就不作数 */
        if (total > it->size) { ok = false; break; }
        CC_SHA256_Update(&ctx, buf, (size_t)k);
    }
    close(fd);
    if (ok && total != it->size) ok = false;
    if (ok) CC_SHA256_Final(md, &ctx);
    return ok;
}

/* 逐字节核对两个同体积的文件（哈希撞车的最后防线）。读不了、打开的不是记下的那两份、没比完都当不同：
 * 宁可漏报不误报 */
static bool same_bytes(const char *a, const char *b, uint64_t size, afe_job *job,
                       const scan_item *ia, const scan_item *ib) {
    int fa = open(a, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int fb = open(b, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fa < 0 || fb < 0) { if (fa >= 0) close(fa); if (fb >= 0) close(fb); return false; }
    if (!fd_is_item(fa, ia) || !fd_is_item(fb, ib)) { close(fa); close(fb); return false; }
    static __thread unsigned char ba[DUPE_COMPARE_BLOCK], bb[DUPE_COMPARE_BLOCK];
    bool same = true;
    uint64_t off = 0;
    while (off < size && same) {
        if (job && !afe_job_pause_point(job)) { same = false; break; }   /* 叫停或没比完的不算相同 */
        ssize_t ka = pread(fa, ba, sizeof ba, (off_t)off);
        ssize_t kb = pread(fb, bb, sizeof bb, (off_t)off);
        if (ka <= 0 || kb <= 0 || ka != kb || memcmp(ba, bb, (size_t)ka) != 0) same = false;
        else off += (uint64_t)ka;
    }
    close(fa);
    close(fb);
    return same;
}

static int members_cmp_path(const void *a, const void *b) {
    return strcmp(((const afe_dupe_member *)a)->path, ((const afe_dupe_member *)b)->path);
}

/* t0 比 t1 早？精确到纳秒。一样早的不算更早（调用方按排好的顺序先到先得）*/
static bool fp_time_less(const afe_ai_fp *t0, const afe_ai_fp *t1) {
    return t0->mtime_s != t1->mtime_s ? t0->mtime_s < t1->mtime_s : t0->mtime_ns < t1->mtime_ns;
}

/* 同一体积段的条目，哈希完按哈希字节排，一段相同哈希的就是候选组 */
typedef struct {
    scan_item *it;
    unsigned char md[CC_SHA256_DIGEST_LENGTH];
} seg_ent;

static int seg_cmp_hash(const void *a, const void *b) {
    return memcmp(((const seg_ent *)a)->md, ((const seg_ent *)b)->md, CC_SHA256_DIGEST_LENGTH);
}

/* 把扫出来的清单变成重复组：按大小分段 → 同体积的算 SHA-256 → 按哈希归堆 →
 * 同一堆里逐字节核对（哈希撞车的最后防线）→ 核对都过、份数 >= 2 的成一组。
 * job：叫停的信号从这儿递进哈希和逐字节核对里（大文件是一块一块读的，读到一半叫停就别再读了）*/
static void scan_build_groups(scan_ctx *x, afe_ai_dupe *d, afe_job *job) {
    qsort(x->items, (size_t)x->n, sizeof(scan_item), scan_by_size);
    seg_ent *seg = malloc(sizeof(seg_ent) * (size_t)(x->n > 0 ? x->n : 1));
    if (!seg) { x->failed = true; snprintf(x->error, sizeof x->error, "内存不够，整理不了结果"); return; }
    char full[2 * AFE_PATH_MAX], other[2 * AFE_PATH_MAX];    /* 工作线程里的临时全路径 */
    bool capped = false;
    int i = 0;
    while (i < x->n && !x->stopped) {
        int j = i;                                        /* 同一体积的一段 [i, j) */
        while (j < x->n && x->items[j].size == x->items[i].size) j++;
        if (j - i < 2 || d->group_n >= AFE_DUPE_MAX_GROUPS) { i = j; continue; }

        /* 哈希的预算：每试一个算一个（读一半失败的也花了读盘和计算）。算到了上限，这一段里已经算过哈希的
         * 照样归组（它们是真比出来的），后面的段不看了 */
        int sn = 0;
        for (int k = i; k < j; k++) {
            if (!afe_job_pause_point(job)) break;
            if (x->hashed >= DUPE_SCAN_MAX_HASH) { x->partial = true; capped = true; break; }
            x->hashed++;
            if (!file_sha256(scan_full_path(x, x->items[k].path, full, sizeof full), seg[sn].md, job, &x->items[k])) {
                x->unverified++;           /* 这一份没法核对（被换掉、读不出）：有没有重复它都不知道，结果不算完整 */
                continue;                  /* 读不了、不是记下的那一份：不进候选 */
            }
            seg[sn].it = &x->items[k];
            sn++;
        }
        if (!afe_job_pause_point(job)) { x->stopped = true; break; }   /* 半截的结果不作数 */
        qsort(seg, (size_t)sn, sizeof(seg_ent), seg_cmp_hash);

        int s = 0;
        while (s < sn && d->group_n < AFE_DUPE_MAX_GROUPS) {
            int e = s;                                    /* 同一哈希的一段 [s, e) */
            while (e < sn && !memcmp(seg[s].md, seg[e].md, sizeof seg[s].md)) e++;
            if (e - s >= 2) {
                /* 逐字节都和第一份相同才算一组；硬链接（dev+ino 相同）只收一次 */
                afe_dupe_member members[AFE_DUPE_MAX_MEMBERS];
                int mn = 0;
                for (int k = s; k < e && mn < AFE_DUPE_MAX_MEMBERS; k++) {
                    if (!afe_job_pause_point(job)) break;   /* 核对到一半叫停：没比完的不算相同，这一组也不作数 */
                    scan_item *it = seg[k].it;
                    bool dup_link = false;
                    for (int q = 0; q < mn && !dup_link; q++)
                        dup_link = members[q].fp.dev == it->dev && members[q].fp.ino == it->ino;
                    if (dup_link) continue;
                    if (k > s && !same_bytes(scan_full_path(x, seg[s].it->path, full, sizeof full),
                                              scan_full_path(x, it->path, other, sizeof other), it->size, job,
                                              seg[s].it, it))
                        continue;                          /* 哈希撞车内容不同：不进组 */
                    afe_dupe_member *m = &members[mn++];
                    memset(m, 0, sizeof *m);
                    snprintf(m->path, sizeof m->path, "%s", it->path);
                    m->size = it->size;
                    m->fp.dev = it->dev;
                    m->fp.ino = it->ino;
                    m->fp.size = (off_t)it->size;
                    m->fp.mtime_s = it->mtime;
                    m->fp.mtime_ns = it->mtime_ns;
                    m->have_fp = true;
                }
                if (!afe_job_pause_point(job)) { x->stopped = true; break; }
                if (mn == AFE_DUPE_MAX_MEMBERS && e - s > mn) x->partial = true;
                if (mn >= 2) {
                    /* 默认保留最旧的一份，其余勾上（要移到废纸篓）。先按路径排好再挑：一样早的
                     * （cp -r、解压缩出来的一批，时间戳常常完全相同）留路径排在前面 的那一份——
                     * 这样留哪份是定的，再扫一遍还是它。在排序以前挑的话，平手时留哪份看哈希排序
                     * 把谁排在前面，每次可能不一样。修改时间是 0（1970 年）也是正经时间，一样比 */
                    qsort(members, (size_t)mn, sizeof(afe_dupe_member), members_cmp_path);
                    int keep = 0;
                    for (int k = 1; k < mn; k++)
                        if (fp_time_less(&members[k].fp, &members[keep].fp)) keep = k;
                    afe_dupe_group *g = &d->group[d->group_n++];
                    for (int k = 0; k < mn; k++) {
                        g->member[k] = members[k];
                        g->member[k].keep = k == keep;
                        g->member[k].selected = k != keep;
                    }
                    g->n = mn;
                    g->save_bytes = members[0].size * ((uint64_t)mn - 1);
                }
            }
            s = e;
        }
        if (d->group_n >= AFE_DUPE_MAX_GROUPS) x->partial = true;
        if (capped) break;                                 /* 这一段归完组了，哈希的预算也到头了：后面的段不看 */
        i = j;
    }
    free(seg);
}

static int dupe_count_selected(const afe_ai_dupe *d) {
    int n = 0;
    for (int i = 0; i < d->group_n; i++)
        for (int k = 0; k < d->group[i].n; k++) n += d->group[i].member[k].selected;
    return n;
}

/* ------------------------------------------------------------------ */
/* AI 的保留建议：每组问一句「保哪份」。不合格就当它没说，用本地默认（最旧的）*/
/* ------------------------------------------------------------------ */

static const char AI_DUPE_SYSTEM[] =
    "你是文件管理器里的重复文件清理助手。用户有一批完全相同的重复文件，按组列出。"
    "每一组请建议保留哪一份：一般保留最完整、最新、或放在主目录下的那份。"
    "只输出一个 JSON 对象，格式：\n"
    "{\"keep\":[{\"group\":1,\"file\":\"那一份的相对路径\"}]}\n"
    "file 必须是这一组列出的成员之一；拿不准的组可以不写。不要解释。";

typedef struct {
    afe_app *a;
    uint64_t seq;
    afe_ai_cfg cfg;
    char body[16384];              /* 发给模型的分组摘要 */
    int listed;                    /* 摘要里列了前几组（放不下的是后面的组）：建议只认这个范围里的 */
    afe_ai_dupe *snapshot;         /* 建议写进这份快照，收尾时并回任务 */
    bool cancelled;
} advise_ctx;

static void advise_free(advise_ctx *x) {
    if (!x) return;
    free(x->snapshot);
    free(x);
}

/* 往摘要后面接一段。o 永远指着结尾的空字符（小于 cap）；这一段放不下就返回 false、o 不动，
 * 缓冲里截断的尾巴用空字符盖掉。snprintf 截断时返回的是「本来要写的长度」，直接拿它累加会让
 * o 越过 cap、下一次 cap - o 无符号下溢——所以成败在这儿判清楚 */
static bool advise_append(char *out, size_t cap, size_t *o, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + *o, cap - *o, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *o) { out[*o] = 0; return false; }
    *o += (size_t)n;
    return true;
}

/* 发给模型的分组摘要。整组整组地放：放不下的组不列（结尾注明还有几组），AI 只对列出来的组给建议，
 * 没列出来的用本地默认。一组都放不下返回 false——那就不用问了。listed_out：列了几组（列的是开头的这几组）*/
static bool advise_build_body(const afe_ai_dupe *d, char *out, size_t cap, int *listed_out) {
    size_t o = 0;
    out[0] = 0;
    if (!advise_append(out, cap, &o, "重复文件的分组（每组内容完全相同，file 写成员的相对路径）：\n")) return false;
    int listed = 0;
    for (int i = 0; i < d->group_n; i++) {
        const afe_dupe_group *g = &d->group[i];
        if (g->n <= 0) continue;
        size_t start = o;
        if (!advise_append(out, cap, &o, "第 %d 组（%d 份，每份 %llu 字节）：\n", i + 1, g->n,
                           (unsigned long long)g->member[0].size)) {
            o = start;
            out[o] = 0;
            break;
        }
        bool whole = true;                                /* 这一组得列全：免得 AI 保了一个没列出来的 */
        for (int k = 0; k < g->n && whole; k++)
            whole = advise_append(out, cap, &o, "- %s\n", g->member[k].path);
        if (!whole) { o = start; out[o] = 0; break; }
        listed++;
    }
    if (!listed) return false;
    if (listed < d->group_n)
        (void)advise_append(out, cap, &o, "（还有 %d 组没有列出来，不用管它们）\n", d->group_n - listed);
    *listed_out = listed;
    return true;
}

static void advise_work(afe_job *j) {
    advise_ctx *x = j->user;
    char *text = NULL;
    char err[192];
    bool ok = afe_ai_chat(&x->cfg, AI_DUPE_SYSTEM, x->body, 2048, &j->cancel, &text, err, sizeof err);
    if (afe_job_cancelled(j)) { free(text); x->cancelled = true; return; }
    if (!ok) { free(text); return; }                      /* 模型没答上来：用本地默认，不出错 */

    /* 宽松地读：读不出期望的形状就整个当它没说 */
    yyjson_doc *doc = yyjson_read(text, strlen(text), 0);
    free(text);
    if (!doc) return;
    yyjson_val *root = yyjson_doc_get_root(doc), *arr = yyjson_obj_get(root, "keep");
    if (yyjson_is_arr(arr)) {
        size_t idx, max_idx;
        yyjson_val *v;
        yyjson_arr_foreach(arr, idx, max_idx, v) {
            yyjson_val *gv = yyjson_obj_get(v, "group"), *fv = yyjson_obj_get(v, "file");
            if (!yyjson_is_str(fv)) continue;
            /* 组号是正整数，解析器记成无符号；先验范围、再减一——按 int 读再减一的话最小的那个 int 会溢出，
             * 64 位的最小值减一也是未定义行为。没列出来的组它没见过，不听它的 */
            int64_t gi = -1;
            if (yyjson_is_sint(gv)) {
                int64_t g = yyjson_get_sint(gv);
                if (g >= 1 && g <= (int64_t)x->listed) gi = g - 1;
            } else if (yyjson_is_uint(gv)) {
                uint64_t gu = yyjson_get_uint(gv);
                if (gu >= 1 && gu <= (uint64_t)x->listed) gi = (int64_t)(gu - 1);
            }
            if (gi < 0 || gi >= x->listed) continue;
            afe_dupe_group *g = &x->snapshot->group[gi];
            int hit = -1;
            for (int k = 0; k < g->n; k++)
                if (!strcmp(g->member[k].path, yyjson_get_str(fv))) { hit = k; break; }
            if (hit < 0) continue;                        /* 它保了个组里没有的：不听 */
            for (int k = 0; k < g->n; k++) {
                g->member[k].keep = k == hit;
                g->member[k].selected = k != hit;
            }
            x->snapshot->ai_advised = true;
        }
    }
    yyjson_doc_free(doc);
}

/* 扫描结果不完整时的那句话：到上限的、没能核对的，有哪个说哪个 */
static void scan_caveat(const afe_ai_dupe *d, char *out, size_t cap) {
    size_t o = (size_t)snprintf(out, cap, "%s", d->partial_scan ? "（扫描到上限，结果可能不完整）" : "");
    if (d->unverified_scan && o + 1 < cap)
        snprintf(out + o, cap - o, "%s（有的文件没能核对，结果可能不完整）", o ? " " : "");
}

static void advise_done(afe_job *j) {
    advise_ctx *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    /* 工作函数检查过一次叫停，但用户在那之后、这一回调之前也可能点了「叫停」：
     * 这时任务不该带着建议进预览，得跟早一点叫停的一个样 */
    if (x->cancelled || (ai && afe_job_cancelled(j))) x->cancelled = true;
    if (ai && ai->dupe && ai->dupe->seq == x->seq && ai->dupe->state == AFE_DUPE_ANALYZING) {
        afe_ai_dupe *d = ai->dupe;
        if (ai->advise_job == j) ai->advise_job = NULL;
        if (x->cancelled) {
            d->state = AFE_DUPE_CANCELLED;
            snprintf(d->message, sizeof d->message, "叫停了");
        } else {
            /* 快照里的建议并回任务：keep/selected 按组照抄 */
            for (int i = 0; i < d->group_n; i++)
                for (int k = 0; k < d->group[i].n && k < x->snapshot->group[i].n; k++) {
                    d->group[i].member[k].keep = x->snapshot->group[i].member[k].keep;
                    d->group[i].member[k].selected = x->snapshot->group[i].member[k].selected;
                }
            d->ai_advised = x->snapshot->ai_advised;
            d->selected = dupe_count_selected(d);
            d->state = AFE_DUPE_REVIEWING;
            /* 扫描到上限、没能核对的提示跟着结果走：有没有建议都不该把它挤掉 */
            char caveat[128];
            scan_caveat(d, caveat, sizeof caveat);
            snprintf(d->message, sizeof d->message, "发现了 %d 组重复%s%s", d->group_n,
                     d->ai_advised ? "（AI 建议了保留哪份）" : "", caveat);
        }
    }
    advise_free(x);
}
static void advise_work_counted(afe_job *j) { advise_work(j); afe_rename_worker_finished(); }   /* 退出时的等待靠这个计数归零 */

static void scan_work(afe_job *j) {
    scan_ctx *x = j->user;
    scan_walk(x, j);
    if (x->stopped || x->failed) return;
    /* 分组结果攒在后台自己的快照里（任务只在界面线程上碰），收尾并回去 */
    x->res = calloc(1, sizeof *x->res);
    if (!x->res) { x->failed = true; snprintf(x->error, sizeof x->error, "内存不够"); return; }
    scan_build_groups(x, x->res, j);
}

/* 让 AI 建议每组保留哪份。接上了返回 true（任务转去 ANALYZING，收尾在 advise_done）；
 * 分组摘要一组都装不下、或者起不了任务，返回 false——调用方接着进预览，本地默认照旧 */
static bool advise_start(afe_app *a, afe_ai_dupe *d) {
    advise_ctx *ax = calloc(1, sizeof *ax);
    if (!ax) return false;
    ax->a = a;
    ax->seq = d->seq;
    afe_ai_cfg_load(a, &ax->cfg);
    if (!advise_build_body(d, ax->body, sizeof ax->body, &ax->listed)) { free(ax); return false; }
    ax->snapshot = malloc(sizeof *ax->snapshot);
    if (!ax->snapshot) { advise_free(ax); return false; }
    memcpy(ax->snapshot, d, sizeof *ax->snapshot);
    ax->snapshot->message[0] = 0;
    afe_job *aj = afe_rename_run(a, advise_work_counted, advise_done, ax, "AI 正在建议保留哪份");
    if (!aj) { advise_free(ax); return false; }
    aj->wake_ms = DUPE_WAKE_MS;
    a->ai->advise_job = aj;
    d->state = AFE_DUPE_ANALYZING;
    return true;
}

static void scan_done(afe_job *j) {
    scan_ctx *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    afe_ai_dupe *d = ai && ai->dupe && ai->dupe->seq == x->seq ? ai->dupe : NULL;
    if (d) {
        if (ai->dupe_job == j) ai->dupe_job = NULL;
        if (x->failed) {
            d->state = AFE_DUPE_FAILED;
            snprintf(d->message, sizeof d->message, "%s", x->error);
            afe_job_fail(j);
        } else if (x->stopped || afe_job_cancelled(j)) {
            d->state = AFE_DUPE_CANCELLED;
            snprintf(d->message, sizeof d->message, "扫描叫停了，没有结果");
        } else {
            /* 后台攒好的结果并回任务 */
            d->group_n = x->res ? x->res->group_n : 0;
            for (int i = 0; i < d->group_n; i++) d->group[i] = x->res->group[i];
            d->partial_scan = x->partial || (x->res && x->res->partial_scan);
            d->unverified_scan = x->unverified > 0;
            char caveat[128];
            scan_caveat(d, caveat, sizeof caveat);
            if (d->group_n == 0) {
                d->state = AFE_DUPE_DONE;
                snprintf(d->message, sizeof d->message, "没有发现完全重复的文件%s", caveat);
            } else {
                /* 有结果：先问 AI 每组保留哪份（没启用、摘要装不下、起不了任务都直接进预览，本地默认照旧）*/
                d->selected = dupe_count_selected(d);
                if (afe_ai_ready(a) && advise_start(a, d)) {
                    scan_free(x);
                    return;
                }
                d->state = AFE_DUPE_REVIEWING;
                snprintf(d->message, sizeof d->message, "发现了 %d 组重复%s", d->group_n, caveat);
            }
        }
    }
    scan_free(x);
}


/* ------------------------------------------------------------------ */
/* 界面线程的接口                                                        */
/* ------------------------------------------------------------------ */

int afe_ai_dupe_rows(const afe_ai_dupe *d) {
    int rows = 0;
    for (int i = 0; i < d->group_n; i++) rows += 1 + d->group[i].n;
    return rows;
}

/* 扫描进行了几秒（状态条上数秒用，同 afe_ai_task_an_seconds）*/
float afe_ai_dupe_seconds(const afe_ai_dupe *d) {
    if (!d || d->state != AFE_DUPE_SCANNING || !d->start_ms) return 0;
    long long ms = afe_rename_now_ms() - d->start_ms;
    return ms > 0 ? (float)ms / 1000.0f : 0;
}

bool afe_ai_dupe_is_header(const afe_ai_dupe *d, int row) {
    int r = 0;
    for (int i = 0; i < d->group_n; i++) {
        if (row == r) return true;
        r += 1 + d->group[i].n;
        if (row < r) return false;
    }
    return false;
}

int afe_ai_dupe_row_group(const afe_ai_dupe *d, int row) {
    int r = 0;
    for (int i = 0; i < d->group_n; i++) {
        if (row == r) return i;
        r += 1 + d->group[i].n;
        if (row < r) return i;
    }
    return -1;
}

int afe_ai_dupe_row_member(const afe_ai_dupe *d, int row) {
    int r = 0;
    for (int i = 0; i < d->group_n; i++) {
        if (row == r) return -1;                      /* 组头 */
        r += 1 + d->group[i].n;
        if (row < r) return row - (r - d->group[i].n);   /* 组头在 r - n - 1 的位置 */
    }
    return -1;
}

void afe_ai_dupe_toggle_keep(afe_app *a, int row) {
    afe_ai *ai = a->ai;
    afe_ai_dupe *d = ai ? ai->dupe : NULL;
    if (!d || d->state != AFE_DUPE_REVIEWING) return;
    int g = afe_ai_dupe_row_group(d, row), k = afe_ai_dupe_row_member(d, row);
    if (g < 0 || k < 0) return;
    /* 勾一个成员 = 换这一组的保留份：保留它，其余的都算要清走的 */
    for (int q = 0; q < d->group[g].n; q++) {
        d->group[g].member[q].keep = q == k;
        d->group[g].member[q].selected = q != k;
        d->group[g].member[q].status = AFE_AI_S_PENDING;
        d->group[g].member[q].error[0] = 0;
    }
    d->selected = dupe_count_selected(d);
}

void afe_ai_dupe_cancel(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (ai->dupe_job) afe_job_cancel(ai->dupe_job);
    if (ai->advise_job) afe_job_cancel(ai->advise_job);
    if (ai->dupe && ai->dupe->state == AFE_DUPE_EXECUTING && ai->dupe_ex_job) afe_job_cancel(ai->dupe_ex_job);
}

void afe_ai_dupe_dismiss(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->dupe) return;
    if (ai->dupe->state == AFE_DUPE_EXECUTING) return;    /* 正在动手的时候不能走 */
    afe_ai_dupe_release(a);
    ai->panel = ai->task != NULL || ai->result != NULL || ai->skill_job != NULL;   /* 没别的内容就收起 */
}

void afe_ai_dupe_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    afe_job_detach(&ai->dupe_job);
    afe_job_detach(&ai->advise_job);
    afe_job_detach(&ai->dupe_ex_job);
    free(ai->dupe);
    ai->dupe = NULL;
}

/* ------------------------------------------------------------------ */
/* 执行：勾上的移到废纸篓（操作记录先行）。批下来那一刻的成员抄一份，后台只认那份   */
/* ------------------------------------------------------------------ */

typedef struct {
    int group, member;             /* 回写结果用 */
    char path[1024];
    afe_ai_fp fp;  bool have_fp;
    char keep_path[1024];          /* 这一组要保留的那一份：清走这一份以前，它得还在、还是扫描时那一版 */
    afe_ai_fp keep_fp;  bool keep_have_fp;
} dupe_item;

typedef struct {
    afe_app *a;
    uint64_t seq;
    char id[48], root[AFE_PATH_MAX];
    dupe_item *items;  int n;
    afe_ai_opres *res;
    afe_ai_row *rows;             /* 操作记录的行，和要动的份数一样多：一份都不能漏记 */
    char (*jfrom)[1024];          /* rows 只存指针，路径的值放这里 */
    int ok, failed, skipped, stopped, recovery, unsealed;
    char error[256];              /* 操作记录函数的进出通道（它往里写原因）*/
    char problem[256];            /* 给用户看的那句：做到一半为什么停（核对不上 / 记录写不进去）*/
    char journal[AFE_PATH_MAX];
} dupe_ex;

static void ex_free(dupe_ex *x) {
    if (!x) return;
    free(x->items);
    free(x->res);
    free(x->rows);
    free(x->jfrom);
    free(x);
}

static bool dupe_journal_write(dupe_ex *x, const char *state) {
    for (int i = 0; i < x->n; i++) {
        afe_ai_row *r = &x->rows[i];
        snprintf(x->jfrom[i], 1024, "%s", x->items[i].path);
        r->from = x->jfrom[i];
        r->to = "";
        r->action = AFE_AI_A_TRASH;
        r->reason = "重复文件清理：保留同组的另一份";
        r->fp = x->items[i].fp;
        r->have_fp = x->items[i].have_fp;
        r->status = x->res[i].status >= 0 ? x->res[i].status : AFE_AI_S_PENDING;
        r->error = x->res[i].error;
    }
    return afe_ai_journal_save(x->id, x->root, state, x->rows, x->n, x->journal, sizeof x->journal,
                               x->error, sizeof x->error);
}

/* 这一组要保留的那一份还在不在、还是不是扫描时那一版。没问题返回 NULL，否则一句话。
 * 清走一份以前要看它：预览到动手的这段工夫里，保留的那份要是被改了、被删了，这一份就成了独一份，不能再清 */
static const char *keep_why(int dfd, const dupe_item *it) {
    struct stat st;
    if (fstatat(dfd, it->keep_path, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode))
        return "这一组要保留的那一份不在了，没有动：重新找一遍";
    afe_ai_fp now;
    afe_ai_fp_of(&st, &now);
    if (it->keep_have_fp && !afe_ai_fp_same(&now, &it->keep_fp))
        return "这一组要保留的那一份变过了，没有动：重新找一遍";
    return NULL;
}

static void dupe_ex_work(afe_job *j) {
    dupe_ex *x = j->user;
    afe_job_set_total(j, 0, x->n);
    /* 动手以前把每一份再连磁盘核对一遍（还在不在、还是不是那一份）。有问题的这趟什么都不动 */
    int dfd = open(x->root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) {
        snprintf(x->error, sizeof x->error, "打不开这个文件夹了（%s），什么都没有动", strerror(errno));
        for (int i = 0; i < x->n; i++) x->res[i].status = AFE_AI_S_FAILED;
        x->failed = x->n;
        return;
    }
    struct stat st;
    for (int i = 0; i < x->n; i++) {
        dupe_item *it = &x->items[i];
        const char *w = keep_why(dfd, it);
        if (w) {
            /* 保留的那一份靠不住了：这一组的都不动（别的组不受牵连），记成跳过 */
            x->res[i].status = AFE_AI_S_SKIPPED;
            snprintf(x->res[i].error, sizeof x->res[i].error, "%s", w);
            x->skipped++;
            continue;
        }
        if (fstatat(dfd, it->path, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISREG(st.st_mode)) {
            snprintf(x->error, sizeof x->error, "%.200s 已经不在了，先重新找一遍", it->path);
            for (int q = 0; q < x->n; q++) { x->res[q].status = AFE_AI_S_FAILED; snprintf(x->res[q].error, sizeof x->res[q].error, "%s", x->error); }
            x->failed = x->n;
            x->skipped = 0;
            close(dfd);
            return;
        }
        afe_ai_fp now;
        afe_ai_fp_of(&st, &now);
        if (it->have_fp && !afe_ai_fp_same(&now, &it->fp)) {
            snprintf(x->error, sizeof x->error, "%.200s 变过了，先重新找一遍", it->path);
            for (int q = 0; q < x->n; q++) { x->res[q].status = AFE_AI_S_FAILED; snprintf(x->res[q].error, sizeof x->res[q].error, "%s", x->error); }
            x->failed = x->n;
            x->skipped = 0;
            close(dfd);
            return;
        }
    }

    /* 操作记录先行：写不下来一份都不动。还没轮到的记成「待办」；核对时已经定了不动的（跳过）保留着 */
    for (int i = 0; i < x->n; i++) if (!x->res[i].status) x->res[i].status = -1;
    if (!dupe_journal_write(x, "executing")) {
        char e[200];
        snprintf(e, sizeof e, "操作记录写不下来，没有动任何文件（%.120s）", x->error);
        for (int i = 0; i < x->n; i++) { x->res[i].status = AFE_AI_S_FAILED; snprintf(x->res[i].error, sizeof x->res[i].error, "%s", e); }
        x->failed = x->n;
        x->skipped = 0;
        snprintf(x->error, sizeof x->error, "%s", e);
        close(dfd);
        return;
    }

    for (int i = 0; i < x->n; i++) {
        dupe_item *it = &x->items[i];
        char e[128] = "";
        int status = AFE_AI_S_DONE;
        if (x->res[i].status > 0) {                       /* 核对的时候已经定了不动它（上面数过跳过了）*/
            afe_job_add(j, 0, 1);
            continue;
        }
        if (afe_job_cancelled(j)) { status = AFE_AI_S_SKIPPED; snprintf(e, sizeof e, "叫停了"); x->stopped = 1; }
        else {
            char full[2 * AFE_PATH_MAX];
            struct stat st2;
            snprintf(full, sizeof full, "%s/%s", x->root, it->path);
            const char *w = keep_why(dfd, it);            /* 临清再看一眼保留的那份 */
            afe_ai_fp now;
            bool same = fstatat(dfd, it->path, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
            if (same) { afe_ai_fp_of(&st, &now); same = !it->have_fp || afe_ai_fp_same(&now, &it->fp); }
            if (!same) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "核对之后变了，没有动");
            } else if (w) {
                status = AFE_AI_S_SKIPPED;
                snprintf(e, sizeof e, "%s", w);
            } else if (!afe_op_trash(full, e, sizeof e)) {
                status = AFE_AI_S_FAILED;
            } else if (fstatat(dfd, it->path, &st2, AT_SYMLINK_NOFOLLOW) == 0 &&
                       st2.st_ino == st.st_ino && st2.st_dev == st.st_dev) {
                /* 移成功了，原地还是它自己：那是移废纸篓的内部出了问题。别的程序这时候在原地放了个
                 * 同名的新文件不算——那是另一份文件，这一份已经走了 */
                status = AFE_AI_S_FAILED;
                snprintf(e, sizeof e, "还在原地，没有挪进废纸篓");
                x->recovery = 1;
                snprintf(x->problem, sizeof x->problem, "有一份（%.100s）移进废纸篓以后核对不上，这一趟停在了半路", it->path);
            }
        }
        x->res[i].status = status;
        snprintf(x->res[i].error, sizeof x->res[i].error, "%s", e);
        if (status == AFE_AI_S_DONE) x->ok++;
        else if (status == AFE_AI_S_FAILED) x->failed++;
        else x->skipped++;
        afe_job_add(j, 0, 1);
        bool journaled = dupe_journal_write(x, "executing");
        if (x->recovery || !journaled) {
            /* 有一份移走以后核对不上、或者操作记录跟不上实际进度：立刻停手，剩下的都不做（移进废纸篓的那几份记着呢）*/
            x->recovery = 1;
            if (!journaled && !x->problem[0]) {
                char reason[192];
                snprintf(reason, sizeof reason, "%.150s", x->error);   /* 先把原因抄出来：下面写的还是 x->error 自己 */
                snprintf(x->problem, sizeof x->problem, "做到一半，操作记录写不进去了：%s", reason);
            }
            for (int k = i + 1; k < x->n; k++) {
                if (x->res[k].status >= 0) continue;      /* 核对的时候就定了不动的那几份：说法和计数都留着 */
                x->res[k].status = AFE_AI_S_SKIPPED;
                snprintf(x->res[k].error, sizeof x->res[k].error, "前面的停了，没有做");
                x->skipped++;
            }
            break;
        }
    }
    if (!x->recovery) {
        /* 收尾：把最后的状态写进操作记录。写不下来文件也已经移走了——数目是真的，面板上说明记录没收住 */
        if (!dupe_journal_write(x, (x->failed || x->skipped) ? "partial" : "done")) {
            x->unsealed = 1;
            snprintf(x->problem, sizeof x->problem, "清走了 %d 份，操作记录没有收尾（%.120s）", x->ok, x->error);
        }
    }
    close(dfd);
}
static void dupe_ex_work_counted(afe_job *j) { dupe_ex_work(j); afe_rename_worker_finished(); }   /* 退出时的等待靠这个计数归零 */

static void dupe_ex_done(afe_job *j) {
    dupe_ex *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai && ai->dupe && ai->dupe->seq == x->seq) {
        afe_ai_dupe *d = ai->dupe;
        if (ai->dupe_ex_job == j) ai->dupe_ex_job = NULL;
        for (int i = 0; i < x->n; i++) {
            afe_dupe_member *m = &d->group[x->items[i].group].member[x->items[i].member];
            if (x->res[i].status > 0) {
                m->status = x->res[i].status;
                snprintf(m->error, sizeof m->error, "%s", x->res[i].error);
            }
        }
        d->ok = x->ok;
        d->failed = x->failed;
        d->skipped = x->skipped;
        snprintf(d->journal, sizeof d->journal, "%s", x->journal);
        /* 清完的页签刷新一下（挪走的消失，留下的还在）*/
        afe_pane *p = afe_pane_by_uid(a, d->pane_uid);
        if (p && !strcmp(p->dir.path, d->root)) afe_pane_reload_uid(a, p->uid);
        /* 先说做到一半为什么停（核对不上、记录写不进去），叫停、清走了几份都记在后面 */
        if (x->recovery) {
            d->state = AFE_DUPE_FAILED;
            if (x->stopped)
                snprintf(d->message, sizeof d->message, "%s（叫停以前清走了 %d 份）",
                         x->problem[0] ? x->problem : x->error, x->ok);
            else
                snprintf(d->message, sizeof d->message, "%s", x->problem[0] ? x->problem : x->error);
        } else if (x->stopped) {
            d->state = x->ok > 0 ? AFE_DUPE_PARTIAL : AFE_DUPE_CANCELLED;
            snprintf(d->message, sizeof d->message, "叫停了：清走了 %d 份%s", x->ok,
                     x->unsealed ? "；操作记录没有收尾" : "");
        } else if (x->unsealed) {
            d->state = AFE_DUPE_PARTIAL;
            snprintf(d->message, sizeof d->message, "%s", x->problem);
        } else if (x->ok == 0) {
            d->state = AFE_DUPE_FAILED;
            /* 整批停下来的时候，让大家停下的那一份写在 x->error 里（res[0] 可能是别的组的跳过原因）*/
            snprintf(d->message, sizeof d->message, "一份都没有清成。%s",
                     x->error[0] ? x->error : (x->n ? x->res[0].error : ""));
        } else {
            d->state = (x->failed || x->skipped) ? AFE_DUPE_PARTIAL : AFE_DUPE_DONE;
            snprintf(d->message, sizeof d->message, "清走了 %d 份%s", x->ok,
                     (x->failed || x->skipped) ? "，有几份没动" : "");
        }
    }
    ex_free(x);
}

void afe_ai_dupe_confirm(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_dupe *d = ai ? ai->dupe : NULL;
    if (!d || d->state != AFE_DUPE_REVIEWING) return;
    int sel = dupe_count_selected(d);
    if (!sel) return;
    ai->err[0] = 0;

    dupe_ex *x = calloc(1, sizeof *x);
    if (!x) return;
    x->a = a;
    x->seq = d->seq;
    snprintf(x->id, sizeof x->id, "%s", d->id);
    snprintf(x->root, sizeof x->root, "%s", d->root);
    x->items = calloc((size_t)sel, sizeof *x->items);
    x->res = calloc((size_t)sel, sizeof *x->res);
    x->rows = calloc((size_t)sel, sizeof *x->rows);
    x->jfrom = calloc((size_t)sel, sizeof *x->jfrom);
    if (!x->items || !x->res || !x->rows || !x->jfrom) { ex_free(x); return; }
    for (int i = 0; i < d->group_n; i++) {
        const afe_dupe_member *keep = NULL;             /* 这一组要保留的那一份（扫描和 toggle 都保证恰好一份）*/
        for (int k = 0; k < d->group[i].n; k++)
            if (d->group[i].member[k].keep) { keep = &d->group[i].member[k]; break; }
        if (!keep && d->group[i].n > 0) keep = &d->group[i].member[0];   /* 万一一个都没标：留头一份，它自己不清 */
        for (int k = 0; k < d->group[i].n; k++) {
            const afe_dupe_member *m = &d->group[i].member[k];
            if (!m->selected || m->status == AFE_AI_S_DONE || m == keep) continue;
            dupe_item *it = &x->items[x->n++];
            it->group = i;
            it->member = k;
            snprintf(it->path, sizeof it->path, "%s", m->path);
            it->fp = m->fp;
            it->have_fp = m->have_fp;
            snprintf(it->keep_path, sizeof it->keep_path, "%s", keep->path);
            it->keep_fp = keep->fp;
            it->keep_have_fp = keep->have_fp;
        }
    }
    d->state = AFE_DUPE_EXECUTING;
    d->message[0] = 0;
    ai->panel = true;
    afe_job *j = afe_rename_run(a, dupe_ex_work_counted, dupe_ex_done, x, "AI 正在清理重复文件");
    if (!j) {
        d->state = AFE_DUPE_REVIEWING;
        snprintf(ai->err, sizeof ai->err, "起不了后台任务，稍后再试");
        ex_free(x);
        return;
    }
    j->wake_ms = 100;
    ai->dupe_ex_job = j;
}

/* ------------------------------------------------------------------ */
/* 入口                                                                  */
/* ------------------------------------------------------------------ */

void afe_ai_dupe_begin(afe_app *a, afe_pane *p) {
    afe_ai *ai = a->ai;
    if (!ai || !p) return;
    if (ai->dupe && ai->dupe->state == AFE_DUPE_EXECUTING) {
        afe_note(a, "正在清理重复文件", CUI_TONE_WARNING);
        return;
    }
    if (afe_ai_busy(a)) {
        /* 面板是同一个：这时候开扫描，会把改名/整理的进度和「叫停」盖掉 */
        afe_note(a, "正在改名或整理，等这一趟完了再找重复文件", CUI_TONE_WARNING);
        return;
    }
    /* 废纸篓在个人文件夹里（同卷改名才挪得进去）：这个文件夹不在那一卷上，清走的那一步做不成，先说清楚 */
    struct stat rs, hs;
    const char *home = getenv("HOME");
    if (home && *home && stat(p->dir.path, &rs) == 0 && stat(home, &hs) == 0 && rs.st_dev != hs.st_dev) {
        afe_note(a, "这个卷上的文件移不进废纸篓，查找重复文件在这儿用不了", CUI_TONE_WARNING);
        return;
    }

    afe_ai_dupe_release(a);
    afe_ai_dupe *d = calloc(1, sizeof *d);
    if (!d) return;
    d->seq = ++g_dupe_seq;
    /* d- 开头：和改名/整理的 t-<时间>-<序号> 分开——两边各数各的序号，同一秒里建的一个改名任务和一个
     * 清理任务会算出同一个名字，操作记录就是同一个文件，后写的把先写的盖掉 */
    snprintf(d->id, sizeof d->id, "d-%lld-%llu", (long long)time(NULL), (unsigned long long)d->seq);
    snprintf(d->root, sizeof d->root, "%s", p->dir.path);
    d->state = AFE_DUPE_SCANNING;
    d->start_ms = afe_rename_now_ms();
    d->pane_uid = p->uid;

    scan_ctx *x = calloc(1, sizeof *x);
    if (!x) { free(d); return; }
    x->a = a;
    x->seq = d->seq;
    snprintf(x->root, sizeof x->root, "%s", p->dir.path);

    ai->dupe = d;
    ai->panel = true;
    ai->err[0] = 0;
    afe_job *j = afe_job_run(a, AFE_JOB_DUPE, scan_work, scan_done, x, "正在查找重复文件");
    if (!j) {
        scan_free(x);
        afe_ai_dupe_release(a);
        afe_note(a, "系统这会儿起不了新的线程，查找没有发出去", CUI_TONE_WARNING);
        return;
    }
    j->wake_ms = DUPE_WAKE_MS;
    afe_job_set_detail(j, d->root);
    afe_job_set_target(j, 0, d->root);
    ai->dupe_job = j;
}

/* ------------------------------------------------------------------ */
/* 转储（自测）                                                          */
/* ------------------------------------------------------------------ */

void afe_ai_dupe_dump(const afe_ai_dupe *d) {
    if (!d) return;
    static const char *const names[] = { "scanning", "analyzing", "reviewing", "executing", "done", "partial", "failed", "cancelled" };
    printf("SET ai.dupest=%s groups=%d sel=%d ok=%d failed=%d skipped=%d partial=%d unver=%d advised=%d msg=%s\n",
           d->state >= 0 && d->state < (int)(sizeof names / sizeof names[0]) ? names[d->state] : "?",
           d->group_n, d->selected, d->ok, d->failed, d->skipped, d->partial_scan ? 1 : 0,
           d->unverified_scan ? 1 : 0, d->ai_advised ? 1 : 0, d->message[0] ? d->message : "-");
    printf("SET ai.dupeq=%s\n", d->journal[0] ? d->journal : "-");
    for (int i = 0; i < d->group_n; i++)
        for (int k = 0; k < d->group[i].n; k++) {
            const afe_dupe_member *m = &d->group[i].member[k];
            printf("DUPE g=%d i=%d keep=%d sel=%d status=%d err=%s path=%s\n", i, k,
                   m->keep ? 1 : 0, m->selected ? 1 : 0, m->status,
                   m->error[0] ? m->error : "-", m->path);
        }
}
