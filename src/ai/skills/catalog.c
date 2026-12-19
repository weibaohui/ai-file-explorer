/*
 * catalog.c —— 声明式技能：skills 文件夹里的 manifest.json + SKILL.md，加载成右键菜单
 *
 * 技能放在 ~/.FileExplorer/extensions/skills/，兼容旧目录 ~/.FileExplorer/skills/（自测用 AFE_EXTENSIONS_DIR / AFE_SKILLS_DIR 指到沙盒），
 * 一个技能一个子文件夹：
 *   manifest.json   {"name":"转换为 Markdown","accept":["*"],"position":"bottom"}
 *   SKILL.md        任务说明，发给模型当 system
 * 两样都在、名字和说明都不空，才加载成一个菜单项；缺一样、JSON 读不了都跳过。
 * 技能只是提示词和菜单文案：它执行不了任何代码，也扩大不了宿主的权限（指南 M4 的红线）。
 * 启动时预热，菜单按需异步刷新。工作线程只构造私有快照。
 */
#if !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "../ai_internal.h"
#include "input.h"
#include "../../monotonic.h"
#include "../../extensions.h"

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
#define PACK_MAX 16                      /* 最多加载这么多个技能包（与 afe_ai 里的数组一致）*/
#define SKILL_MAX 32                     /* 最多加载这么多个技能（与 afe_ai 里的数组一致）*/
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

bool afe_skills_extension_dir_path(char *out, size_t cap) {
    return afe_ext_skills_dir(out, cap);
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

#define SKILL_SCAN_NAMES_MAX 65536
#define SKILL_MANIFEST_MAX 16383u
#define SKILL_META_MAX 8191u
#define SKILL_PROMPT_MAX (256u << 10)

static int skill_name_cmp(const void *left, const void *right) {
    return strcmp((const char *)left, (const char *)right);
}

static char (*list_subdirs(int dirfd, int *out_n, bool *truncated))[AFE_NAME_MAX] {
    if (out_n) *out_n = 0;
    if (truncated) *truncated = false;
    int lsfd = dup(dirfd);
    if (lsfd < 0) return NULL;
    DIR *dp = fdopendir(lsfd);
    if (!dp) { close(lsfd); return NULL; }
    int cap = 64, n = 0;
    char (*names)[AFE_NAME_MAX] = malloc((size_t)cap * sizeof *names);
    if (!names) {
        closedir(dp);
        if (truncated) *truncated = true;
        return NULL;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        struct stat st;
        if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (n == cap) {
            if (cap >= SKILL_SCAN_NAMES_MAX) {
                if (truncated) *truncated = true;
                break;
            }
            int next = cap * 2;
            if (next > SKILL_SCAN_NAMES_MAX) next = SKILL_SCAN_NAMES_MAX;
            char (*grown)[AFE_NAME_MAX] = realloc(names, (size_t)next * sizeof *names);
            if (!grown) {
                if (truncated) *truncated = true;
                break;
            }
            names = grown;
            cap = next;
        }
        snprintf(names[n], AFE_NAME_MAX, "%s", de->d_name);
        n++;
    }
    closedir(dp);
    qsort(names, (size_t)n, sizeof names[0], skill_name_cmp);
    if (out_n) *out_n = n;
    return names;
}

static bool pack_id_exists(const afe_skill_catalog *ai, const char *id) {
    for (int i = 0; i < ai->pack_n; i++)
        if (!strcmp(ai->packs[i].id, id)) return true;
    return false;
}

static bool load_single_skill(afe_skill_catalog *ai, int subfd, const char *slug, int pack_idx,
                              bool *full) {
    if (full) *full = false;
    if (!slug || !*slug) return false;
    if (pack_idx < 0) {
        for (int i = 0; i < ai->skill_n; i++)
            if (ai->skills[i].pack_idx < 0 && !strcmp(ai->skills[i].slug, slug)) return false;
    }
    /* 满额就先返回：不再读 manifest/SKILL.md，免得超限目录里的特殊文件拖住扫描。 */
    if (ai->skill_n >= SKILL_MAX) {
        if (full) *full = true;
        return false;
    }
    afe_ai_skill tmp;
    afe_ai_skill *sk = &tmp;
    memset(sk, 0, sizeof *sk);
    snprintf(sk->slug, sizeof sk->slug, "%s", slug);
    sk->pack_idx = pack_idx;
    sk->default_enabled = true;

    /* manifest 里可能带着 8K 的 user 模板，缓冲跟着放大，不然模板被悄悄截断还以为写全了 */
    char json[16384];
    size_t jn = 0;
    if (!afe_ext_read_at(subfd, "manifest.json", json, sizeof json, &jn, SKILL_MANIFEST_MAX)) return false;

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
        afe_skill_norm_ext(low, sizeof low, ext);
        if (!low[0]) continue;
        snprintf(sk->accept[sk->accept_n], sizeof sk->accept[0], "%s", low);
        sk->accept_n++;
    }
    yyjson_val *pos = yyjson_obj_get(root, "position");
    sk->top = yyjson_is_str(pos) && !strcmp(yyjson_get_str(pos), "top");
    yyjson_val *inp = yyjson_obj_get(root, "input");
    sk->in_image = yyjson_is_str(inp) && !strcmp(yyjson_get_str(inp), "image");
    sk->dir_input = yyjson_is_str(inp) && !strcmp(yyjson_get_str(inp), "dirlisting");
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

    size_t pn = 0;
    if (!afe_ext_read_at(subfd, "SKILL.md", sk->prompt, sizeof sk->prompt, &pn, SKILL_PROMPT_MAX)) return false;
    afe_ai_cut_utf8(sk->prompt, sizeof sk->prompt);
    if (!sk->prompt[0]) return false;                 /* 没有任务说明的技能不成菜单 */

    ai->skills[ai->skill_n++] = tmp;
    return true;
}

