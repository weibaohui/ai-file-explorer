/*
 * ai_skill.c —— 声明式技能：skills 文件夹里的 manifest.json + SKILL.md，加载成右键菜单
 *
 * 技能放在个人文件夹的 skills/ 里（自测用 AFE_SKILLS_DIR 指到沙盒），一个技能一个子文件夹：
 *   manifest.json   {"name":"转换为 Markdown","accept":["*"],"position":"bottom"}
 *   SKILL.md        任务说明，发给模型当 system
 * 两样都在、名字和说明都不空，才加载成一个菜单项；缺一样、JSON 读不了都跳过。
 * 技能只是提示词和菜单文案：它执行不了任何代码，也扩大不了宿主的权限（指南 M4 的红线）。
 * 级联菜单每次打开都重新扫一遍 skills 文件夹——放进去新技能，菜单立刻就有，不用重启。
 *
 * 「转换为 Markdown」这类技能的执行（afe_skill_run）：选中单个文件 → 后台线程读正文
 * （有界，二进制拒收）→ SKILL.md 当 system、文件信息和正文当 user 发给模型 → 回答就是
 * 转换结果：manifest 没写 output（或写的不是 clipboard）时存成同一个文件夹里的「原名.md」，
 * 同名的一律不盖，换下一个序号；写了 "output":"clipboard" 就只复制进剪贴板，不落盘。
 * 网络和读写都在后台线程上，界面线程只收一句「已生成 xxx.md」或「已复制到剪贴板」。
 *
 * output 写 "panel" 的技能（总结这类）：回答不落盘、不进剪贴板，挂到右边的 AI 面板上
 * （Markdown 渲染，面板里给「复制」），面板打开就是反馈。
 *
 * kind 写 "rename" 的技能是任务型的：回答不当「一段话」，走重命名方案的全套——
 * afe_ai_task_begin 建清单、面板里逐条确认、操作记录、撤销。SKILL.md 就是发给模型的
 * system 提示词（内置契约搬到技能文件里了）。菜单项对「选中 ≥1」显示，和普通技能的
 * 「单选文件」不一样。
 *
 * user 消息默认是程序拼好的那条（文件名、大小、正文）；manifest 里写了 "user" 就照它当模板
 * 渲染：{{filename}} {{ext}} {{size}} {{content}} 四个占位符换成值，认不得的原样保留。
 * 正文读不出来或者看着像二进制的时候，{{content}} 换成一句说明——不装作读过（和默认消息
 * 同一个语义）。技能只是提示词和菜单文案，渲染不出任何执行不了的东西（指南 M4 的红线）。
 *
 * manifest 写了 "input":"image" 的技能走图片这一路：整个文件读进来编成 base64，拼成 data URL
 * 附在请求里（OpenAI 兼容接口的 image_url 那套），模型是真的看着图片回答。只认几种常见图片
 * 扩展名，大小有界；带 user 模板的照旧渲染，只是 {{content}} 对图片没有意义，换的还是那句
 * 「读不出来」。没写 input 的老技能一个字不变。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ai_internal.h"

#include <ctype.h>
#include <strings.h>      /* strcasecmp */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <yyjson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SKILL_CONTENT_MAX (256u << 10)   /* 发给模型的正文最多这么多字节 */
#define SKILL_IMAGE_MAX  (8u << 20)      /* 发给模型的图片最多这么多字节（base64 之后约 1.33 倍）*/
#define PACK_MAX 16                      /* 最多加载这么多个技能包（与 afe_ai 里的数组一致）*/
#define SKILL_MAX 32                     /* 最多加载这么多个技能（与 afe_ai 里的数组一致）*/
                                       /* 正文读不出来/像二进制时，{{content}}（和默认消息）用的说明 */
#define SKILL_NO_TEXT "（这个文件的正文读不出来，只能看到上面的信息）"
#define PACKS_DISABLED_KEY "ai.packs_disabled"
#define PACKS_ENABLED_KEY  "ai.packs_enabled"
#define PACK_OVERRIDES_KEY  "ai.pack_overrides"
#define SKILL_OVERRIDES_KEY "ai.skill_overrides"

bool afe_skills_dir_path(char *out, size_t cap) {
    const char *e = getenv("AFE_SKILLS_DIR");         /* 自测把它指到沙盒里 */
    if (e && *e) { snprintf(out, cap, "%s", e); return true; }
    afe_user_data_dir(out, cap);
    size_t n = strlen(out);
    if (!n || n + 8 >= cap) return false;
    strcpy(out + n, "/skills");
    return true;
}

/* 把扩展名规范成小写、去掉开头可能有的点 */
static void norm_ext(char *out, size_t cap, const char *ext) {
    while (*ext == '.') ext++;
    size_t n = 0;
    for (; *ext && n + 1 < cap; ext++) out[n++] = (char)tolower((unsigned char)*ext);
    out[n] = 0;
}

/* 选中的那个文件的扩展名（小写、不带点；没有就是空串）*/
static void item_ext(char *out, size_t cap, const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) { out[0] = 0; return; }
    norm_ext(out, cap, dot);
}

