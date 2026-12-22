/*
 * settings.c —— 设置的读写
 *
 * 存成纯文本，一行一项"键 = 值"，默认在
 *   ~/.FileExplorer/settings.conf
 * 不认识的键原样留着：以后加的新设置、用户手动加的，存盘时都不会被冲掉。
 * 文件不在就全按默认值；存不了（磁盘满、没权限）也不影响本次使用，只是下次启动就不在了。
 * AI 的密钥默认不在这里（在 macOS 钥匙串里）；只有钥匙串不可用时才退回这里保存。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 键值表                                                              */
/* ------------------------------------------------------------------ */

static void trim_right(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
}

/* 两头的空白去掉，中间的原样保留 */
static void trim(char *s) {
    char *v = s;
    while (*v == ' ' || *v == '\t') v++;
    if (v != s) memmove(s, v, strlen(v) + 1);
    trim_right(s);
}

static bool save(const afe_app *a) {
    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    afe_user_data_file("AFE_SETTINGS_FILE", "settings.conf", file, sizeof file);
    /* 这个文件里可能放着 AI 的密钥，所以只给本人读写（权限 600）：新建出来就是 600，以前留下的文件
     * 在头一次存盘时跟着换成 600。不带 AI 的构建里也这样写——用带 AI 的版本存过密钥以后，
     * 换回去用不带 AI 的版本，不能把那个文件又写回人人可读 */
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) return false;
    fprintf(fp, "# FileExplorer 的设置：一行一项「键 = 值」，可以手动改，重新启动后生效\n");
#ifdef AFE_ENABLE_AI
    fprintf(fp, "# ai.enabled / ai.url / ai.model / ai.effort 是 AI 功能的设置：启用、接口地址、模型、思考力度\n");
    fprintf(fp, "# AI 密钥保存在 macOS 钥匙串里；只有钥匙串不可用时，ai.key 才会退回这里保存（权限 600）\n");
#endif
    fprintf(fp, "# terminal 是「在终端中打开」执行的命令，{path} 会换成文件夹的路径\n");
    fprintf(fp, "# places_hidden 是个人收藏里不在侧栏显示的那几项（home desktop documents downloads applications"
                " pictures music movies），逗号分隔\n");
    fprintf(fp, "# open.<扩展名> 是这类文件双击打开时用的应用（应用的路径），比如 open.txt = /Applications/TextEdit.app；"
                "没写的按系统默认的\n");
    fprintf(fp, "# thumb_cache_mb / thumb_cache_days / thumb_cache_entries 是磁盘缩略图缓存的上限（MiB）、"
                "过期天数（0 不过期）和条数；0 MiB 或 0 条关掉磁盘缓存\n");
    for (int i = 0; i < a->settings.count; i++) fprintf(fp, "%s = %s\n", a->settings.items[i].key, a->settings.items[i].value);
    return afe_user_data_end(fp, file, tmp);
}

void afe_settings_load(afe_app *a) {
    a->settings.count = 0;
    char file[AFE_PATH_MAX];
    afe_user_data_file("AFE_SETTINGS_FILE", "settings.conf", file, sizeof file);
    FILE *fp = fopen(file, "r");
    if (!fp) return;
    char line[AFE_SET_VALUE_MAX + 64];
    while (a->settings.count < AFE_SETTINGS_MAX && fgets(line, sizeof line, fp)) {
        size_t n = strlen(line);
        if (n == sizeof line - 1 && line[n - 1] != '\n') {
            /* 这一行比缓冲还长（值超长了）：把剩下的也读掉，整行不要 */
            int c;
            while ((c = fgetc(fp)) != EOF && c != '\n') {}
            continue;
        }
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;    /* 注释、空行、没有 = 的都跳过 */
        *eq = 0;
        char *value = eq + 1;
        trim(line);
        trim(value);
        if (!line[0]) continue;
        if (strlen(line) >= sizeof a->settings.items[0].key || strlen(value) >= sizeof a->settings.items[0].value) continue;
        int at = a->settings.count;              /* 文件里同一项出现两次，以后面的为准 */
        for (int i = 0; i < a->settings.count; i++)
            if (!strcmp(a->settings.items[i].key, line)) { at = i; break; }
        snprintf(a->settings.items[at].key, sizeof a->settings.items[0].key, "%s", line);
        snprintf(a->settings.items[at].value, sizeof a->settings.items[0].value, "%s", value);
        if (at == a->settings.count) a->settings.count++;
    }
    fclose(fp);
}

const char *afe_settings_get(const afe_app *a, const char *key) {
    if (!key) return "";
    for (int i = 0; i < a->settings.count; i++)
        if (!strcmp(a->settings.items[i].key, key)) return a->settings.items[i].value;
    return "";
}

static bool mem_set(afe_app *a, const char *key, const char *value) {
    if (!key || !*key || strlen(key) >= sizeof a->settings.items[0].key) return false;
    if (value && strlen(value) >= AFE_SET_VALUE_MAX) return false;
    char v[AFE_SET_VALUE_MAX];
    snprintf(v, sizeof v, "%s", value ? value : "");
    trim(v);
    if (strlen(v) >= sizeof a->settings.items[0].value) return false;

    int at = -1;
    for (int i = 0; i < a->settings.count; i++)
        if (!strcmp(a->settings.items[i].key, key)) { at = i; break; }

    if (!v[0]) {                                /* 空值等于删掉这一项（下次按默认值） */
        if (at < 0) return true;                /* 本来就没有，不用存盘 */
        for (int i = at; i < a->settings.count - 1; i++) a->settings.items[i] = a->settings.items[i + 1];
        a->settings.count--;
    } else {
        if (at < 0) {
            if (a->settings.count >= AFE_SETTINGS_MAX) return false;
            at = a->settings.count++;
            snprintf(a->settings.items[at].key, sizeof a->settings.items[0].key, "%s", key);
        }
        snprintf(a->settings.items[at].value, sizeof a->settings.items[0].value, "%s", v);
    }
    return true;
}

