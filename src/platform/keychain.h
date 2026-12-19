#ifndef AFE_PLATFORM_KEYCHAIN_H
#define AFE_PLATFORM_KEYCHAIN_H

#include <stdbool.h>
#include <stddef.h>

/* macOS 钥匙串（Security.framework / SecItem）里保存一项通用密码。
 * 返回 AFE_KEYCHAIN_OK 表示找到了或写成了；NOT_FOUND 只是没有这一项；
 * UNAVAILABLE 是钥匙串本身用不了（没权限、被锁、锁屏不可读、写失败……）。
 * 调用的地方按这三档决定要不要退回设置文件。 */
enum {
    AFE_KEYCHAIN_UNAVAILABLE = -1,
    AFE_KEYCHAIN_OK = 0,
    AFE_KEYCHAIN_NOT_FOUND = 1
};

int afe_keychain_get(const char *account, char *out, size_t cap);
int afe_keychain_set(const char *account, const char *value);
int afe_keychain_delete(const char *account);
bool afe_keychain_available(void);

#endif /* AFE_PLATFORM_KEYCHAIN_H */