static bool csv_has(const char *csv, const char *id) {
    if (!csv || !*csv || !id || !*id) return false;
    size_t len = strlen(id);
    const char *p = csv;
    while (*p) {
        const char *comma = strchr(p, ',');
        size_t n = comma ? (size_t)(comma - p) : strlen(p);
        if (n == len && !strncmp(p, id, len)) return true;
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

/* 用百分号编码逗号、空白和控制字符，确保标识只能占 settings.conf 的一行。 */
static bool encode_id(const char *id, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
        bool escape = *p <= ' ' || *p == 127 || *p == '%' || *p == ',';
        if (cap - used <= (escape ? 3u : 1u)) return false;
        if (escape) {
            out[used++] = '%';
            out[used++] = hex[*p >> 4];
            out[used++] = hex[*p & 15];
        } else {
            out[used++] = (char)*p;
        }
    }
    out[used] = 0;
    return true;
}

static bool legacy_enabled(const afe_app *a, const char *id, bool is_pack, bool default_on) {
    /* 旧设置中 @ 是独立技能的前缀。含逗号的旧标识已经无法无歧义地拆分。 */
    if (strchr(id, ',') || (is_pack && id[0] == '@')) return default_on;
    char legacy[AFE_NAME_MAX + 1];
    snprintf(legacy, sizeof legacy, "%s%s", is_pack ? "" : "@", id);
    const char *list = afe_settings_get(a, default_on ? PACKS_DISABLED_KEY : PACKS_ENABLED_KEY);
    return csv_has(list, legacy) ? !default_on : default_on;
}

static bool state_is_enabled(const afe_app *a, const char *id, bool is_pack, bool default_on) {
    const char *list = afe_settings_get(a, is_pack ? PACK_OVERRIDES_KEY : SKILL_OVERRIDES_KEY);
    char token[AFE_SET_VALUE_MAX];
    if (encode_id(id, token + 1, sizeof token - 1)) {
        token[0] = '+';
        if (csv_has(list, token)) return true;
        token[0] = '-';
        if (csv_has(list, token)) return false;
    }
    return legacy_enabled(a, id, is_pack, default_on);
}

static bool csv_append(char *out, size_t cap, size_t *used, const char *token, size_t len) {
    size_t separator = *used != 0;
    if (cap - *used <= separator + len) return false;
    if (separator) out[(*used)++] = ',';
    memcpy(out + *used, token, len);
    *used += len;
    out[*used] = 0;
    return true;
}

static bool state_set_enabled(afe_app *a, const char *id, bool is_pack, bool default_on, bool on) {
    const char *key = is_pack ? PACK_OVERRIDES_KEY : SKILL_OVERRIDES_KEY;
    char token[AFE_SET_VALUE_MAX];
    if (!encode_id(id, token + 1, sizeof token - 1)) return false;
    token[0] = on ? '+' : '-';
    size_t len = strlen(token);
    char out[AFE_SET_VALUE_MAX] = "";
    size_t used = 0;
    for (const char *p = afe_settings_get(a, key); *p;) {
        size_t n = strcspn(p, ",");
        bool same = n == len && (*p == '+' || *p == '-') && !memcmp(p + 1, token + 1, len - 1);
        if (n && !same && !csv_append(out, sizeof out, &used, p, n)) return false;
        p += n;
        if (*p) p++;
    }
    if (on != legacy_enabled(a, id, is_pack, default_on) &&
        !csv_append(out, sizeof out, &used, token, len)) return false;
    return afe_settings_set_persistent(a, key, out);
}

static bool load_single_skill(const afe_app *app, afe_ai *ai, const char *sub, const char *slug, int pack_idx) {
    if (ai->skill_n >= SKILL_MAX) return false;
    afe_ai_skill *sk = &ai->skills[ai->skill_n];
    memset(sk, 0, sizeof *sk);
    snprintf(sk->slug, sizeof sk->slug, "%s", slug);
    sk->pack_idx = pack_idx;
    sk->default_enabled = true;

    char file[AFE_PATH_MAX + 24];
    snprintf(file, sizeof file, "%s/manifest.json", sub);
    FILE *fp = fopen(file, "rb");
    if (!fp) return false;
    /* manifest 里可能带着 8K 的 user 模板，缓冲跟着放大，不然模板被悄悄截断还以为写全了 */
    char json[16384];
    size_t jn = fread(json, 1, sizeof json - 1, fp);
    fclose(fp);
    json[jn] = 0;

    yyjson_doc *doc = yyjson_read(json, jn, 0);
    if (!doc) return false;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *nm = yyjson_is_obj(root) ? yyjson_obj_get(root, "name") : NULL;
    if (!yyjson_is_str(nm) || yyjson_get_len(nm) == 0) { yyjson_doc_free(doc); return false; }
    snprintf(sk->name, sizeof sk->name, "%s", yyjson_get_str(nm));
    afe_ai_cut_utf8(sk->name, sizeof sk->name);

    yyjson_val *en = yyjson_obj_get(root, "enabled");
    if (yyjson_is_bool(en)) sk->default_enabled = yyjson_get_bool(en);

    yyjson_val *acc = yyjson_obj_get(root, "accept");
    size_t an = yyjson_is_arr(acc) ? yyjson_arr_size(acc) : 0;
    for (size_t k = 0; k < an && sk->accept_n < 8; k++) {
        const char *ext = yyjson_get_str(yyjson_arr_get(acc, k));
        if (!ext || !*ext) continue;
        char low[16];
        norm_ext(low, sizeof low, ext);
        if (!low[0]) continue;
        snprintf(sk->accept[sk->accept_n], sizeof sk->accept[0], "%s", low);
        sk->accept_n++;
    }
    yyjson_val *pos = yyjson_obj_get(root, "position");
    sk->top = yyjson_is_str(pos) && !strcmp(yyjson_get_str(pos), "top");
    yyjson_val *inp = yyjson_obj_get(root, "input");
    sk->in_image = yyjson_is_str(inp) && !strcmp(yyjson_get_str(inp), "image");
    yyjson_val *utpl = yyjson_obj_get(root, "user");
    if (yyjson_is_str(utpl)) {                    /* 只认字符串：空串等于没写，照旧用默认消息 */
        snprintf(sk->user_tpl, sizeof sk->user_tpl, "%s", yyjson_get_str(utpl));
        afe_ai_cut_utf8(sk->user_tpl, sizeof sk->user_tpl);
    }
    yyjson_val *dest = yyjson_obj_get(root, "output");
    sk->out_mode = AFE_SKILL_OUT_SIBLING;             /* 缺省、别的值：落盘 */
    if (yyjson_is_str(dest)) {
        if (!strcmp(yyjson_get_str(dest), "clipboard")) sk->out_mode = AFE_SKILL_OUT_CLIPBOARD;
        else if (!strcmp(yyjson_get_str(dest), "panel")) sk->out_mode = AFE_SKILL_OUT_PANEL;
    }
    yyjson_val *knd = yyjson_obj_get(root, "kind");
    sk->is_rename = yyjson_is_str(knd) && !strcmp(yyjson_get_str(knd), "rename");
    yyjson_doc_free(doc);

    snprintf(file, sizeof file, "%s/SKILL.md", sub);
    fp = fopen(file, "rb");
    if (!fp) return false;
    size_t pn = fread(sk->prompt, 1, sizeof sk->prompt - 1, fp);
    fclose(fp);
    sk->prompt[pn] = 0;
    afe_ai_cut_utf8(sk->prompt, sizeof sk->prompt);
    if (!sk->prompt[0]) return false;                 /* 没有任务说明的技能不成菜单 */

    if (pack_idx >= 0) {
        sk->enabled = ai->packs[pack_idx].enabled && sk->default_enabled;
    } else {
        sk->enabled = state_is_enabled(app, sk->slug, false, sk->default_enabled);
    }
    ai->skill_n++;
    return true;
}

static void load_skill_folder(const afe_app *app, afe_ai *ai, const char *sub, const char *slug) {
    char meta_path[AFE_PATH_MAX + 24], skills_sub[AFE_PATH_MAX + 24];
    snprintf(meta_path, sizeof meta_path, "%s/meta.json", sub);
    snprintf(skills_sub, sizeof skills_sub, "%s/skills", sub);
    struct stat st_meta, st_skills;
    bool has_meta = stat(meta_path, &st_meta) == 0 && S_ISREG(st_meta.st_mode);
    bool has_skills = stat(skills_sub, &st_skills) == 0 && S_ISDIR(st_skills.st_mode);
    if (!has_meta) {
        if (load_single_skill(app, ai, sub, slug, -1)) return;
        if (!has_skills) return;
    }
    if (ai->pack_n >= PACK_MAX) return;

    int pack_idx = ai->pack_n++;
    afe_ai_pack *pk = &ai->packs[pack_idx];
    memset(pk, 0, sizeof *pk);
    snprintf(pk->slug, sizeof pk->slug, "%s", slug);
    snprintf(pk->id, sizeof pk->id, "%s", slug);
    snprintf(pk->name, sizeof pk->name, "%s", slug);
    pk->default_enabled = true;

    if (!has_meta) {
        snprintf(pk->err, sizeof pk->err, "缺少 meta.json");
        return;
    }
    FILE *fp = fopen(meta_path, "rb");
    if (!fp) {
        snprintf(pk->err, sizeof pk->err, "打不开 meta.json");
        return;
    }
    char json[8192];
    size_t jn = fread(json, 1, sizeof json - 1, fp);
    fclose(fp);
    json[jn] = 0;

    yyjson_doc *doc = yyjson_read(json, jn, 0);
    if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc))) {
        if (doc) yyjson_doc_free(doc);
        snprintf(pk->err, sizeof pk->err, "meta.json 格式有误");
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *vid = yyjson_obj_get(root, "id");
    if (yyjson_is_str(vid) && yyjson_get_len(vid) > 0) {
        const char *s = yyjson_get_str(vid);
        if (yyjson_get_len(vid) >= sizeof pk->id || strlen(s) != yyjson_get_len(vid)) {
            yyjson_doc_free(doc);
            snprintf(pk->err, sizeof pk->err, "meta.json 的 id 无效");
            return;
        }
        snprintf(pk->id, sizeof pk->id, "%s", s);
    }
    yyjson_val *vname = yyjson_obj_get(root, "name");
    if (yyjson_is_str(vname) && yyjson_get_len(vname) > 0) {
        snprintf(pk->name, sizeof pk->name, "%s", yyjson_get_str(vname));
        afe_ai_cut_utf8(pk->name, sizeof pk->name);
    }
    yyjson_val *vdesc = yyjson_obj_get(root, "description");
    if (yyjson_is_str(vdesc)) {
        snprintf(pk->desc, sizeof pk->desc, "%s", yyjson_get_str(vdesc));
        afe_ai_cut_utf8(pk->desc, sizeof pk->desc);
    }
    yyjson_val *vver = yyjson_obj_get(root, "version");
    if (yyjson_is_str(vver)) {
        snprintf(pk->version, sizeof pk->version, "%s", yyjson_get_str(vver));
        afe_ai_cut_utf8(pk->version, sizeof pk->version);
    }
    yyjson_val *vauth = yyjson_obj_get(root, "author");
    if (yyjson_is_str(vauth)) {
        snprintf(pk->author, sizeof pk->author, "%s", yyjson_get_str(vauth));
        afe_ai_cut_utf8(pk->author, sizeof pk->author);
    }
    yyjson_val *ven = yyjson_obj_get(root, "enabled");
    if (yyjson_is_bool(ven)) pk->default_enabled = yyjson_get_bool(ven);
    yyjson_doc_free(doc);

    if (!has_skills) {
        snprintf(pk->err, sizeof pk->err, "缺少 skills 目录");
        return;
    }
    pk->valid = true;
    pk->enabled = state_is_enabled(app, pk->id, true, pk->default_enabled);

    DIR *sdp = opendir(skills_sub);
    if (!sdp) {
        pk->valid = false;
        snprintf(pk->err, sizeof pk->err, "打不开 skills 目录");
        return;
    }
    struct dirent *sde;
    while (ai->skill_n < SKILL_MAX && (sde = readdir(sdp)) != NULL) {
        if (sde->d_name[0] == '.') continue;
        char ssub[AFE_PATH_MAX + 64];
        if ((size_t)snprintf(ssub, sizeof ssub, "%s/%s", skills_sub, sde->d_name) >= sizeof ssub) continue;
        struct stat sst;
        if (stat(ssub, &sst) != 0 || !S_ISDIR(sst.st_mode)) continue;
        if (load_single_skill(app, ai, ssub, sde->d_name, pack_idx)) pk->skill_count++;
    }
    closedir(sdp);
}

