// catcher_ui_api_macos.mm — catcher_ui.dylib（macOS）C ABI 实现
//
// 27 个现有 catcher_ui_* 导出 + catcher_ui_macos.h 的 run/pump/get_ns_view。
// 线程契约：create/run/pump/destroy 必须在主线程；其余入口可从任意线程调，
// 触碰 AppKit 的动作编组到主线程；宿主事件回调一律在主线程派发。

#include "ui_internal_macos.h"

#include "catcher_version.h"

#include <dispatch/dispatch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>

@interface UiMacAppDelegate : NSObject <NSApplicationDelegate>
@property (nonatomic, assign) catcher_ui* ui;
@end

@implementation UiMacAppDelegate
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender
{
    (void)sender;
    if (self.ui) catcher_ui_request_quit(self.ui);
    return NSTerminateCancel;
}
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication*)sender
{
    (void)sender;
    return NO;
}
@end

namespace {

constexpr const char* kVersion = CATCHER_VERSION_STRING;
thread_local bool tls_in_callback = false;

void dispatch_main_async_guarded(catcher_ui* ui, const std::function<void(catcher_ui*)>& fn)
{
    if (!ui) return;
    auto w = ui->wake;
    if (!w) return;
    auto copy = fn;
    dispatch_async(dispatch_get_main_queue(), ^{
        std::lock_guard<std::mutex> g(w->m);
        if (w->ui) copy(w->ui);
    });
}

void dispatch_main_result_guarded(catcher_ui* ui, const std::function<void(catcher_ui*)>& fn)
{
    if (!ui) return;
    if ([NSThread isMainThread]) { fn(ui); return; }
    dispatch_main_async_guarded(ui, fn);
}

}  // namespace

// ── 版本 / 错误串 ───────────────────────────────────────────────────────────
extern "C" uint32_t catcher_ui_abi_version(void) { return CATCHER_UI_ABI_VERSION; }
extern "C" const char* catcher_ui_version(void) { return kVersion; }

extern "C" const char* catcher_ui_strerror(int code)
{
    switch (code) {
    case CATCHER_OK: return "ok";
    case CATCHER_UI_ERR_WINDOW: return "window creation failed";
    case CATCHER_UI_ERR_INTERNAL: return "internal error";
    case CATCHER_UI_ERR_MAIN_THREAD:
        return "must be called on the main thread (macOS AppKit requirement)";
    case CATCHER_UI_ERR_WOULD_DEADLOCK:
        return "would deadlock: called from a catcher_ui callback (use catcher_ui_request_quit)";
    default:
        return catcher_strerror(code);
    }
}

