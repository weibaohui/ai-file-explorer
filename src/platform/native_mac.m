/*
 * native_mac.m —— macOS 上只有 AppKit 才办得了的事。这里只做搬运，不含业务逻辑；CUI 库没有改。
 *
 *   屏幕顶部的系统菜单栏：菜单里有什么由 menu.c 用 C 描述，每个菜单在打开之前重新问一遍，
 *   选中一项就回调 menu.c。窗口里原来那一行菜单去掉了，省出一行来。
 *
 *   常驻状态栏：右上角一个文件夹图标，左键开/收主窗口，右键弹一个小菜单（开/收窗口、设置…、
 *   退出）。应用的身份跟着主窗口走：窗口开着就是普通应用（屏幕顶上是本应用的菜单栏），收起来
 *   才算 accessory（程序坞里不放图标、菜单栏也收掉）。
 *
 *   没有标题栏的窗口：内容一直画到窗口最上面，红黄绿三个按钮浮在内容上（ui_shell.c 给它们
 *   让出一块地方，工具栏排在右边）。按在那一行的空白处，就把这一下鼠标交给系统去拖窗口。
 *
 *   带着 ⌃ 点是加选。macOS 的惯例是把 ⌃ 点当右键（弹的是右键菜单），所以文件区域里的 ⌃ 点
 *   在本地监视器里截下来，照普通的左键交给 CUI。
 *
 *   打开方式（openwith.c）：问 LaunchServices 哪些应用能打开某个文件、系统默认的是哪个，
 *   以及常见位置里装了哪些应用。
 *
 *   收藏夹的管理窗口（ui_bookmarks.c）里「添加…」「更改…」：弹出系统的选择框挑一个文件夹。
 *
 *   技能的回答进剪贴板（skills/run.c 的 output=clipboard）：NSPasteboard 写一段字符串，
 *   非苹果平台走 native_none.c 的空实现（一调就报失败）。
 *
 *   快速预览（quicklook.c）：按空格弹系统自带的 QLPreviewPanel（访达按空格弹的那一个）。
 *   窗口多大、边框多窄、放什么按钮、图片视频文稿怎么画，全是系统的事；应用这边把正在浏览的
 *   目录列表递上去当数据源，面板里翻到哪一项，文件列表的光标跟着挪。delete（移到废纸篓）、
 *   ⌥⌘⌫（彻底删除）也照旧：delegate 的 handleEvent 接住面板不认的按键，递回给 quicklook.c。
 *   装着面板的 Quartz 框架不进链接（启动就加载它会把帧拖慢，框选自动滚动都滚不动），第一次
 *   按空格才 dlopen 进来。
 *
 *   外观（theme.c）：界面换成浅色或深色的时候，把应用和窗口自己的外观也设过去。
 *
 * 用 -fobjc-arc 编译（CMakeLists.txt 里设的）。
 */
#import <Cocoa/Cocoa.h>
#import <CoreText/CoreText.h>     /* 枚举本机已安装字体，拿到文件路径（设置里的字体选择）*/
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>   /* UTType：查/设「打开文件夹」的默认处理人（macOS 11 起自带这个框架） */
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>
#import <objc/runtime.h>    /* objc_setAssociatedObject：把菜单的代理挂在菜单上 */
#include "../afe.h"
#include "../fontfile.h"
#include <dlfcn.h>          /* dlopen：Quartz 不进链接，第一次用快速预览的面板才加载 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

@class AfeMenuTarget;
@class AfeMenuDelegate;
@class AfeStatusTarget;

static NSWindow *g_window = nil;      /* CUI 建的窗口 */
static NSView *g_view = nil;          /* 它的内容视图（CUIView）*/
static afe_app *g_app = nil;          /* 问「鼠标是不是按在标题栏的空白处」时要找它 */
static AfeMenuTarget *g_target = nil;
static NSMenu *g_services = nil;      /* 「服务」子菜单只能建一次：AppKit 往里面填别家提供的服务 */
static bool g_ctrl_held;              /* 上一记 ⌃ 点在这里被截了下来：它对应的松开也得在这里收，不然 CUI 以为左键一直按着 */
static int g_ctrl_taken;             /* 自测：⌃ 点被截下来几次（按下、松开各算一次）*/
static bool g_resident = false;       /* 常驻状态栏：关窗口时收起来，进程继续运行 */
static NSStatusItem *g_status = nil;  /* 状态栏右上角的那个图标（常驻时才有）*/
static AfeStatusTarget *g_status_target = nil;   /* 状态栏图标的点击目标（button.target 是弱引用，得自己持有）*/
static NSPanel *g_access_panel = nil;
static NSTimer *g_access_position_timer = nil;
static char g_app_version[64];

int afe_native_fonts_installed(afe_native_font *out, int max) {
    if (!out || max <= 0) return 0;
    CFArrayRef families = CTFontManagerCopyAvailableFontFamilyNames();
    if (!families) return 0;
    NSMutableSet<NSString *> *seen_paths = [NSMutableSet set];
    int count = 0;
    CFIndex n = CFArrayGetCount(families);
    for (CFIndex i = 0; i < n && count < max; i++) {
        NSString *family = (__bridge NSString *)CFArrayGetValueAtIndex(families, i);
        if (!family.length) continue;
        CTFontRef font = CTFontCreateWithName((__bridge CFStringRef)family, 12, NULL);
        if (!font) continue;
        CFURLRef url = CTFontCopyAttribute(font, kCTFontURLAttribute);
        CFRelease(font);
        if (!url) continue;
        NSString *path = (__bridge_transfer NSString *)CFURLCopyFileSystemPath(url, kCFURLPOSIXPathStyle);
        CFRelease(url);
        if (!path.length || [seen_paths containsObject:path]) continue;
        [seen_paths addObject:path];
        if (path.length >= AFE_NATIVE_FONT_PATH_MAX) continue;
        char family_name[AFE_NATIVE_FONT_NAME_MAX] = "";
        bool glyf = false;
        if (!afe_fontfile_loadable(path.UTF8String, family_name, sizeof family_name, &glyf) ||
            !glyf || !family_name[0])
            continue;
        bool dup = false;
        for (int k = 0; k < count; k++) {
            if (!strcmp(out[k].name, family_name)) { dup = true; break; }
        }
        if (dup) continue;
        snprintf(out[count].name, sizeof out[count].name, "%s", family_name);
        snprintf(out[count].path, sizeof out[count].path, "%s", path.UTF8String);
        count++;
    }
    CFRelease(families);
    return count;
}

const char *afe_native_app_version(void) {
    if (g_app_version[0]) return g_app_version;
    CFBundleRef bundle = CFBundleGetMainBundle();
    CFDictionaryRef info = bundle ? CFBundleGetInfoDictionary(bundle) : NULL;
    CFStringRef version = info ? CFDictionaryGetValue(info, CFSTR("CFBundleShortVersionString")) : NULL;
    if (version && CFGetTypeID(version) == CFStringGetTypeID())
        (void)CFStringGetCString(version, g_app_version, sizeof g_app_version, kCFStringEncodingUTF8);
    if (!g_app_version[0]) {
#ifdef AFE_VERSION
        snprintf(g_app_version, sizeof g_app_version, "%s", AFE_VERSION);
#else
        snprintf(g_app_version, sizeof g_app_version, "dev");
#endif
    }
    if (!g_app_version[0]) snprintf(g_app_version, sizeof g_app_version, "dev");
    return g_app_version;
}

static void set_menu_bar_visible(bool visible) {
    NSApplicationActivationPolicy policy = visible ? NSApplicationActivationPolicyRegular
                                                    : NSApplicationActivationPolicyAccessory;
    /* 已是 Regular 时重复设置会干扰 AppKit 菜单快捷键。 */
    if (NSApp.activationPolicy != policy) [NSApp setActivationPolicy:policy];
}

static void hide_resident_window(void) {
    [g_access_position_timer invalidate];
    g_access_position_timer = nil;
    if (g_app && g_app->ql.open) afe_quicklook_close(g_app);   /* 预览面板浮在窗口外面：窗口收起来它也一起收 */
    [g_access_panel orderOut:nil];
    [g_window orderOut:nil];
    set_menu_bar_visible(false);
}

