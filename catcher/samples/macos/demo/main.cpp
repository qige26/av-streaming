// catcher/samples/macos/demo/main.cpp — macOS demo（开窗走 catcher_ui，--headless 走 catcher）
#include "catcher.h"
#include "catcher_ui.h"
#include "catcher_ui_macos.h"
#include "demo_config.h"

#include <CoreVideo/CoreVideo.h>

#include <pthread.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<uint64_t> g_videoFrames{0};
std::atomic<uint64_t> g_audioCallbacks{0};
std::atomic<bool> g_connected{false};
std::atomic<bool> g_disconnected{false};
std::atomic<int> g_disconnectCode{0};
std::atomic<bool> g_quitting{false};
std::atomic<bool> g_reconnect_in_flight{false};
std::atomic<int> g_reconnect_attempts{0};
std::mutex g_reconnect_mu;
std::condition_variable g_reconnect_cv;
std::thread g_reconnect_thread;
DemoConfig* g_cfg = nullptr;
int g_dumped = 0;

void usage(const char* argv0)
{
    printf("用法：%s [选项]\n", argv0);
    printf("  --config <路径>             配置文件（默认 <exe>/config/catcher.conf 或 .app Resources）\n");
    printf("  --coordinator <url>         协调器地址（默认 ws://127.0.0.1:8443）\n");
    printf("  --host <id>                 目标主机 machine_id（不写=协调器分配）\n");
    printf("  --list                      只列机器并退出\n");
    printf("  --release                   退出前归还机器\n");
    printf("  --client-id <id>            显式 client_id（默认硬件指纹/持久化回退）\n");
    printf("  --stun <host:port>          STUN 服务器\n");
    printf("  --connection-timeout <ms>   建连等待上限（0=库默认 350000）\n");
    printf("  --width/--height/--fps/--bitrate <n>  请求的串流参数\n");
    printf("  --audio-channels <n>        0/2=立体声，6=5.1\n");
    printf("  --log-level <n>             0=info，3=warning，4=error\n");
    printf("  --log-file <路径>           日志同时写文件\n");
    printf("  --headless                  无窗口模式（自动化验收）\n");
    printf("  --duration <秒>             跑够就退出（0=一直跑）\n");
    printf("  --rounds <n>                create→start→stop→destroy 重复 n 轮\n");
    printf("  --reuse <n>                 同一个 client 上 start→stop 重复 n 次\n");
    printf("  --round-gap <秒>            轮与轮之间等待\n");
    printf("  --reuse-gap <秒>            reuse 之间等待\n");
    printf("  --auto-reconnect            断线自动重连\n");
    printf("  --dump-every <N>            headless：每 N 帧落一张 PPM\n");
    printf("  --dump-prefix <前缀>        PPM 文件名前缀\n");
    printf("  --fullscreen                开窗即全屏\n");
    printf("  --stats-overlay             开窗显示串流质量浮层\n");
    printf("  --absolute-mouse            鼠标绝对模式（默认相对）\n");
    printf("  --input-test                连上后跑一遍输入回传测试\n");
    printf("  -h, --help                  打印本帮助\n");
}

bool next_value(int argc, char** argv, int* i, const char* opt, std::string* out)
{
    if (*i + 1 >= argc) {
        fprintf(stderr, "🔴 %s 缺少值\n", opt);
        return false;
    }
    *out = argv[++*i];
    return true;
}

void write_ppm(const uint8_t* y, int y_stride, const uint8_t* uv, int uv_stride,
               int width, int height, const std::string& path)
{
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { fprintf(stderr, "🔴 打开 %s 失败\n", path.c_str()); return; }
    fprintf(f, "P6\n%d %d\n255\n", width, height);
    std::vector<uint8_t> rgb((size_t)width * 3);
    for (int j = 0; j < height; ++j) {
        const uint8_t* yr = y + (size_t)j * y_stride;
        const uint8_t* uvr = uv + (size_t)(j / 2) * uv_stride;
        for (int i = 0; i < width; ++i) {
            int Y = yr[i];
            int U = uvr[(i / 2) * 2 + 0] - 128;
            int V = uvr[(i / 2) * 2 + 1] - 128;
            int C = Y - 16;
            if (C < 0) C = 0;
            int r = (298 * C + 409 * V + 128) >> 8;
            int g = (298 * C - 100 * U - 208 * V + 128) >> 8;
            int b = (298 * C + 516 * U + 128) >> 8;
            rgb[i * 3 + 0] = (uint8_t)(r < 0 ? 0 : (r > 255 ? 255 : r));
            rgb[i * 3 + 1] = (uint8_t)(g < 0 ? 0 : (g > 255 ? 255 : g));
            rgb[i * 3 + 2] = (uint8_t)(b < 0 ? 0 : (b > 255 ? 255 : b));
        }
        fwrite(rgb.data(), 1, rgb.size(), f);
    }
    fclose(f);
    printf("[demo] 已写出 %s（%dx%d）\n", path.c_str(), width, height);
}

