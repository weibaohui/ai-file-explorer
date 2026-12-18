/*
 * ext_http.c —— 扩展更新用的两个 GET 入口
 *
 * 应用层通过 ai.h 调这里；真正的网络仍集中在 ai_http，不另外引入下载器。
 * Release 的 JSON 很小，直接进内存；zip 一边到一边落临时文件，超过上限就断掉。
 */
#include "../ai.h"
#include "../client/ai_http.h"
#include "../../base.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

static void say(char *error, size_t cap, const afe_http_res *res) {
    if (!error || !cap) return;
    snprintf(error, cap, "%s", res->error[0] ? res->error : "网络出错");
}

bool afe_ext_http_latest(const char *url, const volatile int *cancel, char *json, size_t cap,
                         size_t *len, char *error, size_t error_cap, int *status) {
    if (error && error_cap) error[0] = 0;
    if (len) *len = 0;
    if (!json || cap < 2) {
        if (error && error_cap) snprintf(error, error_cap, "查询结果缓冲太小");
        if (status) *status = 0;
        return false;
    }
    json[0] = 0;
    afe_http_res res = { 0 };
    bool ok = afe_http_get_bytes(url, NULL, 20, cancel, cap - 1, json, cap, len, &res);
    if (status) *status = res.status;
    if (!ok && (!res.status || res.status == 200)) say(error, error_cap, &res);
    afe_http_res_free(&res);
    if (len) json[(*len < cap) ? *len : cap - 1] = '\0';
    return ok;
}

static bool write_file(void *file, const char *bytes, size_t n) {
    return fwrite(bytes, 1, n, (FILE *)file) == n;
}

static void set_error(char *error, size_t cap, const char *text) {
    if (error && cap) snprintf(error, cap, "%s", text);
}

bool afe_ext_http_download(const char *url, const volatile int *cancel, const char *path,
                           size_t max_bytes, char *error, size_t error_cap) {
    if (error && error_cap) error[0] = 0;
    char tmp[AFE_PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s.dl", path) >= (int)sizeof tmp) {
        set_error(error, error_cap, "临时文件路径太长");
        return false;
    }
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (error && error_cap) snprintf(error, error_cap, "无法创建临时文件：%s", strerror(errno));
        return false;
    }
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        int saved = errno;
        close(fd);
        unlink(tmp);
        if (error && error_cap) snprintf(error, error_cap, "无法创建临时文件：%s", strerror(saved));
        return false;
    }
    afe_http_res res = { 0 };
    bool ok = afe_http_get_to(url, NULL, 120, cancel, max_bytes, write_file, fp, &res);
    bool closed = fclose(fp) == 0;
    if (!ok || !closed) {
        unlink(tmp);
        if (!ok) say(error, error_cap, &res);
        else set_error(error, error_cap, "临时文件写入失败");
        afe_http_res_free(&res);
        return false;
    }
    afe_http_res_free(&res);
    if (rename(tmp, path) != 0) {
        int saved = errno;
        unlink(tmp);
        if (error && error_cap) snprintf(error, error_cap, "保存下载失败：%s", strerror(saved));
        return false;
    }
    return true;
}