// ── 日志 ────────────────────────────────────────────────────────────────────
void ui_log_impl_macos(const char* level, const char* fmt, ...)
{
    static std::mutex log_mutex;
    std::lock_guard<std::mutex> g(log_mutex);
    std::fprintf(stderr, "[catcher-ui][%s] ", level);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

bool ui_in_callback() { return tls_in_callback; }
void ui_set_in_callback(bool in) { tls_in_callback = in; }
bool ui_on_main_thread() { return [NSThread isMainThread]; }

void ui_run_on_main_sync(const std::function<void()>& fn)
{
    if ([NSThread isMainThread]) {
        fn();
        return;
    }
    auto copy = fn;
    dispatch_sync(dispatch_get_main_queue(), ^{ copy(); });
}

// ── 事件队列 ────────────────────────────────────────────────────────────────
static void schedule_wake(catcher_ui* ui)
{
    if (!ui || !ui->wake) return;
    auto w = ui->wake;
    dispatch_async(dispatch_get_main_queue(), ^{
        std::lock_guard<std::mutex> g(w->m);
        if (w->ui) {
            ui_drain_events(w->ui);
            catcher_ui_render_tick(w->ui);
        }
    });
}

void ui_emit(catcher_ui* ui, int32_t kind, const void* payload, size_t payload_size)
{
    if (!ui) return;
    UiEvent ev;
    ev.kind = kind;
    if (payload != nullptr && payload_size > 0) {
        const auto* p = static_cast<const uint8_t*>(payload);
        ev.payload.assign(p, p + payload_size);
    }
    {
        std::lock_guard<std::mutex> g(ui->ev_mutex);
        ui->ev_queue.push_back(std::move(ev));
        while (ui->ev_queue.size() > kMaxQueuedEvents) {
            ui->ev_queue.pop_front();
            ++ui->events_dropped;
        }
    }
    schedule_wake(ui);
}

void ui_emit_text(catcher_ui* ui, int32_t kind, const char* text)
{
    if (!ui) return;
    UiEvent ev;
    ev.kind = kind;
    ev.is_text = true;
    ev.text = (text != nullptr) ? text : "";
    {
        std::lock_guard<std::mutex> g(ui->ev_mutex);
        ui->ev_queue.push_back(std::move(ev));
        while (ui->ev_queue.size() > kMaxQueuedEvents) {
            ui->ev_queue.pop_front();
            ++ui->events_dropped;
        }
    }
    schedule_wake(ui);
}

void ui_drain_events(catcher_ui* ui)
{
    if (!ui || ![NSThread isMainThread]) return;
    for (;;) {
        UiEvent ev;
        catcher_ui_event_cb cb = nullptr;
        void* user = nullptr;
        {
            std::lock_guard<std::mutex> g(ui->ev_mutex);
            if (ui->event_cb == nullptr || ui->ev_queue.empty()) return;
            ev = std::move(ui->ev_queue.front());
            ui->ev_queue.pop_front();
            cb = ui->event_cb;
            user = ui->event_user;
        }

        catcher_ui_event_t e;
        e.size = sizeof(e);
        e.kind = ev.kind;
        e.data = ev.is_text ? static_cast<const void*>(ev.text.c_str())
                            : (ev.payload.empty() ? nullptr : ev.payload.data());
        UiCallbackScope scope;
        cb(ui, &e, user);
    }
}

// ── 窗口事件翻译 ────────────────────────────────────────────────────────────
void ui_window_change(catcher_ui* ui, UiWindowMac::Change c)
{
    if (!ui) return;
    switch (c) {
    case UiWindowMac::Change::Created:
    case UiWindowMac::Change::Resized:
    case UiWindowMac::Change::Moved: {
        catcher_ui_window_info_t info;
        std::memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        info.hwnd = ui->window.ns_window();
        int w = 0, h = 0;
        ui->window.client_size(&w, &h);
        info.client_width = w;
        info.client_height = h;
        int x = 0, y = 0;
        ui->window.client_origin(&x, &y);
        info.screen_x = x;
        info.screen_y = y;
        info.fullscreen = ui->window.fullscreen() ? 1 : 0;
        info.focused = ui->window.focused() ? 1 : 0;
        const int32_t kind = (c == UiWindowMac::Change::Created)
                                 ? CATCHER_UI_EV_WINDOW_CREATED
                                 : (c == UiWindowMac::Change::Resized)
                                       ? CATCHER_UI_EV_WINDOW_RESIZED
                                       : CATCHER_UI_EV_WINDOW_MOVED;
        ui_emit(ui, kind, &info, sizeof(info));
        break;
    }
    case UiWindowMac::Change::Fullscreen: {
        const int32_t on = ui->window.fullscreen() ? 1 : 0;
        ui_emit(ui, CATCHER_UI_EV_WINDOW_FULLSCREEN, &on, sizeof(on));
        break;
    }
    case UiWindowMac::Change::Focus: {
        const bool on = ui->window.focused();
        if (!on) {
            ui->input.release_all();
            ui->window.set_cursor_captured(false);
        }
        const int32_t v = on ? 1 : 0;
        ui_emit(ui, CATCHER_UI_EV_FOCUS, &v, sizeof(v));
        break;
    }
    case UiWindowMac::Change::CursorCapture: {
        const int32_t on = ui->window.cursor_captured() ? 1 : 0;
        ui_emit(ui, CATCHER_UI_EV_CURSOR_CAPTURE, &on, sizeof(on));
        break;
    }
    case UiWindowMac::Change::Closed:
        // 关窗请求也要抬键/松鼠标/放光标（与失焦、stop、destroy 同一处置）。
        ui->input.release_all();
        ui->window.set_cursor_captured(false);
        ui_emit(ui, CATCHER_UI_EV_WINDOW_CLOSED, nullptr, 0);
        break;
    case UiWindowMac::Change::QuitRequested:
        ui_emit(ui, CATCHER_UI_EV_QUIT_REQUESTED, nullptr, 0);
        break;
    }
}

// ── 输入策略 / 浮层 ─────────────────────────────────────────────────────────
static void apply_mouse_mode_main(catcher_ui* ui, bool absolute)
{
    ui->mouse_absolute.store(absolute);
    ui->input.set_relative(!absolute);
    if (absolute) ui->window.set_cursor_captured(false);
    const int32_t v = absolute ? 1 : 0;
    ui_emit(ui, CATCHER_UI_EV_MOUSE_MODE, &v, sizeof(v));
}

void ui_apply_mouse_mode(catcher_ui* ui, bool absolute)
{
    dispatch_main_result_guarded(ui, [absolute](catcher_ui* u) {
        apply_mouse_mode_main(u, absolute);
    });
}

void ui_stats_tick(catcher_ui* ui)
{
    if (!ui || ![NSThread isMainThread]) return;
    if (!ui->stats_overlay.load()) return;
    if (ui->running.load() == 0 || ui->client == nullptr) {
        ui->stats.reset();
        return;
    }
    int vx = 0, vy = 0, vw = 0, vh = 0;
    if (!ui->renderer.video_rect_client(&vx, &vy, &vw, &vh) || vw <= 0 || vh <= 0) {
        return;
    }
    double scale = ui->window.backing_scale();
    if (scale <= 0.0) scale = 1.0;
    int font_px = (int)std::lround((double)vh * scale / 60.0);
    font_px = std::max(10, std::min(font_px, 40));

    StatsOverlayMac::Image img;
    if (!ui->stats.update(ui->client, font_px, &img)) return;
    ui->renderer.submit_overlay(img.rgba.data(), img.width, img.height, img.pitch);
}

static void apply_stats_overlay_main(catcher_ui* ui, bool on)
{
    ui->stats_overlay.store(on);
    ui->renderer.set_overlay_enabled(on);
    if (on) {
        ui->stats.reset();
        ui->last_stats_tick = {};
        ui_stats_tick(ui);
    }
    else {
        ui->stats.reset();
        ui->renderer.clear_overlay();
    }
}

void ui_apply_stats_overlay(catcher_ui* ui, bool on)
{
    dispatch_main_result_guarded(ui, [on](catcher_ui* u) {
        apply_stats_overlay_main(u, on);
    });
}

void ui_flush_input(catcher_ui* ui)
{
    if (!ui) return;
    auto fn = [ui] {
        ui->input.release_all();
        ui->window.set_cursor_captured(false);
    };
    if ([NSThread isMainThread]) fn();
    else ui_run_on_main_sync(fn);
}

void catcher_ui_render_tick(catcher_ui* ui)
{
    if (!ui || ![NSThread isMainThread]) return;
    ui->renderer.render_tick();
    if (ui->stats_overlay.load()) {
        const auto now = std::chrono::steady_clock::now();
        if (ui->last_stats_tick.time_since_epoch().count() == 0 ||
            std::chrono::duration<double>(now - ui->last_stats_tick).count() >= 1.0) {
            ui->last_stats_tick = now;
            ui_stats_tick(ui);
        }
    }
}

// ── libcatcher 回调（解码/音频线程） ────────────────────────────────────────
static void ui_video_cb(catcher_client_t* c, const catcher_frame_t* f, void* user)
{
    auto* ui = static_cast<catcher_ui*>(user);
    if (!ui || !f) return;
    ui->renderer.render(f);
    ui->input.set_stream_size(f->width, f->height);
    if (ui->host_video_cb) ui->host_video_cb(c, f, ui->host_video_user);
    schedule_wake(ui);
}

static void ui_audio_cb(catcher_client_t* c, const catcher_pcm_t* p, void* user)
{
    auto* ui = static_cast<catcher_ui*>(user);
    if (!ui || !p) return;
    if (ui->audio_enabled) {
        ui->audio.push(p->samples, p->frames, p->channels, p->sample_rate);
    }
    if (ui->host_audio_cb) ui->host_audio_cb(c, p, ui->host_audio_user);
}

static void ui_catcher_event_cb(catcher_client_t*, const catcher_event_t* ev, void* user)
{
    auto* ui = static_cast<catcher_ui*>(user);
    if (!ui || !ev) return;
    switch (ev->kind) {
    case CATCHER_EV_STAGE_STARTING:
    case CATCHER_EV_STAGE_FAILED:
    case CATCHER_EV_DEGRADED:
        ui_emit_text(ui, ev->kind,
                     ev->data != nullptr ? static_cast<const char*>(ev->data) : "");
        break;
    case CATCHER_EV_DISCONNECTED: {
        const int32_t code = (ev->data != nullptr) ? *static_cast<const int*>(ev->data) : 0;
        ui_emit(ui, ev->kind, &code, sizeof(code));
        break;
    }
    case CATCHER_EV_CONNECTED:
    default:
        ui_emit(ui, ev->kind, nullptr, 0);
        break;
    }
}

// ── 拆除 ────────────────────────────────────────────────────────────────────
void ui_teardown(catcher_ui* ui)
{
    if (!ui) return;
    if (ui->client != nullptr) catcher_cancel_start(ui->client);
    if (ui->start_thread.joinable()) ui->start_thread.join();

    // 手柄 departure 必须在 catcher_stop 之前发，否则会话已停、包会被静默丢掉。
    ui->gamepad.stop();
    if (ui->client != nullptr && ui->running.load() != 0) {
        ui_flush_input(ui);
        catcher_stop(ui->client);
        ui->running.store(0);
    }
    if (ui->client != nullptr) {
        catcher_destroy(ui->client);
        ui->client = nullptr;
    }
    ui->input.attach(nullptr);   // 防止收尾时再往已销毁的 client 发包
    ui->audio.stop();
    ui->gamepad.shutdown();
    ui->renderer.shutdown();
    ui->input.release_all();
    ui->window.set_cursor_captured(false);
    ui->window.destroy();

    if (ui->app_delegate_installed_) {
        [NSApp setDelegate:(__bridge id)ui->old_app_delegate_];
        ui->old_app_delegate_ = nullptr;
        ui->app_delegate_installed_ = false;
    }
    if (ui->wake) {
        std::lock_guard<std::mutex> g(ui->wake->m);
        ui->wake->ui = nullptr;
    }
}

// ── 生命周期 ────────────────────────────────────────────────────────────────
extern "C" int catcher_ui_create(const catcher_ui_config_t* cfg, catcher_ui_t** out)
{
    if (cfg == nullptr || out == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (cfg->size < sizeof(catcher_ui_config_t)) return CATCHER_ERR_INVALID_ARG;
    *out = nullptr;
    if (![NSThread isMainThread]) return CATCHER_UI_ERR_MAIN_THREAD;
    if (cfg->client_config == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (cfg->client_config->size < sizeof(catcher_config_t)) return CATCHER_ERR_INVALID_ARG;

    try {
        @autoreleasepool {
            catcher_ui* ui = new (std::nothrow) catcher_ui();
            if (ui == nullptr) return CATCHER_UI_ERR_INTERNAL;

            ui->wake = std::make_shared<UiWakeState>();
            ui->wake->ui = ui;

            ui->window.on_change = [ui](UiWindowMac::Change c) { ui_window_change(ui, c); };
            ui->window.event_handler = [ui](void* ev) { return ui_input_handle_event(ui, ev); };

            if (!ui->window.create(cfg->title, cfg->window_width, cfg->window_height,
                                   cfg->window_x, cfg->window_y, ui)) {
                ui->wake->ui = nullptr;
                delete ui;
                return CATCHER_UI_ERR_WINDOW;
            }

            // App delegate（run 时安装）
            UiMacAppDelegate* ad = [[UiMacAppDelegate alloc] init];
            ad.ui = ui;
            ui->app_delegate_ = ui_retain_obj(ad);

            ui->renderer.set_layer(ui->window.metal_layer());
            if (!ui->renderer.init()) {
                UI_LOG_ERROR("Metal 管线初始化失败（pipeline_state=%d）—— 画面不可用，会话/音频仍继续",
                             ui->renderer.info().pipeline_state);
            }

            int crc = catcher_create(cfg->client_config, &ui->client);
            if (crc != CATCHER_OK) {
                UI_LOG_ERROR("catcher_create 失败：%s（%d）", catcher_strerror(crc), crc);
                ui_teardown(ui);
                if (ui->app_delegate_) { ui_release_obj(ui->app_delegate_); ui->app_delegate_ = nullptr; }
                delete ui;
                return crc;
            }

            catcher_set_video_cb(ui->client, ui_video_cb, ui);
            catcher_set_audio_cb(ui->client, ui_audio_cb, ui);
            catcher_set_event_cb(ui->client, ui_catcher_event_cb, ui);
            catcher_set_input(ui->client, CATCHER_INPUT_KEYBOARD | CATCHER_INPUT_MOUSE |
                                          CATCHER_INPUT_GAMEPAD | CATCHER_INPUT_TOUCH);

            ui->input.attach(ui->client);
            ui->mouse_absolute.store(cfg->mouse_absolute != 0);
            ui->input.set_relative(cfg->mouse_absolute == 0);
            ui->gamepad.attach(ui->client);
            ui->gamepad.init_watcher();

            ui->audio_enabled = (cfg->audio_disabled == 0);
            if (ui->audio_enabled) {
                ui->audio.on_error = [ui](const char* reason) {
                    ui_emit_text(ui, CATCHER_UI_EV_AUDIO_FAILED,
                                 reason != nullptr ? reason : "CoreAudio 播放设备打不开");
                };
                ui->audio.on_opened = [ui](uint32_t ch, uint32_t rate) {
                    char buf[96];
                    std::snprintf(buf, sizeof(buf), "CoreAudio 已打开：%u 声道 @ %u Hz", ch, rate);
                    ui_emit_text(ui, CATCHER_UI_EV_AUDIO_OPENED, buf);
                };
            }

            ui->window.show();
            // 应用还没激活/activationPolicy 未设为 Regular 时 toggleFullScreen 可能不生效；
            // 记下来在 run 激活后（或 pump 首次调用时）再切。
            ui->start_fullscreen_pending = (cfg->start_fullscreen != 0);

            const int32_t mm = cfg->mouse_absolute ? 1 : 0;
            ui_emit(ui, CATCHER_UI_EV_MOUSE_MODE, &mm, sizeof(mm));

            *out = ui;
            UI_LOG_INFO("窗口已就绪（NSWindow=%p），libcatcher 会话已创建",
                        ui->window.ns_window());
            return CATCHER_OK;
        }
    }
    catch (...) {
        return CATCHER_UI_ERR_INTERNAL;
    }
}

extern "C" int catcher_ui_destroy(catcher_ui_t* ui)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (ui_in_callback()) {
        UI_LOG_ERROR("catcher_ui_destroy 被从本库的回调里调用 —— 回调里请用 catcher_ui_request_quit()");
        return CATCHER_UI_ERR_WOULD_DEADLOCK;
    }
    if (![NSThread isMainThread]) return CATCHER_UI_ERR_MAIN_THREAD;
    ui_teardown(ui);
    if (ui->app_delegate_) {
        ui_release_obj(ui->app_delegate_);
        ui->app_delegate_ = nullptr;
    }
    delete ui;
    return CATCHER_OK;
}

extern "C" int catcher_ui_request_quit(catcher_ui_t* ui)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    ui->quit_requested.store(true);
    ui_emit(ui, CATCHER_UI_EV_QUIT_REQUESTED, nullptr, 0);
    if ([NSThread isMainThread]) {
        ui_stop_run_loop(ui);
    }
    else {
        dispatch_main_result_guarded(ui, [](catcher_ui* u) { ui_stop_run_loop(u); });
    }
    return CATCHER_OK;
}

void ui_stop_run_loop(catcher_ui* ui)
{
    if (!ui || ![NSThread isMainThread]) return;
    if (!ui->run_active) return;
    [NSApp stop:nil];
    NSEvent* ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:0
                                 windowNumber:0
                                      context:nil
                                      subtype:0
                                        data1:0
                                        data2:0];
    [NSApp postEvent:ev atStart:YES];
}