void maybe_dump_frame(const catcher_frame_t* f)
{
    if (g_cfg == nullptr || g_cfg->dump_every <= 0) return;
    const uint64_t n = g_videoFrames.load();
    if (n == 0 || (n % (uint64_t)g_cfg->dump_every) != 0) return;
    if (g_dumped >= 3) return;
    const int idx = g_dumped++;
    const std::string path = g_cfg->dump_prefix + "_" + std::to_string(idx) + ".ppm";

    if (f->format == CATCHER_FMT_NV12_CPU) {
        const uint8_t* y = (const uint8_t*)f->planes[0];
        const uint8_t* uv = (const uint8_t*)f->planes[1];
        if (y && uv) write_ppm(y, (int)f->strides[0], uv, (int)f->strides[1], f->width, f->height, path);
    }
    else if (f->format == CATCHER_FMT_CVPIXELBUFFER && f->gpu_handle) {
        CVPixelBufferRef pb = (CVPixelBufferRef)f->gpu_handle;
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
            if (CVPixelBufferGetPlaneCount(pb) >= 2) {
                const uint8_t* y = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
                const uint8_t* uv = (const uint8_t*)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
                const int ys = (int)CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
                const int uvs = (int)CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
                if (y && uv) write_ppm(y, ys, uv, uvs, f->width, f->height, path);
            }
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
    }
}

void headless_video_cb(catcher_client_t*, const catcher_frame_t* f, void*)
{
    g_videoFrames.fetch_add(1);
    maybe_dump_frame(f);
}

void headless_audio_cb(catcher_client_t*, const catcher_pcm_t*, void*)
{
    g_audioCallbacks.fetch_add(1);
}

void headless_event_cb(catcher_client_t*, const catcher_event_t* ev, void*)
{
    if (!ev) return;
    switch (ev->kind) {
    case CATCHER_EV_STAGE_STARTING:
        printf("[demo] 阶段：%s\n", ev->data ? (const char*)ev->data : "starting");
        break;
    case CATCHER_EV_STAGE_FAILED:
        printf("[demo] 🔴 阶段失败：%s\n", ev->data ? (const char*)ev->data : "failed");
        break;
    case CATCHER_EV_CONNECTED:
        g_connected.store(true);
        printf("[demo] 已连接\n");
        break;
    case CATCHER_EV_DISCONNECTED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        g_disconnected.store(true);
        g_disconnectCode.store(code);
        printf("[demo] 已断开（errorCode=%d）\n", code);
        break;
    }
    case CATCHER_EV_DEGRADED:
        printf("[demo] ⚠️ 降级：%s\n", ev->data ? (const char*)ev->data : "");
        break;
    default:
        break;
    }
}

void run_input_test(catcher_client_t* c)
{
    if (!c) return;
    printf("[demo] 输入回传自测（会作用到对端桌面）…\n");
    catcher_send_key(c, 0x41, CATCHER_ACTION_PRESS, 0);
    usleep(30000);
    catcher_send_key(c, 0x41, CATCHER_ACTION_RELEASE, 0);
    catcher_send_mouse_move(c, 10, 0);
    catcher_send_mouse_button(c, CATCHER_BUTTON_LEFT, CATCHER_ACTION_PRESS);
    catcher_send_mouse_button(c, CATCHER_BUTTON_LEFT, CATCHER_ACTION_RELEASE);
    catcher_send_scroll(c, 120, 0);
    catcher_send_gamepad_arrival(c, 0, CATCHER_GAMEPAD_TYPE_UNKNOWN,
                                 CATCHER_GAMEPAD_A | CATCHER_GAMEPAD_B,
                                 CATCHER_GAMEPAD_CAP_ANALOG_TRIGGERS);
    catcher_send_gamepad(c, 0, CATCHER_GAMEPAD_A, 0, 0, 0, 0, 0, 0);
    catcher_send_gamepad_departure(c, 0);
}