/* 身份跟着主窗口走（文件头的注释）：窗口开着（或最小化挂在程序坞里）就是普通应用，收起来
 * 才算 accessory。开/收窗口的每条路各自调 set_menu_bar_visible；AppKit 自己藏应用的那一条
 * （⌘H）由 afe_native_init 里装着的隐藏/取消隐藏观察者走到这里来补 */
static void sync_policy_to_window(void) {
    if (!NSApp) return;
    set_menu_bar_visible(!g_resident || g_window.isVisible || g_window.isMiniaturized);
}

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

/* 窗口代理：挡在 CUI 的窗口代理（cui_app_cocoa.m 的 CUIPlat）前面。CUI 把"关窗口"当成退出
 * （windowShouldClose 里 running = false），常驻模式下这一下该是收起来，所以在代理里截住；
 * 其余的代理方法原样转给 CUI 的那个。CUIPlat 由 app->plat 持有，这里弱引用它 */
@interface AfeWinProxy : NSProxy
@end
@implementation AfeWinProxy {
    __weak id _real;
}
- (instancetype)initWithReal:(id)real {
    _real = real;
    return self;
}
- (BOOL)windowShouldClose:(NSWindow *)w {
    if (g_resident) { hide_resident_window(); return NO; }
    return [(id)_real windowShouldClose:w];
}
- (BOOL)respondsToSelector:(SEL)s { return s == @selector(windowShouldClose:) || [_real respondsToSelector:s]; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)s { return [(id)_real methodSignatureForSelector:s]; }
- (void)forwardInvocation:(NSInvocation *)inv { [inv invokeWithTarget:_real]; }
@end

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

/* 去掉标题栏。改了样式以后 AppKit 会把窗口连框带内容一起矮掉一个标题栏的高度，
 * 所以先把外框记下来，改完再恢复：矮掉的那一条就归了内容 */
static void hide_title_bar(void) {
    NSWindow *w = g_window;
    NSRect frame = w.frame;
    w.styleMask |= NSWindowStyleMaskFullSizeContentView;
    w.titlebarAppearsTransparent = YES;
    w.titleVisibility = NSWindowTitleHidden;
    if (@available(macOS 11.0, *)) w.titlebarSeparatorStyle = NSTitlebarSeparatorStyleNone;
    [w setFrame:frame display:NO];
}

/* 鼠标按在标题栏那一行的空白处了吗（这一下该交给系统拖窗口）？位置换成界面用的坐标去问 ui_shell.c */
static bool on_title_blank(NSEvent *e) {
    if (e.window != g_window || !g_view || !g_app) return false;
    NSPoint p = [g_view convertPoint:e.locationInWindow fromView:nil];
    if (!afe_title_blank(g_app, p.x, p.y)) return false;

    /* 红黄绿按钮在原生标题栏里，CUI 的工具栏布局不包含它们。 */
    for (NSUInteger which = NSWindowCloseButton; which <= NSWindowZoomButton; which++) {
        NSButton *button = [g_window standardWindowButton:(NSWindowButton)which];
        if (!button || button.hiddenOrHasHiddenAncestor || button.window != e.window) continue;
        NSPoint hit = [button convertPoint:e.locationInWindow fromView:nil];
        if (NSPointInRect(hit, button.bounds)) return false;
    }
    return true;
}

/* AppKit 把事件先交给本地监视器，再送到窗口：在标题栏空白处按下的那一下在这里拦下来。
 * 监视器装一次就一直在这，不用管它；它只在鼠标按下时才被问到 */
static void install_title_drag(void) {
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:^NSEvent *(NSEvent *e) {
        if (!on_title_blank(e)) return e;
        if (e.clickCount >= 2) {
            /* 同系统的标题栏：双击是缩放还是最小化，跟着「系统设置」里的那一项 */
            NSString *act = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleActionOnDoubleClick"];
            if ([act isEqualToString:@"Minimize"]) [g_window performMiniaturize:nil];
            else if ([act isEqualToString:@"Maximize"]) [g_window performZoom:nil];
            return nil;
        }
        [g_window performWindowDragWithEvent:e];
        return nil;
    }];
}

/* 按着 ⌃（Control）点鼠标：Windows 那边"按住 Ctrl 点选"的规矩，这里也认，当成加选。
 * macOS 自己的规矩是把它当右键（访达里 ⌃ 点弹的是右键菜单）：真鼠标的 ⌃ 点到应用手里长什么样，
 * 取决于系统在哪一层动手——可能是带着 ⌃ 的左键，也可能已经换成了右键。所以两种都截：
 * 在本地监视器里认出来，照普通的左键交给 CUI，顺带把这一刻的修饰键告诉它（同 CUI 后端的 flagsChanged:，
 * 万一 ⌃ 是在别的程序里按下的，界面还不知道它按着）；选择那边（views/file_area.c 的 afe_click_item）据此当成加选。
 * 截下来的那一记，松开时不管 ⌃ 还按着没有、来的是左键还是右键，都收回来。
 * 只管文件区域里的（afe_in_file_area）：侧栏、标签页这些地方的 ⌃ 点照旧。
 * 按在标题栏空白处的那种也不截，照旧交给上面拖窗口的监视器 */
static int click_mods(NSEventModifierFlags f) {
    int m = 0;
    if (f & NSEventModifierFlagShift) m |= CUI_MOD_SHIFT;
    if (f & NSEventModifierFlagControl) m |= CUI_MOD_CTRL;
    if (f & NSEventModifierFlagOption) m |= CUI_MOD_ALT;
    if (f & NSEventModifierFlagCommand) m |= CUI_MOD_SUPER;
    return m;
}

static void install_ctrl_click(void) {
    [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp |
                                                  NSEventMaskRightMouseDown | NSEventMaskRightMouseUp
                                          handler:^NSEvent *(NSEvent *e) {
        if (e.window != g_window) return e;                      /* 弹出来的系统面板之类的，不归这里管 */
        bool down = e.type == NSEventTypeLeftMouseDown || e.type == NSEventTypeRightMouseDown;
        if (!g_view || !g_app || !g_app->ui) return e;
        NSPoint p = [g_view convertPoint:e.locationInWindow fromView:nil];
        if (down) {
            g_ctrl_held = false;                                 /* 新的一下：上一记没等到松开，作罢 */
            if (!(e.modifierFlags & NSEventModifierFlagControl) || on_title_blank(e) ||
                !afe_in_file_area(g_app, (float)p.x, (float)p.y))
                return e;
            g_ctrl_held = true;
        } else if (!g_ctrl_held) {
            return e;                                            /* 普通点击的松开 */
        }
        g_ctrl_held = down;
        cui_input_mouse_move(g_app->ui, (float)p.x, (float)p.y);
        if (down) cui_input_key(g_app->ui, CUI_KEY_NONE, false, click_mods(e.modifierFlags));
        cui_input_mouse_button(g_app->ui, CUI_MOUSE_LEFT, down);
        g_ctrl_taken++;
        return nil;
    }];
}

/* 把主窗口调出来（收着的、最小化的都算）：状态栏图标的左键、系统发来路径时都走这一下。
 * 自测里不真的显示（别的场景都躲在 --hidden 后面跑），记一笔给场景去核对 */