extern "C" int catcher_ui_run(catcher_ui_t* ui)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (![NSThread isMainThread]) return CATCHER_UI_ERR_MAIN_THREAD;
    if (ui->run_active) return CATCHER_ERR_ALREADY_STARTED;

    @autoreleasepool {
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp activateIgnoringOtherApps:YES];
        ui->window.make_key_and_order_front();
        if (ui->start_fullscreen_pending) {
            ui->start_fullscreen_pending = false;
            ui->window.set_fullscreen(true);
        }

        // 没有菜单栏时 Cmd+Q 到不了 applicationShouldTerminate:（会被当普通
        // 按键送给主机）。run 模式安装一个最小应用菜单，退出时恢复原菜单。
        NSMenu* old_main_menu = [NSApp mainMenu];
        const bool install_menu = (old_main_menu == nil || old_main_menu.numberOfItems == 0);
        if (install_menu) {
            NSMenu* menubar = [[NSMenu alloc] init];
            NSMenuItem* app_item = [[NSMenuItem alloc] init];
            [menubar addItem:app_item];
            NSString* name = [[NSProcessInfo processInfo] processName];
            NSMenu* app_menu = [[NSMenu alloc] initWithTitle:name];
            NSMenuItem* quit_item =
                [[NSMenuItem alloc] initWithTitle:[@"Quit " stringByAppendingString:name]
                                          action:@selector(terminate:)
                                   keyEquivalent:@"q"];
            [app_menu addItem:quit_item];
            [app_item setSubmenu:app_menu];
            [NSApp setMainMenu:menubar];
        }

        ui->old_app_delegate_ = (__bridge void*)[NSApp delegate];
        [NSApp setDelegate:(__bridge id)ui->app_delegate_];
        ui->app_delegate_installed_ = true;
        ui->run_active = true;
        if (!ui->quit_requested.load()) {
            [NSApp run];
        }
        ui->run_active = false;
        [NSApp setDelegate:(__bridge id)ui->old_app_delegate_];
        ui->old_app_delegate_ = nullptr;
        ui->app_delegate_installed_ = false;
        if (install_menu) {
            [NSApp setMainMenu:old_main_menu];
        }
    }
    ui_drain_events(ui);
    catcher_ui_render_tick(ui);
    return CATCHER_OK;
}

