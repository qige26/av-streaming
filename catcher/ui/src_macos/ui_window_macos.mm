// ui_window_macos.mm — AppKit 窗口/全屏/焦点/光标捕获/本地事件监控
//
// 线程：所有方法除只读缓存外都必须在主线程执行（API 层负责把其他线程的调用编组过来）。
// 本地事件（NSEvent local monitor）只在本应用窗口为 key 时处理，不申请辅助功能权限。

#include "ui_internal_macos.h"
#include "mac_keymap.h"

#include <cmath>
#include <cstring>

namespace {

NSString* nsstring_from_utf8(const char* s)
{
    if (!s || !s[0]) return nil;
    return [NSString stringWithUTF8String:s];
}

}  // namespace

// ── 内容视图 ────────────────────────────────────────────────────────────────
@interface UiMacContentView : NSView
@property (nonatomic, assign) UiWindowMac* owner;
@end

@implementation UiMacContentView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)event { (void)event; return YES; }
- (CALayer*)makeBackingLayer { return [CAMetalLayer layer]; }
// 事件由 local monitor 统一处理；这里吞掉避免系统 beep / 误操作。
- (void)keyDown:(NSEvent*)event { (void)event; }
- (void)keyUp:(NSEvent*)event { (void)event; }
- (void)flagsChanged:(NSEvent*)event { (void)event; }
- (void)mouseDown:(NSEvent*)event { (void)event; }
- (void)mouseUp:(NSEvent*)event { (void)event; }
- (void)rightMouseDown:(NSEvent*)event { (void)event; }
- (void)rightMouseUp:(NSEvent*)event { (void)event; }
- (void)otherMouseDown:(NSEvent*)event { (void)event; }
- (void)otherMouseUp:(NSEvent*)event { (void)event; }
- (void)mouseMoved:(NSEvent*)event { (void)event; }
- (void)mouseDragged:(NSEvent*)event { (void)event; }
- (void)scrollWheel:(NSEvent*)event { (void)event; }
@end

// ── 窗口委托 ────────────────────────────────────────────────────────────────
@interface UiMacWindowDelegate : NSObject <NSWindowDelegate>
@property (nonatomic, assign) UiWindowMac* owner;
@end

@implementation UiMacWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender
{
    (void)sender;
    if (self.owner) self.owner->notify_closed();
    // 关窗是请求，不是销毁：窗口保留到宿主调 catcher_ui_destroy。
    return NO;
}
- (void)windowDidResize:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_resized();
}
- (void)windowDidMove:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_moved();
}
- (void)windowDidEnterFullScreen:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_fullscreen(true);
}
- (void)windowDidExitFullScreen:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_fullscreen(false);
}
- (void)windowDidBecomeKey:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_focus(true);
}
- (void)windowDidResignKey:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_focus(false);
}
- (void)windowDidChangeBackingProperties:(NSNotification*)notification
{
    (void)notification;
    if (self.owner) self.owner->notify_resized();
}
@end

// ── 渲染节拍目标 ────────────────────────────────────────────────────────────
@interface UiMacTickTarget : NSObject
@property (nonatomic, assign) catcher_ui* ui;
- (void)tick:(CADisplayLink*)link;
@end

@implementation UiMacTickTarget
- (void)tick:(CADisplayLink*)link
{
    (void)link;
    if (self.ui) catcher_ui_render_tick(self.ui);
}
@end

// ── UiWindowMac ─────────────────────────────────────────────────────────────
UiWindowMac::~UiWindowMac()
{
    destroy();
}