static void show_main_window(void) {
    if (g_app && g_app->test.enabled) { g_app->test.show_calls++; return; }
    if (!g_window) return;
    set_menu_bar_visible(true);
    if (g_window.isMiniaturized) [g_window deminiaturize:nil];
    [g_window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    if (g_app && g_app->ui) cui_request_redraw(g_app->ui);    /* 藏了一阵的窗口，回来先画一帧 */
}

void afe_native_show_window(void) {
    @autoreleasepool {
        show_main_window();
    }
}

/* 状态栏图标左键切换窗口，右键显示操作菜单。 */
@interface AfeStatusTarget : NSObject
@end
@implementation AfeStatusTarget
- (void)showWindow:(id)sender {
    (void)sender;
    show_main_window();
}
- (void)hideWindow:(id)sender {
    (void)sender;
    hide_resident_window();
}
- (void)openSettings:(id)sender {
    if (!g_window.isKeyWindow || !NSApp.isActive) [self showWindow:sender];
    afe_menu_perform(AFE_M_SETTINGS);
}
- (void)showMenu:(NSStatusBarButton *)button event:(NSEvent *)event {
    NSMenu *menu = [[NSMenu alloc] init];
    bool visible = g_window.isVisible && !g_window.isMiniaturized;
    NSMenuItem *window = [menu addItemWithTitle:visible ? @"收起 FileExplorer" : @"打开 FileExplorer"
                                        action:visible ? @selector(hideWindow:) : @selector(showWindow:)
                                 keyEquivalent:@""];
    window.target = self;
    NSMenuItem *settings = [menu addItemWithTitle:@"设置…" action:@selector(openSettings:) keyEquivalent:@""];
    settings.target = self;
    [menu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *quit = [menu addItemWithTitle:@"退出 FileExplorer" action:@selector(terminate:) keyEquivalent:@""];
    quit.target = NSApp;
    [NSMenu popUpContextMenu:menu withEvent:event forView:button];
}
- (void)clicked:(NSStatusBarButton *)button {
    NSEvent *event = NSApp.currentEvent;
    if (event.type == NSEventTypeRightMouseUp ||
        (event.type == NSEventTypeLeftMouseUp && (event.modifierFlags & NSEventModifierFlagControl))) {
        [self showMenu:button event:event];
    } else if (g_window.isVisible && !g_window.isMiniaturized && g_window.isKeyWindow && NSApp.isActive) {
        [self hideWindow:button];
    } else {
        [self showWindow:button];
    }
}
@end

/* ---- 快速预览（quicklook.c）：系统自带的 QLPreviewPanel ---- */

/* Quartz 这把伞不放在链接里：启动就加载 QuickLookUI 一大串重框架，光加载就把帧拖出 ~9ms 的
 * 尖峰，框选自动滚动这类逐帧的活都跟着遭殃。所以第一次要用面板才 dlopen，之后类就在
 * ObjC runtime 里了，消息照发，不需要链接符号。这里备一份「长得一样」的声明给编译器看；
 * 加载不到 Quartz 的极端情形下面板开不出来，afe_quicklook_toggle 会退回自绘面板 */
@interface AfeQLPanel : NSObject
+ (BOOL)sharedPreviewPanelExists;
+ (id)sharedPreviewPanel;
@property (assign) id dataSource;
@property (assign) id delegate;
@property NSInteger currentPreviewItemIndex;
@property (readonly) BOOL isVisible;
- (void)makeKeyAndOrderFront:(id)sender;
- (void)orderOut:(id)sender;
- (void)reloadData;
@end

/* 面板里的项目：系统的 QLPreviewItem 协议就用得上这一个属性，照着声明一份来 cast */
@protocol AfeQLItem <NSObject>
@property (readonly) NSURL *previewItemURL;
@end

/* 面板的数据源和代理都当：项目就是预览那一页标签的目录列表（quicklook.c 递上来），面板不认的
 * 按键（delete 那些）递回给 C。窗口多大、边框多窄、放什么按钮、内容怎么画，都是面板自己的事 */
@interface AfeQLBridge : NSObject
@end

static AfeQLBridge *g_ql = nil;
static NSInteger g_ql_pending = -1;   /* 面板还没建出来时先记着：开出来要跳到哪一行 */
static Class g_ql_panel = nil;        /* dlopen 之后才有的 QLPreviewPanel 类 */

/* 第一次用到面板的时候才加载 Quartz（dlopen 成功一次就驻留了）*/
static Class ql_panel_class(void) {
    if (!g_ql_panel) {
        void *h = dlopen("/System/Library/Frameworks/Quartz.framework/Quartz", RTLD_LAZY | RTLD_LOCAL);
        if (h) g_ql_panel = NSClassFromString(@"QLPreviewPanel");
    }
    return g_ql_panel;
}

/* 面板此刻在不在（不触发 dlopen）：收起、查状态这些地方不该为它们把框架加载起来 */
static AfeQLPanel *ql_panel_if_exists(void) {
    if (!g_ql_panel) return nil;
    if (![(id)g_ql_panel sharedPreviewPanelExists]) return nil;
    return [(id)g_ql_panel sharedPreviewPanel];   /* 全应用一份的共享面板 */
}

@implementation AfeQLBridge

- (NSInteger)numberOfPreviewItemsInPreviewPanel:(id)panel {
    (void)panel;
    return afe_ql_native_count(g_app);
}

- (id)previewPanel:(id)panel previewItemAtIndex:(NSInteger)index {
    (void)panel;
    char path[AFE_PATH_MAX];
    if (!afe_ql_native_path(g_app, (int)index, path, sizeof path)) return nil;
    NSString *p = [NSString stringWithUTF8String:path];
    return p ? [NSURL fileURLWithPath:p] : nil;
}

/* 面板不认的按键（空格、Esc 有的版本它自己认，认了就不来这儿）：空格、Esc 关面板，
 * delete、⌘⌫ 移到废纸篓，⌥⌘⌫ 彻底删除——具体在 quicklook.c 的 afe_quicklook_native_key。
 * 返回 YES：这一下归我们，面板别再管 */
- (BOOL)previewPanel:(id)panel handleEvent:(NSEvent *)event {
    (void)panel;
    if (!g_app || (event.type != NSEventTypeKeyDown && event.type != NSEventTypeKeyUp)) return NO;
    int key;
    switch (event.keyCode) {          /* kVK_Space / kVK_Escape / kVK_Return / kVK_Delete / kVK_ForwardDelete */
    case 49:  key = AFE_QLKEY_SPACE; break;
    case 53:  key = AFE_QLKEY_ESCAPE; break;
    case 36:  key = AFE_QLKEY_RETURN; break;
    case 51:  key = AFE_QLKEY_BACKSPACE; break;
    case 117: key = AFE_QLKEY_DELETE; break;
    default:  return NO;
    }
    afe_quicklook_native_key(g_app, key, event.type == NSEventTypeKeyDown, click_mods(event.modifierFlags));
    return YES;
}

/* 面板亮出来、收起来时对着文件列表里那一项做个缩放动画：把那一项的矩形换成屏幕坐标递上去。
 * 量不到（那项滚出了屏幕）就给零矩形，面板自己改成淡入淡出 */
- (NSRect)previewPanel:(id)panel sourceFrameOnScreenForPreviewItem:(id)item {
    (void)panel;
    if (!g_app || !g_window || !g_view || !item) return NSZeroRect;
    NSURL *url = ((id<AfeQLItem>)item).previewItemURL;
    if (!url) return NSZeroRect;
    const char *name = url.lastPathComponent.fileSystemRepresentation;
    cui_rect r;
    if (!name || !afe_ql_native_item_rect(g_app, name, &r)) return NSZeroRect;
    CGFloat h = g_view.bounds.size.height;   /* 界面的坐标是左上角原点，AppKit 的窗口、屏幕都是左下角 */
    NSRect inWindow = [g_view convertRect:NSMakeRect(r.x, h - r.y - r.h, r.w, r.h) toView:nil];
    return [g_window convertRectToScreen:inWindow];
}

@end

bool afe_native_reduce_motion(void) {
    if (@available(macOS 10.12, *))
        return NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceMotion;
    return false;
}

bool afe_native_ql_supported(void) { return g_window != nil; }

void afe_native_ql_open(void) {
    @autoreleasepool {
        Class cls = ql_panel_class();
        if (!g_window || !cls) return;
        if (!g_ql) g_ql = [[AfeQLBridge alloc] init];
        AfeQLPanel *panel = [(id)cls sharedPreviewPanel];
        panel.dataSource = g_ql;              /* 上一回打开留下的数据源换成我们的：每次都设一遍 */
        panel.delegate = g_ql;
        [panel makeKeyAndOrderFront:nil];
        if (g_ql_pending >= 0) panel.currentPreviewItemIndex = g_ql_pending;   /* 头一回开，面板还不知道看哪一行 */
    }
}

void afe_native_ql_close(void) {
    AfeQLPanel *panel = ql_panel_if_exists();
    [panel orderOut:nil];                     /* 全应用就这一份，只藏不销毁，下一次空格再亮 */
}

bool afe_native_ql_visible(void) {
    AfeQLPanel *panel = ql_panel_if_exists();
    return panel && panel.isVisible;
}

int afe_native_ql_index(void) {
    AfeQLPanel *panel = ql_panel_if_exists();
    if (!panel) return -1;
    NSInteger i = panel.currentPreviewItemIndex;
    return i == NSNotFound ? -1 : (int)i;
}

void afe_native_ql_set_index(int row) {
    g_ql_pending = row;
    AfeQLPanel *panel = ql_panel_if_exists();
    if (!panel) return;
    panel.currentPreviewItemIndex = row < 0 ? NSNotFound : row;
}

void afe_native_ql_reload(void) {
    AfeQLPanel *panel = ql_panel_if_exists();
    [panel reloadData];
}

/* 常驻时保留状态栏图标，窗口收起后切为后台应用；显示窗口时保留应用菜单。 */
void afe_native_set_resident(bool on) {
    @autoreleasepool {
        if (!NSApp) return;
        g_resident = on;
        sync_policy_to_window();
        if (on && !g_status) {
            g_status = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
            NSStatusBarButton *b = g_status.button;
            NSImage *icon = [NSImage imageWithSystemSymbolName:@"folder"
                                          accessibilityDescription:@"FileExplorer"];
            if (icon) { icon.template = YES; b.image = icon; }
            b.target = (g_status_target = [[AfeStatusTarget alloc] init]);   /* target 是 weak，自己持有 */
            b.action = @selector(clicked:);
            [b sendActionOn:NSEventMaskLeftMouseUp | NSEventMaskRightMouseUp];
            b.toolTip = @"FileExplorer（左键开/收主窗口，右键菜单）";
        } else if (!on && g_status) {
            [[NSStatusBar systemStatusBar] removeStatusItem:g_status];
            g_status = nil;
            g_status_target = nil;
        }
    }
}

/* ⌘W 关到最后一页（menu.c 的 AFE_M_CLOSE_TAB）：常驻时把窗口收起来就算了，返回 true 表示
 * 这一下不用退出；不常驻返回 false，menu.c 照旧 cui_app_quit */
bool afe_native_resident_close_last(void) {
    if (!g_resident || !g_window) return false;
    hide_resident_window();
    return true;
}

bool afe_native_window_visible(void) { return g_window.isVisible; }

/* 自测：常驻时状态栏图标有没有装上。 */
bool afe_native_test_resident_active(void) { return g_resident && g_status != nil; }

/* ---- 系统级的「打开文件夹」默认处理人 ----
 *
 * Info.plist 声明了文件夹类型（CFBundleDocumentTypes）之后，访达的「显示简介 › 打开方式」
 * 里就有本程序了；设置里把它设成默认（macOS 12+ 用 NSWorkspace 的新 API，系统会弹确认框问
 * 用户；更老的系统退回 LaunchServices 的老 API），再配合下面的 odoc Apple Event，open 命令
 * 和别的应用的「打开文件夹」就把路径送到本程序。访达窗口里的双击是访达自己的行为，不走
 * LaunchServices，改不了——所以这只叫「打开文件夹的默认应用」，不叫「替代访达」。 */

static bool g_selftest_def_ours = false;   /* 自测：不真改系统（改了就动到用户的机器了），记下要设成谁，查询按记录回答 */

/* 系统把「打开这些」发过来（odoc Apple Event）：把路径收出来交给 afe 层。回调在主线程上，
 * 且在一帧之外（Apple 事件在事件循环里派发），直接调 afe_tab_open 安全——视图里要用
 * afe_defer_tab_open 是因为正在画那一帧 */
@interface AfeOpenTarget : NSObject
@end
@implementation AfeOpenTarget
- (void)handleOpenEvent:(NSAppleEventDescriptor *)event {
    @autoreleasepool {
        if (!g_app) return;
        NSAppleEventDescriptor *direct = [event paramDescriptorForKeyword:keyDirectObject];
        if (!direct) return;
        NSMutableArray<NSURL *> *urls = [NSMutableArray array];
        if (direct.descriptorType == typeAEList) {          /* 多个一起发来的是一个列表；单个是一份别名 */
            for (NSInteger i = 1; i <= direct.numberOfItems; i++) {
                NSAppleEventDescriptor *d = [direct descriptorAtIndex:i];
                NSURL *u = d.fileURLValue;                  /* 别名和 fileURL 两种都收得了（系统会自己换算）*/
                if (u.path) [urls addObject:u];
            }
        } else {
            NSURL *u = direct.fileURLValue;
            if (u.path) [urls addObject:u];
        }
        const char *paths[16];                              /* 一次最多收 16 个：系统一般只发一两个 */
        int n = 0;
        for (NSURL *u in urls) {
            if (n >= 16) break;
            paths[n++] = u.fileSystemRepresentation;
        }
        if (n > 0) afe_open_paths_from_system(g_app, paths, n);
    }
}
@end

void afe_native_register_open_events(void) {
    @autoreleasepool {
        static AfeOpenTarget *target = nil;
        if (target) return;
        target = [[AfeOpenTarget alloc] init];              /* NSAppleEventManager 持有 target，这里也保一份 */
        [[NSAppleEventManager sharedAppleEventManager] setEventHandler:target
            andSelector:@selector(handleOpenEvent:)
            forEventClass:kCoreEventClass andEventID:kAEOpenDocuments];
    }
}

bool afe_native_default_folder_app(void) {
    @autoreleasepool {
        if (g_app && g_app->test.enabled) return g_selftest_def_ours;
        NSString *bid = NSBundle.mainBundle.bundleIdentifier;
        if (!bid) return false;
        if (@available(macOS 12.0, *)) {
            NSURL *app = [[NSWorkspace sharedWorkspace] URLForApplicationToOpenContentType:
                              [UTType typeWithIdentifier:UTTypeFolder.identifier]];
            if (!app) return false;
            NSString *found = [NSBundle bundleWithURL:app].bundleIdentifier;
            return found && [found isEqualToString:bid];
        }
        CFStringRef h = LSCopyDefaultRoleHandlerForContentType(CFSTR("public.folder"), kLSRolesAll);
        bool ours = h && CFEqual(h, (__bridge CFStringRef)bid);
        if (h) CFRelease(h);
        return ours;
    }
}

bool afe_native_set_default_folder_app(bool ours) {
    @autoreleasepool {
        if (g_app && g_app->test.enabled) {                 /* 自测只记账不动系统 */
            g_selftest_def_ours = ours;
            g_app->test.defapp_calls++;
            snprintf(g_app->test.defapp_last, sizeof g_app->test.defapp_last, "%s", ours ? "ours" : "finder");
            return true;
        }
        NSURL *app = ours ? NSBundle.mainBundle.bundleURL
                          : [[NSWorkspace sharedWorkspace] URLForApplicationWithBundleIdentifier:@"com.apple.finder"];
        if (!app) return false;
        if (@available(macOS 12.0, *)) {
            NSWorkspace *ws = [NSWorkspace sharedWorkspace];
            void (^done)(NSError *) = ^(NSError *err) {
                (void)err;    /* 结果在好几帧之后才回来；失败了也只是没设上，下次用访达的「打开方式」手动改 */
            };
            [ws setDefaultApplicationAtURL:app toOpenContentType:[UTType typeWithIdentifier:UTTypeFolder.identifier]
                                         completionHandler:done];
            [ws setDefaultApplicationAtURL:app toOpenContentType:[UTType typeWithIdentifier:@"public.directory"]
                                         completionHandler:done];
            return true;
        }
        CFStringRef bid = (__bridge CFStringRef)NSBundle.mainBundle.bundleIdentifier;
        OSStatus a = LSSetDefaultRoleHandlerForContentType(CFSTR("public.folder"), kLSRolesAll, bid);
        OSStatus b = LSSetDefaultRoleHandlerForContentType(CFSTR("public.directory"), kLSRolesAll, bid);
        return a == noErr && b == noErr;
    }
}

/* 系统设置接收用户拖入的 .app 文件 URL。 */
@interface AfeAccessIcon : NSImageView <NSDraggingSource>
@property (nonatomic, strong) NSURL *appURL;
@end

@implementation AfeAccessIcon
- (void)mouseDown:(NSEvent *)event {
    NSDraggingItem *item = [[NSDraggingItem alloc] initWithPasteboardWriter:self.appURL];
    [item setDraggingFrame:self.bounds contents:self.image];
    [self beginDraggingSessionWithItems:@[item] event:event source:self];
}

- (NSDragOperation)draggingSession:(NSDraggingSession *)session
 sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    (void)session;
    return context == NSDraggingContextOutsideApplication ? NSDragOperationCopy : NSDragOperationNone;
}

- (void)resetCursorRects {
    [self addCursorRect:self.bounds cursor:NSCursor.openHandCursor];
}
@end

static NSPanel *make_access_panel(NSURL *appURL, bool can_drag) {
    NSPanel *panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 320, 175)
                                               styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                         NSWindowStyleMaskNonactivatingPanel
                                                 backing:NSBackingStoreBuffered defer:NO];
    panel.title = @"FileExplorer 文件访问";
    panel.releasedWhenClosed = NO;
    panel.floatingPanel = YES;
    panel.hidesOnDeactivate = NO;
    panel.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace;

    NSStackView *stack = [NSStackView stackViewWithViews:@[]];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeCenterX;
    stack.spacing = 10;
    stack.edgeInsets = NSEdgeInsetsMake(14, 16, 14, 16);
    panel.contentView = stack;

    if (can_drag && appURL) {
        AfeAccessIcon *icon = [[AfeAccessIcon alloc] init];
        icon.appURL = appURL;
        NSURL *iconURL = [NSBundle.mainBundle URLForResource:@"AppIcon" withExtension:@"icns"];
        NSImage *artwork = iconURL ? [[NSImage alloc] initWithContentsOfURL:iconURL] : nil;
        icon.image = artwork ?: [NSWorkspace.sharedWorkspace iconForFile:appURL.path];
        icon.imageScaling = NSImageScaleProportionallyUpOrDown;
        icon.toolTip = @"拖动 FileExplorer 到完全磁盘访问列表";
        [icon setAccessibilityLabel:@"FileExplorer 应用图标"];
        [stack addArrangedSubview:icon];
        [[icon.widthAnchor constraintEqualToConstant:56] setActive:YES];
        [[icon.heightAnchor constraintEqualToConstant:56] setActive:YES];
    }
    NSString *directions = @"在「隐私与安全性」中打开「完全磁盘访问」，用「+」选中 FileExplorer.app。";
    if (!appURL)
        directions = @"请从已打包的 FileExplorer.app 启动，再在授权列表中用「+」选中它。";
    else if (can_drag)
        directions = @"将上方图标拖到「完全磁盘访问」列表，或用「+」选中 FileExplorer.app。";
    NSTextField *instructions = [NSTextField wrappingLabelWithString:directions];
    instructions.alignment = NSTextAlignmentCenter;
    [stack addArrangedSubview:instructions];
    [[instructions.widthAnchor constraintEqualToConstant:284] setActive:YES];

    NSTextField *confirm = [NSTextField wrappingLabelWithString:
        @"确认列表中的 FileExplorer 已开启。按 ⌘Q 完全退出并重开，再访问原文件夹。"];
    confirm.alignment = NSTextAlignmentCenter;
    confirm.textColor = NSColor.secondaryLabelColor;
    [stack addArrangedSubview:confirm];
    [[confirm.widthAnchor constraintEqualToConstant:284] setActive:YES];
    [panel setContentSize:NSMakeSize(320, stack.fittingSize.height)];
    return panel;
}

