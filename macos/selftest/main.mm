/*
 * ui-selftest-macos — catcher_ui.dylib 的窗口/事件自测宿主（macOS）
 *
 * 用法：ui-selftest-macos [--duration N] [--no-fullscreen]
 * 步骤：建窗 → 等 WINDOW_CREATED → 改尺寸(800x600) → 等 WINDOW_RESIZED →
 *       切全屏/退出全屏（可选）→ 触发关闭请求(NSWindow performClose) →
 *       等 WINDOW_CLOSED 且窗口仍在 → request_quit → 等 QUIT_REQUESTED → destroy。
 * 需要主线程 pump NSApp（catcher_ui_pump），不进入 catcher_ui_run。
 */
#import <AppKit/AppKit.h>

#include "catcher_ui.h"
#include "catcher_ui_macos.h"

#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static std::atomic<int> g_saw_created{0};
static std::atomic<int> g_saw_resized{0};
static std::atomic<int> g_saw_fullscreen{0};
static std::atomic<int> g_saw_fullscreen_off{0};
static std::atomic<int> g_saw_closed{0};
static std::atomic<int> g_saw_quit{0};

static void on_event(catcher_ui_t* ui, const catcher_ui_event_t* ev, void* user)
{
    (void)ui;
    (void)user;
    printf("[selftest] 事件 kind=%d", ev->kind);
    switch (ev->kind) {
    case CATCHER_UI_EV_WINDOW_CREATED:
        g_saw_created.store(1);
        if (ev->data) {
            const catcher_ui_window_info_t* info = (const catcher_ui_window_info_t*)ev->data;
            printf("（客户区 %dx%d，window=%p）",
                   info->client_width, info->client_height, info->hwnd);
        }
        break;
    case CATCHER_UI_EV_WINDOW_RESIZED:
        g_saw_resized.store(1);
        if (ev->data) {
            const catcher_ui_window_info_t* info = (const catcher_ui_window_info_t*)ev->data;
            printf("（客户区 %dx%d）", info->client_width, info->client_height);
        }
        break;
    case CATCHER_UI_EV_WINDOW_FULLSCREEN:
        if (ev->data) {
            const int fs = *(const int*)ev->data;
            printf("（全屏=%d）", fs);
            if (fs) g_saw_fullscreen.store(1);
            else g_saw_fullscreen_off.store(1);
        }
        else {
            g_saw_fullscreen.store(1);
        }
        break;
    case CATCHER_UI_EV_WINDOW_CLOSED:
        g_saw_closed.store(1);
        break;
    case CATCHER_UI_EV_QUIT_REQUESTED:
        g_saw_quit.store(1);
        break;
    default:
        break;
    }
    printf("\n");
    fflush(stdout);
}

static int wait_flag(std::atomic<int>* flag, int timeout_ms)
{
    for (int i = 0; i < timeout_ms / 20; ++i) {
        if (flag->load() != 0) return 1;
        usleep(20000);
    }
    return 0;
}

static void usage(const char* argv0)
{
    printf("用法：%s [--duration N] [--no-fullscreen]\n", argv0);
}

