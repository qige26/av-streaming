/*
 * catcher_ui_macos.h — macOS 专用主循环入口（AppKit 只能主线程运行）
 *
 * Windows 的 catcher_ui_create 会自建窗口线程并跑 GetMessage，所以 create 返回后窗口
 * 自己转动。macOS 的 NSApplication / NSWindow / 事件分发必须在主线程：
 *   1. 主线程调用 catcher_ui_create(...) —— 只建 NSApplication 状态、NSWindow 与
 *      catcher_client，**不进入事件循环**；
 *   2. 主线程调用下面二选一：
 *        · catcher_ui_run(ui)         阻塞运行 AppKit 事件循环（demo 用）；
 *        · catcher_ui_pump(ui, ms)    宿主已有 NSApplication 循环时周期调用。
 *   3. 主线程调用 catcher_ui_destroy(ui)。
 *
 * 所有宿主事件回调都在主线程执行；非主线程调用 create/run/pump/destroy 返回
 * CATCHER_UI_ERR_MAIN_THREAD(-22)。
 */
#ifndef CATCHER_UI_MACOS_H
#define CATCHER_UI_MACOS_H

#include "catcher_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 运行 AppKit 事件循环直到 catcher_ui_request_quit() / 应用退出请求。
 * 必须在主线程调用。进入循环前会设 NSApplicationActivationPolicyRegular 并激活应用；
 * 期间安装 NSApplicationDelegate，把 Cmd+Q / 终止请求转成退出请求而不是直接退出。
 * 返回前派发完队列里的事件；返回后宿主在主线程做 stop + destroy。 */
CATCHER_UI_API int catcher_ui_run(catcher_ui_t* ui);

/* 宿主已有 NSApplication 事件循环时用：最多泵 timeout_ms 毫秒事件并派发，
 * 同时把已入队的事件派发完。必须在主线程调用；timeout_ms = 0 表示非阻塞，
 * < 0 返回 CATCHER_ERR_INVALID_ARG。 */
CATCHER_UI_API int catcher_ui_pump(catcher_ui_t* ui, int32_t timeout_ms);

/* 取内容视图，供宿主把画面嵌进自己的窗口（返回 NSView*）。
 * 返回 0 成功；ui/out_view 为 NULL 返回 CATCHER_ERR_INVALID_ARG。 */
CATCHER_UI_API int catcher_ui_get_ns_view(const catcher_ui_t* ui, void** out_view);

#ifdef __cplusplus
}
#endif

#endif /* CATCHER_UI_MACOS_H */