void fill_config(const DemoConfig& cfg, catcher_config_t* cc, catcher_ui_config_t* uic,
                 catcher_ui_config_t** out_ui)
{
    memset(cc, 0, sizeof(*cc));
    cc->size = sizeof(*cc);
    cc->coordinator_url = cfg.coordinator_url.c_str();
    cc->host_id = cfg.host_id.empty() ? nullptr : cfg.host_id.c_str();
    cc->client_id = cfg.client_id.empty() ? nullptr : cfg.client_id.c_str();
    cc->stun_server = cfg.stun_server.empty() ? nullptr : cfg.stun_server.c_str();
    cc->width = cfg.width;
    cc->height = cfg.height;
    cc->fps = cfg.fps;
    cc->bitrate_kbps = cfg.bitrate_kbps;
    cc->audio_channels = cfg.audio_channels;
    cc->log_level = cfg.log_level;
    cc->log_file = cfg.log_file.empty() ? nullptr : cfg.log_file.c_str();
    cc->connection_timeout_ms = cfg.connection_timeout_ms;

    if (uic) {
        memset(uic, 0, sizeof(*uic));
        uic->size = sizeof(*uic);
        uic->title = "catcher-demo";
        uic->window_width = 1280;
        uic->window_height = 720;
        uic->window_x = INT32_MIN;
        uic->window_y = INT32_MIN;
        uic->start_fullscreen = cfg.fullscreen ? 1 : 0;
        uic->mouse_absolute = cfg.relative_mouse ? 0 : 1;
        uic->client_config = cc;
    }
    if (out_ui) *out_ui = uic;
}

int run_list(const DemoConfig& cfg)
{
    catcher_config_t cc;
    fill_config(cfg, &cc, nullptr, nullptr);
    catcher_client_t* c = nullptr;
    int rc = catcher_create(&cc, &c);
    if (rc != CATCHER_OK) {
        fprintf(stderr, "🔴 catcher_create 失败：%s（%d）\n", catcher_strerror(rc), rc);
        return 1;
    }
    catcher_machine_entry_t entries[64];
    uint32_t count = 0;
    rc = catcher_list_machines(c, entries, 64, &count, 10000);
    if (rc != CATCHER_OK) {
        fprintf(stderr, "🔴 catcher_list_machines 失败：%s（%d）\n", catcher_strerror(rc), rc);
        catcher_destroy(c);
        return 1;
    }
    printf("[demo] 机器列表（%u 台）：\n", count);
    for (uint32_t i = 0; i < count; ++i) {
        printf("  %s  %s  occupied=%d booting=%d eta=%d\n",
               entries[i].machine_id, entries[i].display_name,
               entries[i].occupied, entries[i].booting, entries[i].eta_seconds);
    }
    if (cfg.release_on_exit) catcher_release_machine(c);
    catcher_destroy(c);
    return 0;
}

