/*
 * settings.c —— 设置的读写
 *
 * 存成纯文本，一行一项"键 = 值"，默认在
 *   ~/.FileExplorer/settings.conf
 * 不认识的键原样留着：以后加的新设置、用户手动加的，存盘时都不会被冲掉。
 * 文件不在就全按默认值；存不了（磁盘满、没权限）也不影响本次使用，只是下次启动就不在了。
 *
 * 用户数据目录下的几个文件（书签、设置、上次的标签页）用的都是同一套读写，公共的部分放在这里：
 * afe_user_data_file 算出文件在哪，afe_user_data_begin / end 负责先写临时文件再改名，
 * afe_user_data_upgrade 管换过存放位置以后把旧位置的文件挪过来。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* 这几个文件都放在个人文件夹下的 .FileExplorer 里（Finder 里要按 ⇧⌘. 才看得见）。
 * AFE_DATA_DIR_PREV 是上一版的位置（再往前是 AFE_DATA_DIR_OLD）：启动时挪过来，见 afe_user_data_upgrade */
#define AFE_DATA_DIR      ".FileExplorer"
#define AFE_DATA_DIR_PREV ".ai-file-explorer"
#define AFE_DATA_DIR_OLD  "Library/Application Support/ai-file-explorer"

void afe_user_data_file(const char *env, const char *name, char *out, size_t cap) {
    const char *e = getenv(env);                /* 自测时指到沙盒里，别动真的 */
    if (e && *e) { snprintf(out, cap, "%s", e); return; }
    const char *home = getenv("HOME");
    snprintf(out, cap, "%s/" AFE_DATA_DIR "/%s", home ? home : "", name);
}

/* 数据目录在哪儿（AI 的操作记录、技能文件夹都放在它下面） */
void afe_user_data_dir(char *out, size_t cap) {
    const char *home = getenv("HOME");
    snprintf(out, cap, "%s/" AFE_DATA_DIR, home ? home : "");
}

/* 存放的位置换过两次：最早在 ~/Library/Application Support/ai-file-explorer/，后来在
 * ~/.ai-file-explorer/，现在在 ~/.FileExplorer/。启动的时候、读这几个文件之前调一次，把旧位置上的挪过来：
 *   上一版的位置是整个目录（里面除了三个配置文件还有 AI 的操作记录、技能）：新的位置还没有这个目录
 *   就整个目录改名搬过去，一个文件都不落；两边都有就退一步按文件挪，新位置上已有的不盖掉，挪完旧目录
 *   空了连目录一起删，里面还有用户自己的文件就原样留着；
 *   更早的位置上哪一个文件还在，就照老办法一个一个挪过来，已有的不盖；
 *   三个文件里哪一个被环境变量指到别处了（自测就是这么跑的），哪儿都不挪——动不到真的。
 * 挪不过去（没权限、不在同一个卷上）就留在原地，什么都不会丢 */
