/*
 * dupe_scan.c —— 重复文件清理的本地扫描：子树遍历 → 按大小分段 → SHA-256 → 逐字节核对
 *
 * 不花一个 token：替身不跟进、隐藏项不要、dev+ino 相同的硬链接算同一个文件。扫出来的
 * 清单变成重复组以后交回任务（dupe.c），AI 建议那一棒在 dupe_advise.c，执行在 dupe_exec.c。
 *
 * 扫描有条目和哈希的上限，超出的明说（结果不完整），不悄悄漏报。
 */
#include "internal.h"
#include "../../monotonic.h"
#include "../../diagnostics.h"
#include <CommonCrypto/CommonDigest.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DUPE_SCAN_MAX_ITEMS 100000      /* 子树里最多看这么多条目，超出记 partial */
#define DUPE_SCAN_MAX_HASH  20000       /* 最多给这么多文件算哈希，超出记 partial */
#define DUPE_MAX_DEPTH      128         /* 一次最多探进这么深（同 props.c 的 size_walk）*/
#define DUPE_PROGRESS_EVERY 256
#define DUPE_HASH_BLOCK     (256u << 10)
#define DUPE_COMPARE_BLOCK  (1u << 20)
#define DUPE_SAMPLE_CHUNK   (64u << 10)     /* 大文件采样：头、中、尾各看这么多 */
#define DUPE_SAMPLE_FULL    (128u << 10)    /* 不超过这个大小的文件，采样一次就是全量哈希 */
#define DUPE_HASH_WORKERS   4               /* 哈希阶段的固定并发（含调用线程） */
#define DUPE_PATH_REL_MAX   1024            /* 结果里的相对路径缓冲（成员结构还是定长的） */
#define DUPE_ARENA_BLOCK    (64u << 10)

/* ------------------------------------------------------------------ */
/* 扫描                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;                    /* 相对 root（按需分配，不占每项 1KB） */
    uint64_t size;
    dev_t dev;  ino_t ino;
    int64_t mtime;                 /* 秒（「保留最旧的」用它）*/
    long mtime_ns;                 /* 纳秒：指纹要整的（成员的 fp 同盘上 stat 的比）*/
} scan_item;

typedef struct scan_arena_block {
    struct scan_arena_block *next;
    size_t used, cap;
    char data[];
} scan_arena_block;

typedef struct {
    scan_arena_block *head;
} scan_arena;

typedef struct {
    afe_app *a;
    uint64_t seq;                  /* 回来时对一下号 */
    char root[AFE_PATH_MAX];
    scan_item *items;  int n, cap;
    scan_arena paths;
    int walked, hashed;
    int full_hashed;               /* 采样筛过以后补算全量 SHA-256 的数量（单独设上限） */
    int unverified;                /* 有几份没能核对（扫描后被换掉、读不出来）：结果不算完整，明说 */
    int verified;
    bool partial, stopped, failed;
    char error[256];
    afe_ai_dupe *res;              /* 分组结果在这里攒（后台线程写它自己的这份），收尾并回任务 */
    double scan_ms, hash_ms, compare_ms;
} scan_ctx;

static void scan_free(scan_ctx *x) {
    if (!x) return;
    free(x->items);
    free(x->res);
    for (scan_arena_block *b = x->paths.head; b;) {
        scan_arena_block *next = b->next;
        free(b);
        b = next;
    }
    free(x);
}

