/*
 * native_mac.m —— macOS 上只有 AppKit 才办得了的事。这里只做搬运，不含业务逻辑；CUI 库没有改。
 *
 *   屏幕顶部的系统菜单栏：菜单里有什么由 menu.c 用 C 描述，每个菜单在打开之前重新问一遍，
 *   选中一项就回调 menu.c。窗口里原来那一行菜单去掉了，省出一行来。
 *
 * 用 -fobjc-arc 编译（CMakeLists.txt 里设的）。
 */
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>    /* objc_setAssociatedObject：把菜单的代理挂在菜单上 */
#include "afe.h"

@class AfeMenuTarget;
@class AfeMenuDelegate;

static NSWindow *g_window = nil;      /* CUI 建的窗口 */
static NSView *g_view = nil;          /* 它的内容视图（CUIView）*/
static AfeMenuTarget *g_target = nil;
static NSMenu *g_services = nil;      /* 「服务」子菜单只能建一次：AppKit 往里面填别家提供的服务 */

/* menu.c 的修饰键 ↔ NSEvent 的标志 */
static NSEventModifierFlags mac_mods(unsigned m) {
    NSEventModifierFlags f = 0;
    if (m & 1u) f |= NSEventModifierFlagCommand;
    if (m & 2u) f |= NSEventModifierFlagShift;
    if (m & 4u) f |= NSEventModifierFlagOption;
    return f;
}
static unsigned app_mods(NSEventModifierFlags f) {
    return (f & NSEventModifierFlagCommand ? 1u : 0u) | (f & NSEventModifierFlagShift ? 2u : 0u) |
           (f & NSEventModifierFlagOption ? 4u : 0u);
}

/* 菜单项的目标：应用自己的菜单项都指向它，动作编号放在 tag 里 */
@interface AfeMenuTarget : NSObject
@end
@implementation AfeMenuTarget
- (void)invoke:(NSMenuItem *)item { afe_menu_perform((int)item.tag); }
/* 没有动作的项（分隔线、只是说明的）永远不响应；⌘W 这种交给菜单的快捷键也只认有动作的项 */
- (BOOL)validateMenuItem:(NSMenuItem *)item { return item.tag > 0; }
@end

/* 每个菜单一个代理：打开之前照着 menu.c 此刻的描述重建一遍（能不能点、打没打勾都会变）*/
@interface AfeMenuDelegate : NSObject <NSMenuDelegate>
@property (nonatomic, assign) int menu;
@end

static NSMenuItem *make_item(const afe_menu_item *it) {
    if (it->action == AFE_M_SEPARATOR) return [NSMenuItem separatorItem];
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:[NSString stringWithUTF8String:it->title ? it->title : ""]
                                               action:it->action > 0 ? @selector(invoke:) : NULL
                                        keyEquivalent:it->key ? [NSString stringWithUTF8String:it->key] : @""];
    m.target = it->action > 0 ? g_target : nil;
    m.tag = it->action;
    m.keyEquivalentModifierMask = mac_mods(it->mods);
    m.enabled = it->action > 0 && !it->disabled;
    m.state = it->checked ? NSControlStateValueOn : NSControlStateValueOff;
    return m;
}