/* 只查询窗口位置和属主进程，不读取系统设置窗口的内容。 */
static NSRect settings_window_frame(void) {
    NSRunningApplication *settings =
        [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.systempreferences"].firstObject;
    if (!settings) return NSZeroRect;
    NSArray<NSDictionary *> *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
    for (NSDictionary *window in windows) {
        if ([window[(__bridge NSString *)kCGWindowOwnerPID] intValue] != settings.processIdentifier ||
            [window[(__bridge NSString *)kCGWindowLayer] intValue] != 0) continue;
        NSDictionary *bounds = window[(__bridge NSString *)kCGWindowBounds];
        CGRect rect;
        if (!bounds || !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds, &rect) ||
            rect.size.width < 300 || rect.size.height < 250) continue;
        /* Core Graphics 从主屏左上角向下计数，AppKit 从主屏左下角向上计数。 */
        return NSMakeRect(rect.origin.x, NSMaxY(NSScreen.screens.firstObject.frame) - CGRectGetMaxY(rect),
                          rect.size.width, rect.size.height);
    }
    return NSZeroRect;
}

static NSPoint access_panel_origin(NSRect anchor, NSSize panel, bool beside) {
    NSScreen *screen = g_window.screen ?: NSScreen.mainScreen;
    CGFloat largest = 0;
    for (NSScreen *candidate in NSScreen.screens) {
        NSRect overlap = NSIntersectionRect(candidate.frame, anchor);
        CGFloat area = overlap.size.width * overlap.size.height;
        if (area > largest) { screen = candidate; largest = area; }
    }
    NSRect visible = NSInsetRect(screen.visibleFrame, 12, 12);
    CGFloat x = NSMidX(anchor) - panel.width / 2;
    CGFloat y = NSMidY(anchor) - panel.height / 2;
    if (beside) {
        x = NSMaxX(anchor) + 12;
        y = NSMaxY(anchor) - panel.height;
        if (x + panel.width > NSMaxX(visible)) {
            CGFloat left = NSMinX(anchor) - 12 - panel.width;
            if (left >= NSMinX(visible)) x = left;
            else x = NSMaxX(anchor) - panel.width - 12;
        }
    }
    return NSMakePoint(MAX(NSMinX(visible), MIN(x, NSMaxX(visible) - panel.width)),
                       MAX(NSMinY(visible), MIN(y, NSMaxY(visible) - panel.height)));
}