static char *scan_arena_dup(scan_arena *arena, const char *text, size_t len) {
    scan_arena_block *b = arena->head;
    if (!b || b->cap - b->used < len + 1) {
        size_t cap = len + 1 > DUPE_ARENA_BLOCK ? len + 1 : DUPE_ARENA_BLOCK;
        b = malloc(sizeof *b + cap);
        if (!b) return NULL;
        b->next = arena->head;
        b->used = 0;
        b->cap = cap;
        arena->head = b;
    }
    char *out = b->data + b->used;
    memcpy(out, text, len);
    out[len] = 0;
    b->used += len + 1;
    return out;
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

        /* 相对路径放不进结果成员里就跳过：截断了的名字可能正好是另一个文件 */
        size_t rl = strlen(path + n + 1);
        if (rl >= DUPE_PATH_REL_MAX) { x->partial = true; continue; }

        if (x->n == x->cap) {
            int nc = x->cap ? x->cap * 2 : 4096;
            scan_item *ni = realloc(x->items, (size_t)nc * sizeof *ni);
            if (!ni) { x->partial = true; break; }
            x->items = ni;
            x->cap = nc;
        }
        scan_item *it = &x->items[x->n++];
        it->path = scan_arena_dup(&x->paths, path + n + 1, rl);   /* 去掉 root 和那道斜线 */
        if (!it->path) { x->n--; x->partial = true; break; }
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
                        const scan_item *it, uint64_t *read_bytes, double *read_ms) {
    *read_bytes = 0;
    *read_ms = 0;
    /* O_NONBLOCK：路径要是被换成了管道，开着普通方式 open 会一直等对面写过来，取消检查就到不了；
     * 普通文件不受 O_NONBLOCK 影响。开出来的对指纹核不上就跳过（fd_is_item 里的类型检查）*/
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    if (!fd_is_item(fd, it)) { close(fd); return false; }
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    double t0 = afe_diagnostics() ? afe_now_ms() : 0;
    size_t block = it->size < DUPE_HASH_BLOCK ? (size_t)it->size : DUPE_HASH_BLOCK;
    if (block < 4096) block = 4096;
    unsigned char *buf = malloc(block);
    if (!buf) { close(fd); return false; }
    bool ok = true;
    uint64_t total = 0;
    for (;;) {
        if (job && !afe_job_pause_point(job)) { ok = false; break; }
        ssize_t k = read(fd, buf, block);
        if (k < 0) { if (errno == EINTR) continue; ok = false; break; }
        if (k == 0) break;
        total += (uint64_t)k;                                /* 读的工夫里它被改长、改短了：哈希就不作数 */
        if (total > it->size) { ok = false; break; }
        CC_SHA256_Update(&ctx, buf, (size_t)k);
    }
    free(buf);
    close(fd);
    if (ok && total != it->size) ok = false;
    if (ok) CC_SHA256_Final(md, &ctx);
    *read_bytes = total;
    *read_ms = t0 ? afe_now_ms() - t0 : 0;
    return ok;
}

/* 从 off 起读满 len 字节再回来；碰到 EOF 就少读些，出错返回 -1。EINTR 重试 */
static ssize_t pread_full(int fd, unsigned char *buf, size_t len, uint64_t off) {
    size_t got = 0;
    while (got < len) {
        ssize_t k = pread(fd, buf + got, len - got, (off_t)(off + got));
        if (k < 0) { if (errno == EINTR) continue; return -1; }
        if (k == 0) break;
        got += (size_t)k;
    }
    return (ssize_t)got;
}

/* 采样：小文件一次读完整份（得到的就是全量 SHA-256），大文件只读头、中、尾三段。
 * 采样只用来筛候选：内容相同的文件采样一定相同，采样相同的再逐个算全量 SHA-256。 */