int run_headless(const DemoConfig& cfg)
{
    const int rounds = cfg.rounds > 0 ? cfg.rounds : 1;
    const int reuse = cfg.reuse_sessions > 0 ? cfg.reuse_sessions : 1;

    for (int round = 0; round < rounds; ++round) {
        catcher_config_t cc;
        fill_config(cfg, &cc, nullptr, nullptr);
        catcher_client_t* c = nullptr;
        int rc = catcher_create(&cc, &c);
        if (rc != CATCHER_OK) {
            fprintf(stderr, "🔴 catcher_create 失败：%s（%d）\n", catcher_strerror(rc), rc);
            return 1;
        }
        catcher_set_event_cb(c, headless_event_cb, nullptr);
        catcher_set_video_cb(c, headless_video_cb, nullptr);
        catcher_set_audio_cb(c, headless_audio_cb, nullptr);
        catcher_set_input(c, CATCHER_INPUT_KEYBOARD | CATCHER_INPUT_MOUSE |
                             CATCHER_INPUT_GAMEPAD | CATCHER_INPUT_TOUCH);

        int round_rc = 0;
        for (int r = 0; r < reuse; ++r) {
            int attempt = 0;
            bool finished = false;
            while (!finished) {
                g_connected.store(false);
                g_disconnected.store(false);
                g_disconnectCode.store(0);
                printf("[demo] 第 %d/%d 轮开始连接 %s%s%s\n", round + 1, rounds,
                       cfg.coordinator_url.c_str(), cfg.host_id.empty() ? "" : " (host)",
                       attempt > 0 ? " [reconnect]" : "");
                rc = catcher_start(c);
                if (rc != CATCHER_OK) {
                    fprintf(stderr, "🔴 catcher_start 失败：%s（%d）\n", catcher_strerror(rc), rc);
                    if (cfg.auto_reconnect && attempt < 5) {
                        ++attempt;
                        int backoff = attempt * 2 > 10 ? 10 : attempt * 2;
                        printf("[demo] %d 秒后重试…\n", backoff);
                        sleep((unsigned)backoff);
                        continue;
                    }
                    round_rc = rc;
                    break;
                }
                if (cfg.input_test) run_input_test(c);

                int duration = cfg.duration_sec > 0 ? cfg.duration_sec : 15;
                if (cfg.duration_sec <= 0) {
                    printf("[demo] headless 需要正的 --duration；使用 %d 秒\n", duration);
                }
                const auto t0 = std::chrono::steady_clock::now();
                while (!g_disconnected.load()) {
                    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                    if (elapsed >= duration) break;
                    usleep(100000);
                }
                catcher_stats_t st;
                memset(&st, 0, sizeof(st));
                st.size = sizeof(st);
                catcher_get_stats(c, &st);
                printf("[demo] 收/解/交=%llu/%llu/%llu 丢=%llu fps=%.2f 码率=%.2fMbps rtt=%u\n",
                       (unsigned long long)st.received_frames,
                       (unsigned long long)st.decoded_frames,
                       (unsigned long long)st.delivered_frames,
                       (unsigned long long)st.network_dropped_frames,
                       st.fps, st.video_mbps, st.rtt_ms);
                rc = catcher_stop(c);
                printf("[demo] catcher_stop rc=%d\n", rc);
                if (g_disconnected.load() && cfg.auto_reconnect && attempt < 5) {
                    ++attempt;
                    int backoff = attempt * 2 > 10 ? 10 : attempt * 2;
                    printf("[demo] 对端断开，%d 秒后重连…\n", backoff);
                    sleep((unsigned)backoff);
                    continue;
                }
                finished = true;
            }
            if (round_rc != 0) break;
            if (cfg.reuse_gap_sec > 0 && r + 1 < reuse) sleep((unsigned)cfg.reuse_gap_sec);
        }
        if (cfg.release_on_exit) catcher_release_machine(c);
        catcher_destroy(c);
        if (round + 1 < rounds && cfg.round_gap_sec > 0) sleep((unsigned)cfg.round_gap_sec);
        if (round_rc != 0) return 1;
    }
    return 0;
}

// ── 开窗一路 ────────────────────────────────────────────────────────────────
void cancel_reconnect_wait()
{
    {
        std::lock_guard<std::mutex> g(g_reconnect_mu);
        g_quitting.store(true);
    }
    g_reconnect_cv.notify_all();
    if (g_reconnect_thread.joinable()) g_reconnect_thread.join();
}

void schedule_reconnect(catcher_ui_t* ui)
{
    if (g_quitting.load()) return;
    if (g_reconnect_in_flight.exchange(true)) return;
    int attempt = g_reconnect_attempts.fetch_add(1) + 1;
    int backoff = attempt * 2;
    if (backoff > 10) backoff = 10;
    if (attempt > 5) {
        printf("[demo] 重连次数已达上限，停止尝试\n");
        g_reconnect_in_flight.store(false);
        catcher_ui_request_quit(ui);
        return;
    }
    if (g_reconnect_thread.joinable()) g_reconnect_thread.join();
    g_reconnect_thread = std::thread([ui, backoff] {
        {
            std::unique_lock<std::mutex> lk(g_reconnect_mu);
            g_reconnect_cv.wait_for(lk, std::chrono::seconds(backoff),
                                    [] { return g_quitting.load(); });
        }
        if (g_quitting.load()) { g_reconnect_in_flight.store(false); return; }
        printf("[demo] 重连尝试…\n");
        int rc = catcher_ui_start(ui);
        if (rc != CATCHER_OK) {
            printf("[demo] 重连 start 返回 %s（%d）\n", catcher_ui_strerror(rc), rc);
            g_reconnect_in_flight.store(false);
        }
    });
}