int main(int argc, char** argv)
{
    int duration = 12;
    int do_fullscreen = 1;
    if (const char* nf = getenv("CATCHER_UI_SELFTEST_NO_FULLSCREEN")) {
        if (nf[0] != '\0' && nf[0] != '0') do_fullscreen = 0;
    }
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) duration = atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-fullscreen") == 0) do_fullscreen = 0;
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        else {
            fprintf(stderr, "不认识的选项：%s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    if ([[NSScreen screens] count] == 0) {
        printf("SKIP 无可用显示（Aqua 会话不可用）\n");
        return 77;
    }
    printf("catcher_ui 版本 %s（ABI %u）\n", catcher_ui_version(), catcher_ui_abi_version());

    catcher_config_t ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.size = sizeof(ccfg);
    ccfg.coordinator_url = "ws://127.0.0.1:8443";
    ccfg.host_id = "ui-selftest";

    catcher_ui_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.title = "ui-selftest — catcher_ui macOS 窗口自测";
    cfg.window_width = 640;
    cfg.window_height = 480;
    cfg.window_x = INT32_MIN;
    cfg.window_y = INT32_MIN;
    cfg.start_fullscreen = 0;
    cfg.client_config = &ccfg;

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    [NSApp activateIgnoringOtherApps:YES];

    catcher_ui_t* ui = NULL;
    int rc = catcher_ui_create(&cfg, &ui);
    if (rc != CATCHER_OK) {
        printf("🔴 catcher_ui_create 失败：%s（%d）\n", catcher_ui_strerror(rc), rc);
        return 1;
    }
    printf("[selftest] create 成功\n");
    {
        void* hwnd = NULL;
        if (catcher_ui_get_hwnd(ui, &hwnd) == CATCHER_OK && hwnd != NULL) {
            NSWindow* win = (__bridge NSWindow*)hwnd;
            [NSApp activateIgnoringOtherApps:YES];
            [win makeKeyAndOrderFront:nil];
            printf("[selftest] 窗口 isVisible=%d key=%d\n", [win isVisible] ? 1 : 0,
                   [win isKeyWindow] ? 1 : 0);
        }
    }

    catcher_ui_set_event_cb(ui, on_event, NULL);

    // Pump 事件循环直到超时；每轮 10ms。慢速虚拟机上窗口动画/通知可能超过 3s，给 8s。
    const int step_timeout = 8000;
    for (int t = 0; t < step_timeout; t += 20) {
        catcher_ui_pump(ui, 10);
        if (g_saw_created.load()) break;
        usleep(10000);
    }
    if (!g_saw_created.load()) {
        printf("FAIL 未收到 WINDOW_CREATED\n");
        catcher_ui_destroy(ui);
        return 1;
    }

    catcher_ui_set_size(ui, 800, 600);
    for (int t = 0; t < step_timeout; t += 20) {
        catcher_ui_pump(ui, 10);
        if (g_saw_resized.load()) break;
        usleep(10000);
    }

    if (do_fullscreen) {
        catcher_ui_set_fullscreen(ui, 1);
        for (int t = 0; t < step_timeout; t += 20) {
            catcher_ui_pump(ui, 10);
            if (g_saw_fullscreen.load()) break;
            usleep(10000);
        }
        if (!g_saw_fullscreen.load()) printf("[selftest] 超时：未收到进入全屏事件\n");
        catcher_ui_set_fullscreen(ui, 0);
        for (int t = 0; t < step_timeout; t += 20) {
            catcher_ui_pump(ui, 10);
            if (g_saw_fullscreen_off.load()) break;
            usleep(10000);
        }
        if (!g_saw_fullscreen_off.load()) printf("[selftest] 超时：未收到退出全屏事件\n");
    }
    if (!g_saw_resized.load()) printf("[selftest] 超时：未收到 WINDOW_RESIZED\n");

    // 触发关窗请求（windowShouldClose 返回 NO → WINDOW_CLOSED，窗口保留）
    void* hwnd = NULL;
    catcher_ui_get_hwnd(ui, &hwnd);
    if (hwnd != NULL) {
        NSWindow* win = (__bridge NSWindow*)hwnd;
        [win performClose:nil];
    }
    for (int t = 0; t < step_timeout; t += 20) {
        catcher_ui_pump(ui, 10);
        if (g_saw_closed.load()) break;
        usleep(10000);
    }
    if (!g_saw_closed.load()) printf("[selftest] 超时：未收到 WINDOW_CLOSED\n");
    int window_still_there = 0;
    if (hwnd != NULL) {
        NSWindow* win = (__bridge NSWindow*)hwnd;
        window_still_there = [win isVisible] ? 1 : 0;
    }
    if (window_still_there) printf("[selftest] 关窗请求后窗口仍在\n");

    // request_quit 后仍要 pump 一次把事件派发出来
    catcher_ui_request_quit(ui);
    for (int t = 0; t < step_timeout; t += 20) {
        catcher_ui_pump(ui, 10);
        if (g_saw_quit.load()) break;
        usleep(10000);
    }
    if (!g_saw_quit.load()) printf("[selftest] 超时：未收到 QUIT_REQUESTED\n");

    int ok = g_saw_created.load() && g_saw_resized.load() &&
             g_saw_closed.load() && window_still_there && g_saw_quit.load();
    if (do_fullscreen) ok = ok && g_saw_fullscreen.load() && g_saw_fullscreen_off.load();

    printf("[selftest] 结果 created=%d resized=%d fullscreen=%d fullscreen_off=%d closed=%d window_still=%d quit=%d\n",
           g_saw_created.load(), g_saw_resized.load(),
           g_saw_fullscreen.load(), g_saw_fullscreen_off.load(),
           g_saw_closed.load(), window_still_there, g_saw_quit.load());

    catcher_ui_destroy(ui);
    (void)duration;
    if (!ok) {
        printf("FAIL 自测未全部通过\n");
        return 1;
    }
    printf("PASS\n");
    return 0;
}
