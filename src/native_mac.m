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
 *   技能的回答进剪贴板（ai_skill.c 的 output=clipboard）：NSPasteboard 写一段字符串，
 *   非苹果平台走 native_none.c 的空实现（一调就报失败）。
 *
 *   外观（theme.c）：界面换成浅色或深色的时候，把应用和窗口自己的外观也设过去。
 *
 * 用 -fobjc-arc 编译（CMakeLists.txt 里设的）。
 */
#import <Cocoa/Cocoa.h>
#import <objc/runtime.h>    /* objc_setAssociatedObject：把菜单的代理挂在菜单上 */
#include "afe.h"
#include <string.h>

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
static bool g_resident = false;       /* 常驻状态栏：关窗口只是收起来，图标留在右上角 */
static NSStatusItem *g_status = nil;  /* 状态栏右上角的那个图标（常驻时才有）*/
static AfeStatusTarget *g_status_target = nil;   /* 状态栏图标的点击目标（button.target 是弱引用，得自己持有）*/
static id g_status_monitor = nil;     /* 右键状态栏图标弹菜单的本地监视器（常驻时才有）*/

/* 常驻时应用的身份跟着主窗口走：窗口开着就是 Regular（程序坞有图标，屏幕顶上是本应用的菜单栏，
 * ⌘ 快捷键也归它），收进状态栏就是 Accessory（两样都收掉，只剩右上角的图标）。不常驻就一直是
 * Regular。只在真的要换的时候才调 setActivationPolicy：对一个本来就是 Regular 的应用再设一次
 * Regular，AppKit 会打乱主菜单的状态，⌘ 组合键就认不到菜单项了（nkeyclose 踩过）*/
static void sync_activation_policy(void) {
    if (!NSApp) return;
    NSApplicationActivationPolicy want = (g_resident && g_window && !g_window.isVisible)
        ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular;
    if (NSApp.activationPolicy != want) [NSApp setActivationPolicy:want];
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
    if (g_resident) { [w orderOut:nil]; sync_activation_policy(); return NO; }    /* 收进状态栏，程序接着跑 */
    return [(id)_real windowShouldClose:w];
}
- (BOOL)respondsToSelector:(SEL)s { return [_real respondsToSelector:s]; }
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
    return afe_title_blank(g_app, p.x, p.y);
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
 * 万一 ⌃ 是在别的程序里按下的，界面还不知道它按着）；选择那边（state.c 的 afe_click_item）据此当成加选。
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

/* 状态栏图标的点击目标：左键开/收主窗口，右键弹一个小菜单（开/收窗口、设置…、退出）。
 * button.target 是弱引用，g_status_target 自己持有它 */
@interface AfeStatusTarget : NSObject
- (void)popup:(NSEvent *)e;        /* 右键弹菜单：本地监视器拦下右键后调它 */
@end
@implementation AfeStatusTarget
/* 把主窗口亮出来。先把激活策略换回 Regular，屏幕顶上的菜单栏才会跟着亮，再激活、把窗口提到最前 */
- (void)showWindow {
    if (!g_window) return;
    sync_activation_policy();
    [NSApp activateIgnoringOtherApps:YES];
    [g_window makeKeyAndOrderFront:nil];
    if (g_app && g_app->ui) cui_request_redraw(g_app->ui);    /* 藏了一阵的窗口，回来先画一帧 */
}
/* 收进状态栏：窗口藏起来，应用退回 accessory（程序坞图标、菜单栏都还给系统）*/
- (void)hideWindow {
    if (!g_window) return;
    [g_window orderOut:nil];
    sync_activation_policy();
}
- (void)clicked:(id)sender {
    (void)sender;
    if (!g_window) return;
    if (g_window.isVisible && g_window.isKeyWindow) [self hideWindow];
    else [self showWindow];
}
/* 右键菜单：弹出那一刻现建，名字照当下的状态写。退出走系统的 terminate:，常驻收起窗口之后
 * 它就是唯一的退路 */