static bool set_value(afe_app *a, const char *key, const char *value, bool require_disk) {
    if (!mem_set(a, key, value)) return false;
    bool saved = save(a);
    if (!require_disk || saved) afe_save_result(a, SAVE_SETTINGS, saved);
    return !require_disk || saved;
}

void afe_settings_retry(afe_app *a) {
    afe_save_result(a, SAVE_SETTINGS, save(a));
}

bool afe_settings_set(afe_app *a, const char *key, const char *value) {
    return set_value(a, key, value, false);
}

bool afe_settings_set_persistent(afe_app *a, const char *key, const char *value) {
    afe_setting saved[AFE_SETTINGS_MAX];
    memcpy(saved, a->settings.items, sizeof saved);
    int count = a->settings.count;
    if (set_value(a, key, value, true)) return true;
    memcpy(a->settings.items, saved, sizeof saved);
    a->settings.count = count;
    return false;
}

bool afe_settings_set_pair_keep(afe_app *a, const char *key1, const char *value1,
                                const char *key2, const char *value2) {
    afe_setting saved[AFE_SETTINGS_MAX];
    memcpy(saved, a->settings.items, sizeof saved);
    int count = a->settings.count;
    if (!mem_set(a, key1, value1) || !mem_set(a, key2, value2)) {
        memcpy(a->settings.items, saved, sizeof saved);
        a->settings.count = count;
        return false;
    }
    bool saved_ok = save(a);
    afe_save_result(a, SAVE_SETTINGS, saved_ok);
    return saved_ok;
}

/* 缩略图格子的边长（设置里的 thumb_size，64–256，默认 112） */
float afe_settings_thumb_size(const afe_app *a) {
    const char *v = afe_settings_get(a, "thumb_size");
    float f = v[0] ? (float)atoi(v) : (float)0;
    if (f < AFE_THUMB_MIN || f > AFE_THUMB_MAX) f = AFE_THUMB_DEFAULT;
    return f;
}

/* 滑块停下来以后把缩略图大小存进设置（连着拖的时候每帧都存就太费） */
void afe_settings_save_thumb_size(afe_app *a, float size) {
    char buf[16];
    snprintf(buf, sizeof buf, "%d", (int)(size + 0.5f));
    afe_settings_set(a, "thumb_size", buf);
}

/* 照片视图的目标行高（设置里的 photo_size，96–400，默认 180） */
float afe_settings_photo_size(const afe_app *a) {
    const char *v = afe_settings_get(a, "photo_size");
    float f = v[0] ? (float)atoi(v) : (float)0;
    if (f < AFE_PHOTO_MIN || f > AFE_PHOTO_MAX) f = AFE_PHOTO_DEFAULT;
    return f;
}

void afe_settings_save_photo_size(afe_app *a, float size) {
    char buf[16];
    snprintf(buf, sizeof buf, "%d", (int)(size + 0.5f));
    afe_settings_set(a, "photo_size", buf);
}

static const char *const list_column_names[] = { "name", "size", "mtime", "kind", "mode", "subdir" };

/* 列表列序。设置里只认完整的一遍六列，且名称必须第一：别的值（老数据、手改错了、半截值）
 * 都回默认，而不是拿一列都不全的布局硬撑。 */
static int list_column_token(const char *token, size_t n) {
    for (int k = 0; k < AFE_SORT_COUNT; k++)
        if (strlen(list_column_names[k]) == n && !strncmp(token, list_column_names[k], n)) return k;
    return -1;
}

static void list_columns_default(int *order) {
    const int fallback[] = { AFE_SORT_NAME, AFE_SORT_MTIME, AFE_SORT_SIZE,
                             AFE_SORT_KIND, AFE_SORT_MODE, AFE_SORT_SUBDIR };
    memcpy(order, fallback, sizeof fallback);
}

void afe_list_columns_load(afe_app *a) {
    list_columns_default(a->list_columns.order);
    const char *v = afe_settings_get(a, AFE_LIST_COLUMNS_KEY);
    if (!v[0]) return;

    int seen[AFE_SORT_COUNT] = {0};
    int order[AFE_SORT_COUNT];
    int at = 0;
    const char *p = v;
    while (*p) {
        const char *end = strchr(p, ',');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (at >= AFE_SORT_COUNT) return;
        int k = list_column_token(p, n);
        if (k < 0 || seen[k]) return;
        seen[k] = 1;
        order[at++] = k;
        if (!end) break;
        p = end + 1;
    }
    if (at != AFE_SORT_COUNT || order[0] != AFE_SORT_NAME) return;
    memcpy(a->list_columns.order, order, sizeof order);
}

void afe_list_columns_save(afe_app *a) {
    char value[AFE_SET_VALUE_MAX];
    size_t used = 0;
    value[0] = 0;
    for (int i = 0; i < AFE_SORT_COUNT; i++) {
        int k = a->list_columns.order[i];
        if (k < 0 || k >= AFE_SORT_COUNT) return;
        int n = snprintf(value + used, sizeof value - used, "%s%s", i ? "," : "", list_column_names[k]);
        if (n < 0 || (size_t)n >= sizeof value - used) return;
        used += (size_t)n;
    }
    afe_settings_set(a, AFE_LIST_COLUMNS_KEY, value);
}
