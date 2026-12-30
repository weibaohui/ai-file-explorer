#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _POSIX_C_SOURCE 200809L
#endif
#include "../src/settings.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static int sync_calls;
static int fail_sync = -1;

int afe_test_fsync(int fd) {
    int call = sync_calls++;
    if (call == fail_sync) {
        errno = EIO;
        return -1;
    }
    (void)fd;
    return 0;
}

bool afe_path_parent(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
    if (!slash) return false;
    size_t len = slash == path ? 1 : (size_t)(slash - path);
    if (len + 1 > cap) return false;
    memcpy(out, path, len);
    out[len] = 0;
    return true;
}

static int write_file(const char *file, const char *text, bool durable) {
    char tmp[AFE_PATH_MAX + 16];
    FILE *fp = afe_user_data_begin(file, tmp, sizeof tmp);
    if (!fp || fputs(text, fp) == EOF) return 0;
    return durable ? afe_user_data_end_durable(fp, file, tmp) : afe_user_data_end(fp, file, tmp);
}

static int read_file(const char *file, char *out, size_t cap) {
    FILE *fp = fopen(file, "r");
    if (!fp) return 0;
    size_t n = fread(out, 1, cap - 1, fp);
    out[n] = 0;
    int ok = !ferror(fp) && fclose(fp) == 0;
    return ok;
}

int main(void) {
    char root[] = "/tmp/afe-user-data-test.XXXXXX";
    CHECK(mkdtemp(root) != NULL);
    char file[AFE_PATH_MAX], text[64];
    snprintf(file, sizeof file, "%s/index.idx", root);

    CHECK(write_file(file, "old\n", false));
    CHECK(sync_calls == 0);
    CHECK(write_file(file, "new\n", true));
    CHECK(sync_calls == 2);
    CHECK(read_file(file, text, sizeof text) && !strcmp(text, "new\n"));

    sync_calls = 0;
    fail_sync = 0;
    CHECK(!write_file(file, "partial\n", true));
    fail_sync = -1;
    CHECK(read_file(file, text, sizeof text) && !strcmp(text, "new\n"));

    sync_calls = 0;
    fail_sync = 1;
    CHECK(!write_file(file, "committed\n", true));
    fail_sync = -1;
    CHECK(read_file(file, text, sizeof text) && !strcmp(text, "committed\n"));

    sync_calls = 0;
    fail_sync = 0;
    CHECK(!afe_user_data_sync_parent(file));
    fail_sync = -1;
    CHECK(unlink(file) == 0 && rmdir(root) == 0);
    puts("user_data: OK");
    return 0;
}
