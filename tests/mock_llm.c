/*
 * afe-mock-llm —— 自测用的假模型服务（tests/mock_llm.c）
 *
 * 用法：afe-mock-llm <端口> <日志目录>
 *   端口填 0：自己挑一个空着的端口，把它打印到标准输出（自测从管道里读）。
 *   只听 127.0.0.1，别的机器连不上。一次只接一个请求。
 *
 * 它长得同一个 OpenAI 兼容的接口：POST /v1/chat/completions，Authorization: Bearer …。
 * 怎么回答，看请求里的模型名（设置里把模型填成下面这些就行）：
 *   mock-ok              给每个文件加一个「AI-」前缀（扩展名不动）
 *   mock-noext           新名字丢了扩展名：程序该自己补回去
 *   mock-same            每个文件都不改
 *   mock-foldsame        文件夹不改，别的加前缀（模型觉得文件夹的名字已经够清楚）
 *   mock-foldext         文件夹的新名字去掉了「扩展名」（proj.backup → AI-proj）：文件夹没有扩展名的说法，该照常改
 *   mock-empty           operations 是空的
 *   mock-fenced         JSON 是对的，只是包在 ```json … ``` 里（模型爱这么干）：程序该剥掉这一层照常用
 *   mock-think          回答前头带着一段 <think>…</think> 的思考（MiniMax 的 M 系列就这样），思考里还有一个空的清单
 *   mock-prose          JSON 是对的，只是前后各有一句客套话，没有代码块
 *   mock-extra          JSON 是对的，只是多写了几个没约定的字段：程序不去读它们，方案照常用
 *   mock-badjson         回的不是 JSON
 *   mock-truncated       JSON 说到一半断了
 *   mock-unknown-action  第一条的动作是 delete
 *   mock-wrong-type      第一条的 target_name 是个数字
 *   mock-unknown-id      用了一个清单里没有的编号
 *   mock-dup-id          同一个文件出现两次
 *   mock-escape          新名字想跑到别处去（../、/ 开头、带斜杠）
 *   mock-dup             头两个文件起了同一个名字
 *   mock-swap            头两个文件互换名字（a 改成 b、b 改成 a）：一个环
 *   mock-blank           回答是空的
 *   mock-echokey         回答没问题，只是把收到的密钥原样写进了理由里：看程序抹不抹得掉
 *   mock-existing        头一个文件改成第二个文件现在的名字（只有一个文件时改成「已存在.txt」）
 *   mock-401             状态码 401。回答里把收到的密钥原样带回来，看程序抹不抹得掉
 *   mock-429 / mock-500  状态码是这些
 *   mock-baseerr         状态码 200，错误写在 base_resp 里（MiniMax 自己的错法）
 *   mock-redirect        302，想让程序跳到别的地址去
 *   mock-md             给声明式技能用的：回答是一份纯 Markdown 正文
 *   mock-echo           也给声明式技能用的：把收到的 user 消息原样带回答案里——
 *                        自测好断言「发给模型的就是渲染后的模板」（从剪贴板、生成的 .md 里对答案）。
 *                        user 的 content 是数组（带图的请求）也认：取数组里 text 那一项
 *   mock-organize        整理任务：先建一个「文档」文件夹，再把 a.txt、notes.md 挪进去
 *   mock-organize-escape 整理任务：move 的 target_dir 带着路径（sub/逃出去），整份方案该被拒
 *   mock-organize-full  整理任务：建「文本」「数据」「其他」三个文件夹，把清单里的文件按扩展名都挪进去
 *                        （条数比清单里的项多；清单多的分几批问，文件夹只在头一批里建）
 *   mock-dupe-keep       重复清理：第 1 组保「sub/a-copy.txt」、第 2 组保「b.txt」（配 selftest 的夹具）
 *   mock-dupe-bad        重复清理：建议全都不合格（组里没有的文件、不存在的组、缺字段），程序该当它没说
 *   mock-dupe-last       重复清理：每组保留分组摘要里列在最后的那一份（摘要里没列的组不提）
 *   mock-filter          自然语言筛选：回一个「扩展名 pdf」的条件 JSON
 *   mock-filter-late     同上，只是先睡 1.5 秒再回（测「等回答的时候用户切到了别的页签」）
 *   mock-filter-bad      自然语言筛选：回一堆不认识的词，程序该原地报错、列表一个不动
 *   mock-slow            睡 6 秒再回答，对方先断了就提前收手（测超时、取消）
 *   别的                 同 mock-ok
 *
 * 请求里带 "stream":true 的（面板上的技能对话都走流式）：回答照旧按模型名拼，
 * 只是改成 SSE 那套发出去——text/event-stream，正文切成几小段，一段一个
 * data: 事件，中间歇 120 毫秒，收尾 [DONE]。程序该一段一段收到、拼回原样。
 * requests.log 的行尾带上 stream=yes 好让自测断言。
 *
 * 每个请求在日志目录里记两样：requests.log 一行（第几个、模型名、带没带 Authorization、正文多长），
 * <n>.json 是请求的正文（自测核对发了什么）。Authorization 的值不记。
 */
