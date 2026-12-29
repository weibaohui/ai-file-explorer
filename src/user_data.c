/* 用户数据目录、旧版迁移和原子替换。各模块只负责自己的文件格式。 */
#define _POSIX_C_SOURCE 200809L
#include "settings.h"
#include "nav.h"
#include <fcntl.h>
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
    (void)mkdir(dir, 0700);
    /* 同目录独立临时文件，避免多窗口同时保存互相截断。 */
    if ((size_t)snprintf(tmp, tmpcap, "%s.XXXXXX", file) >= tmpcap) return NULL;
    int fd = mkstemp(tmp);
    if (fd < 0) return NULL;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fchmod(fd, 0600) < 0) {
        close(fd);
        unlink(tmp);
        return NULL;
    }
    FILE *fp = fdopen(fd, "w");
    if (!fp) { close(fd); unlink(tmp); }
    return fp;
}

bool afe_user_data_end(FILE *fp, const char *file, const char *tmp) {
    if (!fp) return false;
    bool written = !ferror(fp);
    if (fclose(fp) == 0 && written && rename(tmp, file) == 0) return true;
    unlink(tmp);
    return false;
}

bool afe_user_data_sync_parent(const char *file) {
    char dir[AFE_PATH_MAX];
    if (!file || !afe_path_parent(file, dir, sizeof dir)) return false;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    return ok;
}

bool afe_user_data_end_durable(FILE *fp, const char *file, const char *tmp) {
    if (!fp) return false;
    bool ok = !ferror(fp) && fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    if (fclose(fp) != 0) ok = false;
    if (!ok || rename(tmp, file) != 0) {
        unlink(tmp);
        return false;
    }
    return afe_user_data_sync_parent(file);
}
