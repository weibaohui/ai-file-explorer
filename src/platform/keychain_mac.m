/*
 * keychain_mac.m —— macOS 钥匙串里的 AI 密钥
 *
 * 用 Security.framework 的 SecItem 存一项通用密码（service = com.weibaohui.FileExplorer.ai，
 * account = ai.key）。自测不碰真的登录钥匙串：
 *   AFE_KEYCHAIN_FILE=/path      用一个私有文件当钥匙串（只给自测用）
 *   AFE_KEYCHAIN_DISABLE=1       当作钥匙串不可用，验证退回设置文件的那条路
 */
#import <Security/Security.h>
#include "keychain.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define KEYCHAIN_SERVICE_DEFAULT "com.weibaohui.FileExplorer.ai"

static bool disabled(void) {
    const char *e = getenv("AFE_KEYCHAIN_DISABLE");
    return e && *e && strcmp(e, "0");
}

static const char *service(void) {
    const char *e = getenv("AFE_KEYCHAIN_SERVICE");
    return e && *e ? e : KEYCHAIN_SERVICE_DEFAULT;
}

/* 自测用的文件钥匙串：一行就是那一个密钥。读写都只碰这一个文件，和真钥匙串完全隔开 */
static int file_get(const char *path, char *out, size_t cap) {
    FILE *fp = fopen(path, "r");
    if (!fp) return errno == ENOENT ? AFE_KEYCHAIN_NOT_FOUND : AFE_KEYCHAIN_UNAVAILABLE;
    size_t n = fread(out, 1, cap - 1, fp);
    bool bad = ferror(fp) != 0;
    fclose(fp);
    if (bad) { out[0] = 0; return AFE_KEYCHAIN_UNAVAILABLE; }
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) n--;
    out[n] = 0;
    return n ? AFE_KEYCHAIN_OK : AFE_KEYCHAIN_NOT_FOUND;
}

static int file_set(const char *path, const char *value) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return AFE_KEYCHAIN_UNAVAILABLE;
    size_t n = strlen(value), off = 0;
    bool ok = true;
    while (off < n) {
        ssize_t w = write(fd, value + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            ok = false;
            break;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) ok = false;
    if (!ok) unlink(path);
    return ok ? AFE_KEYCHAIN_OK : AFE_KEYCHAIN_UNAVAILABLE;
}

static CFStringRef cfstr(const char *s) {
    return CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
}

int afe_keychain_get(const char *account, char *out, size_t cap) {
    if (!account || !out || !cap) return AFE_KEYCHAIN_UNAVAILABLE;
    out[0] = 0;
    if (disabled()) return AFE_KEYCHAIN_UNAVAILABLE;
    const char *file = getenv("AFE_KEYCHAIN_FILE");
    if (file && *file) return file_get(file, out, cap);

    CFStringRef svc = cfstr(service()), acct = cfstr(account);
    if (!svc || !acct) {
        if (svc) CFRelease(svc);
        if (acct) CFRelease(acct);
        return AFE_KEYCHAIN_UNAVAILABLE;
    }
    const void *keys[] = { kSecClass, kSecAttrService, kSecAttrAccount, kSecReturnData, kSecMatchLimit };
    const void *vals[] = { kSecClassGenericPassword, svc, acct, kCFBooleanTrue, kSecMatchLimitOne };
    CFDictionaryRef q = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 5,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFTypeRef data = NULL;
    OSStatus st = q ? SecItemCopyMatching(q, &data) : errSecAllocate;
    if (q) CFRelease(q);
    CFRelease(svc);
    CFRelease(acct);
    if (st == errSecItemNotFound) {
        if (data) CFRelease(data);
        return AFE_KEYCHAIN_NOT_FOUND;
    }
    if (st != errSecSuccess || !data) {
        if (data) CFRelease(data);
        return AFE_KEYCHAIN_UNAVAILABLE;
    }
    int r = AFE_KEYCHAIN_UNAVAILABLE;
    if (CFGetTypeID(data) == CFDataGetTypeID()) {
        CFIndex n = CFDataGetLength((CFDataRef)data);
        if (n > 0 && (size_t)n < cap) {
            memcpy(out, CFDataGetBytePtr((CFDataRef)data), (size_t)n);
            out[n] = 0;
            r = AFE_KEYCHAIN_OK;
        }
    }
    CFRelease(data);
    return r;
}