#include <arpa/inet.h>
#include <stdbool.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_BODY (8u << 20)
#define MAX_FILES 256

typedef struct { char id[64]; char name[1024]; bool is_dir; } file_item;

static size_t put(char *dst, size_t cap, size_t o, const char *src) {
    if (o >= cap) return o;
    size_t n = strlen(src);
    if (n >= cap - o) n = cap - o - 1;
    memcpy(dst + o, src, n);
    dst[o + n] = 0;
    return o + n;
}

/* 把一段文字写成 JSON 的字符串（不带两头的引号）*/
static size_t json_escape(char *dst, size_t cap, size_t o, const char *src) {
    for (; *src; src++) {
        unsigned char c = (unsigned char)*src;
        if (o + 8 >= cap) break;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (c == '\r') { dst[o++] = '\\'; dst[o++] = 'r'; }
        else if (c == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
        else if (c < 0x20) o += (size_t)snprintf(dst + o, cap - o, "\\u%04x", c);
        else dst[o++] = (char)c;
    }
    dst[o] = 0;
    return o;
}

/* 请求正文里的转义去掉一层，好按明文找东西（自测用的名字里没有引号和反斜杠，够用了）*/
static void unescape(char *s) {
    char *w = s;
    for (char *r = s; *r;) {
        if (*r == '\\' && r[1]) {
            r++;
            switch (*r) {
            case 'n': *w++ = '\n'; break;
            case 't': *w++ = '\t'; break;
            case 'r': *w++ = '\r'; break;
            case 'b': *w++ = '\b'; break;
            case 'f': *w++ = '\f'; break;
            case 'u': {                               /* \uXXXX：测试用不着，写个问号占位 */
                int k = 0;
                while (k < 4 && r[1] && w - s < MAX_BODY) { r++; k++; }
                *w++ = '?';
                break;
            }
            default: *w++ = *r;
            }
            r++;
        } else *w++ = *r++;
    }
    *w = 0;
}

/* 从请求正文里找出文件清单（file_id、name 成对出现的地方）*/
static int files_in(char *body, file_item *out, int max) {
    unescape(body);
    /* 只看用户那一段：系统提示里也写着一行示例（file_id f001），不能把它当成文件 */
    const char *user = strstr(body, "\"role\":\"user\"");
    int n = 0;
    const char *p = user ? user : body;
    while (n < max && (p = strstr(p, "\"file_id\":\""))) {
        p += strlen("\"file_id\":\"");
        const char *e = strchr(p, '"');
        const char *np = e ? strstr(e, "\"name\":\"") : NULL;
        if (!e || !np) break;
        np += strlen("\"name\":\"");
        const char *ne = strchr(np, '"');
        if (!ne) break;
        size_t len = (size_t)(e - p);
        if (len >= sizeof out[0].id) len = sizeof out[0].id - 1;
        memcpy(out[n].id, p, len);
        out[n].id[len] = 0;
        len = (size_t)(ne - np);
        if (len >= sizeof out[0].name) len = sizeof out[0].name - 1;
        memcpy(out[n].name, np, len);
        out[n].name[len] = 0;
        /* 清单里每一项后面紧跟着它的种类：是文件夹还是文件（新名字的规矩不一样）*/
        out[n].is_dir = false;
        const char *ks = strstr(ne, "\"kind\":\"");
        if (ks && ks - ne < 8) {
            ks += strlen("\"kind\":\"");
            const char *ke = strchr(ks, '"');
            out[n].is_dir = ke && (size_t)(ke - ks) == strlen("文件夹") && !memcmp(ks, "文件夹", ke - ks);
        }
        n++;
        p = ne;
    }
    return n;
}

static void strip_ext(char *name) {
    char *dot = strrchr(name, '.');
    if (dot && dot != name && dot[1]) *dot = 0;
}

/* 模型的回答（content 里那一段）：一份方案，或者某种坏掉的东西 */
static void make_plan(char *plan, size_t cap, const char *model, const file_item *files, int n, const char *key) {
    if (!strcmp(model, "mock-md")) {                 /* 声明式技能用：回答就是一份 Markdown 正文 */
        snprintf(plan, cap, "# 转换结果\n\n这是 mock-md 转换出来的 Markdown 文档。");
        return;
    }
    /* 整理任务的回答：先建一个「文档」文件夹，再把两个文本文件挪进去（按名字找，不赌清单顺序）。
     * mock-organize-escape 的 target_dir 带着路径：整份方案该被拒掉 */
    if (!strcmp(model, "mock-organize") || !strcmp(model, "mock-organize-escape")) {
        if (!strcmp(model, "mock-organize-escape")) {
            snprintf(plan, cap,
                     "{\"operations\":[{\"action\":\"move\",\"file_id\":\"%s\",\"target_dir\":\"sub/逃出去\",\"reason\":\"乱来\"}]}",
                     n ? files[0].id : "f001");
            return;
        }
        size_t o = put(plan, cap, 0, "{\"operations\":[{\"action\":\"mkdir\",\"target_name\":\"文档\",\"reason\":\"按用途归组\"}");
        static const char *const want[] = { "a.txt", "notes.md" };
        for (int i = 0; i < n; i++)
            for (int k = 0; k < 2; k++)
                if (!strcmp(files[i].name, want[k])) {
                    char op[220];
                    snprintf(op, sizeof op,
                             ",{\"action\":\"move\",\"file_id\":\"%s\",\"target_dir\":\"文档\",\"reason\":\"文本归到文档\"}",
                             files[i].id);
                    o = put(plan, cap, o, op);
                }
        put(plan, cap, o, "]}");
        return;
    }
    /* 整理任务：不是文件夹的都按扩展名挪进三个文件夹（文本、数据、其他）。条数比清单里的项还多：
     * 「建几个文件夹、把东西都挪进去」是整理里最平常的方案。文件夹只在头一批里建（清单头一项的编号是 f001
     * 的就是头一批），后面几批只挪——不然每一批都要建同一批文件夹，方案里就撞了 */
    if (!strcmp(model, "mock-organize-full")) {
        size_t o = put(plan, cap, 0, "{\"operations\":[");
        bool any = false;
        if (n > 0 && !strcmp(files[0].id, "f001")) {
            o = put(plan, cap, o, "{\"action\":\"mkdir\",\"target_name\":\"文本\",\"reason\":\"按种类归组\"},"
                                  "{\"action\":\"mkdir\",\"target_name\":\"数据\",\"reason\":\"按种类归组\"},"
                                  "{\"action\":\"mkdir\",\"target_name\":\"其他\",\"reason\":\"按种类归组\"}");
            any = true;
        }
        for (int i = 0; i < n; i++) {
            if (files[i].is_dir) continue;
            const char *dot = strrchr(files[i].name, '.');
            const char *dir = !dot ? "其他" : !strcmp(dot, ".txt") || !strcmp(dot, ".md") ? "文本"
                                 : !strcmp(dot, ".csv") ? "数据" : "其他";
            char op[256];
            snprintf(op, sizeof op, "%s{\"action\":\"move\",\"file_id\":\"%s\",\"target_dir\":\"%s\",\"reason\":\"按种类归组\"}",
                     any ? "," : "", files[i].id, dir);
            o = put(plan, cap, o, op);
            any = true;
        }
        put(plan, cap, o, "]}");
        return;
    }
    /* 重复清理的保留建议：mock-dupe-keep 按夹具点名保哪份；mock-dupe-bad 全都不合格，
     * 程序该当它没说（用本地默认：每组保最旧的） */
    if (!strcmp(model, "mock-dupe-keep") || !strcmp(model, "mock-dupe-bad")) {
        if (!strcmp(model, "mock-dupe-keep"))
            snprintf(plan, cap,
                     "{\"keep\":[{\"group\":1,\"file\":\"sub/a-copy.txt\"},{\"group\":2,\"file\":\"b.txt\"}]}");
        else
            snprintf(plan, cap,
                     "{\"keep\":[{\"group\":1,\"file\":\"组里没有的.txt\"},{\"group\":9,\"file\":\"哪儿来的\"},{\"group\":2}]}");
        return;
    }
    /* 自然语言筛选：mock-filter 回一个能用的条件；mock-filter-bad 全是认不得的词 */
    if (!strcmp(model, "mock-filter") || !strcmp(model, "mock-filter-late") || !strcmp(model, "mock-filter-bad")) {
        snprintf(plan, cap, strcmp(model, "mock-filter-bad")
                     ? "{\"type\":\"any\",\"extension\":\"pdf\",\"size\":\"any\",\"date\":\"any\"}"
                     : "{\"type\":\"galaxy\",\"size\":\"hugemusic\",\"date\":\"last dynasty\",\"extension\":\"/etc/\"}");
        return;
    }
    bool extra = !strcmp(model, "mock-extra");
    size_t o = put(plan, cap, 0, extra ? "{\"说明\":\"\",\"operations\":[" : "{\"operations\":[");
    if (!strcmp(model, "mock-empty")) { put(plan, cap, o, "]}"); return; }
    if (!strcmp(model, "mock-badjson")) { put(plan, cap, 0, "这不是 JSON，只是一段话。"); return; }
    if (!strcmp(model, "mock-truncated")) {
        snprintf(plan, cap, "{\"operations\":[{\"action\":\"rename\",\"file_id\":\"%s\",\"target_name\":\"说到一半", n ? files[0].id : "f001");
        return;
    }
    bool dup_id = !strcmp(model, "mock-dup-id");
    int count = dup_id ? (n ? 2 : 0) : (n ? n : 0);                  /* 同一个文件写两遍 */
    int first = 1;
    for (int i = 0; i < count; i++) {
        const file_item *f = &files[dup_id ? 0 : i];
        char to[1100], id[64], action[16] = "rename";
        bool numeric = false;
        snprintf(to, sizeof to, "AI-%s", f->name);
        snprintf(id, sizeof id, "%s", f->id);
        if (!strcmp(model, "mock-noext")) strip_ext(to);
        else if (!strcmp(model, "mock-same")) snprintf(to, sizeof to, "%s", f->name);
        else if (!strcmp(model, "mock-foldsame") && f->is_dir) snprintf(to, sizeof to, "%s", f->name);
        else if (!strcmp(model, "mock-foldext") && f->is_dir) strip_ext(to);
        else if (!strcmp(model, "mock-escape")) {
            if (i == 0) snprintf(to, sizeof to, "../逃出去-%s", files[0].name);
            else if (i == 1) snprintf(to, sizeof to, "/tmp/绝对路径-%s", files[1].name);
            else if (i == 2) snprintf(to, sizeof to, "a/b-%s", files[2].name);
        } else if (!strcmp(model, "mock-dup") && i < 2) {
            snprintf(to, sizeof to, "重复的名字%d.txt", 1);         /* 两个一样 */
        } else if (!strcmp(model, "mock-swap") && i < 2 && n > 1) {
            snprintf(to, sizeof to, "%s", files[1 - i].name);        /* 互换 */
        } else if (!strcmp(model, "mock-existing") && i == 0) {
            /* 改成另一个文件的现在的名字：先找扩展名相同的那一个（扩展名不同的话程序按「扩展名变了」拦，
             * 测不到「名字被占」这一条）*/
            int j = 0;
            for (int k = 1; k < n; k++) {
                const char *de = strrchr(files[k].name, '.'), *d0 = strrchr(files[0].name, '.');
                if (de && d0 && !strcmp(de, d0)) { j = k; break; }
            }
            if (!j && n > 1) j = 1;
            if (j) snprintf(to, sizeof to, "%s", files[j].name);
            else snprintf(to, sizeof to, "%s", "已存在.txt");
        }
        if (i == 0 && !strcmp(model, "mock-unknown-action")) snprintf(action, sizeof action, "delete");
        if (i == 0 && !strcmp(model, "mock-unknown-id")) snprintf(id, sizeof id, "f999");
        if (i == 0 && !strcmp(model, "mock-wrong-type")) numeric = true;
        o = put(plan, cap, o, first ? "" : ",");
        first = 0;
        char head[160];
        snprintf(head, sizeof head, "{\"action\":\"%s\",\"file_id\":\"%s\",\"target_name\":", action, id);
        o = put(plan, cap, o, head);
        if (numeric) o = put(plan, cap, o, "123");
        else { o = put(plan, cap, o, "\""); o = json_escape(plan, cap, o, to); o = put(plan, cap, o, "\""); }
        o = put(plan, cap, o, ",\"reason\":\"");
        if (!strcmp(model, "mock-echokey") && key) {               /* 把密钥带回来 */
            o = put(plan, cap, o, "你发来的密钥是 ");
            o = json_escape(plan, cap, o, key);
            o = put(plan, cap, o, "，收好");
        } else o = put(plan, cap, o, "测试给出的理由");
        o = put(plan, cap, o, "\"");
        o = put(plan, cap, o, extra ? ",\"confidence\":0.9,\"备注\":\"\"}" : "}");
    }
    o = put(plan, cap, o, extra ? "],\"多余\":{\"a\":[1,2,3]}}" : "]}");
    if (!strcmp(model, "mock-fenced") || !strcmp(model, "mock-think") || !strcmp(model, "mock-prose")) {
        static char inner[1u << 18];                         /* 外面再包一层 */
        memcpy(inner, plan, strlen(plan) + 1 > sizeof inner ? sizeof inner : strlen(plan) + 1);
        if (!strcmp(model, "mock-fenced"))
            snprintf(plan, cap, "好的，这是我的建议：\n```json\n%s\n```\n希望有帮助！", inner);
        else if (!strcmp(model, "mock-think"))
            snprintf(plan, cap, "<think>\n用户要改名。先想想格式：{\"operations\":[]}……不对，得一条一条列出来。\n</think>\n%s", inner);
        else
            snprintf(plan, cap, "好的，这是我的建议：\n%s\n希望有帮助！", inner);
    }
}

static int write_all(int fd, const char *s, size_t n) {
    while (n) {
        ssize_t w = write(fd, s, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

static const char *status_text(int code) {
    switch (code) {
    case 200: return "OK";
    case 302: return "Found";
    case 401: return "Unauthorized";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    default: return "OK";
    }
}

static void respond(int fd, int status, const char *body, const char *extra) {
    char head[1024];
    int hl = snprintf(head, sizeof head,
                      "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n%s\r\n",
                      status, status_text(status), strlen(body), extra ? extra : "");
    (void)write_all(fd, head, (size_t)hl);
    (void)write_all(fd, body, strlen(body));
}

/* 从请求正文里把 user 那条消息抽出来（声明式技能的对答案用）。messages 里 user 排在 system
 * 后面，取最后一个 "content":"；带图的那套（技能的 input=image）user 的 content 是个数组，
 * 文字写在数组里 "text" 那一项——两个都找一遍，取靠后的那个。字符串的边界按 JSON 的规矩认：
 * 反斜杠护住的引号不算到头，路上的转义顺手还原。找不到返回 false */
static bool user_message_of(const char *body, char *out, size_t cap) {
    const char *p = NULL;
    for (const char *q = body; (q = strstr(q, "\"content\":\"")) != NULL; q++) p = q + 11;
    const char *tp = NULL;
    for (const char *q = body; (q = strstr(q, "\"text\":\"")) != NULL; q++) tp = q + 8;
    if (tp && (!p || tp > p)) p = tp;                 /* content 是数组：文字在 "text" 里，它更靠后 */
    if (!p) return false;
    size_t o = 0;
    for (; *p && o + 1 < cap; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
            case 'n': out[o++] = '\n'; break;
            case 't': out[o++] = '\t'; break;
            case 'r': out[o++] = '\r'; break;
            case 'b': out[o++] = '\b'; break;
            case 'f': out[o++] = '\f'; break;
            case 'u': {                               /* \uXXXX：测试用不着，写个问号占位 */
                int k = 0;
                while (k < 4 && p[1] && o + 1 < cap) { p++; k++; }
                out[o++] = '?';
                break;
            }
            default: out[o++] = *p;                   /* "、\\、\/ 都落在这里 */
            }
        } else if (*p == '"') break;                  /* 没护住的引号：消息到头了 */
        else out[o++] = *p;
    }
    out[o] = 0;
    return true;
}

/* 流式回答（stream:true 的请求）：回答切成几小段，一段一个 data: 事件，
 * 中间歇 120 毫秒，收尾 finish_reason 和 [DONE]。切段不拆一个汉字（UTF-8 的
 * 后续字节不切开），每段单独转义成 JSON 再放进事件里 */
static void respond_stream(int fd, const char *plan) {
    static char esc[1u << 13];
    char ev[(1u << 13) + 256];
    (void)write_all(fd, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n",
                    strlen("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n"));
    (void)write_all(fd, "data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n",
                    strlen("data: {\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}\n\n"));
    size_t total = strlen(plan);
    int pieces = (int)((total + 4095) / 4096);
    if (pieces < 6) pieces = 6;
    size_t step = total / (size_t)pieces + 1;
    for (size_t at = 0; at < total; ) {
        size_t end = at + step;
        if (end > total) end = total;
        while (end < total && ((unsigned char)plan[end] & 0xC0) == 0x80) end++;   /* 不切开一个汉字 */
        if (end > at + 4095) end = at + 4095;                                    /* 单段别太大，缓冲好安排 */
        char piece[4096];
        memcpy(piece, plan + at, end - at);
        piece[end - at] = 0;
        json_escape(esc, sizeof esc, 0, piece);
        int n = snprintf(ev, sizeof ev, "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"%s\"}}]}\n\n", esc);
        (void)write_all(fd, ev, (size_t)n);
        usleep(120000);
        at = end;
    }
    char fin[256];                                    /* 收尾事件带着 token 用量（程序该记下来）*/
    int fn = snprintf(fin, sizeof fin,
                      "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}],"
                      "\"usage\":{\"prompt_tokens\":%d,\"completion_tokens\":%d,\"total_tokens\":%d}}\n\n",
                      (int)(total / 3 + 8), (int)(total / 2 + 1), (int)(total / 3 + total / 2 + 9));
    (void)write_all(fd, fin, (size_t)fn);
    (void)write_all(fd, "data: [DONE]\n\n", strlen("data: [DONE]\n\n"));
}

/* 往建议里接一条「第 group 组保留 file」*/
static size_t dupe_emit(char *plan, size_t cap, size_t o, bool *first, int group, const char *file) {
    char one[1200];
    snprintf(one, sizeof one, "%s{\"group\":%d,\"file\":\"%s\"}", *first ? "" : ",", group, file);
    *first = false;
    return put(plan, cap, o, one);
}

/* 重复清理的保留建议（mock-dupe-last）：每组保留摘要里列在最后的那一份。摘要里没列出来的组
 * 它没看见，自然不提（配 selftest 里「摘要太长」的场景）。files_in 已经把正文里的转义去掉了，
 * 这儿按行认「第 N 组」和「- 路径」*/
static void dupe_last_plan(const char *body, char *plan, size_t cap) {
    static char copy[1u << 18];
    snprintf(copy, sizeof copy, "%s", body);
    size_t o = put(plan, cap, 0, "{\"keep\":[");
    int group = 0;
    bool first = true;
    char last[1024] = "";
    for (char *save = NULL, *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        int g;
        if (sscanf(line, "第 %d 组", &g) == 1) {
            if (last[0]) o = dupe_emit(plan, cap, o, &first, group, last);   /* 上一组到头了 */
            group = g;
            last[0] = 0;
        } else if (!strncmp(line, "- ", 2)) {
            snprintf(last, sizeof last, "%s", line + 2);
        }
    }
    if (last[0]) o = dupe_emit(plan, cap, o, &first, group, last);           /* 最后一组后面没有下一个标题了 */
    put(plan, cap, o, "]}");
}

static void handle(int fd, const char *logdir, FILE *log, int seq, int port) {
    struct timeval tv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    static char buf[MAX_BODY + 1];
    size_t n = 0;
    size_t body_at = 0, body_len = 0;
    bool got_head = false;
    for (;;) {
        if (n >= MAX_BODY) break;
        ssize_t r = recv(fd, buf + n, MAX_BODY - n, 0);
        if (r <= 0) break;
        n += (size_t)r;
        buf[n] = 0;
        if (!got_head) {
            char *end = strstr(buf, "\r\n\r\n");
            if (!end) continue;
            got_head = true;
            body_at = (size_t)(end + 4 - buf);
            char *cl = strcasestr(buf, "Content-Length:");
            body_len = cl ? (size_t)strtoul(cl + 15, NULL, 10) : 0;
        }
        if (got_head && n - body_at >= body_len) break;
    }
    char *body = buf + body_at;
    buf[n] = 0;

    /* 请求头里的几样：Authorization（只看有没有，值不记进日志）、模型名 */
    char model[128] = "", auth[1024] = "";
    char *mp = strcasestr(body, "\"model\":\"");
    if (mp) {
        mp += strlen("\"model\":\"");
        char *me = strchr(mp, '"');
        size_t len = me ? (size_t)(me - mp) : 0;
        if (len >= sizeof model) len = sizeof model - 1;
        memcpy(model, mp, len);
        model[len] = 0;
    }
    char *ap = strcasestr(buf, "\nAuthorization:");
    if (ap) {
        ap += 15;
        while (*ap == ' ') ap++;
        char *ae = strstr(ap, "\r\n");
        size_t len = ae ? (size_t)(ae - ap) : 0;
        if (len >= sizeof auth) len = sizeof auth - 1;
        memcpy(auth, ap, len);
        auth[len] = 0;
    }
    /* 请求的正文原样记下来（下面找文件清单的时候会把正文里的转义去掉一层，所以要先记）*/
    char path[2048];
    snprintf(path, sizeof path, "%s/%d.json", logdir, seq);
    FILE *f = fopen(path, "w");
    if (f) { fwrite(body, 1, body_len, f); fclose(f); }
    bool want_stream = strstr(body, "\"stream\":true") != NULL;   /* 流式的请求（趁转义还原前看一眼）*/
    /* user 那条消息要趁转义还在的时候抽出来：files_in 马上会把 body 里的转义就地还原 */
    static char echo_user[1u << 19];
    bool have_user = user_message_of(body, echo_user, sizeof echo_user);
    file_item files[MAX_FILES];
    int nf = files_in(body, files, MAX_FILES);
    fprintf(log, "#%d model=%s auth=%s len=%zu files=%d%s\n", seq, model, auth[0] ? "yes" : "no", body_len, nf,
            want_stream ? " stream=yes" : "");
    fflush(log);

    const char *key = auth;                   /* Bearer 后面那一段 */
    if (!strncasecmp(key, "Bearer ", 7)) key += 7;
    char plan[1u << 18];
    if (!strcmp(model, "mock-echo")) {                /* 声明式技能：答案就是收到的 user 消息 */
        snprintf(plan, sizeof plan, "%s", have_user ? echo_user : "（mock-echo 没认出 user 消息）");
    } else if (!strcmp(model, "mock-dupe-last")) {   /* 重复清理：看摘要里列了什么，按那个回答 */
        dupe_last_plan(body, plan, sizeof plan);
    } else {
        make_plan(plan, sizeof plan, model, files, nf, key);
    }
    if (!strcmp(model, "mock-blank")) {
        respond(fd, 200, "{\"id\":\"mock\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\","
                         "\"content\":\"\"},\"finish_reason\":\"stop\"}]}", NULL);
        return;
    }
    /* 睡一会儿再回答：mock-slow 6 秒，mock-filter-late 1.5 秒（够自测在这个请求还在路上的时候做点别的）。
     * 对方等不及把连接断了就提前收手：这个服务一次只接一个请求，别拖着后面的场景 */
    int slow_ms = !strcmp(model, "mock-slow") ? 6000 : !strcmp(model, "mock-filter-late") ? 1500 : 0;
    if (slow_ms) {
        for (int ms = 0; ms < slow_ms; ms += 100) {
            char peek;
            usleep(100000);
            if (recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT) == 0) break;
        }
    }
    if (!strcmp(model, "mock-401")) {
        char out[2048], msg[1200];
        const char *key = auth;
        if (!strncasecmp(key, "Bearer ", 7)) key += 7;
        snprintf(msg, sizeof msg, "login fail: 密钥不对（你发来的是 %s）", key);
        json_escape(out, sizeof out, 0, msg);
        char resp[2400];
        snprintf(resp, sizeof resp, "{\"type\":\"error\",\"error\":{\"type\":\"authorized_error\",\"message\":\"%s\"}}", out);
        respond(fd, 401, resp, NULL);
        return;
    }
    if (!strcmp(model, "mock-429")) { respond(fd, 429, "{\"error\":{\"message\":\"rate limit exceeded，请求太频繁了\"}}", NULL); return; }
    if (!strcmp(model, "mock-500")) { respond(fd, 500, "{\"error\":{\"message\":\"internal error\"}}", NULL); return; }
    if (!strcmp(model, "mock-redirect")) {
        char loc[256];
        snprintf(loc, sizeof loc, "Location: http://127.0.0.1:%d/别的地方/chat/completions\r\n", port);
        respond(fd, 302, "{}", loc);
        return;
    }
    if (!strcmp(model, "mock-baseerr")) {
        respond(fd, 200, "{\"base_resp\":{\"status_code\":1004,\"status_msg\":\"invalid api key\"}}", NULL);
        return;
    }
    if (want_stream) {                                /* 流式：同样的回答，切成 SSE 一段一段发 */
        respond_stream(fd, plan);
        return;
    }
    /* 回答的正文是另一段 JSON：整段转义以后放进 content */
    static char esc[1u << 19], resp[1u << 19];
    json_escape(esc, sizeof esc, 0, plan);
    size_t o = put(resp, sizeof resp, 0,
                   "{\"id\":\"mock\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":\"");
    o = put(resp, sizeof resp, o, esc);
    if (!strcmp(model, "mock-truncated"))
        o = put(resp, sizeof resp, o, "\"},\"finish_reason\":\"length\"}],\"usage\":{\"prompt_tokens\":9,\"completion_tokens\":9,\"total_tokens\":18}}");
    else
        o = put(resp, sizeof resp, o, "\"},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,\"total_tokens\":2}}");
    (void)o;
    respond(fd, 200, resp, NULL);
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "用法：afe-mock-llm <端口> <日志目录>\n"); return 2; }
    signal(SIGPIPE, SIG_IGN);
    (void)mkdir(argv[2], 0700);

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);     /* 只听本机 */
    addr.sin_port = htons((uint16_t)atoi(argv[1]));
    if (bind(s, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(s, 16) != 0) { perror("bind/listen"); return 1; }
    socklen_t len = sizeof addr;
    (void)getsockname(s, (struct sockaddr *)&addr, &len);
    int port = ntohs(addr.sin_port);
    printf("%d\n", port);
    fflush(stdout);

    char logpath[2048];
    snprintf(logpath, sizeof logpath, "%s/requests.log", argv[2]);
    /* 追加着写（O_APPEND）：自测会把这个日志截成空的再从头数，这样下一条还是写在文件当下的末尾，
     * 不会照着原来的位置写、把中间补成一串空字节 */
    int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    FILE *log = logfd >= 0 ? fdopen(logfd, "a") : NULL;
    if (!log) { perror("requests.log"); return 1; }
    for (int seq = 1;; seq++) {
        int fd = accept(s, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) { seq--; continue; } break; }
        handle(fd, argv[2], log, seq, port);
        close(fd);
    }
    return 0;
}