void afe_skills_rescan(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    ai->pack_n = 0;
    ai->skill_n = 0;
    char dir[AFE_PATH_MAX];
    if (!afe_skills_dir_path(dir, sizeof dir)) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sub[AFE_PATH_MAX];
        if ((size_t)snprintf(sub, sizeof sub, "%s/%s", dir, de->d_name) >= sizeof sub) continue;
        struct stat st;
        if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        load_skill_folder(a, ai, sub, de->d_name);
    }
    closedir(dp);
}

int afe_skills_count(const afe_app *a) { return a->ai ? a->ai->skill_n : 0; }

bool afe_skills_enabled(const afe_app *a, int i) {
    return a->ai && i >= 0 && i < a->ai->skill_n && a->ai->skills[i].enabled;
}

int afe_skills_enabled_count(const afe_app *a) {
    if (!a->ai) return 0;
    int n = 0;
    for (int i = 0; i < a->ai->skill_n; i++)
        if (a->ai->skills[i].enabled) n++;
    return n;
}

bool afe_pack_set_enabled(afe_app *a, int pack_idx, bool on) {
    afe_ai *ai = a->ai;
    if (!ai || pack_idx < 0 || pack_idx >= ai->pack_n) return false;
    afe_ai_pack *pk = &ai->packs[pack_idx];
    if (!pk->valid || !state_set_enabled(a, pk->id, true, pk->default_enabled, on)) return false;
    pk->enabled = on;
    for (int i = 0; i < ai->skill_n; i++) {
        if (ai->skills[i].pack_idx == pack_idx)
            ai->skills[i].enabled = on && ai->skills[i].default_enabled;
    }
    return true;
}

bool afe_standalone_skill_set_enabled(afe_app *a, int skill_idx, bool on) {
    afe_ai *ai = a->ai;
    if (!ai || skill_idx < 0 || skill_idx >= ai->skill_n) return false;
    afe_ai_skill *sk = &ai->skills[skill_idx];
    if (sk->pack_idx >= 0 || !state_set_enabled(a, sk->slug, false, sk->default_enabled, on)) return false;
    sk->enabled = on;
    return true;
}

const char *afe_skills_name(const afe_app *a, int i) {
    return (a->ai && i >= 0 && i < a->ai->skill_n) ? a->ai->skills[i].name : "";
}

bool afe_skills_top(const afe_app *a, int i) {
    return a->ai && i >= 0 && i < a->ai->skill_n && a->ai->skills[i].top;
}

bool afe_skills_accept_name(const afe_app *a, int i, const char *name) {
    char ext[16];
    item_ext(ext, sizeof ext, name);
    return afe_skills_accepts(a, i, ext);
}

bool afe_skills_accepts(const afe_app *a, int i, const char *ext) {
    if (!a->ai || i < 0 || i >= a->ai->skill_n) return false;
    const afe_ai_skill *sk = &a->ai->skills[i];
    for (int k = 0; k < sk->accept_n; k++)
        if (!strcmp(sk->accept[k], "*") || !strcasecmp(sk->accept[k], ext)) return true;
    return sk->accept_n == 0;                         /* 没写 accept 就当任意文件都能用 */
}

/* ------------------------------------------------------------------ */
/* 执行：把选中的文件转换成 .md                                          */
/* ------------------------------------------------------------------ */

typedef struct afe_skill_req {
    afe_app *a;
    afe_ai_cfg cfg;                   /* 点下去那一刻的配置 */
    char skill[64];                   /* 技能名（manifest 的 name）：output=panel 时面板标题用它 */
    char skill_slug[AFE_NAME_MAX];    /* 技能的文件夹名（重新生成时认它）*/
    int skill_idx;                    /* 跑的时候的技能下标（重新生成再认一遍）*/
    char dir[AFE_PATH_MAX];           /* 源文件所在的文件夹（生成的 .md 也放这里）*/
    char src[AFE_PATH_MAX];           /* 源文件的完整路径 */
    char name[AFE_NAME_MAX];          /* 源文件名 */
    char stem[AFE_NAME_MAX];          /* 去掉扩展名的名字（.md 的名字从这里来）*/
    char prompt[8192];                /* SKILL.md 的任务说明 */
    char user_tpl[8192];              /* manifest 的 user：写了就照它渲染，没写走默认拼法 */
    int out_mode;                     /* manifest 的 output：AFE_SKILL_OUT_* */
    bool in_image;                    /* manifest 的 input=image：源文件整个编成 base64 附在请求里 */
    char *image;                      /* 图片的 data URL（in_image 且读成了才带上，skill_done 放掉）*/
    char *user_msg;                   /* 拼好的 user 消息（output=panel 时存进对话，追问接着用）*/
    afe_ai_result *conv;              /* 对话（跑之前就建好：请求气泡先挂出来）*/
    char *answer;                     /* output=clipboard：回答带回去，主线程上贴进剪贴板（AppKit）*/
    bool stream_out;                  /* output=panel：回答走流式（一段一段到，面板上看得见）*/
    char out[AFE_PATH_MAX];           /* 生成的 .md（成功时写上）*/
    char mdname[AFE_NAME_MAX + 8];    /* 生成的 .md 文件名 */
    bool ok;
    char err[192];
} afe_skill_req;

