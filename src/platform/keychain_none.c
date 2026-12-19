#include "keychain.h"

int afe_keychain_get(const char *account, char *out, size_t cap) {
    (void)account;
    if (out && cap) out[0] = 0;
    return AFE_KEYCHAIN_UNAVAILABLE;
}

int afe_keychain_set(const char *account, const char *value) {
    (void)account; (void)value;
    return AFE_KEYCHAIN_UNAVAILABLE;
}

int afe_keychain_delete(const char *account) {
    (void)account;
    return AFE_KEYCHAIN_UNAVAILABLE;
}

bool afe_keychain_available(void) { return false; }