static void track_settings_window(void) {
    [g_access_position_timer invalidate];
    /* 系统设置冷启动或切换空间时，窗口要稍后才出现。 */
    NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + 2;
    __block bool placed = false;
    g_access_position_timer = [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer) {
        if (placed && !g_access_panel.isVisible) {
            [timer invalidate];
            g_access_position_timer = nil;
            return;
        }
        NSRect settings = settings_window_frame();
        bool beside = !NSIsEmptyRect(settings);
        if (!beside && (placed || NSProcessInfo.processInfo.systemUptime < deadline)) return;
        NSRect anchor = beside ? settings : g_window.frame;
        NSPoint origin = access_panel_origin(anchor, g_access_panel.frame.size, beside);
        if (!NSEqualPoints(origin, g_access_panel.frame.origin)) [g_access_panel setFrameOrigin:origin];
        if (!placed) {
            [g_access_panel orderFrontRegardless];
            placed = true;
        }
    }];
    [g_access_position_timer fire];
}

static void record_test_settings_pane(const char *pane) {
    if (!g_app || !g_app->test.enabled) return;
    afe_test_state *t = &g_app->test;
    t->disk_settings_calls++;
    snprintf(t->disk_settings_last, sizeof t->disk_settings_last, "%s", pane);
    size_t n = strlen(t->disk_settings_log);
    if (n < sizeof t->disk_settings_log)
        snprintf(t->disk_settings_log + n, sizeof t->disk_settings_log - n, "%s%s", n ? "," : "", pane);
}

bool afe_native_open_disk_access(void) {
    return afe_native_open_privacy_pane(AFE_NATIVE_PRIVACY_ALL_FILES);
}

bool afe_native_open_privacy_pane(afe_native_privacy_pane target) {
    const char *anchor = target == AFE_NATIVE_PRIVACY_FILES_AND_FOLDERS
                         ? "Privacy_FilesAndFolders" : "Privacy_AllFiles";
    if (g_app && g_app->test.enabled) {
        record_test_settings_pane(anchor);
        return true;
    }
    NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
    /* macOS 27.3 改用选择应用的授权流程，旧链接会打开「隐私与安全性」首页。 */
    bool can_drag = ![NSProcessInfo.processInfo isOperatingSystemAtLeastVersion:(NSOperatingSystemVersion){27, 3, 0}];
    NSString *pane = @"x-apple.systempreferences:com.apple.preference.security";
    if (@available(macOS 13.0, *)) pane = @"x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension";
    NSURL *privacy = [NSURL URLWithString:pane];
    NSString *link = [NSString stringWithFormat:@"%@?%s", pane, anchor];
    NSURL *settings = [NSURL URLWithString:link];
    bool opened = can_drag && [workspace openURL:settings];
    if (!opened && ![workspace openURL:privacy]) return false;

    /* 拖到列表里的引导只针对完全磁盘访问；文件与文件夹页直接在系统设置里勾选即可。 */
    if (target != AFE_NATIVE_PRIVACY_ALL_FILES) return true;
    if (!g_access_panel) {
        NSURL *bundle = NSBundle.mainBundle.bundleURL;
        NSURL *appURL = [bundle.pathExtension.lowercaseString isEqualToString:@"app"] ? bundle : nil;
        g_access_panel = make_access_panel(appURL, can_drag);
    }
    track_settings_window();
    return true;
}

