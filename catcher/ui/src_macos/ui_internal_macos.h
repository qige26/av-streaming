// ui_internal_macos.h — catcher_ui.dylib（macOS）内部共享定义。**不对外**。
#pragma once

#include "catcher_ui.h"
#include "catcher_ui_macos.h"

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/CAMetalLayer.h>
#import <Metal/Metal.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AudioUnit/AudioUnit.h>
#import <AudioUnit/AudioOutputUnit.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct catcher_ui;

// ── 日志 ────────────────────────────────────────────────────────────────────
void ui_log_impl_macos(const char* level, const char* fmt, ...);
#define UI_LOG_INFO(...)  ui_log_impl_macos("INFO", __VA_ARGS__)
#define UI_LOG_WARN(...)  ui_log_impl_macos("WARN", __VA_ARGS__)
#define UI_LOG_ERROR(...) ui_log_impl_macos("ERROR", __VA_ARGS__)

// ── ARC 下把 ObjC 对象借给 C++ 字段（void*） ────────────────────────────────
// 所有字段存 void*；需要长期持有时 ui_retain_obj，释放时 ui_release_obj。
// 注意：header 只被 .mm 包含（ARC 编译）。
static inline void* ui_retain_obj(id obj)
{
    return obj ? (__bridge_retained void*)obj : nullptr;
}
static inline void ui_release_obj(void* p)
{
    if (p) {
        id obj = (__bridge_transfer id)p;
        (void)obj;
    }
}

// ── 回调作用域与主线程 ──────────────────────────────────────────────────────
bool ui_in_callback();
void ui_set_in_callback(bool in);
struct UiCallbackScope {
    UiCallbackScope()  { ui_set_in_callback(true); }
    ~UiCallbackScope() { ui_set_in_callback(false); }
    UiCallbackScope(const UiCallbackScope&) = delete;
    UiCallbackScope& operator=(const UiCallbackScope&) = delete;
};

bool ui_on_main_thread();
void ui_run_on_main_sync(const std::function<void()>& fn);

// ── 事件队列 ────────────────────────────────────────────────────────────────
constexpr size_t kMaxQueuedEvents = 64;

struct UiEvent {
    int32_t              kind = 0;
    std::vector<uint8_t> payload;
    std::string          text;
    bool                 is_text = false;
};

struct UiWakeState {
    std::mutex    m;
    catcher_ui*   ui = nullptr;
};

void ui_emit(catcher_ui* ui, int32_t kind, const void* payload, size_t payload_size);
void ui_emit_text(catcher_ui* ui, int32_t kind, const char* text);
void ui_drain_events(catcher_ui* ui);

// ── 窗口 ────────────────────────────────────────────────────────────────────
class UiWindowMac {
public:
    enum class Change { Created, Resized, Moved, Fullscreen, Focus, CursorCapture, Closed, QuitRequested };

    UiWindowMac() = default;
    ~UiWindowMac();
    UiWindowMac(const UiWindowMac&) = delete;
    UiWindowMac& operator=(const UiWindowMac&) = delete;

    bool create(const char* title_utf8, int w, int h, int x, int y, catcher_ui* ui_for_tick);
    void destroy();
    void show();
    void make_key_and_order_front();
    void set_title(const char* utf8);
    void set_content_size(int w, int h);
    void set_position(int x, int y);
    void set_fullscreen(bool on);
    void set_cursor_captured(bool on);
    void release_capture_only();

    bool fullscreen() const { return fullscreen_.load(); }
    bool cursor_captured() const { return cursor_captured_.load(); }
    bool focused() const { return focused_.load(); }
    bool client_size(int* w, int* h) const;
    bool client_origin(int* x, int* y) const;
    double backing_scale() const { return backing_scale_; }
    void* ns_window() const { return ns_window_; }
    void* ns_view() const { return view_; }
    void* metal_layer() const { return metal_layer_; }

    // NSWindowDelegate 通知（主线程）
    void notify_created();
    void notify_resized();
    void notify_moved();
    void notify_fullscreen(bool on);
    void notify_focus(bool on);
    void notify_closed();
    void notify_quit_requested();

    std::function<void(Change)> on_change;
    std::function<bool(void* nsevent)> event_handler;

    // 供 .mm 内部委托/监控使用
    void handle_ns_event_from_monitor(NSEvent* ev, bool* consumed);
    void* delegate_ptr() const { return delegate_; }

private:
    void update_geometry_cache();
    void install_monitor();
    void remove_monitor();