extern "C" int catcher_ui_pump(catcher_ui_t* ui, int32_t timeout_ms)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (timeout_ms < 0) return CATCHER_ERR_INVALID_ARG;
    if (![NSThread isMainThread]) return CATCHER_UI_ERR_MAIN_THREAD;

    @autoreleasepool {
        if (ui->start_fullscreen_pending) {
            ui->start_fullscreen_pending = false;
            ui->window.set_fullscreen(true);
        }
        ui_drain_events(ui);
        NSDate* until = (timeout_ms > 0)
                            ? [NSDate dateWithTimeIntervalSinceNow:(NSTimeInterval)timeout_ms / 1000.0]
                            : [NSDate distantPast];
        NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:until
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        if (ev != nil) {
            [NSApp sendEvent:ev];
            while ((ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:[NSDate distantPast]
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES]) != nil) {
                [NSApp sendEvent:ev];
            }
        }
        catcher_ui_render_tick(ui);
        ui_drain_events(ui);
    }
    return CATCHER_OK;
}

extern "C" int catcher_ui_start(catcher_ui_t* ui)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (ui->client == nullptr) return CATCHER_ERR_NOT_STARTED;
    int expected = 0;
    if (!ui->running.compare_exchange_strong(expected, 1)) {
        return CATCHER_ERR_ALREADY_STARTED;
    }
    if (ui->start_thread.joinable()) ui->start_thread.join();
    ui->gamepad.start();
    ui->start_thread = std::thread([ui] {
        const int rc = catcher_start(ui->client);
        if (rc == CATCHER_OK) {
            ui_emit(ui, CATCHER_UI_EV_STARTED, nullptr, 0);
        }
        else {
            ui->running.store(0);
            const int32_t code = rc;
            ui_emit(ui, CATCHER_UI_EV_START_FAILED, &code, sizeof(code));
        }
    });
    return CATCHER_OK;
}