/* 读整个文件（有界）。返回 false 分两种：
 *   *binary = true：看着像二进制（有 NUL，或换行回车制表之外的控制字符不止一个）——按设计
 *                   只发元数据，不算错误（指南：未支持格式仅使用元数据并告知用户）；
 *   *binary = false：真的读不了（打不开、不是常规文件、太大）——err 里写明原因，调用方终止。 */
static bool skill_read_text(const char *path, char **out, size_t *out_n, bool *binary, char *err, size_t errcap) {
    *out = NULL; *out_n = 0; *binary = false;
    if (err && errcap) err[0] = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { snprintf(err, errcap, "打不开这个文件（%s）", strerror(errno)); return false; }
    struct stat st;
    if (fstat(fd, &st) != 0) { snprintf(err, errcap, "看不了这个文件（%s）", strerror(errno)); close(fd); return false; }
    if (!S_ISREG(st.st_mode)) { snprintf(err, errcap, "它不是常规文件"); close(fd); return false; }
    if (st.st_size > (off_t)SKILL_CONTENT_MAX) {
        snprintf(err, errcap, "文件超过 %u KB，这一版转换不了", (unsigned)(SKILL_CONTENT_MAX >> 10));
        close(fd); return false;
    }
    size_t cap = (size_t)st.st_size > 0 ? (size_t)st.st_size : 1;
    char *buf = malloc(cap + 1);
    if (!buf) { snprintf(err, errcap, "内存不够，读不了这个文件"); close(fd); return false; }
    size_t n = 0;
    for (;;) {
        if (n >= cap) break;
        ssize_t k = pread(fd, buf + n, cap - n, (off_t)n);
        if (k <= 0) break;
        n += (size_t)k;
    }
    close(fd);
    if (n == 0) { free(buf); *binary = true; return false; }          /* 空文件：只有元数据可用 */
    if (memchr(buf, 0, n)) { free(buf); *binary = true; return false; }
    int ctrl = 0;
    size_t check = n < 4096 ? n : 4096;               /* 和内容提取一个口径：看开头像不像文本 */
    for (size_t i = 0; i < check; i++)
        if ((unsigned char)buf[i] < 0x20 && buf[i] != '\n' && buf[i] != '\r' && buf[i] != '\t') ctrl++;
    if (ctrl > 1) { free(buf); *binary = true; return false; }
    buf[n] = 0;
    *out = buf; *out_n = n;
    return true;
}

/* ------------------------------------------------------------------ */
/* 图片这一路：整个文件编成 base64 附在请求里（input=image 的技能）       */
/* ------------------------------------------------------------------ */

/* 认得的图片扩展名和它们的 MIME（data URL 用）。扩展名已经是小写、不带点的 */
static const char *skill_image_mime(const char *ext) {
    if (!strcmp(ext, "png")) return "image/png";
    if (!strcmp(ext, "jpg") || !strcmp(ext, "jpeg")) return "image/jpeg";
    if (!strcmp(ext, "gif")) return "image/gif";
    if (!strcmp(ext, "webp")) return "image/webp";
    if (!strcmp(ext, "bmp")) return "image/bmp";
    return NULL;
}

/* base64 编码（RFC 4648，带 padding）。malloc 出来，调用方放掉；分不出来返回 NULL */
static char *skill_base64(const unsigned char *src, size_t n) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char *out = malloc(((n + 2) / 3) * 4 + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        bool one = i + 1 >= n, two = i + 2 >= n;         /* 收尾凑不齐三个字节：用 0 补、用 = 占 */
        unsigned v = (unsigned)src[i] << 16;
        if (!one) v |= (unsigned)src[i + 1] << 8;
        if (!two) v |= (unsigned)src[i + 2];
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = one ? '=' : tab[(v >> 6) & 63];
        out[o++] = two ? '=' : tab[v & 63];
    }
    out[o] = 0;
    return out;
}

/* 读整个图片文件（有界），编成 base64，拼成 data URL。返回 false 时 err 里写明原因，
 * 不发请求。和 skill_read_text 一个口径：大小、类型先核对，读一半断了也明说 */
static bool skill_read_image(const char *path, const char *ext, char **out, char *err, size_t errcap) {
    *out = NULL;
    const char *mime = skill_image_mime(ext);
    if (!mime) { snprintf(err, errcap, "这个技能只认图片（png、jpg、gif、webp、bmp）"); return false; }
    /* 先用非阻塞方式打开，再确认是普通文件，避免在检查前卡在管道上。 */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) { snprintf(err, errcap, "打不开这个文件（%s）", strerror(errno)); return false; }
    struct stat st;
    if (fstat(fd, &st) != 0) { snprintf(err, errcap, "看不了这个文件（%s）", strerror(errno)); close(fd); return false; }
    if (!S_ISREG(st.st_mode)) { snprintf(err, errcap, "它不是常规文件"); close(fd); return false; }
    if (st.st_size == 0) { snprintf(err, errcap, "这个图片文件是空的"); close(fd); return false; }
    if (st.st_size > (off_t)SKILL_IMAGE_MAX) {
        snprintf(err, errcap, "图片超过 %u MB，这一版识别不了", (unsigned)(SKILL_IMAGE_MAX >> 20));
        close(fd); return false;
    }
    size_t n = (size_t)st.st_size;
    unsigned char *buf = malloc(n);
    if (!buf) { snprintf(err, errcap, "内存不够，读不了这张图片"); close(fd); return false; }
    size_t got = 0;
    while (got < n) {
        ssize_t k = pread(fd, buf + got, n - got, (off_t)got);
        if (k <= 0) { snprintf(err, errcap, "图片读到一半断了，发不出去"); free(buf); close(fd); return false; }
        got += (size_t)k;
    }
    close(fd);
    char *b64 = skill_base64(buf, n);
    free(buf);
    if (!b64) { snprintf(err, errcap, "内存不够，图片编不了码"); return false; }
    size_t cap = strlen("data:") + strlen(mime) + strlen(";base64,") + strlen(b64) + 1;
    char *url = malloc(cap);
    if (!url) { free(b64); snprintf(err, errcap, "内存不够，图片拼不出附件"); return false; }
    snprintf(url, cap, "data:%s;base64,%s", mime, b64);   /* 少算一个字节都会把收尾的 = 截掉 */
    free(b64);
    *out = url;
    return true;
}

/* ------------------------------------------------------------------ */
/* user 消息模板：manifest 里的 "user"。四个占位符换成值，认不得的原样保留；            */
/* 渲染结果 malloc 出来，调用方放掉。分配不出来返回 NULL（err 里已说明），不发半条请求   */
/* ------------------------------------------------------------------ */

/* 认占位符：name 是 {{ 和 }} 之间的那一段。认得的返回它该换成什么，认不得返回 NULL */
static const char *skill_var(const char *name, size_t n, const char *filename, const char *ext,
                             const char *size_txt, const char *content) {
    if (n == 8 && !memcmp(name, "filename", 8)) return filename;
    if (n == 3 && !memcmp(name, "ext", 3)) return ext;
    if (n == 4 && !memcmp(name, "size", 4)) return size_txt;
    if (n == 7 && !memcmp(name, "content", 7)) return content;
    return NULL;
}