    void* ns_window_ = nullptr;   // NSWindow*（retained）
    void* view_ = nullptr;        // NSView*（retained）
    void* delegate_ = nullptr;    // UiMacWindowDelegate*（retained）
    void* metal_layer_ = nullptr; // CAMetalLayer*（非拥有，view 持有）
    void* monitor_ = nullptr;     // local monitor token（retained）
    void* tick_target_ = nullptr; // UiMacTickTarget*（retained）
    void* display_link_ = nullptr;// CADisplayLink*（retained）
    catcher_ui* tick_ui_ = nullptr;

    std::atomic<bool> fullscreen_{false};
    std::atomic<bool> cursor_captured_{false};
    std::atomic<bool> focused_{false};
    std::atomic<int32_t> client_w_{1280};
    std::atomic<int32_t> client_h_{720};
    std::atomic<int32_t> origin_x_{0};
    std::atomic<int32_t> origin_y_{0};
    std::atomic<double> backing_scale_{1.0};
    bool created_ = false;
};

// ── Metal 呈现 ──────────────────────────────────────────────────────────────
class UiRenderMetal {
public:
    UiRenderMetal() = default;
    ~UiRenderMetal();
    UiRenderMetal(const UiRenderMetal&) = delete;
    UiRenderMetal& operator=(const UiRenderMetal&) = delete;

    void set_layer(void* metal_layer);
    bool init();                         // 主线程；失败置 state=3
    void render(const catcher_frame_t* frame); // 解码线程：只保留最新帧
    void render_tick();                  // 主线程：消费最新帧并绘制
    void shutdown();

    struct Info {
        int      pipeline_state = 0;
        uint64_t frames_rendered = 0;
        uint64_t frames_dropped_before_ready = 0;
        bool     have_last_frame = false;
        int      last_frame_width = 0;
        int      last_frame_height = 0;
        bool     last_frame_gpu = false;
    };
    Info info() const;
    bool video_rect_client(int* x, int* y, int* w, int* h) const;

    void set_overlay_enabled(bool on);
    bool overlay_enabled() const { return overlay_enabled_.load(); }
    void submit_overlay(const void* rgba, int width, int height, int pitch);
    void clear_overlay();

private:
    enum { kStateNotStarted = 0, kStateBuilding = 1, kStateReady = 2, kStateFailed = 3 };

    struct Frame {
        bool valid = false;
        int  width = 0;
        int  height = 0;
        bool gpu = false;
        void* pb = nullptr;              // CVPixelBufferRef（CFRetain 过）
        std::vector<uint8_t> y;          // 连续 Y 平面（width*height）
        std::vector<uint8_t> uv;         // 连续 UV 平面（width*height/2）
    };

    void release_frame(Frame& f);
    void release_metal_locked();
    bool ensure_cpu_textures(int w, int h);
    void upload_overlay_if_pending();

    void* layer_ = nullptr;              // CAMetalLayer*（非拥有）
    void* device_ = nullptr;             // id<MTLDevice>（retained）
    void* queue_ = nullptr;              // id<MTLCommandQueue>（retained）
    void* sampler_ = nullptr;            // id<MTLSamplerState>（retained）
    void* pipeline_video_ = nullptr;     // id<MTLRenderPipelineState>（retained）
    void* pipeline_overlay_ = nullptr;   // id<MTLRenderPipelineState>（retained）
    void* cm_cache_ = nullptr;           // CVMetalTextureCacheRef（CF 拥有）

    void* cpu_tex_y_ = nullptr;          // id<MTLTexture>（retained）
    void* cpu_tex_uv_ = nullptr;
    int   cpu_w_ = 0;
    int   cpu_h_ = 0;

    void* overlay_tex_ = nullptr;        // id<MTLTexture>（retained）
    int   overlay_w_ = 0;
    int   overlay_h_ = 0;

    std::mutex frame_mu_;
    Frame latest_;
    bool  have_latest_ = false;

    std::atomic<bool> overlay_enabled_{false};
    std::mutex overlay_mu_;
    std::vector<uint8_t> overlay_pending_;
    int  overlay_pending_w_ = 0;
    int  overlay_pending_h_ = 0;
    int  overlay_pending_pitch_ = 0;
    bool overlay_pending_dirty_ = false;