extern "C" int catcher_ui_stop(catcher_ui_t* ui)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (ui->running.load() == 0) {
        ui->gamepad.stop();
        ui_flush_input(ui);
        return CATCHER_ERR_NOT_STARTED;
    }

    if (ui->client != nullptr) catcher_cancel_start(ui->client);
    if (ui->start_thread.joinable()) ui->start_thread.join();
    if (ui->running.load() == 0) {
        ui->gamepad.stop();
        ui_flush_input(ui);
        return CATCHER_ERR_NOT_STARTED;
    }

    ui_flush_input(ui);
    ui->gamepad.stop();
    const int rc = (ui->client != nullptr) ? catcher_stop(ui->client) : CATCHER_ERR_NOT_STARTED;
    ui->running.store(0);
    ui->audio.stop();
    ui_run_on_main_sync([ui] { ui->renderer.shutdown(); });
    return rc;
}

extern "C" int catcher_ui_is_running(const catcher_ui_t* ui)
{
    if (ui == nullptr) return 0;
    return ui->running.load() != 0 ? 1 : 0;
}

extern "C" int catcher_ui_set_event_cb(catcher_ui_t* ui, catcher_ui_event_cb cb, void* user)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    {
        std::lock_guard<std::mutex> g(ui->ev_mutex);
        ui->event_cb = cb;
        ui->event_user = user;
    }
    dispatch_main_async_guarded(ui, [](catcher_ui* u) { ui_drain_events(u); });
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_video_cb(catcher_ui_t* ui, catcher_video_cb cb, void* user)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (ui->running.load() != 0) return CATCHER_ERR_ALREADY_STARTED;
    ui->host_video_cb = cb;
    ui->host_video_user = user;
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_audio_cb(catcher_ui_t* ui, catcher_audio_cb cb, void* user)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (ui->running.load() != 0) return CATCHER_ERR_ALREADY_STARTED;
    ui->host_audio_cb = cb;
    ui->host_audio_user = user;
    return CATCHER_OK;
}

