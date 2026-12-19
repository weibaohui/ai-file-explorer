/*
 * icons.c —— 文件图标套餐
 *
 * 套餐放在个人文件夹的 icons/ 里（自测用 AFE_ICONS_DIR 指到沙盒），一个套餐一个子文件夹：
 *   manifest.json
 *   icons/<kind>.png、<kind>-light.png、<kind>-dark.png
 * manifest 只读 id、name、version、author、description 和 default；图标文件只是资源，
 * 不执行也不解释路径。扫描和尺寸、字节上限检查在后台任务里做；解码完成后在界面线程上传。
 * 只缓存当前套餐当前明暗的一套纹理；目录没了或设置指向的套餐无效时回到 CUI 内置图标。
 */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 200809L
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"
#include "platform/media.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <strings.h>
#include <sys/stat.h>

#include <yyjson.h>

static const char *const k_kinds[AFE_ICON_KIND_COUNT] = {
    "folder", "app", "image", "audio", "video", "archive", "code", "doc",
    "pdf", "sheet", "slide", "font", "link", "file", "executable",
};

bool afe_icons_dir_path(char *out, size_t cap) {
    const char *env = getenv("AFE_ICONS_DIR");
    if (env && *env) {
        snprintf(out, cap, "%s", env);
        return true;
    }
    afe_user_data_dir(out, cap);
    size_t n = strlen(out);
    if (!n || n + 7 >= cap) return false;
    strcpy(out + n, "/icons");
    return true;
}

static void cut_utf8(char *out, size_t cap, const char *text) {
    size_t n = strlen(text), used = 0;
    while (used < cap - 1) {
        unsigned char c = (unsigned char)text[used];
        size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 :
                     (c & 0xF8) == 0xF0 ? 4 : 1;
        if (used + len >= cap || used + len > n) break;
        memcpy(out + used, text + used, len);
        used += len;
    }
    out[used] = 0;
}

static bool valid_id(const char *id) {
    if (!id || !*id || strlen(id) >= AFE_ICON_ID_MAX) return false;
    for (const unsigned char *p = (const unsigned char *)id; *p; p++)
        if (*p == '/' || *p <= ' ' || *p == 127) return false;
    return true;
}

static bool local_path(const char *root, const char *path, char *out, size_t cap) {
    char resolved[AFE_PATH_MAX], root_resolved[AFE_PATH_MAX];
    if (!realpath(path, resolved) || !realpath(root, root_resolved)) return false;
    size_t n = strlen(root_resolved);
    if (!n || strncmp(resolved, root_resolved, n) != 0 ||
        (resolved[n] && resolved[n] != '/'))
        return false;
    return snprintf(out, cap, "%s", resolved) < (int)cap;
}

static bool open_local_file(const char *root, const char *path, int *out) {
    char resolved[AFE_PATH_MAX];
    if (!local_path(root, path, resolved, sizeof resolved)) return false;
    int fd = open(resolved, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }
    *out = fd;
    return true;
}

static bool read_local_file(const char *root, const char *path, uint8_t *out, size_t cap,
                            size_t *read_n) {
    int fd;
    if (!open_local_file(root, path, &fd)) return false;
    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return false;
    }
    size_t n = fread(out, 1, cap - 1, fp);
    bool complete = !ferror(fp);
    fclose(fp);
    out[n] = 0;
    if (read_n) *read_n = n;
    return complete;
}

static int pack_cmp(const void *left, const void *right) {
    const afe_icon_pack *a = left, *b = right;
    return strcmp(a->id, b->id);
}

