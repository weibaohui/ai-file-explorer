/*
 * session.c —— 上次开着哪些标签页，下次启动时恢复
 *
 * 存成纯文本，默认在
 *   ~/.FileExplorer/session.txt
 * 一行一个标签页："路径 | 锁没锁 | 颜色序号"，最后一行 "active 序号" 记着当时开着哪一页。
 *
 * 开着的标签页一有变化（换文件夹、开关、挪位置、锁定、改颜色）就在那一帧结束时存盘，
 * 不靠"正常退出"那一步：被强制退出、崩溃，下次打开也还是最后一刻的样子。
 * 设置里把"启动时恢复上次的标签页"关掉，就既不恢复也不存。
 *
 * 路径不在这里检查：恢复出来的标签页一律在后台线程上读，网络盘、已经拔掉的卷都不会
 * 卡住启动，读不出来的标签页里会写明原因。
 */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "app.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool afe_session_restore_on(const afe_app *a) {
    return strcmp(afe_settings_get(a, "session_restore"), "0") != 0;
}

/* 路径里的换行、回车和反斜杠转义成 \n、\r、\\：一条记录永远是一行。
 * v2 的文件头（下面那行带 "v2"）标明转义过了，老文件按原样读 */
static void session_write_path(FILE *fp, const char *path) {
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        if (*p == '\\') fputs("\\\\", fp);
        else if (*p == '\n') fputs("\\n", fp);
        else if (*p == '\r') fputs("\\r", fp);
        else fputc(*p, fp);
    }
}

static void session_decode_path(char *s) {
    char *out = s;
    for (char *p = s; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') *out++ = '\n';
            else if (*p == 'r') *out++ = '\r';
            else *out++ = *p;
        } else {
            *out++ = *p;
        }
    }
    *out = 0;
}

void afe_session_flush(afe_app *a) {
    if (!a->browser.session_dirty) return;
    if (!afe_session_restore_on(a)) {
        a->browser.session_dirty = false;
        afe_save_result(a, SAVE_SESSION, true);
        return;
    }
    char file[AFE_PATH_MAX], tmp[AFE_PATH_MAX + 8];
    afe_user_data_file("AFE_SESSION_FILE", "session.txt", file, sizeof file);
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp) { afe_save_result(a, SAVE_SESSION, false); return; }
    fprintf(fp, "# FileExplorer 上次开着的标签页 v2：一行一个「路径 | 锁定 0/1 | 颜色序号」，可以手动增删（路径里的换行写成 \\n）\n");
    for (int i = 0; i < a->browser.count; i++) {
        session_write_path(fp, a->browser.tabs[i].dir.path);
        fprintf(fp, "|%d|%d\n", a->browser.tabs[i].locked ? 1 : 0, a->browser.tabs[i].color);
    }
    fprintf(fp, "active %d\n", a->browser.active);
    bool ok = afe_user_data_end(fp, file, tmp);
    a->browser.session_dirty = !ok;
    afe_save_result(a, SAVE_SESSION, ok);
}

bool afe_session_restore(afe_app *a) {
    char file[AFE_PATH_MAX];
    afe_user_data_file("AFE_SESSION_FILE", "session.txt", file, sizeof file);
    FILE *fp = fopen(file, "r");
    if (!fp) return false;
    /* v2 路径里的反斜杠/换行转义后最多变成两倍长：读取行缓冲按两倍留 */
    char line[AFE_PATH_MAX * 2 + 16];
    int active = 0;
    bool escaped = false;                                   /* v2：路径里的换行是转义过的 */
    while (a->browser.count < AFE_MAX_TABS && fgets(line, sizeof line, fp)) {
        size_t n = strlen(line);
        if (n == sizeof line - 1 && line[n - 1] != '\n') {   /* 比缓冲还长的一行：整个不要 */
            int c;
            while ((c = fgetc(fp)) != EOF && c != '\n') {}
            continue;
        }
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!escaped && line[0] == '#') {
            if (strstr(line, " v2：") || strstr(line, " v2:")) escaped = true;
            continue;
        }
        if (!strncmp(line, "active ", 7)) { active = atoi(line + 7); continue; }
        /* 路径里什么字符都可能有（包括 |），所以从右边拆：最后一段是颜色，再往前一段是锁定 */
        char *color = strrchr(line, '|');
        if (!color || color == line) continue;
        *color++ = 0;
        char *locked = strrchr(line, '|');
        if (!locked || locked == line) continue;
        *locked++ = 0;
        if (line[0] != '/') continue;                        /* 注释、空行、不是绝对路径的都跳过 */
        if (escaped) session_decode_path(line);
        int c = atoi(color);
        afe_pane *p = &a->browser.tabs[a->browser.count];
        afe_pane_create_async(a, p, line);
        p->locked = atoi(locked) != 0;
        p->color = (uint8_t)(c >= 0 && c <= AFE_TAB_COLORS ? c : 0);
        a->browser.count++;
    }
    fclose(fp);
    if (a->browser.count == 0) return false;
    if (active < 0 || active >= a->browser.count) active = 0;
    a->browser.active = active;
    return true;
}