void windowed_event_cb(catcher_ui_t* ui, const catcher_ui_event_t* ev, void*)
{
    if (!ev) return;
    switch (ev->kind) {
    case CATCHER_UI_EV_STARTED:
        printf("[demo] 会话已启动\n");
        g_reconnect_attempts.store(0);
        g_reconnect_in_flight.store(false);
        if (g_cfg && g_cfg->input_test) run_input_test(catcher_ui_get_client(ui));
        break;
    case CATCHER_UI_EV_START_FAILED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        printf("[demo] 🔴 会话启动失败（%d）：%s\n", code, catcher_ui_strerror(code));
        g_reconnect_in_flight.store(false);
        if (g_quitting.load()) break;
        catcher_ui_stop(ui);
        schedule_reconnect(ui);
        break;
    }
    case CATCHER_UI_EV_DISCONNECTED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        printf("[demo] 已断开（errorCode=%d）\n", code);
        if (g_quitting.load()) break;
        catcher_ui_stop(ui);
        schedule_reconnect(ui);
        break;
    }
    case CATCHER_UI_EV_WINDOW_CLOSED:
        printf("[demo] 收到关闭请求，准备收工\n");
        g_quitting.store(true);
        catcher_ui_stop(ui);
        catcher_ui_request_quit(ui);
        break;
    case CATCHER_UI_EV_QUIT_REQUESTED:
        printf("[demo] 收到退出请求\n");
        g_quitting.store(true);
        break;
    case CATCHER_UI_EV_AUDIO_FAILED:
        printf("[demo] 🔴 音频打不开：%s\n", ev->data ? (const char*)ev->data : "?");
        break;
    default:
        break;
    }
}