static char *skill_render_user(const char *tpl, const char *filename, const char *ext,
                               const char *size_txt, const char *content, size_t content_n,
                               char *err, size_t errcap) {
    /* {{content}} 可能写了好几处：先数一遍，按次数给正文留够地方。模板 ≤ 8K、正文 ≤ 256K，
     * 怎么写都有界；只有内存真的不够才发不出去，明说一声，不悄悄发半条 */
    size_t runs = 0;
    for (const char *p = tpl; (p = strstr(p, "{{content}}")) != NULL; p += 11) runs++;
    size_t cap = strlen(tpl) + runs * content_n + 256;
    char *out = malloc(cap);
    if (!out) { snprintf(err, errcap, "内存不够，user 消息拼不出来"); return NULL; }
    size_t o = 0;
    const char *p = tpl;
    while (*p) {
        const char *b = strstr(p, "{{");
        if (!b) { size_t n = strlen(p); memcpy(out + o, p, n); o += n; break; }   /* 后面没有占位符了 */
        size_t head = (size_t)(b - p);
        memcpy(out + o, p, head); o += head;
        const char *e = strstr(b, "}}");
        if (!e) { size_t n = strlen(b); memcpy(out + o, b, n); o += n; break; }   /* 没收口的 {{：到结尾原样保留 */
        const char *v = skill_var(b + 2, (size_t)(e - b) - 2, filename, ext, size_txt, content);
        size_t seg = (size_t)(e + 2 - b);          /* 不认识的占位符原样保留（连 {{ }} 一起）*/
        if (v) { size_t vn = strlen(v); memcpy(out + o, v, vn); o += vn; }
        else   { memcpy(out + o, b, seg); o += seg; }
        p = e + 2;
    }
    out[o] = 0;
    return out;
}

static void skill_done(afe_job *j);
static void skill_work(afe_job *j);
static bool result_push(afe_ai_result *res, bool mine, char *text, const char *model);   /* 往对话里挂一轮（下面定义）*/
static void result_archive(afe_app *a, afe_ai_result *res);           /* 收进历史（下面定义）*/

static void skill_work(afe_job *j) {
    afe_skill_req *r = j->user;
    char *content = NULL;
    size_t content_n = 0;
    bool binary = false;
    bool have_text = false;

    char ext[16];
    item_ext(ext, sizeof ext, r->name);
    if (r->in_image) {
        /* 图片这一路：没有「正文」的概念，整个文件就是附件。读不成（打不开、太大……）错误
         * 已经在 r->err 里：不请求模型、不建文件 */
        if (!skill_read_image(r->src, ext, &r->image, r->err, sizeof r->err)) return;
    } else {
        have_text = skill_read_text(r->src, &content, &content_n, &binary, r->err, sizeof r->err);
        if (!have_text && !binary) return;                /* 真的读不了：错误已经在 r->err 里，不请求模型、不建文件 */
    }

    /* 大小：老拼法给默认消息用（历史行为，一个字不动）；{{size}} 用 afe_fmt_size 的原话 */
    char size_line[64] = "大小读不出来";
    char size_txt[48] = "读不出来";
    struct stat st;
    if (stat(r->src, &st) == 0) {
        char sz[32];
        afe_fmt_size((uint64_t)st.st_size, sz, sizeof sz);
        snprintf(size_line, sizeof size_line, "%s 字节", sz);
        snprintf(size_txt, sizeof size_txt, "%s", sz);
    }

    /* user 消息：写了模板的照模板渲染（认得的占位符换掉，认不得的原样保留）；没写的走老拼法，
     * 一个字都不改。二进制的没有正文，换成一句说明，不装作读过。图片这一路没有正文，
     * {{content}}（和默认消息里的正文段）都换不成值——图片本身附在请求里，模板只管说话 */
    const char *body = have_text ? content : SKILL_NO_TEXT;
    size_t body_n = have_text ? content_n : strlen(SKILL_NO_TEXT);
    char *user = NULL;
    if (r->user_tpl[0]) {
        user = skill_render_user(r->user_tpl, r->name, ext, size_txt, body, body_n, r->err, sizeof r->err);
        if (!user) { free(content); return; }    /* err 里已说明，不请求模型、不建文件 */
    } else if (r->in_image) {
        size_t cap = 512;
        user = malloc(cap);
        if (!user) { snprintf(r->err, sizeof r->err, "内存不够，转换没发出去"); free(content); return; }
        snprintf(user, cap, "文件名：%s\n大小：%s\n\n请看附带的这张图片。", r->name, size_line);
    } else {
        size_t cap = content_n + 1024;
        user = malloc(cap);
        if (!user) { snprintf(r->err, sizeof r->err, "内存不够，转换没发出去"); free(content); return; }
        snprintf(user, cap,
                 "文件名：%s\n大小：%s\n\n正文：\n%s",
                 r->name, size_line, body);
    }

    char *md = NULL;
    afe_ai *ai = r->a ? r->a->ai : NULL;
    r->stream_out = r->out_mode == AFE_SKILL_OUT_PANEL && ai;
    if (r->stream_out) {
        /* 面板这一路走流式：回答一段一段写进 ai->stream（界面线程随时读快照），
         * 收工时 skill_done 把全文接过去挂成对话 */
        r->ok = r->in_image
            ? afe_ai_chat_stream(&r->cfg, r->prompt, user, r->image, r->cfg.max_tokens, &j->cancel, &r->a->ai->stream, r->err, sizeof r->err)
            : afe_ai_chat_stream(&r->cfg, r->prompt, user, NULL, r->cfg.max_tokens, &j->cancel, &r->a->ai->stream, r->err, sizeof r->err);
        r->user_msg = user, user = NULL;               /* user 消息交给对话留着（追问要用），失败收尾也要留 */
    } else {
        r->ok = r->in_image
            ? afe_ai_chat_image(&r->cfg, r->prompt, user, r->image, r->cfg.max_tokens, &j->cancel, &md, r->err, sizeof r->err)
            : afe_ai_chat(&r->cfg, r->prompt, user, r->cfg.max_tokens, &j->cancel, &md, r->err, sizeof r->err);
    }
    if (r->ok && md && md[0]) {
        if (r->out_mode == AFE_SKILL_OUT_CLIPBOARD) {
            /* 进剪贴板的：回答整个带回去，主线程上再安置（AppKit 在界面线程上用最稳当），不落盘 */
            r->answer = md;
            md = NULL;
        } else {
            /* 落盘的：同名的一律不盖，排他创建（O_EXCL）挑一个空名字，绝不断开已有文件的连接 */
            int out_fd = -1;
            for (int seq = 1; seq < 100 && out_fd < 0; seq++) {
                if (seq == 1) snprintf(r->mdname, sizeof r->mdname, "%s.md", r->stem);
                else snprintf(r->mdname, sizeof r->mdname, "%s %d.md", r->stem, seq);
                snprintf(r->out, sizeof r->out, "%s/%s", r->dir, r->mdname);
                out_fd = open(r->out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
                if (out_fd < 0 && errno != EEXIST) {      /* 不是重名（是权限之类的）：直接失败 */
                    snprintf(r->err, sizeof r->err, "建不了 %s（%s）", r->mdname, strerror(errno));
                    break;
                }
            }
            if (out_fd >= 0) {
                size_t mn = strlen(md), written = 0;
                bool wok = true;
                while (written < mn) {
                    ssize_t k = write(out_fd, md + written, mn - written);
                    if (k <= 0) { wok = false; break; }
                    written += (size_t)k;
                }
                if (close(out_fd) != 0) wok = false;
                if (!wok) {                               /* 半截文件拿掉，不留下假的成果 */
                    r->ok = false;
                    snprintf(r->err, sizeof r->err, "写 %s 中途出错", r->mdname);
                    unlink(r->out);
                }
            } else {
                r->ok = false;
                snprintf(r->err, sizeof r->err, "同名文档太多了，没有空名字可用");
            }
        }
    } else if (!r->stream_out && (r->ok || !r->err[0])) {
        r->ok = false;
        snprintf(r->err, sizeof r->err, "模型的回答是空的");
    }
    free(md);
    free(content);
    free(user);
}

static void skill_done(afe_job *j) {
    afe_skill_req *r = j->user;
    afe_app *a = r->a;
    afe_ai *ai = a->ai;
    if (ai && ai->skill_job == j) ai->skill_job = NULL;
    if (ai) ai->live_skill[0] = 0;
    if (r->stream_out) {
        /* 对话在跑之前就建好了（请求气泡先挂着）。收工时把回答追加为下一轮；
         * 失败就留着问题——用户可以「重新生成」再问一遍。user 消息这会儿才拼好，
         * 补进对话里（追问的上下文要用） */
        char *answer = r->ok ? afe_ai_stream_take(&ai->stream) : NULL;
        if (r->ok && (!answer || !answer[0])) {           /* 流完了却没字：按失败说 */
            free(answer);
            answer = NULL;
            r->ok = false;
            snprintf(r->err, sizeof r->err, "模型的回答是空的");
        }
        if (r->conv) {
            if (!r->conv->user0) {                        /* user 消息成功失败都要留：失败后的追问也带着文件上下文 */
                r->conv->user0 = r->user_msg;
                r->user_msg = NULL;
            }
            if (r->ok) {
                result_push(r->conv, false, answer, r->cfg.model);   /* answer 的所有权交给对话 */
                answer = NULL;
                long ptok = 0, ctok = 0;
                afe_ai_stream_usage(&ai->stream, &ptok, &ctok);
                r->conv->turns[r->conv->turn_n - 1].tokens = ctok;   /* 这条回答的 token 消耗 */
                r->conv->ctx_used = ptok + ctok;          /* 最近一次请求的总量 ≈ 当前上下文占用 */
                ai->result_version++;                     /* 新的一轮有自己的滚动位置 */
            } else {
                free(answer);
                if (r->err[0]) afe_note(a, r->err, CUI_TONE_DANGER);
            }
        } else {
            free(answer);                                 /* 对话没了（异常场合）：回答只能扔掉 */
            if (!r->ok && r->err[0]) afe_note(a, r->err, CUI_TONE_DANGER);
        }
    } else if (r->ok && r->answer) {
        /* output=clipboard：回答进剪贴板，不落盘也不刷新页签。贴不进去按失败说，不谎报成 */
        if (afe_native_clipboard_set(r->answer)) afe_note(a, "已复制到剪贴板", CUI_TONE_SUCCESS);
        else afe_note(a, "复制不进剪贴板", CUI_TONE_DANGER);
    } else if (r->ok) {
        char msg[AFE_PATH_MAX + 32];
        snprintf(msg, sizeof msg, "已生成 %s", r->mdname);
        afe_note(a, msg, CUI_TONE_SUCCESS);
        /* 生成的 .md 落在源文件的那个文件夹里：哪个页签开着它就刷新哪个（按页签身份找回，
         * 同 jobs.c 后台任务做完同步现场的既有机制），新文件马上出现在列表里 */
        for (int i = 0; i < a->browser.count; i++) {
            if (!strncmp(a->browser.tabs[i].dir.path, r->dir, AFE_PATH_MAX)) { afe_pane_reload_uid(a, a->browser.tabs[i].uid); break; }
        }
    } else {
        afe_note(a, r->err, CUI_TONE_DANGER);
    }
    free(r->answer);
    free(r->user_msg);
    free(r->image);
    free(r);
    free(j);
}

void afe_skill_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->skill_job) return;
    afe_job_cancel(ai->skill_job);
    afe_job_unwatch(ai->skill_job);                   /* 同 props：收尾那一下不再叫醒空闲循环 */
    ai->skill_job = NULL;
}