    std::atomic<int>      pipeline_state_{kStateNotStarted};
    std::atomic<uint64_t> frames_rendered_{0};
    std::atomic<uint64_t> dropped_before_ready_{0};
    std::atomic<bool>     have_last_frame_{false};
    std::atomic<int>      last_frame_width_{0};
    std::atomic<int>      last_frame_height_{0};
    std::atomic<bool>     last_frame_gpu_{false};
    std::atomic<uint64_t> frames_dropped_while_ready_{0};
    // 0 = 未设置，1 = sRGB（Rec.601），2 = ITU-R 709
    int layer_colorspace_kind_ = 0;
    void* layer_colorspace_ = nullptr; // CGColorSpaceRef（我们自己持有一份引用）

    mutable std::mutex state_mu_;
    bool has_video_rect_ = false;
    int  vr_x_ = 0, vr_y_ = 0, vr_w_ = 0, vr_h_ = 0;
};

// ── CoreAudio 播放 ──────────────────────────────────────────────────────────
class UiAudioCoreAudio {
public:
    UiAudioCoreAudio() = default;
    ~UiAudioCoreAudio();
    UiAudioCoreAudio(const UiAudioCoreAudio&) = delete;
    UiAudioCoreAudio& operator=(const UiAudioCoreAudio&) = delete;

    void push(const float* interleaved, uint32_t frames, uint32_t channels, uint32_t sample_rate);
    void stop();
    bool device_ok() const { return ok_.load(); }
    std::function<void(const char* reason)> on_error;
    std::function<void(uint32_t channels, uint32_t sample_rate)> on_opened;
    uint64_t dropped_frames() const { return dropped_frames_.load(); }
    uint32_t negotiated_rate() const { return rate_; }
    uint32_t negotiated_channels() const { return channels_; }

private:
    void open_and_start(uint32_t channels, uint32_t sample_rate);
    static OSStatus render_callback(void* refCon, AudioUnitRenderActionFlags* flags,
                                    const AudioTimeStamp* ts, UInt32 bus, UInt32 frames,
                                    AudioBufferList* ioData);

    std::mutex mutex_;
    std::vector<float> ring_;
    size_t read_pos_ = 0;
    size_t write_pos_ = 0;
    size_t count_ = 0;

    std::atomic<bool> ok_{false};
    std::atomic<bool> failed_{false};
    std::atomic<uint32_t> opened_device_id_{0};
    std::atomic<bool> device_changed_notified_{false};
    std::atomic<uint32_t> push_count_{0};
    bool started_ = false;
    uint32_t channels_ = 0;
    uint32_t rate_ = 0;
    std::thread open_thread_;
    void* unit_ = nullptr; // AudioComponentInstance
    std::atomic<uint64_t> dropped_frames_{0};
};

// ── 键鼠输入 ────────────────────────────────────────────────────────────────
class UiInputMac {
public:
    void attach(catcher_client_t* client) { client_ = client; }
    void set_stream_size(int w, int h) { stream_w_.store(w); stream_h_.store(h); }
    void set_relative(bool relative) { relative_ = relative; }
    bool relative() const { return relative_; }
    void release_all();
    bool handle_event(catcher_ui* ui, void* nsevent);
    unsigned long long key_events() const { return key_events_; }

private:
    void send_key(uint16_t vk, uint8_t action, uint8_t mods);
    uint8_t current_modifiers(NSEventModifierFlags flags) const;
    bool handle_hotkey(catcher_ui* ui, uint16_t kvk, NSEventModifierFlags flags);

    catcher_client_t* client_ = nullptr;
    bool relative_ = true;
    std::atomic<int32_t> stream_w_{0};
    std::atomic<int32_t> stream_h_{0};
    bool down_[256] = {};
    bool mouse_down_[6] = {};
    unsigned long long key_events_ = 0;
    double rel_acc_x_ = 0.0;
    double rel_acc_y_ = 0.0;
};

// ── 手柄（GameController） ──────────────────────────────────────────────────
class UiInputGamepadMac {
public:
    static constexpr int kSlots = 16;
    UiInputGamepadMac() = default;
    ~UiInputGamepadMac();
    UiInputGamepadMac(const UiInputGamepadMac&) = delete;
    UiInputGamepadMac& operator=(const UiInputGamepadMac&) = delete;