void afe_user_data_upgrade(void) {
    static const struct { const char *env, *name; } files[] = {
        { "AFE_BOOKMARKS_FILE", "bookmarks.txt" },
        { "AFE_SETTINGS_FILE",  "settings.conf" },
        { "AFE_SESSION_FILE",   "session.txt" },
    };
    const char *home = getenv("HOME");
    if (!home || !*home) return;
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        const char *e = getenv(files[i].env);
        if (e && *e) return;
    }
    char dir[AFE_PATH_MAX], prev[AFE_PATH_MAX];
    snprintf(dir, sizeof dir, "%s/" AFE_DATA_DIR, home);
    snprintf(prev, sizeof prev, "%s/" AFE_DATA_DIR_PREV, home);
    if (access(prev, F_OK) == 0) {
        if (access(dir, F_OK) != 0) {
            (void)rename(prev, dir);            /* 新的位置还没有：整个目录一次搬走 */
        } else {
            for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
                char from[AFE_PATH_MAX], to[AFE_PATH_MAX];
                snprintf(from, sizeof from, "%s/%s", prev, files[i].name);
                snprintf(to, sizeof to, "%s/%s", dir, files[i].name);
                if (access(from, F_OK) == 0 && access(to, F_OK) != 0) (void)rename(from, to);
            }
            (void)rmdir(prev);                  /* 只有空目录删得掉；里面还有别的文件就原样留着 */
        }
    }
    (void)mkdir(dir, 0755);                     /* 没有的话建出来（已经在了也没关系），下面按文件挪要用 */
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        char neu[AFE_PATH_MAX], old[AFE_PATH_MAX];
        snprintf(neu, sizeof neu, "%s/%s", dir, files[i].name);
        snprintf(old, sizeof old, "%s/" AFE_DATA_DIR_OLD "/%s", home, files[i].name);
        if (access(old, F_OK) != 0 || access(neu, F_OK) == 0) continue;
        (void)rename(old, neu);
    }
    char olddir[AFE_PATH_MAX];
    snprintf(olddir, sizeof olddir, "%s/" AFE_DATA_DIR_OLD, home);
    (void)rmdir(olddir);                        /* 只有空目录删得掉 */
}

FILE *afe_user_data_begin(const char *file, char *tmp, size_t tmpcap) {
    char dir[AFE_PATH_MAX];
    if (!afe_path_parent(file, dir, sizeof dir)) return NULL;
    (void)mkdir(dir, 0755);                     /* 已经在了也没关系 */

    /* 先写到旁边的临时文件，写完再改名顶替正式文件：写到一半出错也不会留下半份 */
    snprintf(tmp, tmpcap, "%s.tmp", file);
    return fopen(tmp, "w");
}

FILE *afe_user_data_begin_private(const char *file, char *tmp, size_t tmpcap) {
    char dir[AFE_PATH_MAX];
    if (!afe_path_parent(file, dir, sizeof dir)) return NULL;
    (void)mkdir(dir, 0755);

    /* 文件一建出来就是 600（open 的 mode 只对新建的文件生效，所以打开以后再补一道 chmod：
     * 上次没写完留下的同名临时文件可能是别的权限）*/
    snprintf(tmp, tmpcap, "%s.tmp", file);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    (void)fchmod(fd, 0600);
    FILE *fp = fdopen(fd, "w");
    if (!fp) close(fd);
    return fp;
}

bool afe_user_data_end(FILE *fp, const char *file, const char *tmp) {
    if (!fp) return false;
    bool written = !ferror(fp);
    if (fclose(fp) == 0 && written && rename(tmp, file) == 0) return true;
    unlink(tmp);
    return false;
}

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
    FILE *fp = afe_user_data_begin_private(file, tmp, sizeof tmp);
    if (!fp) return false;
    fprintf(fp, "# FileExplorer 的设置：一行一项「键 = 值」，可以手动改，重新启动后生效\n");
#ifdef AFE_ENABLE_AI
    fprintf(fp, "# ai.enabled / ai.url / ai.model / ai.key / ai.effort 是 AI 功能的设置：启用、接口地址、模型、密钥、思考力度\n");
    fprintf(fp, "# ai.key 是明文存的，这个文件因此只有本人读得到；不想把密钥放在这里，把那一行删掉就行\n");
#endif
    fprintf(fp, "# terminal 是「在终端中打开」执行的命令，{path} 会换成文件夹的路径\n");
    fprintf(fp, "# places_hidden 是个人收藏里不在侧栏显示的那几项（home desktop documents downloads applications"
                " pictures music movies），逗号分隔\n");
    fprintf(fp, "# open.<扩展名> 是这类文件双击打开时用的应用（应用的路径），比如 open.txt = /Applications/TextEdit.app；"
                "没写的按系统默认的\n");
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

static bool set_value(afe_app *a, const char *key, const char *value, bool require_disk) {
    if (!key || !*key || strlen(key) >= sizeof a->settings.items[0].key) return false;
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
    bool saved = save(a);
    return saved || !require_disk;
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