static void load_skill_folder(afe_skill_catalog *ai, int subfd, const char *slug,
                              afe_ai_pack *invalid, int *invalid_n) {
    struct stat st;
    bool has_meta = fstatat(subfd, "meta.json", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode);
    bool has_skills = fstatat(subfd, "skills", &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode);
    if (!has_meta) {
        bool full = false;
        if (load_single_skill(ai, subfd, slug, -1, &full)) return;
        if (full) {
            ai->partial = true;
            return;
        }
        if (!has_skills) return;
    }

    afe_ai_pack pk;
    memset(&pk, 0, sizeof pk);
    int skillsfd = -1;
    snprintf(pk.slug, sizeof pk.slug, "%s", slug);
    snprintf(pk.id, sizeof pk.id, "%s", slug);
    snprintf(pk.name, sizeof pk.name, "%s", slug);
    pk.default_enabled = true;

    if (!has_meta) {
        snprintf(pk.err, sizeof pk.err, "缺少 meta.json");
    } else {
        char json[8192];
        size_t jn = 0;
        if (!afe_ext_read_at(subfd, "meta.json", json, sizeof json, &jn, SKILL_META_MAX)) {
            snprintf(pk.err, sizeof pk.err, "打不开 meta.json");
        } else {
            yyjson_doc *doc = yyjson_read(json, jn, 0);
            if (!doc || !yyjson_is_obj(yyjson_doc_get_root(doc))) {
                if (doc) yyjson_doc_free(doc);
                snprintf(pk.err, sizeof pk.err, "meta.json 格式有误");
            } else {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *vid = yyjson_obj_get(root, "id");
                if (yyjson_is_str(vid) && yyjson_get_len(vid) > 0) {
                    const char *s = yyjson_get_str(vid);
                    if (yyjson_get_len(vid) >= sizeof pk.id || strlen(s) != yyjson_get_len(vid)) {
                        yyjson_doc_free(doc);
                        snprintf(pk.err, sizeof pk.err, "meta.json 的 id 无效");
                        goto append_pack;
                    }
                    snprintf(pk.id, sizeof pk.id, "%s", s);
                }
                yyjson_val *vname = yyjson_obj_get(root, "name");
                if (yyjson_is_str(vname) && yyjson_get_len(vname) > 0) {
                    snprintf(pk.name, sizeof pk.name, "%s", yyjson_get_str(vname));
                    afe_ai_cut_utf8(pk.name, sizeof pk.name);
                }
                yyjson_val *vdesc = yyjson_obj_get(root, "description");
                if (yyjson_is_str(vdesc)) {
                    snprintf(pk.desc, sizeof pk.desc, "%s", yyjson_get_str(vdesc));
                    afe_ai_cut_utf8(pk.desc, sizeof pk.desc);
                }
                yyjson_val *vver = yyjson_obj_get(root, "version");
                if (yyjson_is_str(vver)) {
                    snprintf(pk.version, sizeof pk.version, "%s", yyjson_get_str(vver));
                    afe_ai_cut_utf8(pk.version, sizeof pk.version);
                }
                yyjson_val *vauth = yyjson_obj_get(root, "author");
                if (yyjson_is_str(vauth)) {
                    snprintf(pk.author, sizeof pk.author, "%s", yyjson_get_str(vauth));
                    afe_ai_cut_utf8(pk.author, sizeof pk.author);
                }
                yyjson_val *ven = yyjson_obj_get(root, "enabled");
                if (yyjson_is_bool(ven)) pk.default_enabled = yyjson_get_bool(ven);
                yyjson_doc_free(doc);
                if (!has_skills) snprintf(pk.err, sizeof pk.err, "缺少 skills 目录");
                else pk.valid = true;
            }
        }
    }

append_pack:
    if (pack_id_exists(ai, pk.id)) return;
    if (pk.valid && ai->pack_n >= PACK_MAX) {
        ai->partial = true;
        return;
    }
    if (pk.valid) {
        skillsfd = openat(subfd, "skills", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (skillsfd < 0) {
            pk.valid = false;
            snprintf(pk.err, sizeof pk.err, "打不开 skills 目录");
        }
    }
    if (!pk.valid) {
        bool dup = pack_id_exists(ai, pk.id);
        for (int i = 0; !dup && invalid && i < *invalid_n; i++)
            if (!strcmp(invalid[i].id, pk.id)) dup = true;
        if (!dup && invalid && invalid_n) {
            if (*invalid_n < PACK_MAX) invalid[(*invalid_n)++] = pk;
            else ai->partial = true;
        }
        return;
    }
    int pack_idx = ai->pack_n++;
    ai->packs[pack_idx] = pk;

    int n = 0;
    bool truncated = false;
    char (*names)[AFE_NAME_MAX] = list_subdirs(skillsfd, &n, &truncated);
    if (names) {
        if (truncated) ai->partial = true;
        for (int i = 0; i < n; i++) {
            int sfd = openat(skillsfd, names[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sfd < 0) continue;
            bool full = false;
            if (load_single_skill(ai, sfd, names[i], pack_idx, &full))
                ai->packs[pack_idx].skill_count++;
            else if (full) {
                ai->partial = true;
                close(sfd);
                break;
            }
            close(sfd);
        }
        free(names);
    } else if (truncated) ai->partial = true;
    close(skillsfd);
}

typedef struct {
    afe_app *a;
    afe_skill_catalog snapshot;
    int error;
} scan_req;

static void scan_work(afe_job *j) {
    scan_req *r = j->user;
    afe_skill_catalog *ai = &r->snapshot;
    char dir[AFE_PATH_MAX];
    afe_ai_pack invalid[PACK_MAX];
    int invalid_n = 0;
    for (int pass = 0; pass < 2 && !afe_job_cancelled(j); pass++) {
        bool ok = pass == 0 ? afe_skills_extension_dir_path(dir, sizeof dir)
                            : afe_skills_dir_path(dir, sizeof dir);
        if (!ok) continue;
        int rootfd = -1;
        if (!afe_ext_open_dir(dir, &rootfd)) continue;
        int n = 0;
        bool truncated = false;
        char (*names)[AFE_NAME_MAX] = list_subdirs(rootfd, &n, &truncated);
        if (!names) {
            if (truncated) ai->partial = true;
            close(rootfd);
            continue;
        }
        if (truncated) ai->partial = true;
        for (int i = 0; i < n && !afe_job_cancelled(j); i++) {
            int subfd = openat(rootfd, names[i], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (subfd < 0) continue;
            load_skill_folder(ai, subfd, names[i], invalid, &invalid_n);
            close(subfd);
        }
        free(names);
        close(rootfd);
    }
    for (int i = 0; i < invalid_n; i++) {
        if (pack_id_exists(ai, invalid[i].id)) continue;
        if (ai->pack_n >= PACK_MAX) {
            ai->partial = true;
            break;
        }
        ai->packs[ai->pack_n++] = invalid[i];
    }
}

static void scan_done(afe_job *j) {
    scan_req *r = j->user;
    afe_ai *ai = r->a->ai;
    if (!ai || ai->scan_job != j) { free(r); return; }
    ai->scan_job = NULL;
    bool notify = ai->scan_notify;
    ai->scan_notify = false;
    if (r->error || afe_job_cancelled(j)) {
        if (notify) afe_note(r->a, "无法扫描技能目录", CUI_TONE_WARNING);
        free(r);
        return;
    }
    /* 扫描期间设置可能变化，按发布时的开关计算。 */
    afe_skill_catalog *c = &r->snapshot;
    for (int i = 0; i < c->pack_n; i++) {
        afe_ai_pack *p = &c->packs[i];
        p->enabled = p->valid && state_is_enabled(r->a, p->id, true, p->default_enabled);
    }
    int standalone = 0;
    for (int i = 0; i < c->skill_n; i++) {
        afe_ai_skill *s = &c->skills[i];
        if (s->pack_idx < 0) {
            standalone++;
            s->enabled = state_is_enabled(r->a, s->slug, false, s->default_enabled);
        } else s->enabled = c->packs[s->pack_idx].enabled && s->default_enabled;
    }
    ai->catalog = *c;
    ai->scan_after = afe_now_ms() + 5000;
    if (notify) {
        char msg[128];
        snprintf(msg, sizeof msg, "已识别 %d 个技能包，%d 个独立技能%s", c->pack_n, standalone,
                 c->partial ? "（达到上限）" : "");
        afe_note(r->a, msg, CUI_TONE_SUCCESS);
    }
    if (r->a->ui) cui_request_wakeup(r->a->ui, 0.001f);
    free(r);
}

void afe_skills_refresh(afe_app *a, bool manual) {
    afe_ai *ai = a->ai;
    if (!ai) return;
    if (ai->scan_job) { ai->scan_notify |= manual; return; }
    if (!manual && afe_now_ms() < ai->scan_after) return;
    scan_req *r = calloc(1, sizeof *r);
    if (r) {
        r->a = a;
                ai->scan_job = afe_job_run(a, AFE_JOB_SCAN, scan_work, scan_done, r, "扫描技能");
    }
    if (!ai->scan_job) {
        free(r);
        if (manual) afe_note(a, "无法启动技能扫描", CUI_TONE_WARNING);
    } else ai->scan_notify = manual;
}

int afe_skills_count(const afe_app *a) { return a->ai ? a->ai->catalog.skill_n : 0; }

bool afe_skills_enabled(const afe_app *a, int i) {
    return a->ai && i >= 0 && i < a->ai->catalog.skill_n && a->ai->catalog.skills[i].enabled;
}

int afe_skills_enabled_count(const afe_app *a) {
    if (!a->ai) return 0;
    int n = 0;
    for (int i = 0; i < a->ai->catalog.skill_n; i++)
        if (a->ai->catalog.skills[i].enabled) n++;
    return n;
}

bool afe_pack_set_enabled(afe_app *a, int pack_idx, bool on) {
    afe_ai *ai = a->ai;
    if (!ai || pack_idx < 0 || pack_idx >= ai->catalog.pack_n) return false;
    afe_ai_pack *pk = &ai->catalog.packs[pack_idx];
    if (!pk->valid || !state_set_enabled(a, pk->id, true, pk->default_enabled, on)) return false;
    pk->enabled = on;
    for (int i = 0; i < ai->catalog.skill_n; i++) {
        if (ai->catalog.skills[i].pack_idx == pack_idx)
            ai->catalog.skills[i].enabled = on && ai->catalog.skills[i].default_enabled;
    }
    return true;
}

bool afe_standalone_skill_set_enabled(afe_app *a, int skill_idx, bool on) {
    afe_ai *ai = a->ai;
    if (!ai || skill_idx < 0 || skill_idx >= ai->catalog.skill_n) return false;
    afe_ai_skill *sk = &ai->catalog.skills[skill_idx];
    if (sk->pack_idx >= 0 || !state_set_enabled(a, sk->slug, false, sk->default_enabled, on)) return false;
    sk->enabled = on;
    return true;
}

const char *afe_skills_name(const afe_app *a, int i) {
    return (a->ai && i >= 0 && i < a->ai->catalog.skill_n) ? a->ai->catalog.skills[i].name : "";
}

bool afe_skills_top(const afe_app *a, int i) {
    return a->ai && i >= 0 && i < a->ai->catalog.skill_n && a->ai->catalog.skills[i].top;
}

bool afe_skills_accept_name(const afe_app *a, int i, const char *name) {
    char ext[16];
    afe_skill_item_ext(ext, sizeof ext, name);
    return afe_skills_accepts(a, i, ext);
}

bool afe_skills_accepts(const afe_app *a, int i, const char *ext) {
    if (!a->ai || i < 0 || i >= a->ai->catalog.skill_n) return false;
    const afe_ai_skill *sk = &a->ai->catalog.skills[i];
    for (int k = 0; k < sk->accept_n; k++)
        if (!strcmp(sk->accept[k], "*") || !strcasecmp(sk->accept[k], ext)) return true;
    return sk->accept_n == 0;                         /* 没写 accept 就当任意文件都能用 */
}
