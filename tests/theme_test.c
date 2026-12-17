#include "../src/extensions.h"

#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
    char id[AFE_PATH_MAX];
    CHECK(afe_ext_sanitize_native_id(" native ", id, sizeof id) && !strcmp(id, "native"));
    CHECK(afe_ext_sanitize_native_id("blue  sky", id, sizeof id) && !strcmp(id, "blue--sky"));
    CHECK(afe_ext_sanitize_native_id("a/b\\c=d\ae", id, sizeof id) && !strcmp(id, "a-b-c-d-e"));
    CHECK(!afe_ext_sanitize_native_id(" \t ", id, sizeof id));
    CHECK(!afe_ext_sanitize_native_id("", id, sizeof id));
    return 0;
}
