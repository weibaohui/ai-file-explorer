/*
 * native_none.c —— 不是 macOS 的时候：这一层的原生助手还没有实现（接口在 afe.h）
 *
 * native_mac.m 里那些「只有 AppKit 才办得了的事」，别的平台一件都还没接。这里先把
 * 技能回答进剪贴板这一件补上（ai_skill.c 的 output=clipboard 用到它），同 ai_http_none.c
 * 的分文件模式：函数照常编进去，一调就返回失败，界面上报一句「复制不进剪贴板」，不会崩。
 * 技能想去剪贴板又不落盘的话，在这类平台上等于什么都没发生——明说，不装作成功了。
 */
#include "../afe.h"

bool afe_native_clipboard_set(const char *text) {
    (void)text;
    return false;
}