static void load_manifest(afe_icon_pack *pack, const char *slug) {
    char file[AFE_PATH_MAX + 32], icons[AFE_PATH_MAX + 16];
    char resolved_slug[AFE_PATH_MAX];
    if (!local_path(slug, slug, resolved_slug, sizeof resolved_slug)) {
        snprintf(pack->error, sizeof pack->error, "套餐路径无效");
        return;
    }
    snprintf(pack->root, sizeof pack->root, "%s", resolved_slug);
    snprintf(pack->id, sizeof pack->id, "%s", afe_path_last(resolved_slug));
    snprintf(pack->name, sizeof pack->name, "%s", pack->id);
    snprintf(icons, sizeof icons, "%s/icons", resolved_slug);
    snprintf(file, sizeof file, "%s/manifest.json", resolved_slug);
    struct stat st;
    if (stat(file, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(pack->error, sizeof pack->error, "缺少 manifest.json");
        return;
    }
    if (st.st_size > 8192) {
        snprintf(pack->error, sizeof pack->error, "manifest.json 太大");
        return;
    }
    int root_fd = open(resolved_slug, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_fd < 0 ||
        fstatat(root_fd, "icons", &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(st.st_mode)) {
        if (root_fd >= 0) close(root_fd);
        snprintf(pack->error, sizeof pack->error, "缺少 icons 目录");
        return;
    }
    close(root_fd);
    uint8_t json[8192];
    size_t n;
    if (!read_local_file(resolved_slug, file, json, sizeof json, &n)) {
        snprintf(pack->error, sizeof pack->error, "打不开 manifest.json");
        return;
    }
    json[n] = 0;
    yyjson_doc *doc = yyjson_read((const char *)json, n, 0);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    if (!doc || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        snprintf(pack->error, sizeof pack->error, "manifest.json 格式有误");
        return;
    }
    yyjson_val *value = yyjson_obj_get(root, "id");
    if (yyjson_is_str(value)) {
        if (!valid_id(yyjson_get_str(value))) {
            yyjson_doc_free(doc);
            snprintf(pack->error, sizeof pack->error, "manifest.json 的 id 无效");
            return;
        }
        snprintf(pack->id, sizeof pack->id, "%s", yyjson_get_str(value));
    }
    value = yyjson_obj_get(root, "name");
    if (yyjson_is_str(value)) cut_utf8(pack->name, sizeof pack->name, yyjson_get_str(value));
    value = yyjson_obj_get(root, "version");
    if (yyjson_is_str(value)) cut_utf8(pack->version, sizeof pack->version, yyjson_get_str(value));
    value = yyjson_obj_get(root, "author");
    if (yyjson_is_str(value)) cut_utf8(pack->author, sizeof pack->author, yyjson_get_str(value));
    value = yyjson_obj_get(root, "description");
    if (yyjson_is_str(value)) cut_utf8(pack->description, sizeof pack->description, yyjson_get_str(value));
    yyjson_doc_free(doc);
    if (!valid_id(pack->id)) {
        snprintf(pack->error, sizeof pack->error, "manifest.json 的 id 无效");
        return;
    }
    pack->valid = true;
}

#define ICON_SCAN_NAMES_MAX 65536
#define ICON_SCAN_VALID_MAX 512

static int scan_name_cmp(const void *left, const void *right) {
    return strcmp((const char *)left, (const char *)right);
}

static void scan_catalog(afe_icon_pack packs[], int *count, int *valid, bool *truncated) {
    *count = 0;
    *valid = 0;
    *truncated = false;
    char dir[AFE_PATH_MAX];
    if (!afe_icons_dir_path(dir, sizeof dir)) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    int cap = 64, n = 0;
    char (*names)[AFE_NAME_MAX] = malloc((size_t)cap * sizeof *names);
    if (!names) {
        closedir(dp);
        return;
    }
    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.') continue;
        struct stat st;
        if (fstatat(dirfd(dp), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISDIR(st.st_mode))
            continue;
        if (n == cap) {
            if (cap >= ICON_SCAN_NAMES_MAX) {
                *truncated = true;
                break;
            }
            int next = cap * 2;
            if (next > ICON_SCAN_NAMES_MAX) next = ICON_SCAN_NAMES_MAX;
            char (*grown)[AFE_NAME_MAX] = realloc(names, (size_t)next * sizeof *names);
            if (!grown) {
                *truncated = true;
                break;
            }
            names = grown;
            cap = next;
        }
        snprintf(names[n], AFE_NAME_MAX, "%s", de->d_name);
        n++;
    }
    closedir(dp);
    qsort(names, (size_t)n, sizeof names[0], scan_name_cmp);
    /* 只留住有效套餐：逐个读 manifest，无效目录不占内存也不占后面的有效名额。 */
    afe_icon_pack *candidates = calloc(ICON_SCAN_VALID_MAX, sizeof *candidates);
    if (!candidates) {
        free(names);
        return;
    }
    int valid_n = 0;
    for (int i = 0; i < n; i++) {
        char sub[AFE_PATH_MAX];
        if ((size_t)snprintf(sub, sizeof sub, "%s/%s", dir, names[i]) >= sizeof sub) continue;
        if (valid_n >= ICON_SCAN_VALID_MAX) {
            *truncated = true;
            break;
        }
        afe_icon_pack *pack = &candidates[valid_n];
        memset(pack, 0, sizeof *pack);
        load_manifest(pack, sub);
        if (pack->valid) valid_n++;
    }
    qsort(candidates, (size_t)valid_n, sizeof candidates[0], pack_cmp);
    for (int i = 0; i < valid_n; i++) {
        bool dup = false;
        for (int old = 0; old < *count; old++) {
            if (!strcmp(packs[old].id, candidates[i].id)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        if (*count >= AFE_ICON_PACK_MAX) {
            *truncated = true;
            break;
        }
        packs[(*count)++] = candidates[i];
        (*valid)++;
    }
    free(names);
    free(candidates);
}

typedef struct {
    afe_app *a;
    afe_icon_pack packs[AFE_ICON_PACK_MAX];
    int pack_n;
    char selection[AFE_ICON_ID_MAX];
    char root[AFE_PATH_MAX];
    uint64_t gen;
    char paths[AFE_ICON_KIND_COUNT][2][AFE_PATH_MAX];
    afe_bitmap bitmaps[AFE_ICON_KIND_COUNT][2];
    int selection_index;
} icon_load;

static void release_pixels(icon_load *r) {
    for (int kind = 0; kind < AFE_ICON_KIND_COUNT; kind++)
        for (int dark = 0; dark < 2; dark++) {
            free(r->bitmaps[kind][dark].pixels);
            r->bitmaps[kind][dark] = (afe_bitmap){0};
        }
}

static void load_work(afe_job *j) {
    icon_load *r = j->user;
    if (r->selection_index < 0) return;
    size_t decoded_bytes = 0;
    for (int kind = 0; kind < AFE_ICON_KIND_COUNT && !afe_job_cancelled(j); kind++) {
        for (int dark = 0; dark < 2 && !afe_job_cancelled(j); dark++) {
            const char *path = r->paths[kind][dark];
            if (!path[0]) continue;
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
                char fallback[AFE_PATH_MAX];
                const char *ext = strrchr(path, '.');
                if (!ext) continue;
                snprintf(fallback, sizeof fallback, "%.*s.png", (int)(ext - path), path);
                path = fallback;
                if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
            }
            if (st.st_size > AFE_ICON_FILE_MAX ||
                decoded_bytes + (size_t)st.st_size > AFE_ICON_BYTES_MAX)
                continue;
            int fd;
            if (!open_local_file(r->root, path, &fd)) continue;
            close(fd);
            afe_bitmap *out = &r->bitmaps[kind][dark];
            if (afe_decode_image(path, AFE_ICON_MAX_PIXELS, AFE_MEDIA_THUMBNAIL, out) &&
                out->pixels && out->w > 0 && out->h > 0 &&
                (size_t)out->w * (size_t)out->h * 4 <= AFE_ICON_FILE_MAX)
                decoded_bytes += (size_t)out->w * out->h * 4;
            else {
                free(out->pixels);
                *out = (afe_bitmap){0};
            }
        }
    }
}

static void clear_images(afe_app *a) {
    if (!a->ui) return;
    for (int kind = 0; kind < AFE_ICON_KIND_COUNT; kind++)
        for (int dark = 0; dark < 2; dark++) {
            if (a->icons.images[kind][dark].tex)
                cui_image_destroy(a->ui, a->icons.images[kind][dark].tex);
            a->icons.images[kind][dark] = (afe_icon_image){0};
        }
    a->icons.image_count = 0;
    a->icons.image_bytes = 0;
}

static void load_done(afe_job *j) {
    icon_load *r = j->user;
    afe_app *a = r->a;
    if (a->icons.load_job == j) a->icons.load_job = NULL;
    if (afe_job_cancelled(j)) {
        if (a->icons.loaded_gen == r->gen) a->icons.loaded_gen = 0;
        release_pixels(r);
        free(r);
        return;
    }
    if (a->icons.loaded_gen != r->gen) {
        release_pixels(r);
        free(r);
        return;
    }
    clear_images(a);
    for (int kind = 0; kind < AFE_ICON_KIND_COUNT; kind++)
        for (int dark = 0; dark < 2; dark++) {
            const afe_bitmap *bm = &r->bitmaps[kind][dark];
            if (!bm->pixels) continue;
            cui_texture tex = cui_image_create(a->ui, bm->w, bm->h, bm->pixels);
            if (!tex) continue;
            a->icons.images[kind][dark] = (afe_icon_image){ tex, bm->w, bm->h };
            a->icons.image_count++;
            a->icons.image_bytes += (size_t)bm->w * (size_t)bm->h * 4;
        }
    release_pixels(r);
    cui_request_redraw(a->ui);
    free(r);
}

static int selected_index(const afe_app *a, const afe_icon_pack packs[], int n) {
    const char *selection = afe_settings_get(a, "icon_pack");
    if (!*selection) return -1;
    for (int i = 0; i < n; i++)
        if (packs[i].valid && !strcmp(packs[i].id, selection)) return i;
    return -1;
}

static void build_active(afe_app *a, const afe_icon_pack *pack, int index) {
    if (!pack) {
        const char *selection = afe_settings_get(a, "icon_pack");
        snprintf(a->icons.active_id, sizeof a->icons.active_id, "%s", selection);
        snprintf(a->icons.active_name, sizeof a->icons.active_name, "默认");
        a->icons.active_default = true;
        a->icons.active_missing = *selection != 0;
        a->icons.active_ready = true;
        return;
    }
    snprintf(a->icons.active_id, sizeof a->icons.active_id, "%s", pack->id);
    snprintf(a->icons.active_name, sizeof a->icons.active_name, "%s", pack->name);
    a->icons.active_default = false;
    a->icons.active_missing = false;
    a->icons.active_ready = true;
    (void)index;
}

void afe_icons_tick(cui_ctx *ui, afe_app *a) {
    (void)ui;
    if (!a->icons.scan_job && a->icons.catalog_gen == 0) afe_icons_refresh(a, false);
    if (a->icons.scan_job || a->icons.load_job) return;
    int index = selected_index(a, a->icons.packs, a->icons.pack_n);
    uint64_t gen = a->icons.catalog_gen * 4096 + (uint64_t)(index + 4097);
    if (gen == a->icons.loaded_gen) return;
    icon_load *r = calloc(1, sizeof *r);
    if (!r) return;
    r->a = a;
    r->gen = gen;
    r->selection_index = index;
    if (index >= 0) {
        const afe_icon_pack *pack = &a->icons.packs[index];
        snprintf(a->icons.root, sizeof a->icons.root, "%s", pack->root);
        snprintf(r->root, sizeof r->root, "%s", pack->root);
        for (int kind = 0; kind < AFE_ICON_KIND_COUNT; kind++)
            for (int dark = 0; dark < 2; dark++) {
                char name[64];
                snprintf(name, sizeof name, "%s%s.png", k_kinds[kind],
                         dark ? "-dark" : "-light");
                snprintf(r->paths[kind][dark], sizeof r->paths[kind][0], "%s/icons/%s", a->icons.root, name);
            }
        build_active(a, pack, index);
    } else build_active(a, NULL, -1);
    a->icons.loaded_gen = gen;
    a->icons.load_job = afe_job_run(a, AFE_JOB_SCAN, load_work, load_done, r, "加载文件图标");
    if (!a->icons.load_job) {
        a->icons.loaded_gen = 0;
        free(r);
    }
}

typedef struct {
    afe_app *a;
    afe_icon_pack packs[AFE_ICON_PACK_MAX];
    int pack_n, valid_n;
    uint64_t gen;
    bool truncated;
} icon_scan;

static void scan_work(afe_job *j) {
    icon_scan *r = j->user;
    scan_catalog(r->packs, &r->pack_n, &r->valid_n, &r->truncated);
}

static void scan_done(afe_job *j) {
    icon_scan *r = j->user;
    afe_app *a = r->a;
    if (a->icons.scan_job == j) a->icons.scan_job = NULL;
    bool notify = a->icons.scan_notify;
    a->icons.scan_notify = false;
    if (afe_job_cancelled(j)) {
        free(r);
        return;
    }
    memcpy(a->icons.packs, r->packs, sizeof r->packs);
    a->icons.pack_n = r->pack_n;
    a->icons.valid_n = r->valid_n;
    a->icons.catalog_gen++;
    a->icons.scan_truncated = r->truncated;
    if (notify) {
        char msg[96];
        snprintf(msg, sizeof msg, "已识别 %d 个图标套餐%s", r->valid_n,
                 r->truncated ? "（达到上限）" : "");
        afe_note(a, msg, CUI_TONE_SUCCESS);
    }
    free(r);
}

void afe_icons_refresh(afe_app *a, bool manual) {
    if (a->icons.scan_job) {
        a->icons.scan_notify |= manual;
        return;
    }
    icon_scan *r = calloc(1, sizeof *r);
    if (!r) {
        if (manual) afe_note(a, "无法扫描图标目录", CUI_TONE_WARNING);
        return;
    }
    r->a = a;
    a->icons.scan_notify = manual;
    a->icons.scan_job = afe_job_run(a, AFE_JOB_SCAN, scan_work, scan_done, r, "扫描图标套餐");
    if (!a->icons.scan_job) {
        free(r);
        a->icons.scan_notify = false;
        if (manual) afe_note(a, "无法启动图标扫描", CUI_TONE_WARNING);
    }
}

void afe_icons_init(afe_app *a) {
    memset(&a->icons, 0, sizeof a->icons);
    snprintf(a->icons.active_name, sizeof a->icons.active_name, "默认");
    a->icons.active_default = true;
}

void afe_icons_release(afe_app *a) {
    afe_job_detach(&a->icons.scan_job);
    afe_job_detach(&a->icons.load_job);
}

int afe_icons_count(const afe_app *a) { return a->icons.valid_n; }

int afe_icons_entry(const afe_app *a, int selection) {
    if (selection < 0) return -1;
    int seen = 0;
    for (int i = 0; i < a->icons.pack_n; i++) {
        if (!a->icons.packs[i].valid) continue;
        if (seen++ == selection) return i;
    }
    return -1;
}

int afe_icons_active_ready(const afe_app *a) { return a->icons.active_ready ? 1 : 0; }

const char *afe_icons_id(const afe_app *a, int i) {
    i = afe_icons_entry(a, i);
    return i >= 0 ? a->icons.packs[i].id : "";
}

const char *afe_icons_name(const afe_app *a, int i) {
    i = afe_icons_entry(a, i);
    return i >= 0 ? a->icons.packs[i].name : "";
}

const char *afe_icons_meta(const afe_app *a, int i) {
    i = afe_icons_entry(a, i);
    if (i < 0) return "";
    const afe_icon_pack *p = &a->icons.packs[i];
    if (p->version[0] && p->author[0]) return "v版本 · 作者";
    if (p->version[0]) return "v版本";
    if (p->author[0]) return "作者";
    return "";
}

int afe_icons_selected(const afe_app *a) {
    int index = selected_index(a, a->icons.packs, a->icons.pack_n);
    if (index < 0) return -1;
    int selection = 0;
    for (int i = 0; i < a->icons.pack_n; i++) {
        if (!a->icons.packs[i].valid) continue;
        if (i == index) return selection;
        selection++;
    }
    return -1;
}

bool afe_icons_set(afe_app *a, int i) {
    int index = i == 0 ? -1 : afe_icons_entry(a, i - 1);
    if (i != 0 && index < 0) return false;
    const char *id = index < 0 ? "" : a->icons.packs[index].id;
    if (i > 0 && !*id) return false;
    if (!afe_settings_set_persistent(a, "icon_pack", id)) {
        afe_note(a, "未能保存文件图标套餐", CUI_TONE_WARNING);
        return false;
    }
    if (a->ui) cui_request_redraw(a->ui);
    return true;
}

cui_texture afe_kind_texture(afe_app *a, afe_kind kind) {
    bool dark = a->ui && cui_get_theme_mode(a->ui) == CUI_THEME_DARK;
    int slot = kind >= 0 && kind < AFE_KIND_COUNT ? kind : AFE_KIND_FILE;
    const afe_icon_image *im = &a->icons.images[slot][dark];
    return im->tex;
}

cui_texture afe_entry_texture(afe_app *a, const afe_entry *e) {
    bool dark = a->ui && cui_get_theme_mode(a->ui) == CUI_THEME_DARK;
    int slot = e->is_exec ? AFE_ICON_EXECUTABLE : (e->kind >= 0 && e->kind < AFE_KIND_COUNT ? e->kind : AFE_KIND_FILE);
    return a->icons.images[slot][dark].tex;
}