/* 应用菜单的后半截：系统的服务、隐藏、退出 */
static void append_system_items(NSMenu *menu) {
    NSString *name = [[NSProcessInfo processInfo] processName];
    if (!g_services) {
        g_services = [[NSMenu alloc] initWithTitle:@"服务"];
        [NSApp setServicesMenu:g_services];
    }
    NSMenuItem *services = [[NSMenuItem alloc] initWithTitle:@"服务" action:nil keyEquivalent:@""];
    services.submenu = g_services;
    [menu addItem:services];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItem:[[NSMenuItem alloc] initWithTitle:[@"隐藏 " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"]];
    NSMenuItem *others = [[NSMenuItem alloc] initWithTitle:@"隐藏其它" action:@selector(hideOtherApplications:) keyEquivalent:@"h"];
    others.keyEquivalentModifierMask = NSEventModifierFlagCommand | NSEventModifierFlagOption;
    [menu addItem:others];
    [menu addItem:[[NSMenuItem alloc] initWithTitle:@"显示全部" action:@selector(unhideAllApplications:) keyEquivalent:@""]];
    [menu addItem:[NSMenuItem separatorItem]];
    [menu addItem:[[NSMenuItem alloc] initWithTitle:[@"退出 " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"]];
}

@implementation AfeMenuDelegate
- (void)menuNeedsUpdate:(NSMenu *)menu {
    [menu removeAllItems];
    int n = 0;
    const afe_menu_item *items = afe_menu_build(self.menu, &n);
    for (int i = 0; i < n; i++) [menu addItem:make_item(&items[i])];
    if (self.menu == AFE_MENU_APP) append_system_items(menu);
}
@end

static char kDelegateKey;    /* 代理只被菜单弱引用，挂在菜单上保住它 */

static NSMenu *make_menu(int menu, NSString *title) {
    NSMenu *m = [[NSMenu alloc] initWithTitle:title];
    m.autoenablesItems = NO;          /* 能不能点由 menu.c 说了算 */
    AfeMenuDelegate *d = [[AfeMenuDelegate alloc] init];
    d.menu = menu;
    m.delegate = d;
    objc_setAssociatedObject(m, &kDelegateKey, d, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    [d menuNeedsUpdate:m];            /* 先建一遍：⌘W 这种交给菜单的快捷键要靠建好的菜单项来认 */
    return m;
}

static NSMenuItem *top_item(NSString *title, NSMenu *sub) {
    NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    it.submenu = sub;
    return it;
}

static void install_menu_bar(void) {
    g_target = [[AfeMenuTarget alloc] init];
    NSString *name = [[NSProcessInfo processInfo] processName];
    NSMenu *bar = [[NSMenu alloc] init];
    [bar addItem:top_item(name, make_menu(AFE_MENU_APP, name))];
    [bar addItem:top_item(@"文件", make_menu(AFE_MENU_FILE, @"文件"))];
    [bar addItem:top_item(@"编辑", make_menu(AFE_MENU_EDIT, @"编辑"))];
    [bar addItem:top_item(@"显示", make_menu(AFE_MENU_VIEW, @"显示"))];
    [bar addItem:top_item(@"前往", make_menu(AFE_MENU_GO, @"前往"))];
    [bar addItem:top_item(@"收藏夹", make_menu(AFE_MENU_FAVORITES, @"收藏夹"))];

    NSMenu *win = [[NSMenu alloc] initWithTitle:@"窗口"];
    win.autoenablesItems = NO;
    [win addItem:[[NSMenuItem alloc] initWithTitle:@"最小化" action:@selector(performMiniaturize:) keyEquivalent:@"m"]];
    [win addItem:[[NSMenuItem alloc] initWithTitle:@"缩放" action:@selector(performZoom:) keyEquivalent:@""]];
    [bar addItem:top_item(@"窗口", win)];

    [bar addItem:top_item(@"帮助", make_menu(AFE_MENU_HELP, @"帮助"))];
    [NSApp setMainMenu:bar];
    [NSApp setWindowsMenu:win];
}

bool afe_native_init(cui_app *ca) {
    @autoreleasepool {
        if (!NSApp || !ca) return false;
        g_window = (__bridge NSWindow *)cui_app_native_window(ca);
        g_view = g_window.contentView;
        install_menu_bar();
        return true;
    }
}

/* ---- 自测用：把系统菜单里的内容打出来，或者直接触发某一项 ---- */

/* NMENU <菜单> | <菜单项> | <键> | <修饰键> | <能不能点> | <打没打勾>（修饰键：1 ⌘，2 ⇧，4 ⌥）*/

void afe_native_menu_dump(void) {
    @autoreleasepool {
        NSMenu *bar = NSApp.mainMenu;
        for (NSMenuItem *top in bar.itemArray) {
            NSMenu *sub = top.submenu;
            if (!sub) continue;
            [(id<NSMenuDelegate>)sub.delegate menuNeedsUpdate:sub];    /* 按这一刻的状态重建一遍 */
            for (NSMenuItem *it in sub.itemArray) {
                if (it.separatorItem) continue;
                printf("NMENU %s | %s | %s | %u | %d | %d\n", top.title.UTF8String ?: "", it.title.UTF8String ?: "",
                       afe_menu_key_name(it.keyEquivalent.UTF8String), app_mods(it.keyEquivalentModifierMask),
                       it.enabled ? 1 : 0, (int)it.state);
            }
        }
        fflush(stdout);
    }
}

bool afe_native_menu_click(const char *menu, const char *item) {
    @autoreleasepool {
        NSString *m = [NSString stringWithUTF8String:menu], *t = [NSString stringWithUTF8String:item];
        for (NSMenuItem *top in NSApp.mainMenu.itemArray) {
            if (!top.submenu || ![top.title isEqualToString:m]) continue;
            [(id<NSMenuDelegate>)top.submenu.delegate menuNeedsUpdate:top.submenu];
            for (NSMenuItem *it in top.submenu.itemArray)
                if ([it.title isEqualToString:t]) { [NSApp sendAction:it.action to:it.target from:it]; return true; }
        }
        return false;
    }
}

int afe_native_test_key(const char *key, unsigned mods) {
    @autoreleasepool {
        NSString *chars = [NSString stringWithUTF8String:key];
        NSEvent *down = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:mac_mods(mods)
                                        timestamp:0 windowNumber:g_window.windowNumber context:nil
                                      characters:chars charactersIgnoringModifiers:chars isARepeat:NO keyCode:0];
        /* AppKit 派发 ⌘ 加某个键时的次序：先问窗口里的视图，视图不接才轮到系统菜单 */
        BOOL byView = [g_window performKeyEquivalent:down];
        BOOL byMenu = byView ? NO : [[NSApp mainMenu] performKeyEquivalent:down];
        NSEvent *up = [NSEvent keyEventWithType:NSEventTypeKeyUp location:NSZeroPoint modifierFlags:mac_mods(mods)
                                      timestamp:0 windowNumber:g_window.windowNumber context:nil
                                    characters:chars charactersIgnoringModifiers:chars isARepeat:NO keyCode:0];
        [g_view keyUp:up];
        return (byView ? 1 : 0) | (byMenu ? 2 : 0);
    }
}