static int read_access_error(const char *path) {
    if (!path || !*path) return EINVAL;
    struct stat st;
    if (stat(path, &st) != 0) return errno;
    if (S_ISDIR(st.st_mode)) {
        /* TCC 可能允许 stat/open 一个文件夹却拒绝列目录，真正读一次目录项才算能访问。 */
        DIR *dp = opendir(path);
        if (!dp) return errno;
        errno = 0;
        struct dirent *de = readdir(dp);
        int error = de || errno == 0 ? 0 : errno;
        closedir(dp);
        return error;
    }
    char parent[AFE_PATH_MAX];
    const char *probe = path;
    if (S_ISFIFO(st.st_mode) || S_ISCHR(st.st_mode) || S_ISBLK(st.st_mode) || S_ISSOCK(st.st_mode)) {
        size_t n = strlen(path);
        while (n > 1 && path[n - 1] == '/') n--;
        while (n > 0 && path[n - 1] != '/') n--;
        while (n > 1 && path[n - 1] == '/') n--;
        if (n >= sizeof parent) return ENAMETOOLONG;
        if (n == 0) { parent[0] = '/'; parent[1] = 0; }
        else { memcpy(parent, path, n); parent[n] = 0; }
        probe = parent;
    }
    int fd = open(probe, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    int error = fd >= 0 ? 0 : errno;
    if (fd >= 0) close(fd);
    return error;
}

int afe_native_path_access_error(const char *path) {
    return read_access_error(path);
}

int afe_native_mounted_volumes(afe_native_volume_kind kind, char out[][AFE_PATH_MAX], int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    @autoreleasepool {
        NSArray<NSURL *> *urls = [[NSFileManager defaultManager]
            mountedVolumeURLsIncludingResourceValuesForKeys:@[NSURLVolumeIsRemovableKey, NSURLVolumeIsLocalKey,
                                                              NSURLVolumeURLForRemountingKey]
                                                     options:NSVolumeEnumerationSkipHiddenVolumes];
        for (NSURL *url in urls) {
            if (n >= max) break;
            NSNumber *removable = nil, *local = nil;
            [url getResourceValue:&removable forKey:NSURLVolumeIsRemovableKey error:NULL];
            [url getResourceValue:&local forKey:NSURLVolumeIsLocalKey error:NULL];
            bool match;
            if (kind == AFE_NATIVE_VOLUME_REMOVABLE) {
                match = removable.boolValue;
            } else if (local) {
                match = !local.boolValue;          /* 网络卷不是本地卷 */
            } else {
                NSURL *remount = nil;
                [url getResourceValue:&remount forKey:NSURLVolumeURLForRemountingKey error:NULL];
                match = remount != nil;
            }
            if (!match) continue;
            const char *path = url.path.fileSystemRepresentation;
            if (!path || !*path) continue;
            snprintf(out[n], AFE_PATH_MAX, "%s", path);
            n++;
        }
    }
    return n;
}

bool afe_native_request_file_access(const char *path) {
    if (!path || !*path) return false;
    if (g_app && g_app->test.enabled) {
        g_app->test.disk_auth_calls++;
        snprintf(g_app->test.disk_auth_last, sizeof g_app->test.disk_auth_last, "%s", path);
    }
    return read_access_error(path) == 0;
}

bool afe_native_init(cui_app *ca, afe_app *a) {
    @autoreleasepool {
        if (!NSApp || !ca) return false;
        g_window = (__bridge NSWindow *)cui_app_native_window(ca);
        g_view = g_window.contentView;
        g_app = a;
        /* 应用的身份跟着窗口走，开/收窗口的每条路各自调了 sync。应用菜单栏里系统标准的
         * 「隐藏」（⌘H，@selector(hide:)）不在这几条路里：AppKit 直接把整个应用藏掉，窗口
         * 没了身份却不会跟着换——藏起来以后程序坞图标还挂着，和「收起来才算 accessory」
         * 对不上。盯住 AppKit 的这对通知在这里补一次同步，再显示出来（unhide:、状态栏图标
         * 的「打开」）时换回 Regular。非常驻时 sync 只会把策略按回 Regular，回调等于空转。
         * 观察者装一次随进程活到头，跟标题拖拽、⌃ 点那两个监视器一样不用摘 */
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [nc addObserverForName:NSApplicationDidHideNotification object:NSApp queue:nil
                    usingBlock:^(NSNotification *n) { (void)n; sync_policy_to_window(); }];
        [nc addObserverForName:NSApplicationDidUnhideNotification object:NSApp queue:nil
                    usingBlock:^(NSNotification *n) { (void)n; sync_policy_to_window(); }];
        install_menu_bar();
        /* CUI 给窗口设了它自己的代理（windowShouldClose = 退出）。常驻模式要在这一下之前
         * 拦住：换成我们的代理挡在前面，别的代理方法原样转过去。挂在窗口上保住代理 */
        id real = g_window.delegate;
        if (real) {
            AfeWinProxy *proxy = (AfeWinProxy *)[[AfeWinProxy alloc] initWithReal:real];
            objc_setAssociatedObject(g_window, &kDelegateKey, proxy, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
            g_window.delegate = (id<NSWindowDelegate>)proxy;
        }
        hide_title_bar();
        install_title_drag();
        install_ctrl_click();
        /* 设了「打开文件夹的默认应用」之后，系统用 odoc Apple Event 把路径送进来：在开始
         * 泵事件之前注册好，冷启动时排在队列头里的那一条也不会丢 */
        afe_native_register_open_events();
        return true;
    }
}

/* 应用和窗口自己的外观（theme.c 调）：follow_system 是交还给系统，不然固定成深色或浅色。界面的明暗是 CUI
 * 自己画的，可输入法的候选窗、系统菜单栏里的菜单是 macOS 画的，按应用的外观来，得跟着一起换。
 * CUI 问"系统现在是深是浅"看的是 NSApp 自己的外观，所以交还给系统的时候要把它设回 nil */
void afe_native_appearance(bool follow_system, bool dark) {
    @autoreleasepool {
        if (@available(macOS 10.14, *)) {
            NSAppearance *ap = nil;
            if (!follow_system) ap = [NSAppearance appearanceNamed:dark ? NSAppearanceNameDarkAqua : NSAppearanceNameAqua];
            NSApp.appearance = ap;
            g_window.appearance = ap;
        }
    }
}

/* 文件监听（watch.c）报了变动，叫醒睡在「取下一个事件」里的主循环：往事件队列里塞一个谁也不处理的
 * 空事件，那一取马上就返回，下一帧跑起来就看见页签上的「列表过期」记号了。只在主线程上被调
 * （FSEventStream 挂在主 runloop 上，回调本来就到主线程）*/
void afe_native_wake(void) {
    @autoreleasepool {
        if (!NSApp) return;
        NSEvent *e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSMakePoint(0, 0) modifierFlags:0 timestamp:0
                                     windowNumber:0 context:nil subtype:0 data1:0 data2:0];
        [NSApp postEvent:e atStart:YES];
    }
}

/* 红黄绿按钮合起来占的地方，换成界面用的坐标（内容视图的左上角是原点，y 向下）。
 * 每一帧都会来问，量过一次就记着，窗口大小或样式变了才重量。全屏的时候没有这几个按钮
 * （进全屏、出全屏，窗口的样式都会变，所以自然就重量了）*/
bool afe_native_lights(cui_rect *r) {
    @autoreleasepool {
        if (!g_window || !g_view) return false;
        static cui_rect cached;
        static NSSize cached_size;
        static NSWindowStyleMask cached_mask;
        bool fullscreen = (g_window.styleMask & NSWindowStyleMaskFullScreen) != 0;
        if (!NSEqualSizes(cached_size, g_view.bounds.size) || cached_mask != g_window.styleMask) {
            NSRect all = NSZeroRect;
            if (!fullscreen) {
                for (NSUInteger which = NSWindowCloseButton; which <= NSWindowZoomButton; which++) {
                    NSButton *b = [g_window standardWindowButton:(NSWindowButton)which];
                    if (!b || b.hidden) continue;
                    NSRect f = [b convertRect:b.bounds toView:g_view];
                    all = NSEqualRects(all, NSZeroRect) ? f : NSUnionRect(all, f);
                }
            }
            cached_size = g_view.bounds.size;
            cached_mask = g_window.styleMask;
            cached = NSEqualRects(all, NSZeroRect) ? (cui_rect){ 0, 0, 0, 0 }
                                                   : (cui_rect){ (float)all.origin.x, (float)all.origin.y,
                                                                 (float)all.size.width, (float)all.size.height };
        }
        if (cached.w <= 0) return false;
        *r = cached;
        return true;
    }
}

/* ---- 打开方式（openwith.c）：问系统的三件事，都可以在后台线程上调用 ---- */

/* 访达里显示的应用名：应用包的文件名去掉 .app。系统的应用跟着系统语言 */
static NSString *app_label(NSString *path) {
    NSString *n = [[NSFileManager defaultManager] displayNameAtPath:path];
    if (!n) n = path.lastPathComponent;
    return [n.pathExtension isEqualToString:@"app"] ? n.stringByDeletingPathExtension : n;
}

static bool put_app(afe_ow_app *dst, NSString *path, NSString *label) {
    if (!path || !label || [path lengthOfBytesUsingEncoding:NSUTF8StringEncoding] >= sizeof dst->path ||
        [label lengthOfBytesUsingEncoding:NSUTF8StringEncoding] >= sizeof dst->name) return false;
    strcpy(dst->path, path.UTF8String);
    strcpy(dst->name, label.UTF8String);
    return true;
}

/* 按名字排好（中文按拼音）写进 apps。重名的（装了两份的）名字后面带上所在的文件夹，免得分不清 */
static int put_apps(NSMutableArray<NSURL *> *urls, afe_ow_app *apps, int max) {
    [urls sortUsingComparator:^NSComparisonResult(NSURL *x, NSURL *y) {
        NSString *a = app_label(x.path), *b = app_label(y.path);
        return [a compare:b options:NSCaseInsensitiveSearch | NSForcedOrderingSearch range:NSMakeRange(0, a.length)
                    locale:[NSLocale currentLocale]];
    }];
    NSCountedSet *tally = [NSCountedSet set];
    for (NSURL *u in urls) [tally addObject:app_label(u.path)];
    int n = 0;
    for (NSURL *u in urls) {
        if (n >= max) break;
        NSString *label = app_label(u.path);
        if ([tally countForObject:label] > 1)
            label = [NSString stringWithFormat:@"%@（%@）", label, u.URLByDeletingLastPathComponent.lastPathComponent];
        if (put_app(&apps[n], u.path, label)) n++;
    }
    return n;
}

int afe_native_apps_for(const char *path, afe_ow_app *apps, int max, afe_ow_app *def) {
    @autoreleasepool {
        if (!path || !*path || !apps || max < 1) return -1;
        @try {
            /* 系统不认识的扩展名：没有默认的，列表也是空的 */
            NSWorkspace *ws = [NSWorkspace sharedWorkspace];
            NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path] ?: @"/"];
            NSURL *d = [ws URLForApplicationToOpenURL:url];
            if (def) {
                memset(def, 0, sizeof *def);
                if (d) put_app(def, d.path, app_label(d.path));
            }
            NSMutableArray<NSURL *> *rest = [NSMutableArray array];
            for (NSURL *u in [ws URLsForApplicationsToOpenURL:url])
                if (u.path && ![u.path isEqualToString:d.path]) [rest addObject:u];
            return put_apps(rest, apps, max);
        } @catch (NSException *e) {
            return -1;
        }
    }
}