extern "C" catcher_client_t* catcher_ui_get_client(catcher_ui_t* ui)
{
    return (ui != nullptr) ? ui->client : nullptr;
}

// ── 窗口控制 ────────────────────────────────────────────────────────────────
extern "C" int catcher_ui_set_title(catcher_ui_t* ui, const char* utf8_title)
{
    if (ui == nullptr || utf8_title == nullptr) return CATCHER_ERR_INVALID_ARG;
    std::string title(utf8_title);
    dispatch_main_result_guarded(ui, [title](catcher_ui* u) {
        u->window.set_title(title.c_str());
    });
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_size(catcher_ui_t* ui, int32_t client_width, int32_t client_height)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (client_width <= 0 || client_height <= 0) return CATCHER_ERR_INVALID_ARG;
    const int w = client_width, h = client_height;
    dispatch_main_result_guarded(ui, [w, h](catcher_ui* u) {
        u->window.set_content_size(w, h);
    });
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_position(catcher_ui_t* ui, int32_t x, int32_t y)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    const int px = x, py = y;
    dispatch_main_result_guarded(ui, [px, py](catcher_ui* u) {
        u->window.set_position(px, py);
    });
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_fullscreen(catcher_ui_t* ui, int32_t on)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    const bool fs = (on != 0);
    dispatch_main_result_guarded(ui, [fs](catcher_ui* u) {
        u->window.set_fullscreen(fs);
    });
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_fullscreen(const catcher_ui_t* ui, int32_t* out_on)
{
    if (ui == nullptr || out_on == nullptr) return CATCHER_ERR_INVALID_ARG;
    *out_on = ui->window.fullscreen() ? 1 : 0;
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_client_size(const catcher_ui_t* ui, int32_t* out_w, int32_t* out_h)
{
    if (ui == nullptr || out_w == nullptr || out_h == nullptr) return CATCHER_ERR_INVALID_ARG;
    int w = 0, h = 0;
    if (!ui->window.client_size(&w, &h)) return CATCHER_ERR_NOT_STARTED;
    *out_w = w;
    *out_h = h;
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_hwnd(const catcher_ui_t* ui, void** out_hwnd)
{
    if (ui == nullptr || out_hwnd == nullptr) return CATCHER_ERR_INVALID_ARG;
    *out_hwnd = ui->window.ns_window();
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_ns_view(const catcher_ui_t* ui, void** out_view)
{
    if (ui == nullptr || out_view == nullptr) return CATCHER_ERR_INVALID_ARG;
    *out_view = ui->window.ns_view();
    return CATCHER_OK;
}

// ── 输入策略 / 浮层 / 取证 ──────────────────────────────────────────────────
extern "C" int catcher_ui_set_cursor_captured(catcher_ui_t* ui, int32_t on)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    const bool cap = (on != 0);
    dispatch_main_result_guarded(ui, [cap](catcher_ui* u) {
        u->window.set_cursor_captured(cap);
    });
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_cursor_captured(const catcher_ui_t* ui, int32_t* out_on)
{
    if (ui == nullptr || out_on == nullptr) return CATCHER_ERR_INVALID_ARG;
    *out_on = ui->window.cursor_captured() ? 1 : 0;
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_mouse_mode(catcher_ui_t* ui, int32_t absolute)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    ui->mouse_absolute.store(absolute != 0);
    ui_apply_mouse_mode(ui, absolute != 0);
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_mouse_mode(const catcher_ui_t* ui, int32_t* out_absolute)
{
    if (ui == nullptr || out_absolute == nullptr) return CATCHER_ERR_INVALID_ARG;
    *out_absolute = ui->mouse_absolute.load() ? 1 : 0;
    return CATCHER_OK;
}

extern "C" int catcher_ui_set_stats_overlay(catcher_ui_t* ui, int32_t on)
{
    if (ui == nullptr) return CATCHER_ERR_INVALID_ARG;
    ui->stats_overlay.store(on != 0);
    ui_apply_stats_overlay(ui, on != 0);
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_stats_overlay(const catcher_ui_t* ui, int32_t* out_on)
{
    if (ui == nullptr || out_on == nullptr) return CATCHER_ERR_INVALID_ARG;
    *out_on = ui->stats_overlay.load() ? 1 : 0;
    return CATCHER_OK;
}

extern "C" int catcher_ui_get_render_info(const catcher_ui_t* ui,
                                          catcher_ui_render_info_t* out)
{
    if (ui == nullptr || out == nullptr) return CATCHER_ERR_INVALID_ARG;
    if (out->size < sizeof(catcher_ui_render_info_t)) return CATCHER_ERR_INVALID_ARG;
    const UiRenderMetal::Info info = ui->renderer.info();
    out->pipeline_state = info.pipeline_state;
    out->frames_rendered = info.frames_rendered;
    out->frames_dropped_before_ready = info.frames_dropped_before_ready;
    out->have_last_frame = info.have_last_frame ? 1 : 0;
    out->last_frame_width = info.last_frame_width;
    out->last_frame_height = info.last_frame_height;
    out->last_frame_gpu = info.last_frame_gpu ? 1 : 0;
    return CATCHER_OK;
}