bool UiWindowMac::create(const char* title_utf8, int w, int h, int x, int y, catcher_ui* ui_for_tick)
{
    if (created_) return false;
    if (w <= 0) w = 1280;
    if (h <= 0) h = 720;
    tick_ui_ = ui_for_tick;

    @autoreleasepool {
        [NSApplication sharedApplication];

        NSRect content_rect = NSMakeRect(0, 0, w, h);
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                  NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        NSWindow* win = [[NSWindow alloc] initWithContentRect:content_rect
                                                   styleMask:style
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
        if (!win) {
            UI_LOG_ERROR("NSWindow 创建失败");
            return false;
        }
        [win setReleasedWhenClosed:NO];
        [win setAcceptsMouseMovedEvents:YES];
        [win setCollectionBehavior:NSWindowCollectionBehaviorFullScreenPrimary];
        NSString* title = nsstring_from_utf8(title_utf8);
        [win setTitle:title ? title : @"catcher"];

        UiMacContentView* view = [[UiMacContentView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        view.owner = this;
        view.wantsLayer = YES;
        [win setContentView:view];
        [win makeFirstResponder:view];

        CAMetalLayer* layer = (CAMetalLayer*)view.layer;
        if (layer) {
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = YES;
            layer.contentsScale = [win backingScaleFactor];
        }
        metal_layer_ = (__bridge void*)layer;

        UiMacWindowDelegate* del = [[UiMacWindowDelegate alloc] init];
        del.owner = this;
        [win setDelegate:del];

        ns_window_ = ui_retain_obj(win);
        view_ = ui_retain_obj(view);
        delegate_ = ui_retain_obj(del);

        if (x != INT32_MIN && y != INT32_MIN) {
            NSScreen* primary = [[NSScreen screens] firstObject];
            CGFloat screen_h = primary ? primary.frame.size.height : 0;
            NSRect fr = [win frame];
            [win setFrameOrigin:NSMakePoint((CGFloat)x, screen_h - (CGFloat)y - fr.size.height)];
        }
        else {
            [win center];
        }

        created_ = true;
        update_geometry_cache();
        install_monitor();

        UiMacTickTarget* target = [[UiMacTickTarget alloc] init];
        target.ui = ui_for_tick;
        tick_target_ = ui_retain_obj(target);
        CADisplayLink* link = [view displayLinkWithTarget:target selector:@selector(tick:)];
        if (link) {
            [link addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
            display_link_ = ui_retain_obj(link);
        }
        else {
            UI_LOG_WARN("CADisplayLink 创建失败 —— 需要宿主周期调用 catcher_ui_pump 驱动渲染");
        }
    }
    notify_created();
    return true;
}

void UiWindowMac::show()
{
    if (!ns_window_) return;
    // create 阶段只显示不抢焦点：嵌入模式（pump）由宿主决定什么时候 key；
    // run 模式在激活应用后再调 make_key_and_order_front()。
    NSWindow* win = (__bridge NSWindow*)ns_window_;
    [win orderFront:nil];
    if (view_) [win makeFirstResponder:(__bridge NSView*)view_];
    (void)tick_ui_;
}

void UiWindowMac::make_key_and_order_front()
{
    if (!ns_window_) return;
    NSWindow* win = (__bridge NSWindow*)ns_window_;
    [win makeKeyAndOrderFront:nil];
    if (view_) [win makeFirstResponder:(__bridge NSView*)view_];
}

void UiWindowMac::destroy()
{
    // 拆除期间不再通知宿主（on_change 里的 ui 可能正处于 destroy/析构路径）。
    on_change = nullptr;
    event_handler = nullptr;
    if (display_link_) {
        CADisplayLink* link = (__bridge CADisplayLink*)display_link_;
        [link invalidate];
        ui_release_obj(display_link_);
        display_link_ = nullptr;
    }
    if (tick_target_) {
        ui_release_obj(tick_target_);
        tick_target_ = nullptr;
    }
    remove_monitor();

    if (created_ || ns_window_) {
        set_cursor_captured(false);
    }
    if (ns_window_) {
        NSWindow* win = (__bridge NSWindow*)ns_window_;
        win.delegate = nil;
        [win orderOut:nil];
        [win close];
    }
    if (view_)        { ui_release_obj(view_); view_ = nullptr; }
    if (delegate_)    { ui_release_obj(delegate_); delegate_ = nullptr; }
    if (ns_window_)   { ui_release_obj(ns_window_); ns_window_ = nullptr; }
    metal_layer_ = nullptr;
    created_ = false;
    tick_ui_ = nullptr;
}

void UiWindowMac::update_geometry_cache()
{
    if (!ns_window_ || !view_) return;
    NSWindow* win = (__bridge NSWindow*)ns_window_;
    NSView* view = (__bridge NSView*)view_;
    const NSSize sz = view.bounds.size;
    client_w_.store((int32_t)std::lround(sz.width));
    client_h_.store((int32_t)std::lround(sz.height));

    NSScreen* primary = [[NSScreen screens] firstObject];
    const CGFloat screen_h = primary ? primary.frame.size.height : 0;
    const NSRect content_screen = [win contentRectForFrameRect:win.frame];
    origin_x_.store((int32_t)std::lround(content_screen.origin.x));
    origin_y_.store((int32_t)std::lround(screen_h - (content_screen.origin.y + content_screen.size.height)));

    const CGFloat scale = [win backingScaleFactor];
    backing_scale_.store((double)scale);
    if (metal_layer_) {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)metal_layer_;
        layer.contentsScale = scale;
        layer.drawableSize = CGSizeMake(sz.width * scale, sz.height * scale);
    }
}

void UiWindowMac::set_title(const char* utf8)
{
    if (!ns_window_ || !utf8) return;
    NSString* s = nsstring_from_utf8(utf8);
    if (s) [(__bridge NSWindow*)ns_window_ setTitle:s];
}

void UiWindowMac::set_content_size(int w, int h)
{
    if (!ns_window_ || w <= 0 || h <= 0) return;
    NSWindow* win = (__bridge NSWindow*)ns_window_;
    if (fullscreen_.load()) return;   // 全屏时改尺寸无意义（与 Windows 同口径）
    [win setContentSize:NSMakeSize(w, h)];
}

void UiWindowMac::set_position(int x, int y)
{
    if (!ns_window_) return;
    NSWindow* win = (__bridge NSWindow*)ns_window_;
    NSScreen* primary = [[NSScreen screens] firstObject];
    const CGFloat screen_h = primary ? primary.frame.size.height : 0;
    const NSRect fr = [win frame];
    [win setFrameOrigin:NSMakePoint((CGFloat)x, screen_h - (CGFloat)y - fr.size.height)];
}

void UiWindowMac::set_fullscreen(bool on)
{
    if (!ns_window_) return;
    NSWindow* win = (__bridge NSWindow*)ns_window_;
    const bool cur = (win.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (cur != on) [win toggleFullScreen:nil];
}

void UiWindowMac::set_cursor_captured(bool on)
{
    if (!created_) return;
    if (on == cursor_captured_.load()) return;
    if (on) {
        CGAssociateMouseAndMouseCursorPosition(false);
        CGDisplayHideCursor(CGMainDisplayID());
        cursor_captured_.store(true);
    }
    else {
        // 配对恢复：隐藏/释放计数必须成对，否则系统光标会消失。
        CGDisplayShowCursor(CGMainDisplayID());
        CGAssociateMouseAndMouseCursorPosition(true);
        cursor_captured_.store(false);
    }
    if (on_change) on_change(Change::CursorCapture);
}

void UiWindowMac::release_capture_only()
{
    if (cursor_captured_.load()) set_cursor_captured(false);
}

bool UiWindowMac::client_size(int* w, int* h) const
{
    if (!created_) return false;
    if (w) *w = client_w_.load();
    if (h) *h = client_h_.load();
    return true;
}

bool UiWindowMac::client_origin(int* x, int* y) const
{
    if (!created_) return false;
    if (x) *x = origin_x_.load();
    if (y) *y = origin_y_.load();
    return true;
}

void UiWindowMac::notify_created()
{
    if (on_change) on_change(Change::Created);
}

void UiWindowMac::notify_resized()
{
    update_geometry_cache();
    if (on_change) on_change(Change::Resized);
}

void UiWindowMac::notify_moved()
{
    update_geometry_cache();
    if (on_change) on_change(Change::Moved);
}

void UiWindowMac::notify_fullscreen(bool on)
{
    fullscreen_.store(on);
    update_geometry_cache();
    if (on_change) on_change(Change::Fullscreen);
}

void UiWindowMac::notify_focus(bool on)
{
    focused_.store(on);
    if (on_change) on_change(Change::Focus);
}

void UiWindowMac::notify_closed()
{
    if (on_change) on_change(Change::Closed);
}

void UiWindowMac::notify_quit_requested()
{
    if (on_change) on_change(Change::QuitRequested);
}

void UiWindowMac::handle_ns_event_from_monitor(NSEvent* ev, bool* consumed)
{
    *consumed = false;
    if (ev == nil || !event_handler) return;
    if (event_handler((__bridge void*)ev)) *consumed = true;
}

void UiWindowMac::install_monitor()
{
    if (monitor_ || !ns_window_) return;
    UiWindowMac* self = this;
    const NSEventMask mask =
        NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskFlagsChanged |
        NSEventMaskMouseMoved | NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp |
        NSEventMaskRightMouseDown | NSEventMaskRightMouseUp |
        NSEventMaskOtherMouseDown | NSEventMaskOtherMouseUp |
        NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDragged |
        NSEventMaskOtherMouseDragged | NSEventMaskScrollWheel;

    id token = [NSEvent addLocalMonitorForEventsMatchingMask:mask
                                                    handler:^NSEvent*(NSEvent* event) {
        if (!self->ns_window_) return event;
        NSWindow* win = (__bridge NSWindow*)self->ns_window_;
        const NSEventType t = event.type;
        const bool is_key = (t == NSEventTypeKeyDown || t == NSEventTypeKeyUp ||
                             t == NSEventTypeFlagsChanged);
        if (is_key) {
            if (![win isKeyWindow]) return event;
        }
        else if (event.window != win) {
            return event;
        }
        bool consumed = false;
        self->handle_ns_event_from_monitor(event, &consumed);
        return consumed ? nil : event;
    }];
    monitor_ = ui_retain_obj(token);
}

void UiWindowMac::remove_monitor()
{
    if (!monitor_) return;
    id token = (__bridge id)monitor_;
    [NSEvent removeMonitor:token];
    ui_release_obj(monitor_);
    monitor_ = nullptr;
}