- (void)popup:(NSEvent *)e {
    if (!g_status || !g_status.button) return;
    NSMenu *m = [[NSMenu alloc] initWithTitle:@"FileExplorer"];
    m.autoenablesItems = NO;
    NSMenuItem *win = [[NSMenuItem alloc] initWithTitle:(g_window && g_window.isVisible) ? @"隐藏主窗口" : @"打开主窗口"
                                                 action:@selector(flipWindow:) keyEquivalent:@""];
    NSMenuItem *set = [[NSMenuItem alloc] initWithTitle:@"设置…" action:@selector(openSettings:) keyEquivalent:@""];
    NSMenuItem *quit = [[NSMenuItem alloc] initWithTitle:@"退出" action:@selector(quit:) keyEquivalent:@""];
    win.target = set.target = quit.target = self;
    [m addItem:win];
    [m addItem:set];
    [m addItem:[NSMenuItem separatorItem]];
    [m addItem:quit];
    g_status.button.highlighted = YES;
    [NSMenu popUpContextMenu:m withEvent:e forView:g_status.button];
    g_status.button.highlighted = NO;
}
- (void)flipWindow:(id)sender {
    (void)sender;
    if (!g_window) return;
    if (g_window.isVisible && g_window.isKeyWindow) [self hideWindow];
    else [self showWindow];
}
- (void)openSettings:(id)sender {
    (void)sender;
    if (!g_window || !g_window.isKeyWindow) [self showWindow];   /* 设置画在主窗口里：先把它亮出来 */
    afe_menu_perform(AFE_M_SETTINGS);       /* 和菜单栏里的「设置…」走同一条路，下一帧开头执行 */
}
- (void)quit:(id)sender { (void)sender; [NSApp terminate:self]; }
@end

/* 开或关常驻。开：状态栏右上角加一个文件夹图标（左键开/收主窗口，右键弹菜单），应用的身份
 * 跟着主窗口走——窗口开着是 Regular（程序坞有图标，屏幕顶上是本应用的菜单栏），收进状态栏
 * 是 Accessory（两样都收掉，快捷键照旧走 SetMainMenu 装进去的那套主菜单）；关：图标拿掉，
 * 换回普通应用。设置里的开关（state.c 的 afe_set_resident）实时调它 */
void afe_native_set_resident(bool on) {
    @autoreleasepool {
        if (!NSApp) return;
        g_resident = on;
        sync_activation_policy();    /* 身份跟窗口走：见上面 sync_activation_policy 的说明 */
        if (on && !g_status) {
            g_status = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
            NSButton *b = g_status.button;
            NSImage *icon = [NSImage imageWithSystemSymbolName:@"folder"
                                          accessibilityDescription:@"FileExplorer"];
            if (icon) { icon.template = YES; b.image = icon; }
            b.target = (g_status_target = [[AfeStatusTarget alloc] init]);   /* target 是 weak，自己持有 */
            b.action = @selector(clicked:);
            b.toolTip = @"FileExplorer（左键开/收主窗口，右键菜单）";
            /* 右键图标弹菜单：本地监视器比按钮先收到这一下，拦下来自己去弹（不拦的话按钮不理右键）。
             * 只认按在图标上的那一下，别的右键原样放行 */
            g_status_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskRightMouseDown
                                                                     handler:^NSEvent *(NSEvent *e) {
                if (g_status && e.window == g_status.button.window) {
                    [g_status_target popup:e];
                    return nil;      /* 这一下自己消化了，别再往下送 */
                }
                return e;
            }];
        } else if (!on && g_status) {
            [[NSStatusBar systemStatusBar] removeStatusItem:g_status];
            g_status = nil;
            g_status_target = nil;
            if (g_status_monitor) { [NSEvent removeMonitor:g_status_monitor]; g_status_monitor = nil; }
        }
    }
}

/* ⌘W 关到最后一页（menu.c 的 AFE_M_CLOSE_TAB）：常驻时把窗口收起来就算了，返回 true 表示
 * 这一下不用退出；不常驻返回 false，menu.c 照旧 cui_app_quit */
bool afe_native_resident_close_last(void) {
    if (!g_resident || !g_window) return false;
    [g_window orderOut:nil];
    sync_activation_policy();    /* 收进状态栏了：退回 accessory */
    return true;
}

bool afe_native_window_visible(void) { return g_window.isVisible; }

/* 自测：常驻的原生这头换过去了没有（状态栏图标在、激活策略换过）*/
bool afe_native_test_resident_active(void) { return g_resident && g_status != nil; }

bool afe_native_init(cui_app *ca, afe_app *a) {
    @autoreleasepool {
        if (!NSApp || !ca) return false;
        g_window = (__bridge NSWindow *)cui_app_native_window(ca);
        g_view = g_window.contentView;
        g_app = a;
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

/* 技能的回答进剪贴板（ai_skill.c 的 output=clipboard，界面线程上调）：往系统剪贴板放一段文本 */
bool afe_native_clipboard_set(const char *text) {
    @autoreleasepool {
        if (!text) return false;
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        [pb clearContents];
        /* 正文不是合法的 UTF-8 时 stringWithUTF8String 给 nil，setString 就返回 NO：照实报失败 */
        return [pb setString:[NSString stringWithUTF8String:text] forType:NSPasteboardTypeString] == YES;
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