/* ------------------------------------------------------------------ */
/* 面板上的对话（output=panel）：追问、重新生成、放掉                     */
/* ------------------------------------------------------------------ */

/* 把一轮挂进对话（text 的所有权交给对话；model 是这条回答实际用的模型，malloc 存进
 * 轮次里——追问可能换了模型，老回答的署名不该跟着改）。放不下返回 false，text 由调用方处理 */
static bool result_push(afe_ai_result *res, bool mine, char *text, const char *model) {
    if (!text) return false;
    if (res->turn_n == res->turn_cap) {
        int cap = res->turn_cap ? res->turn_cap * 2 : 8;
        afe_ai_turn *grown = realloc(res->turns, (size_t)cap * sizeof *grown);
        if (!grown) { free(text); return false; }
        res->turns = grown;
        res->turn_cap = cap;
    }
    res->turns[res->turn_n].mine = mine;
    res->turns[res->turn_n].text = text;
    res->turns[res->turn_n].model = model && *model ? strdup(model) : NULL;
    res->turns[res->turn_n].tokens = 0;
    res->turn_n++;
    return true;
}

/* 把一场对话整个放掉（turns、最初的请求原文这些）*/
static void result_free(afe_ai_result *res) {
    if (!res) return;
    for (int i = 0; i < res->turn_n; i++) { free(res->turns[i].text); free(res->turns[i].model); }
    free(res->turns);
    free(res->user0);
    if (res->follow) afe_job_cancel(res->follow);    /* 还在跑的追问：收尾发现对话没了，自己把话咽回去 */
    free(res);
}

void afe_ai_result_release(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->result) return;
    afe_ai_result *res = ai->result;
    ai->result = NULL;
    result_free(res);
}

/* 把一场对话收进历史（最近用过的在前；留几场看 ai.history，0 是不留）。
 * 同一个文件在历史里已有旧场：先扔掉它——一个文件留一场 */
static void result_archive(afe_app *a, afe_ai_result *res) {
    afe_ai *ai = a->ai;
    if (!ai || !res) return;
    if (ai->result == res) ai->result = NULL;         /* 先解除当前引用：max=0 时下面直接放掉它 */
    int max = afe_ai_history_max(a);
    if (max == 0) { result_free(res); return; }
    for (int i = 0; i < ai->hist_n; i++) {           /* 同一文件的旧场让位 */
        if (!strcmp(ai->hist[i]->src_path, res->src_path)) {
            result_free(ai->hist[i]);
            memmove(ai->hist + i, ai->hist + i + 1, (size_t)(ai->hist_n - i - 1) * sizeof *ai->hist);
            ai->hist_n--;
            break;
        }
    }
    if (ai->hist_n >= max) {                          /* 满了：最旧的让位 */
        result_free(ai->hist[ai->hist_n - 1]);
        ai->hist_n--;
    }
    memmove(ai->hist + 1, ai->hist, (size_t)ai->hist_n * sizeof *ai->hist);
    ai->hist[0] = res;
    ai->hist_n++;
}

/* 「完成」：当前这场收进历史（误点能切回来），面板收起 */
void afe_ai_result_finish(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai || !ai->result) return;
    afe_ai_result *res = ai->result;
    result_archive(a, res);
}

int afe_ai_history_count(const afe_app *a) { return a->ai ? a->ai->hist_n : 0; }

const afe_ai_result *afe_ai_history_at(const afe_app *a, int i) {
    return (a->ai && i >= 0 && i < a->ai->hist_n) ? a->ai->hist[i] : NULL;
}

/* 切到历史里的第 i 场：它成为当前场，原当前场进历史。
 * 有回答正在生成（首答或追问）时不动：切走会让生成中的任务找不到对话 */