static bool file_sample(const char *path, unsigned char md[CC_SHA256_DIGEST_LENGTH], bool *whole,
                        afe_job *job, const scan_item *it, uint64_t *read_bytes, double *read_ms) {
    *whole = false;
    if (it->size <= DUPE_SAMPLE_FULL) {
        *whole = true;
        return file_sha256(path, md, job, it, read_bytes, read_ms);
    }
    *read_bytes = 0;
    *read_ms = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    if (!fd_is_item(fd, it)) { close(fd); return false; }
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    unsigned char buf[DUPE_SAMPLE_CHUNK];
    uint64_t size = it->size;
    uint64_t offs[3] = { 0, size / 2 - DUPE_SAMPLE_CHUNK / 2, size - DUPE_SAMPLE_CHUNK };
    bool ok = true, counted = false;
    double t0 = afe_diagnostics() ? afe_now_ms() : 0;
    uint64_t total = 0;
    for (int k = 0; k < 3 && ok; k++) {
        if (!afe_job_pause_point(job)) { ok = false; break; }
        uint64_t off = offs[k];
        if (off == 0 && k > 0) continue;
        size_t want = DUPE_SAMPLE_CHUNK;
        if (off + want > size) want = (size_t)(size - off);
        ssize_t got = pread_full(fd, buf, want, off);
        if (got != (ssize_t)want) { ok = false; break; }
        CC_SHA256_Update(&ctx, buf, want);
        total += (uint64_t)got;
        counted = true;
    }
    close(fd);
    if (ok) CC_SHA256_Final(md, &ctx);
    *read_bytes = counted ? total : 0;
    *read_ms = t0 ? afe_now_ms() - t0 : 0;
    return ok;
}

/* 逐字节核对两个同体积的文件（哈希撞车的最后防线）：1 相同，0 内容不同，-1 没法核对
 * （打不开、不是记下的那两份、读不了、内存不够）。没法核对的不进组，但要记进 unverified */