// 可取消的 --duration 定时器：窗口提前关闭时不能在 ui 销毁后还在栈上引用它。
class WindowedTimer {
public:
    WindowedTimer(catcher_ui_t* ui, int seconds) : ui_(ui), seconds_(seconds) {}
    ~WindowedTimer() { stop(); }
    void start()
    {
        if (seconds_ <= 0) return;
        thread_ = std::thread([this] {
            std::unique_lock<std::mutex> lk(mu_);
            if (cv_.wait_for(lk, std::chrono::seconds(seconds_),
                             [this] { return cancel_; })) {
                return;
            }
            auto* ui = ui_;
            lk.unlock();
            if (ui != nullptr) catcher_ui_request_quit(ui);
        });
    }
    void stop()
    {
        {
            std::lock_guard<std::mutex> g(mu_);
            cancel_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

private:
    catcher_ui_t* ui_ = nullptr;
    int seconds_ = 0;
    std::mutex mu_;
    std::condition_variable cv_;
    bool cancel_ = false;
    std::thread thread_;
};

int run_windowed(DemoConfig& cfg)
{
    g_cfg = &cfg;
    g_quitting.store(false);
    g_reconnect_in_flight.store(false);
    g_reconnect_attempts.store(0);

    catcher_config_t cc;
    catcher_ui_config_t uic;
    fill_config(cfg, &cc, &uic, nullptr);
    catcher_ui_t* ui = nullptr;
    int rc = catcher_ui_create(&uic, &ui);
    if (rc != CATCHER_OK) {
        fprintf(stderr, "🔴 catcher_ui_create 失败：%s（%d）\n", catcher_ui_strerror(rc), rc);
        return 1;
    }
    catcher_ui_set_event_cb(ui, windowed_event_cb, nullptr);
    if (cfg.stats_overlay) catcher_ui_set_stats_overlay(ui, 1);
    catcher_ui_start(ui);

    WindowedTimer timer(ui, cfg.duration_sec);
    timer.start();

    catcher_ui_run(ui);
    timer.stop();
    cancel_reconnect_wait();
    catcher_ui_stop(ui);
    catcher_ui_destroy(ui);
    g_cfg = nullptr;
    return 0;
}

}  // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
    }

    DemoConfig cfg;
    std::string config_path;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--config") == 0) {
            std::string v;
            if (!next_value(argc, argv, &i, "--config", &v)) return 2;
            config_path = v;
        }
    }
    if (config_path.empty()) config_path = demo_default_config_path();

    std::string err;
    bool found = false;
    if (!demo_config_load(config_path, &cfg, &err, &found)) {
        fprintf(stderr, "🔴 配置错误：%s\n", err.c_str());
        return 2;
    }
    if (found) printf("[demo] 读取配置：%s\n", config_path.c_str());

    auto need_int = [&](int* i, const char* opt, int* out) -> bool {
        std::string v;
        if (!next_value(argc, argv, i, opt, &v)) return false;
        char* end = nullptr;
        long n = strtol(v.c_str(), &end, 10);
        if (end == v.c_str() || *end != '\0') {
            fprintf(stderr, "🔴 %s 需要整数，得到 `%s`\n", opt, v.c_str());
            return false;
        }
        *out = (int)n;
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--config") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
        }
        else if (strcmp(argv[i], "--coordinator") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
            cfg.coordinator_url = v;
        }
        else if (strcmp(argv[i], "--host") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
            cfg.host_id = v;
        }
        else if (strcmp(argv[i], "--client-id") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
            cfg.client_id = v;
        }
        else if (strcmp(argv[i], "--stun") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
            cfg.stun_server = v;
        }
        else if (strcmp(argv[i], "--connection-timeout") == 0) {
            if (!need_int(&i, argv[i], &cfg.connection_timeout_ms)) return 2;
        }
        else if (strcmp(argv[i], "--width") == 0) { if (!need_int(&i, argv[i], &cfg.width)) return 2; }
        else if (strcmp(argv[i], "--height") == 0) { if (!need_int(&i, argv[i], &cfg.height)) return 2; }
        else if (strcmp(argv[i], "--fps") == 0) { if (!need_int(&i, argv[i], &cfg.fps)) return 2; }
        else if (strcmp(argv[i], "--bitrate") == 0) { if (!need_int(&i, argv[i], &cfg.bitrate_kbps)) return 2; }
        else if (strcmp(argv[i], "--audio-channels") == 0) { if (!need_int(&i, argv[i], &cfg.audio_channels)) return 2; }
        else if (strcmp(argv[i], "--log-level") == 0) { if (!need_int(&i, argv[i], &cfg.log_level)) return 2; }
        else if (strcmp(argv[i], "--log-file") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
            cfg.log_file = v;
        }
        else if (strcmp(argv[i], "--list") == 0) cfg.list_only = true;
        else if (strcmp(argv[i], "--release") == 0) cfg.release_on_exit = true;
        else if (strcmp(argv[i], "--headless") == 0) cfg.headless = true;
        else if (strcmp(argv[i], "--duration") == 0) { if (!need_int(&i, argv[i], &cfg.duration_sec)) return 2; }
        else if (strcmp(argv[i], "--rounds") == 0) { if (!need_int(&i, argv[i], &cfg.rounds)) return 2; }
        else if (strcmp(argv[i], "--reuse") == 0) { if (!need_int(&i, argv[i], &cfg.reuse_sessions)) return 2; }
        else if (strcmp(argv[i], "--round-gap") == 0) { if (!need_int(&i, argv[i], &cfg.round_gap_sec)) return 2; }
        else if (strcmp(argv[i], "--reuse-gap") == 0) { if (!need_int(&i, argv[i], &cfg.reuse_gap_sec)) return 2; }
        else if (strcmp(argv[i], "--auto-reconnect") == 0) cfg.auto_reconnect = true;
        else if (strcmp(argv[i], "--dump-every") == 0) { if (!need_int(&i, argv[i], &cfg.dump_every)) return 2; }
        else if (strcmp(argv[i], "--dump-prefix") == 0) {
            std::string v; if (!next_value(argc, argv, &i, argv[i], &v)) return 2;
            cfg.dump_prefix = v;
        }
        else if (strcmp(argv[i], "--fullscreen") == 0) cfg.fullscreen = true;
        else if (strcmp(argv[i], "--stats-overlay") == 0) cfg.stats_overlay = true;
        else if (strcmp(argv[i], "--absolute-mouse") == 0) cfg.relative_mouse = false;
        else if (strcmp(argv[i], "--input-test") == 0) cfg.input_test = true;
        else {
            fprintf(stderr, "🔴 不认识的选项：%s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    // 负向参数校验
    if (cfg.width < 0 || cfg.height < 0 || cfg.fps < 0 || cfg.bitrate_kbps < 0) {
        fprintf(stderr, "🔴 串流参数不能为负\n"); return 2;
    }
    if (cfg.audio_channels != 0 && cfg.audio_channels != 2 && cfg.audio_channels != 6) {
        fprintf(stderr, "🔴 audio_channels 只能是 0/2/6\n"); return 2;
    }
    if (cfg.connection_timeout_ms < 0 || cfg.duration_sec < 0 ||
        cfg.rounds < 1 || cfg.reuse_sessions < 1 ||
        cfg.round_gap_sec < 0 || cfg.reuse_gap_sec < 0 || cfg.dump_every < 0) {
        fprintf(stderr, "🔴 数值参数非法（timeout/duration/rounds/reuse/gap/dump 必须合理）\n"); return 2;
    }
    if (cfg.coordinator_url.empty()) {
        fprintf(stderr, "🔴 coordinator_url 不能为空\n"); return 2;
    }

    if (cfg.list_only) return run_list(cfg);
    if (cfg.headless) return run_headless(cfg);
    return run_windowed(cfg);
}