    void attach(catcher_client_t* client) { client_ = client; }
    void init_watcher();   // 主线程（create 时）
    void shutdown();       // 主线程（destroy 时）
    bool start();
    void stop();
    uint64_t packets_sent() const { return packets_sent_.load(); }
    uint64_t arrivals() const { return arrivals_.load(); }

    // 由 ObjC valueChangedHandler / 通知回调调用（主线程）
    void on_controller_connected(void* controller);
    void on_controller_disconnected(void* controller);
    void on_extended_value_changed(int slot);

private:
    struct SlotSnapshot {
        bool present = false;
        void* controller = nullptr;
        uint32_t type = CATCHER_GAMEPAD_TYPE_UNKNOWN;
        uint32_t supported_buttons = 0;
        uint32_t capabilities = 0;
        uint32_t buttons = 0;
        uint8_t  lt = 0, rt = 0;
        int16_t  lx = 0, ly = 0, rx = 0, ry = 0;
    };
    struct SlotSent {
        bool present = false;
        uint32_t buttons = 0;
        uint8_t  lt = 0, rt = 0;
        int16_t  lx = 0, ly = 0, rx = 0, ry = 0;
    };

    void poll_loop();
    void poll_once();
    uint8_t trigger_value(float v) const;

    catcher_client_t* client_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> want_stop_{false};

    std::mutex mu_;
    SlotSnapshot snap_[kSlots];
    SlotSent sent_[kSlots];

    void* observer_connect_ = nullptr;
    void* observer_disconnect_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_;
 
    std::atomic<uint64_t> packets_sent_{0};
    std::atomic<uint64_t> arrivals_{0};
};

// ── 统计浮层 ────────────────────────────────────────────────────────────────
class StatsOverlayMac {
public:
    struct Image {
        std::vector<uint8_t> rgba; // premultiplied RGBA8
        int width = 0;
        int height = 0;
        int pitch = 0;
    };
    void reset();
    bool update(catcher_client_t* client, int font_px, Image* out);

private:
    struct Snapshot {
        bool valid = false;
        uint64_t received_frames = 0;
        uint64_t decoded_frames = 0;
        uint64_t delivered_frames = 0;
        uint64_t dropped_frames = 0;
        uint64_t video_bytes = 0;
        double   decode_seconds = 0.0;
        std::chrono::steady_clock::time_point at {};
    };
    Snapshot last_;
};

// ── 句柄 ────────────────────────────────────────────────────────────────────
struct catcher_ui {
    catcher_client_t* client = nullptr;
    std::thread start_thread;
    std::atomic<int> running{0};

    bool audio_enabled = true;
    std::atomic<bool> mouse_absolute{false};
    std::atomic<bool> stats_overlay{false};
    std::atomic<bool> quit_requested{false};
    bool run_active = false;                 // 主线程
    bool start_fullscreen_pending = false;   // 主线程：create 后等 run/pump 激活应用再切
    std::chrono::steady_clock::time_point last_stats_tick {};
    void* app_delegate_ = nullptr;           // UiMacAppDelegate*（retained）
    void* old_app_delegate_ = nullptr;       // run 前的 NSApp.delegate（unretained）
    bool  app_delegate_installed_ = false;

    catcher_video_cb host_video_cb = nullptr;
    void*            host_video_user = nullptr;
    catcher_audio_cb host_audio_cb = nullptr;
    void*            host_audio_user = nullptr;

    std::shared_ptr<UiWakeState> wake;

    std::mutex          ev_mutex;
    std::deque<UiEvent> ev_queue;
    catcher_ui_event_cb event_cb = nullptr;
    void*               event_user = nullptr;
    uint64_t            events_dropped = 0;

    UiWindowMac        window;
    UiRenderMetal      renderer;
    UiAudioCoreAudio   audio;
    UiInputMac         input;
    UiInputGamepadMac  gamepad;
    StatsOverlayMac    stats;
};

// 实现于 catcher_ui_api_macos.mm
void catcher_ui_render_tick(catcher_ui* ui);
void ui_window_change(catcher_ui* ui, UiWindowMac::Change c);
void ui_apply_mouse_mode(catcher_ui* ui, bool absolute);
void ui_apply_stats_overlay(catcher_ui* ui, bool on);
void ui_stats_tick(catcher_ui* ui);
void ui_flush_input(catcher_ui* ui);
void ui_teardown(catcher_ui* ui);
void ui_stop_run_loop(catcher_ui* ui);

bool ui_input_handle_event(catcher_ui* ui, void* nsevent);