bool afe_ai_history_pick(afe_app *a, int i) {
    afe_ai *ai = a->ai;
    if (!ai || ai->skill_job || (ai->result && ai->result->follow)) return false;
    if (i < 0 || i >= ai->hist_n) return false;
    afe_ai_result *res = ai->hist[i];
    memmove(ai->hist + i, ai->hist + i + 1, (size_t)(ai->hist_n - i - 1) * sizeof *ai->hist);
    ai->hist_n--;
    if (ai->result) result_archive(a, ai->result);
    ai->result = res;
    ai->result_version++;
    return true;
}

/* 退出收尾：历史整段放掉（当前场由 afe_ai_result_release 管）*/
void afe_ai_hist_clear(afe_app *a) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    for (int i = 0; i < ai->hist_n; i++) result_free(ai->hist[i]);
    ai->hist_n = 0;
}

/* 追问的后台任务：system 还是技能的 SKILL.md，user 是拼好的「之前的对话 + 新问题」。
 * image 非空（重新生成图片对话的第一轮）就照原样带上 */
typedef struct afe_follow_req {
    afe_app *a;
    afe_ai_cfg cfg;
    char system[8192];
    char *user;                    /* 拼好的 user 消息（malloc）*/
    char *image;                   /* 图片的 data URL（重新生成图片对话的第一轮才有）*/
    bool ok;
    char err[192];
} afe_follow_req;

static void follow_work(afe_job *j) {
    afe_follow_req *x = j->user;
    afe_ai *ai = x->a ? x->a->ai : NULL;
    if (!ai) return;
    x->ok = afe_ai_chat_stream(&x->cfg, x->system, x->user, x->image, x->cfg.max_tokens, &j->cancel,
                               &x->a->ai->stream, x->err, sizeof x->err);
}

static void follow_done(afe_job *j) {
    afe_follow_req *x = j->user;
    afe_app *a = x->a;
    afe_ai *ai = a ? a->ai : NULL;
    if (ai) {
        afe_ai_result *res = ai->result;
        if (res && res->follow == j) {                /* 还是同一场对话：回答挂上去；对话换过了就只把任务清掉 */
            res->follow = NULL;
            if (x->ok) {
                char *answer = afe_ai_stream_take(&ai->stream);
                if (answer && answer[0]) {
                    result_push(res, false, answer, x->cfg.model);
                    long ptok = 0, ctok = 0;
                    afe_ai_stream_usage(&ai->stream, &ptok, &ctok);
                    res->turns[res->turn_n - 1].tokens = ctok;   /* 这条回答的 token 消耗 */
                    res->ctx_used = ptok + ctok;
                    ai->result_version++;             /* 新的一轮有自己的滚动位置 */
                } else {
                    free(answer);
                    afe_note(a, "模型的回答是空的", CUI_TONE_DANGER);
                }
            } else {
                afe_note(a, x->err, CUI_TONE_DANGER);
            }
        }
    }
    free(x->user);
    free(x->image);
    free(x);
    free(j);
}

/* 拼追问的 user 消息：最初的请求原文 + 到目前为止的对话，末尾是新的问题。
 * 文件正文在最初的请求里，回答要接得上就原样带上。对话带最近几轮（ai.follow_turns，
 * 默认 8），更早的略去——上下文太长模型抓不住重点，请求也越拖越大 */
static char *follow_build_user(const afe_ai_result *res, const char *q, int turns_max) {
    size_t un = res->user0 ? strlen(res->user0) : 0;
    size_t cap = un + 2048;
    int from = res->turn_n - 1 - turns_max;
    if (from < 0) from = 0;
    for (int i = from; i < res->turn_n; i++) cap += strlen(res->turns[i].text) + 16;
    char *out = malloc(cap);
    if (!out) return NULL;
    size_t o = (size_t)snprintf(out, cap, "之前你为文件 %s 回答过。这是同一件事的延续：\n\n【用户最初的请求】\n%s\n\n【之后的对话】\n",
                                res->src, res->user0 && res->user0[0] ? res->user0 : "（原话没留下）");
    if (from > 0) o += (size_t)snprintf(out + o, cap - o, "（更早的问答略去了）\n");
    for (int i = from; i < res->turn_n - 1; i++) {    /* 最后一条是新问题，单独写在末尾 */
        if (o + strlen(res->turns[i].text) + 32 >= cap) break;
        o += (size_t)snprintf(out + o, cap - o, "%s：%s\n", res->turns[i].mine ? "用户" : "助手", res->turns[i].text);
    }
    snprintf(out + o, cap - o, "\n现在用户接着问：%s\n只回答这个新问题。", q);
    return out;
}

/* follow_req 需要一张图时（重新生成图片对话的第一轮）在这里读好带过去 */
static void follow_start(afe_app *a, const char *q, char *image /* malloc 的 data URL，所有权跟进来 */) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai->result;
    if (!res || res->follow || !q || !*q) {
        free(image);
        return;
    }
    if (!afe_ai_ready(a)) { afe_note(a, "还没有启用 AI", CUI_TONE_WARNING); free(image); return; }
    if (ai->skill_job) { afe_note(a, "上一次转换还在跑", CUI_TONE_WARNING); free(image); return; }

    afe_follow_req *x = calloc(1, sizeof *x);
    if (!x) { afe_note(a, "内存不够，问题没发出去", CUI_TONE_WARNING); free(image); return; }
    x->a = a;
    afe_ai_cfg_load(a, &x->cfg);
    snprintf(x->system, sizeof x->system, "%s", res->system);
    x->user = follow_build_user(res, q, afe_ai_follow_turns(a));
    x->image = image;                                 /* 有就带上（图片技能的重新生成）*/
    if (!x->user) { free(x->image); free(x); afe_note(a, "内存不够，问题没发出去", CUI_TONE_WARNING); return; }

    afe_job *job = afe_job_run_async(a, follow_work, follow_done, x, "AI 正在回答");
    if (!job) { free(x->user); free(x->image); free(x); afe_note(a, "系统这会儿起不了新的线程，问题没发出去", CUI_TONE_WARNING); return; }
    job->kind = AFE_JOB_AI;
    job->wake_ms = 60;
    res->follow = job;
}

/* 面板对话的追问：把问题挂成一轮（mine），后台接着原来的对话问模型，回答流式回来 */
void afe_ai_result_follow(afe_app *a, const char *q) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai ? ai->result : NULL;
    if (!res || res->follow) return;
    if (!q || !*q) return;
    if (!result_push(res, true, strdup(q), NULL)) { afe_note(a, "内存不够，问题没发出去", CUI_TONE_WARNING); return; }
    follow_start(a, q, NULL);
}

/* 重新生成最后一条回答：把最后一轮回答扔掉，按它前面的那个问题重新问一遍。
 * 还没追问过（对话就是请求 + 回答）：按最初的请求原样重发——图片对话把图片
 * 重新读出来附上（图片在首答发完就放了，重发得重读） */
void afe_ai_result_regenerate(afe_app *a) {
    afe_ai *ai = a->ai;
    afe_ai_result *res = ai ? ai->result : NULL;
    if (!res || res->follow) return;
    int last_mine = -1;
    for (int i = 0; i < res->turn_n; i++)
        if (res->turns[i].mine) last_mine = i;
    if (last_mine < 0) return;
    if (last_mine + 1 < res->turn_n && !res->turns[last_mine + 1].mine) {
        free(res->turns[last_mine + 1].text);         /* 旧的那条回答不要了 */
        free(res->turns[last_mine + 1].model);
        memmove(res->turns + last_mine + 1, res->turns + last_mine + 2,
                (size_t)(res->turn_n - last_mine - 2) * sizeof *res->turns);
        res->turn_n--;
    }
    /* 重发的是第一轮请求、而且这一场是图片对话：把源文件重新读成 data URL 附上。
     * 读不成（文件没了、坏了）就不带图问——至少话还在 */
    char *image = NULL;
    if (res->in_image && last_mine == 0) {
        char ext[16] = "";
        const char *dot = strrchr(res->src_path, '.');
        if (dot && dot != res->src_path) norm_ext(ext, sizeof ext, dot + 1);
        char err[192];
        if (!skill_read_image(res->src_path, ext, &image, err, sizeof err))
            afe_note(a, err, CUI_TONE_WARNING);       /* 图没了：还是把话发出去，模型能靠历史接上 */
    }
    follow_start(a, res->turns[last_mine].text, image);
}