static int same_bytes(const char *a, const char *b, uint64_t size, afe_job *job,
                      const scan_item *ia, const scan_item *ib, scan_ctx *x) {
    double t0 = afe_diagnostics() ? afe_now_ms() : 0;
    int fa = open(a, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int fb = open(b, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    int result = -1;
    if (fa < 0 || fb < 0) goto done;
    if (!fd_is_item(fa, ia) || !fd_is_item(fb, ib)) goto done;
    unsigned char *ba = malloc(DUPE_COMPARE_BLOCK), *bb = malloc(DUPE_COMPARE_BLOCK);
    if (!ba || !bb) { free(ba); free(bb); goto done; }
    result = 1;
    uint64_t off = 0;
    while (off < size) {
        if (job && !afe_job_pause_point(job)) { result = -1; break; }   /* 叫停或没比完的没法核对 */
        size_t want = size - off < DUPE_COMPARE_BLOCK ? (size_t)(size - off) : DUPE_COMPARE_BLOCK;
        ssize_t ka = pread_full(fa, ba, want, off);
        ssize_t kb = pread_full(fb, bb, want, off);
        if (ka < 0 || kb < 0) { result = -1; break; }
        if (ka != (ssize_t)want || kb != (ssize_t)want) { result = 0; break; }   /* 读不满：长度对不上/文件变了 */
        if (memcmp(ba, bb, want) != 0) { result = 0; break; }
        off += want;
    }
    free(ba);
    free(bb);
done:
    if (fa >= 0) close(fa);
    if (fb >= 0) close(fb);
    if (t0) x->compare_ms += afe_now_ms() - t0;
    return result;
}

static int members_cmp_path(const void *a, const void *b) {
    return strcmp(((const afe_dupe_member *)a)->path, ((const afe_dupe_member *)b)->path);
}

/* t0 比 t1 早？精确到纳秒。一样早的不算更早（调用方按排好的顺序先到先得）*/
static bool fp_time_less(const afe_ai_fp *t0, const afe_ai_fp *t1) {
    return t0->mtime_s != t1->mtime_s ? t0->mtime_s < t1->mtime_s : t0->mtime_ns < t1->mtime_ns;
}

/* 同一体积段的条目：先按采样哈希筛候选，候选再按全量 SHA-256 归堆 */
typedef struct {
    scan_item *it;
    unsigned char md[CC_SHA256_DIGEST_LENGTH];
    bool ok, whole;                /* whole：md 已经是全量 SHA-256（小文件或补算过） */
    uint64_t read_bytes;
    double read_ms;
} seg_ent;

static int seg_cmp_hash(const void *a, const void *b) {
    return memcmp(((const seg_ent *)a)->md, ((const seg_ent *)b)->md, CC_SHA256_DIGEST_LENGTH);
}

static bool hash_budget_take(scan_ctx *x) {
    int used = __atomic_load_n(&x->hashed, __ATOMIC_RELAXED);
    for (;;) {
        if (used >= DUPE_SCAN_MAX_HASH) return false;
        if (__atomic_compare_exchange_n(&x->hashed, &used, used + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
}

static bool full_budget_take(scan_ctx *x) {
    int used = __atomic_load_n(&x->full_hashed, __ATOMIC_RELAXED);
    for (;;) {
        if (used >= DUPE_SCAN_MAX_HASH) return false;
        if (__atomic_compare_exchange_n(&x->full_hashed, &used, used + 1, false,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return true;
    }
}

typedef struct {
    scan_ctx *x;
    afe_job *job;
    int base;
    seg_ent *seg;
} hash_stage;

static void sample_one(void *arg, int i) {
    hash_stage *h = arg;
    scan_ctx *x = h->x;
    seg_ent *e = &h->seg[i];
    e->ok = false;
    e->read_bytes = 0;
    e->read_ms = 0;
    if (!afe_job_pause_point(h->job)) return;
    if (!hash_budget_take(x)) {
        __atomic_store_n(&x->partial, true, __ATOMIC_RELAXED);
        return;
    }
    scan_item *it = &x->items[h->base + i];
    char full[AFE_PATH_MAX + DUPE_PATH_REL_MAX];
    scan_full_path(x, it->path, full, sizeof full);
    e->it = it;
    if (file_sample(full, e->md, &e->whole, h->job, it, &e->read_bytes, &e->read_ms)) e->ok = true;
    else __atomic_add_fetch(&x->unverified, 1, __ATOMIC_RELAXED);
}

static void full_hash_one(void *arg, int i) {
    hash_stage *h = arg;
    scan_ctx *x = h->x;
    seg_ent *e = &h->seg[i];
    e->read_bytes = 0;
    e->read_ms = 0;
    if (!afe_job_pause_point(h->job)) return;
    if (!full_budget_take(x)) {
        __atomic_store_n(&x->partial, true, __ATOMIC_RELAXED);
        e->ok = false;
        return;
    }
    char full[AFE_PATH_MAX + DUPE_PATH_REL_MAX];
    scan_full_path(x, e->it->path, full, sizeof full);
    if (file_sha256(full, e->md, h->job, e->it, &e->read_bytes, &e->read_ms)) e->whole = true;
    else {
        e->ok = false;
        __atomic_add_fetch(&x->unverified, 1, __ATOMIC_RELAXED);
    }
}

static void scan_hash_diag(const seg_ent *seg, int n) {
    uint64_t bytes = 0;
    double ms = 0;
    for (int i = 0; i < n; i++) { bytes += seg[i].read_bytes; ms += seg[i].read_ms; }
    if (bytes) afe_diag_io_read(bytes, ms);
}

/* 把同一全量哈希的一段 [s, e) 逐字节核对后变成一组 */
static void scan_emit_group(scan_ctx *x, afe_ai_dupe *d, afe_job *job, seg_ent *seg, int s, int e) {
    char full[AFE_PATH_MAX + DUPE_PATH_REL_MAX], other[AFE_PATH_MAX + DUPE_PATH_REL_MAX];
    afe_dupe_member members[AFE_DUPE_MAX_MEMBERS];
    int mn = 0;
    for (int k = s; k < e && mn < AFE_DUPE_MAX_MEMBERS; k++) {
        if (!afe_job_pause_point(job)) break;   /* 核对到一半叫停：没比完的不算相同，这一组也不作数 */
        scan_item *it = seg[k].it;
        bool dup_link = false;
        for (int q = 0; q < mn && !dup_link; q++)
            dup_link = members[q].fp.dev == it->dev && members[q].fp.ino == it->ino;
        if (dup_link) continue;
        if (k > s) {
            int cmp = same_bytes(scan_full_path(x, seg[s].it->path, full, sizeof full),
                                 scan_full_path(x, it->path, other, sizeof other), it->size, job,
                                 seg[s].it, it, x);
            if (cmp < 0) { x->unverified++; continue; }   /* 没法核对：记一笔，说结果不完整 */
            if (cmp == 0) continue;                        /* 哈希撞车内容不同：不进组 */
        }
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
    if (!afe_job_pause_point(job)) { x->stopped = true; return; }
    if (mn == AFE_DUPE_MAX_MEMBERS && e - s > mn) x->partial = true;
    if (mn < 2) return;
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
    x->verified += mn;
}

/* 把扫出来的清单变成重复组：按大小分段 → 采样哈希筛候选 → 候选并行算全量 SHA-256 →
 * 同一哈希堆里逐字节核对（哈希撞车的最后防线）→ 核对都过、份数 >= 2 的成一组。
 * job：叫停的信号从这儿递进采样、哈希和逐字节核对里（大文件是一块一块读的）*/
static void scan_build_groups(scan_ctx *x, afe_ai_dupe *d, afe_job *job) {
    qsort(x->items, (size_t)x->n, sizeof(scan_item), scan_by_size);
    seg_ent *seg = malloc(sizeof(seg_ent) * (size_t)(x->n > 0 ? x->n : 1));
    if (!seg) { x->failed = true; snprintf(x->error, sizeof x->error, "内存不够，整理不了结果"); return; }
    int i = 0;
    while (i < x->n && !x->stopped && d->group_n < AFE_DUPE_MAX_GROUPS) {
        int j = i;                                        /* 同一体积的一段 [i, j) */
        while (j < x->n && x->items[j].size == x->items[i].size) j++;
        if (j - i < 2) { i = j; continue; }
        if (x->hashed >= DUPE_SCAN_MAX_HASH) {
            __atomic_store_n(&x->partial, true, __ATOMIC_RELAXED);
            break;
        }

        /* 采样：每个候选文件只算一次内容哈希。小文件这一步就是全量 SHA-256。 */
        hash_stage hs = { x, job, i, seg };
        int workers = j - i < DUPE_HASH_WORKERS ? j - i : DUPE_HASH_WORKERS;
        double hash_t0 = afe_diagnostics() ? afe_now_ms() : 0;
        afe_parallel_for(workers, j - i, sample_one, &hs);
        if (hash_t0) x->hash_ms += afe_now_ms() - hash_t0;
        if (!afe_job_pause_point(job)) { x->stopped = true; break; }   /* 半截的结果不作数 */
        scan_hash_diag(seg, j - i);

        int sn = 0;
        for (int k = 0; k < j - i; k++)
            if (seg[k].ok) { if (sn != k) seg[sn] = seg[k]; sn++; }
        qsort(seg, (size_t)sn, sizeof(seg_ent), seg_cmp_hash);

        int s = 0;
        while (s < sn && d->group_n < AFE_DUPE_MAX_GROUPS) {
            int e = s + 1;                                /* 同一采样哈希的一段 [s, e) */
            while (e < sn && !memcmp(seg[s].md, seg[e].md, sizeof seg[s].md)) e++;
            int sample_end = e;
            if (e - s >= 2) {
                if (!seg[s].whole) {
                    /* 采样只筛候选：同一采样段的文件再并行算全量 SHA-256 */
                    hash_stage fs = { x, job, 0, seg + s };
                    int fw = e - s < DUPE_HASH_WORKERS ? e - s : DUPE_HASH_WORKERS;
                    double full_t0 = afe_diagnostics() ? afe_now_ms() : 0;
                    afe_parallel_for(fw, e - s, full_hash_one, &fs);
                    if (full_t0) x->hash_ms += afe_now_ms() - full_t0;
                    if (!afe_job_pause_point(job)) { x->stopped = true; break; }
                    scan_hash_diag(seg + s, e - s);
                    int fn = 0;
                    for (int k = s; k < e; k++)
                        if (seg[k].ok) { if (s + fn != k) seg[s + fn] = seg[k]; fn++; }
                    e = s + fn;
                    qsort(seg + s, (size_t)fn, sizeof(seg_ent), seg_cmp_hash);
                }
                int h = s;
                while (h < e && d->group_n < AFE_DUPE_MAX_GROUPS) {
                    int he = h + 1;                       /* 同一全量哈希的一段 [h, he) */
                    while (he < e && !memcmp(seg[h].md, seg[he].md, sizeof seg[h].md)) he++;
                    if (he - h >= 2) scan_emit_group(x, d, job, seg, h, he);
                    if (x->stopped) break;
                    h = he;
                }
            }
            if (x->stopped) break;
            s = sample_end;
        }
        if (x->stopped) break;
        if (d->group_n >= AFE_DUPE_MAX_GROUPS) __atomic_store_n(&x->partial, true, __ATOMIC_RELAXED);
        i = j;
    }
    free(seg);
}

/* 扫描结果不完整时的那句话：到上限的、没能核对的，有哪个说哪个 */
void dupe_scan_caveat(const afe_ai_dupe *d, char *out, size_t cap) {
    size_t o = (size_t)snprintf(out, cap, "%s", d->partial_scan ? "（扫描到上限，结果可能不完整）" : "");
    if (d->unverified_scan && o + 1 < cap)
        snprintf(out + o, cap - o, "%s（有的文件没能核对，结果可能不完整）", o ? " " : "");
}

static void scan_work(afe_job *j) {
    scan_ctx *x = j->user;
    double t0 = afe_diagnostics() ? afe_now_ms() : 0;
    scan_walk(x, j);
    if (t0) x->scan_ms = afe_now_ms() - t0;
    if (x->stopped || x->failed) return;
    /* 分组结果攒在后台自己的快照里（任务只在界面线程上碰），收尾并回去 */
    x->res = calloc(1, sizeof *x->res);
    if (!x->res) { x->failed = true; snprintf(x->error, sizeof x->error, "内存不够"); return; }
    scan_build_groups(x, x->res, j);
    if (t0) afe_diag_dupe(x->walked, x->hashed, x->verified, x->unverified,
                          x->partial, x->scan_ms, x->hash_ms, x->compare_ms);
}

static void scan_done(afe_job *j) {
    scan_ctx *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    afe_ai_dupe *d = ai && ai->dupe && ai->dupe->seq == x->seq ? ai->dupe : NULL;
    if (d) {
        d->dbg_walked = x->walked;
        d->dbg_hashed = x->hashed;
        d->dbg_full = x->full_hashed;
        d->dbg_verified = x->verified;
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
            dupe_scan_caveat(d, caveat, sizeof caveat);
            if (d->group_n == 0) {
                d->state = AFE_DUPE_DONE;
                snprintf(d->message, sizeof d->message, "没有发现完全重复的文件%s", caveat);
            } else {
                /* 有结果：先问 AI 每组保留哪份（没启用、摘要装不下、起不了任务都直接进预览，本地默认照旧）*/
                d->selected = dupe_count_selected(d);
                if (afe_ai_ready(a) && dupe_advise_start(a, d)) {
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

/* 给任务起一个后台扫描（dfd 由 scan_walk 自己开）。起不了线程返回 false，调用方负责提示 */
bool dupe_scan_start(afe_app *a, afe_ai_dupe *d) {
    scan_ctx *x = calloc(1, sizeof *x);
    if (!x) return false;
    x->a = a;
    x->seq = d->seq;
    snprintf(x->root, sizeof x->root, "%s", d->root);
    afe_job *j = afe_job_run(a, AFE_JOB_DUPE, scan_work, scan_done, x, "正在查找重复文件");
    if (!j) { scan_free(x); return false; }
    j->wake_ms = DUPE_WAKE_MS;
    afe_job_set_detail(j, d->root);
    afe_job_set_target(j, 0, d->root);
    a->ai->dupe_job = j;
    return true;
}