int afe_keychain_set(const char *account, const char *value) {
    if (!account || !value) return AFE_KEYCHAIN_UNAVAILABLE;
    if (disabled()) return AFE_KEYCHAIN_UNAVAILABLE;
    const char *file = getenv("AFE_KEYCHAIN_FILE");
    if (file && *file) return file_set(file, value);

    CFStringRef svc = cfstr(service()), acct = cfstr(account);
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)value, (CFIndex)strlen(value));
    if (!svc || !acct || !data) {
        if (svc) CFRelease(svc);
        if (acct) CFRelease(acct);
        if (data) CFRelease(data);
        return AFE_KEYCHAIN_UNAVAILABLE;
    }
    const void *qkeys[] = { kSecClass, kSecAttrService, kSecAttrAccount };
    const void *qvals[] = { kSecClassGenericPassword, svc, acct };
    CFDictionaryRef q = CFDictionaryCreate(kCFAllocatorDefault, qkeys, qvals, 3,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const void *vkeys[] = { kSecValueData };
    const void *vvals[] = { data };
    CFDictionaryRef v = CFDictionaryCreate(kCFAllocatorDefault, vkeys, vvals, 1,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus st = errSecAllocate;
    if (q && v) st = SecItemUpdate(q, v);
    if (st == errSecItemNotFound && q) {
        const void *akeys[] = { kSecClass, kSecAttrService, kSecAttrAccount, kSecValueData, kSecAttrAccessible };
        const void *avals[] = { kSecClassGenericPassword, svc, acct, data,
                                kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly };
        CFDictionaryRef add = CFDictionaryCreate(kCFAllocatorDefault, akeys, avals, 5,
                                                 &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (add) {
            st = SecItemAdd(add, NULL);
            CFRelease(add);
        }
    }
    if (q) CFRelease(q);
    if (v) CFRelease(v);
    CFRelease(svc);
    CFRelease(acct);
    CFRelease(data);
    return st == errSecSuccess ? AFE_KEYCHAIN_OK : AFE_KEYCHAIN_UNAVAILABLE;
}

int afe_keychain_delete(const char *account) {
    if (!account) return AFE_KEYCHAIN_UNAVAILABLE;
    if (disabled()) return AFE_KEYCHAIN_UNAVAILABLE;
    const char *file = getenv("AFE_KEYCHAIN_FILE");
    if (file && *file) {
        if (unlink(file) == 0) return AFE_KEYCHAIN_OK;
        return errno == ENOENT ? AFE_KEYCHAIN_OK : AFE_KEYCHAIN_UNAVAILABLE;
    }

    CFStringRef svc = cfstr(service()), acct = cfstr(account);
    if (!svc || !acct) {
        if (svc) CFRelease(svc);
        if (acct) CFRelease(acct);
        return AFE_KEYCHAIN_UNAVAILABLE;
    }
    const void *keys[] = { kSecClass, kSecAttrService, kSecAttrAccount };
    const void *vals[] = { kSecClassGenericPassword, svc, acct };
    CFDictionaryRef q = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus st = q ? SecItemDelete(q) : errSecAllocate;
    if (q) CFRelease(q);
    CFRelease(svc);
    CFRelease(acct);
    return (st == errSecSuccess || st == errSecItemNotFound) ? AFE_KEYCHAIN_OK : AFE_KEYCHAIN_UNAVAILABLE;
}

bool afe_keychain_available(void) {
    if (disabled()) return false;
    const char *file = getenv("AFE_KEYCHAIN_FILE");
    if (file && *file) return true;
    /* 不为了探活弹窗：拿一项不存在的账号问一次，只认「没找到 / 成功」算可用 */
    CFStringRef svc = cfstr(service()), acct = cfstr("__afe_probe__");
    if (!svc || !acct) {
        if (svc) CFRelease(svc);
        if (acct) CFRelease(acct);
        return false;
    }
    const void *keys[] = { kSecClass, kSecAttrService, kSecAttrAccount, kSecMatchLimit };
    const void *vals[] = { kSecClassGenericPassword, svc, acct, kSecMatchLimitOne };
    CFDictionaryRef q = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 4,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus st = q ? SecItemCopyMatching(q, NULL) : errSecAllocate;
    if (q) CFRelease(q);
    CFRelease(svc);
    CFRelease(acct);
    return st == errSecSuccess || st == errSecItemNotFound;
}