void afe_skill_run(afe_app *a, int i) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    afe_skills_rescan(a);                         /* 直接入口（自测）也先扫一遍，和菜单看到的一致 */
    if (i < 0 || i >= ai->skill_n) { afe_note(a, "没有这个技能", CUI_TONE_WARNING); return; }

    /* kind=rename 的任务型技能：不建转换任务，走重命名方案的全套。SKILL.md 是发给模型的
     * system 提示词，技能的 prompt 数组就有 8 KB，正好整个放下 */
    if (ai->skills[i].is_rename) {
        if (afe_ai_busy(a)) { afe_note(a, "AI 正在改名字", CUI_TONE_WARNING); return; }
        if (!afe_ai_ready(a)) { afe_note(a, "还没有启用 AI", CUI_TONE_WARNING); return; }
        afe_pane *p = afe_active(a);
        /* 能改名的项（替身不算）一个都没有：和菜单灰着时那句说明一个意思 */
        bool any = false;
        for (int r = 0; r < p->dir.view_count && !any; r++) {
            int idx = p->dir.view[r];
            any = idx >= 0 && idx < p->dir.count && p->sel.flags && p->sel.flags[idx] && !p->dir.items[idx].is_link;
        }
        if (!any) { afe_note(a, "没有能改名的项目（替身不改名）", CUI_TONE_WARNING); return; }
        afe_ai_task_begin(a, p);                  /* 清单建好了、面板打开了：把 system 换成 SKILL.md */
        if (ai->task) snprintf(ai->task->system, sizeof ai->task->system, "%s", ai->skills[i].prompt);
        return;
    }

    if (ai->skill_job) { afe_note(a, "上一次转换还在跑", CUI_TONE_WARNING); return; }
    if (ai->result && ai->result->follow) { afe_note(a, "上一次回答还在生成", CUI_TONE_WARNING); return; }
    if (!afe_ai_ready(a)) { afe_note(a, "还没有启用 AI", CUI_TONE_WARNING); return; }

    afe_pane *p = afe_active(a);
    /* 选中的必须是一个文件（文件夹不走技能；多选不是属性面板这一路的事，这里只认一个）*/
    int sel = -1;
    for (int k = 0; k < p->dir.view_count && sel < 0; k++) {
        int idx = p->dir.view[k];
        if (idx >= 0 && idx < p->dir.count && p->sel.flags[idx]) sel = idx;
    }
    if (sel < 0 || p->sel.count != 1) { afe_note(a, "先选中一个文件", CUI_TONE_WARNING); return; }
    const afe_entry *e = &p->dir.items[sel];
    if (e->is_dir || e->is_link) { afe_note(a, "技能只认文件（文件夹和替身不走）", CUI_TONE_WARNING); return; }

    char ext[16];
    item_ext(ext, sizeof ext, afe_entry_name(&p->dir, sel));
    if (!afe_skills_accepts(a, i, ext)) { afe_note(a, "这个技能不适用于这类文件", CUI_TONE_WARNING); return; }
    /* input=image 的技能还得是真图片：accept 写漏了在这儿兜底，别把正文那一路糊弄过去 */
    if (ai->skills[i].in_image && !skill_image_mime(ext)) {
        afe_note(a, "这个技能只认图片（png、jpg、gif、webp、bmp）", CUI_TONE_WARNING); return;
    }
    if (ai->skills[i].in_image && !afe_ai_vision(a)) {   /* 设置里关了图片识别（直接入口也拦）*/
        afe_note(a, "设置里没有开图片识别", CUI_TONE_WARNING); return;
    }

    afe_skill_req *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    snprintf(r->skill, sizeof r->skill, "%s", ai->skills[i].name);
    snprintf(ai->live_skill, sizeof ai->live_skill, "%s", ai->skills[i].name);
    snprintf(ai->live_src, sizeof ai->live_src, "%s", afe_entry_name(&p->dir, sel));
    snprintf(r->skill_slug, sizeof r->skill_slug, "%s", ai->skills[i].slug);
    r->skill_idx = i;
    afe_ai_cfg_load(a, &r->cfg);                      /* 点下去那一刻的配置 */
    afe_path_join(r->src, sizeof r->src, p->dir.path, afe_entry_name(&p->dir, sel));
    afe_path_parent(r->src, r->dir, sizeof r->dir);
    snprintf(r->name, sizeof r->name, "%s", afe_entry_name(&p->dir, sel));
    const char *dot = strrchr(r->name, '.');
    size_t stem_len = dot && dot != r->name ? (size_t)(dot - r->name) : strlen(r->name);
    if (stem_len >= sizeof r->stem) stem_len = sizeof r->stem - 1;
    memcpy(r->stem, r->name, stem_len); r->stem[stem_len] = 0;
    snprintf(r->prompt, sizeof r->prompt, "%s", ai->skills[i].prompt);
    snprintf(r->user_tpl, sizeof r->user_tpl, "%s", ai->skills[i].user_tpl);
    r->out_mode = ai->skills[i].out_mode;
    r->in_image = ai->skills[i].in_image;
    r->stream_out = r->out_mode == AFE_SKILL_OUT_PANEL;   /* 面板那一路走流式：回答一段一段到，面板上看得见 */

    char title[AFE_NAME_MAX + 32];
    snprintf(title, sizeof title, "%s：%s", ai->skills[i].name, r->name);
    afe_job *job = afe_job_run_async(a, skill_work, skill_done, r, title);
    if (!job) { free(r); afe_note(a, "系统这会儿起不了新的线程，转换没发出去", CUI_TONE_WARNING); return; }
    job->kind = AFE_JOB_AI;
    ai->skill_job = job;
    if (r->stream_out) {
        /* 面板马上打开，对话当场建好：请求气泡先挂出来（像真实对话一样，先有你的话，
         * 再是打字三点、流式的回答）。回答收工时 skill_done 把 turn 追加到这场对话上 */
        afe_ai_result *res = calloc(1, sizeof *res);
        if (res) {
            char req[160];
            snprintf(res->skill, sizeof res->skill, "%s", r->skill);
            snprintf(res->src, sizeof res->src, "%s", r->name);
            snprintf(res->src_path, sizeof res->src_path, "%s", r->src);
            snprintf(res->model, sizeof res->model, "%s", r->cfg.model);
            res->skill_idx = r->skill_idx;
            res->in_image = r->in_image;               /* 重新生成第一轮时要重新读图 */
            snprintf(res->skill_slug, sizeof res->skill_slug, "%s", r->skill_slug);
            snprintf(res->system, sizeof res->system, "%s", r->prompt);
            snprintf(req, sizeof req, "%s：%s", r->skill, r->name);
            result_push(res, true, strdup(req), NULL);
            /* 同一文件重跑：替换重开；换了文件：原来那场收进历史（能切回来） */
            afe_ai_result *old = ai->result;
            if (old && !strcmp(old->src_path, r->src)) afe_ai_result_release(a);
            else result_archive(a, old);
            ai->result = res;
            ai->result_version++;
            ai->panel = true;
            r->conv = res;
        }
    }
}