int afe_native_apps_installed(afe_ow_app *apps, int max) {
    @autoreleasepool {
        if (!apps || max < 1) return -1;
        @try {
            NSFileManager *fm = [NSFileManager defaultManager];
            NSArray<NSString *> *roots = @[@"/Applications", [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"],
                                           @"/System/Applications", @"/System/Applications/Utilities"];
            NSMutableDictionary<NSString *, NSURL *> *found = [NSMutableDictionary dictionary];   /* 去重：同一条路可能走到两次 */
            for (NSString *root in roots) {
                NSArray<NSURL *> *kids = [fm contentsOfDirectoryAtURL:[NSURL fileURLWithPath:root]
                                                             includingPropertiesForKeys:@[NSURLIsDirectoryKey]
                                                                                options:NSDirectoryEnumerationSkipsHiddenFiles error:NULL];
                for (NSURL *u in kids) {
                    if ([u.pathExtension isEqualToString:@"app"]) { found[u.path.stringByStandardizingPath] = u; continue; }
                    NSNumber *isDir = nil;
                    if (![u getResourceValue:&isDir forKey:NSURLIsDirectoryKey error:NULL] || !isDir.boolValue) continue;
                    /* 普通文件夹：厂商把几个应用放在一个文件夹里，只再看一层 */
                    for (NSURL *v in [fm contentsOfDirectoryAtURL:u includingPropertiesForKeys:nil options:0 error:NULL])
                        if ([v.pathExtension isEqualToString:@"app"]) found[v.path.stringByStandardizingPath] = v;
                }
            }
            return put_apps([NSMutableArray arrayWithArray:found.allValues], apps, max);
        } @catch (NSException *e) {
            return -1;
        }
    }
}

void afe_native_app_label(const char *path, char *out, size_t cap) {
    @autoreleasepool {
        if (!out || cap == 0) return;
        out[0] = 0;
        if (!path || !*path) return;
        @try {
            NSString *p = [NSString stringWithUTF8String:path];
            if (p) snprintf(out, cap, "%s", app_label(p).UTF8String ?: "");
        } @catch (NSException *e) {}
    }
}

/* NSWorkspace 拿的是系统此刻用的图标（含用户自定义）。AppKit 画好后 CoreGraphics 已经交给一块
 * 预乘位图；贴图这边要的是非预乘 RGBA，照 media_mac.c 的做法换回来。路径不存在、读不了或者
 * 不是目录时直接失败：NSWorkspace 对这类路径会返回一张通用图标，菜单不能拿它闪一下 */
bool afe_native_app_icon(const char *path, int px, afe_bitmap *out) {
    if (out) memset(out, 0, sizeof *out);
    if (!path || !*path || px < 1 || !out) return false;
    @autoreleasepool {
        @try {
            NSString *name = [NSString stringWithUTF8String:path];
            NSFileManager *fm = NSFileManager.defaultManager;
            BOOL is_dir = NO;
            if (![name length] || ![fm fileExistsAtPath:name isDirectory:&is_dir] ||
                !is_dir || ![fm isReadableFileAtPath:name]) return false;
            NSImage *image = [NSWorkspace.sharedWorkspace iconForFile:name];
            if (!image.valid || image.size.width <= 0 || image.size.height <= 0) return false;
            CGColorSpaceRef rgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            CGContextRef ctx = rgb ? CGBitmapContextCreate(NULL, (size_t)px, (size_t)px, 8, (size_t)px * 4,
                                                            rgb, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big)
                                   : NULL;
            if (rgb) CGColorSpaceRelease(rgb);
            if (!ctx) return false;
            NSGraphicsContext *saved = NSGraphicsContext.currentContext;
            NSGraphicsContext *drawing = [NSGraphicsContext graphicsContextWithCGContext:ctx flipped:NO];
            bool ok = false;
            if (drawing) {
                CGContextClearRect(ctx, CGRectMake(0, 0, px, px));
                NSGraphicsContext.currentContext = drawing;
                [image drawInRect:NSMakeRect(0, 0, px, px) fromRect:NSZeroRect
                        operation:NSCompositingOperationSourceOver fraction:1.0
                     respectFlipped:YES hints:nil];
                NSGraphicsContext.currentContext = saved;
                uint8_t *src = (uint8_t *)CGBitmapContextGetData(ctx);
                size_t n = (size_t)px * (size_t)px;
                uint8_t *pixels = malloc(n * 4);
                if (src && pixels) {
                    memcpy(pixels, src, n * 4);
                    for (size_t i = 0; i < n; i++) {
                        uint8_t *p = pixels + i * 4;
                        int alpha = p[3];
                        if (alpha && alpha != 255) {
                            p[0] = (uint8_t)AFE_MIN(255, p[0] * 255 / alpha);
                            p[1] = (uint8_t)AFE_MIN(255, p[1] * 255 / alpha);
                            p[2] = (uint8_t)AFE_MIN(255, p[2] * 255 / alpha);
                        }
                    }
                    *out = (afe_bitmap){ .pixels = pixels, .w = px, .h = px };
                    ok = true;
                }
            }
            CGContextRelease(ctx);
            return ok;
        } @catch (NSException *) {
            return false;
        }
    }
}

/* 用系统的选择框挑一个文件夹（「收藏夹」管理窗口里的「添加…」「更改…」）。贴在窗口上的一张表单，
 * 不挡着事件循环：程序照常走帧，挑好了在界面线程上调 done，给它文件系统里的路径；取消就不调 */
void afe_native_pick_folder(afe_app *a, void (*done)(afe_app *a, const char *path)) {
    @autoreleasepool {
        NSOpenPanel *panel = [NSOpenPanel openPanel];
        panel.canChooseDirectories = YES;
        panel.canChooseFiles = NO;
        panel.allowsMultipleSelection = NO;
        panel.canCreateDirectories = YES;
        panel.prompt = @"选择";
        void (^finish)(NSInteger) = ^(NSInteger result) {
            NSString *p = result == NSModalResponseOK ? panel.URL.path : nil;
            if (p && done) done(a, p.fileSystemRepresentation);
        };
        if (g_window) [panel beginSheetModalForWindow:g_window completionHandler:finish];
        else [panel beginWithCompletionHandler:finish];
    }
}

/* 技能的回答进剪贴板（skills/run.c 的 output=clipboard，界面线程上调）：往系统剪贴板放一段文本 */
bool afe_native_clipboard_set(const char *text) {
    @autoreleasepool {
        if (!text) return false;
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        /* 正文不是合法的 UTF-8 时 stringWithUTF8String 给 nil，setString 就返回 NO：照实报失败 */
        return [pb setString:[NSString stringWithUTF8String:text] forType:NSPasteboardTypeString] == YES;
    }
}

/* 现在是不是确定接在电源上。IOPS 的接口很便宜（查系统里的一个摘要），在后台线程上调也没问题。
 * 取不到供电类型时不要把「不知道」当「接电源」：闲时扫描先等下一次查询，免得电池上误跑 */
bool afe_native_on_power(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    if (!info) return false;
    CFStringRef type = IOPSGetProvidingPowerSourceType(info);
    bool ac = type && CFStringCompare(type, CFSTR(kIOPSACPowerValue), 0) == kCFCompareEqualTo;
    CFRelease(info);
    return ac;
}

/* 用系统输入状态判断空闲：用户在别的应用里打字、动鼠标也能暂停后台扫描。
 * 查不到时返回负数，调用方退回本应用自己记录的活动时间 */
double afe_native_system_idle_sec(void) {
    CFTimeInterval idle = CGEventSourceSecondsSinceLastEventType(
        kCGEventSourceStateCombinedSessionState, kCGAnyInputEventType);
    return idle >= 0 ? idle : -1;
}

/* 推出一个挂载卷（侧栏卷行上的「推出」）：NSWorkspace 一步完成卸载和弹出，
 * 盘镜像、U 盘、网络卷都走这一个入口。可能卡一两秒，调用方放在后台线程上。
 * 推不出来（卷上的文件还开着之类）把系统给的原因带回去，界面上报给用户 */
bool afe_native_eject_volume(const char *path, char *err, size_t errcap) {
    @autoreleasepool {
        if (err && errcap) err[0] = 0;
        if (!path || !*path) { snprintf(err, errcap, "路径是空的"); return false; }
        NSString *p = [NSString stringWithUTF8String:path];
        NSURL *url = p ? [NSURL fileURLWithPath:p] : nil;
        if (!url) { snprintf(err, errcap, "路径打不出来"); return false; }
        NSError *e = nil;
        BOOL ok = [[NSWorkspace sharedWorkspace] unmountAndEjectDeviceAtURL:url error:&e];
        if (!ok) snprintf(err, errcap, "%s", e.localizedDescription.UTF8String ?: "推不出来：卷还在被使用");
        return ok == YES;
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

/* 界面坐标 (x, y) 处按下鼠标，会不会被当成「按在标题栏空白处」拦下来。只问不拖 */
bool afe_native_test_blank(float x, float y) {
    if (!g_window || !g_view) return false;
    NSPoint inWindow = [g_view convertPoint:NSMakePoint(x, y) toView:nil];
    NSEvent *e = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:inWindow modifierFlags:0 timestamp:0
                                windowNumber:g_window.windowNumber context:nil eventNumber:0 clickCount:1 pressure:1];
    return on_title_blank(e);
}

/* 自测：隐藏模式下窗口没显示出来，AppKit 不给它派鼠标事件。要试"鼠标事件一路走到视图"的场景
 * 先调这个：窗口设成全透明、不接真鼠标，再"显示"出来，屏幕上不会出现任何东西。
 * 代价是视图从此会收真鼠标的移动（NSTrackingArea）：用户正好在这块动鼠标的话，合成输入的鼠标位置
 * 会被冲掉。所以只在事件必须走到视图的场景里调，而且要等依赖合成位置的点击都做完了再调。
 * （想挪到屏幕外是做不到的：窗口一显示，系统就把它拉回屏幕里）*/
void afe_native_test_show_transparent(void) {
    if (!g_window) return;
    [g_window setAlphaValue:0.0];
    [g_window setIgnoresMouseEvents:YES];
    [g_window orderFrontRegardless];
}

/* 自测：带着 ⌃ 在界面坐标 (x, y) 处按下（或松开）鼠标。合成的事件排进应用的事件队列，这一帧结束后
 * CUI 的事件循环把它取出来派发，和真鼠标走的是同一条路（取事件 → 本地监视器 → 窗口）。
 * right = true 时事件是右键（⌃ 点被换成右键以后的样子）。不能直接 sendEvent：那样 AppKit 不给没显示的
 * 窗口派鼠标事件。排进队列的就不一样：本地监视器排在窗口前面，窗口没显示也照常叫到——只走监视器的
 * 场景不用显示窗口；要事件真的走到视图的，才先调上面的 afe_native_test_show_transparent */
void afe_native_test_ctrl_click(float x, float y, bool down, bool right) {
    if (!g_window || !g_view) return;
    NSPoint inWindow = [g_view convertPoint:NSMakePoint(x, y) toView:nil];
    NSEventType type = down ? (right ? NSEventTypeRightMouseDown : NSEventTypeLeftMouseDown)
                            : (right ? NSEventTypeRightMouseUp : NSEventTypeLeftMouseUp);
    NSEvent *e = [NSEvent mouseEventWithType:type location:inWindow modifierFlags:NSEventModifierFlagControl
                                   timestamp:0 windowNumber:g_window.windowNumber context:nil eventNumber:0
                                    clickCount:down ? 1 : 0 pressure:down ? 1 : 0];
    [NSApp postEvent:e atStart:NO];
}

/* 自测：⌃ 点被截下来几次（按下、松开各算一次）*/
int afe_native_test_ctrl_taken(void) { return g_ctrl_taken; }

/* 自测：应用此刻的身份（0 Regular 1 Accessory 2 Prohibited；问不到是 -1）。⌘H 场景用它看
 * 隐藏/取消隐藏观察者有没有把身份跟着窗口换过去 */
int afe_native_activation_policy(void) { return NSApp ? (int)NSApp.activationPolicy : -1; }

/* 自测：走系统菜单「隐藏」（⌘H）同一条 sendAction 入路把应用藏起来 */
void afe_native_test_hide_app(void) {
    @autoreleasepool { [NSApp sendAction:@selector(hide:) to:nil from:nil]; }
}

/* 自测：再显示出来（unhide:，和别的应用的「显示全部」同一个动作）*/
void afe_native_test_unhide_app(void) {
    @autoreleasepool { [NSApp sendAction:@selector(unhide:) to:nil from:nil]; }
}

/* 自测：状态栏图标左键的「打开」那几步真实开窗动作（换策略、亮窗、激活）。不走
 * showWindow → show_main_window：那条路在自测里被接管成只记账（defapp / sysopen 场景要
 * 确定性），这边要的是真的亮出窗口，才好接着试 ⌘H 的身份切换 */
void afe_native_test_status_show(void) {
    @autoreleasepool {
        if (!g_window) return;
        set_menu_bar_visible(true);
        if (g_window.isMiniaturized) [g_window deminiaturize:nil];
        [g_window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        if (g_app && g_app->ui) cui_request_redraw(g_app->ui);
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
