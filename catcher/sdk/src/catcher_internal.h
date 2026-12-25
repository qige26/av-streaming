// catcher_internal.h — 库内部共享的定义。**不对外**（不在 include/ 下）。
#pragma once

#include "catcher.h"

#include <channel.h>            // nt_channel_t —— 客户端级通道（见下）
#include <signaling_client.h>   // nt_signaling_t —— 客户端级协调器连接（见下）

#include <chrono>
#include <cstdarg>
#include <cstdio>

// ── 日志 ────────────────────────────────────────────────────────────────────
// 第一期先走 stderr。**不用任何现成的日志库**：那些库的初始化时机与库的
// "无主循环、无全局初始化"约束冲突（SPEC §5.1 的同类理由）。
//
// 🔴 刻意**不做 Release 下置空**的日志（上游 moonlight-qt 的 ga_log 就这么干过，
// 导致一次真机验收的判据锚点打了空 —— 见 session.cpp 里那段注释）。
// 库的日志是宿主排查的唯一来源，不能只在 Debug 构建里存在。
void catcher_log_impl(const char* level, const char* fmt, ...);

#define CAT_LOG_INFO(...)  catcher_log_impl("INFO", __VA_ARGS__)
#define CAT_LOG_WARN(...)  catcher_log_impl("WARN", __VA_ARGS__)
#define CAT_LOG_ERROR(...) catcher_log_impl("ERROR", __VA_ARGS__)

// ── 客户端对象 ──────────────────────────────────────────────────────────────
struct catcher_session;   // 定义在 session_cross.cpp

struct catcher_client {
    // 配置的副本（malloc 出来的字符串，解构时释放）
    char* coordinator_url;
    char* host_id;
    char* client_id;
    char* stun_server;
    char* log_file;

    int32_t width;
    int32_t height;
    int32_t fps;
    int32_t bitrate_kbps;
    int32_t audio_channels;   // 2 = 立体声（默认），6 = 5.1；已校验
    int32_t log_level;        // 2 = info（默认）/ 3 = warning / 4 = error

    // 🔴 「已协商」的流尺寸，与上面的 width/height **不是一回事**：
    //    上面那两个是**请求值**（可能为 0 = 用库默认），这里由 `dr_setup`
    //    按 mcc 协商出来的真实分辨率写入。`catcher_send_mouse_position`
    //    要靠它把宿主给的"帧内坐标"换算成协议侧的参考尺寸。
    //    ≤0 表示还没协商出来。
    int32_t stream_width;
    int32_t stream_height;
    // 同一次 `dr_setup` 里协商出来的帧率与视频格式（Limelight 的 VIDEO_FORMAT_*）。
    // 给 `catcher_get_stream_stats` 用；0 = 尚未协商。都是 POD int —— 这个对象
    // 在 `catcher_create` 里被整个 memset（见下面红字）。
    int32_t stream_fps;
    int32_t video_format;

    catcher_video_cb video_cb;
    void*            video_user;
    catcher_audio_cb audio_cb;
    void*            audio_user;
    catcher_event_cb event_cb;
    void*            event_user;

    uint32_t input_mask;
    int      started;

    // 🔴 「会话已死」锁存（2026-11-02）：mcc 回调（cl_connection_terminated）与
    //    轮询线程（poller 的 TRANSPORT_DEAD / REMOTE_DISCONNECT）在会话异常终止时
    //    置 1；`catcher_start()` 每次开跑前清 0。
    //    读方：`check_can_send`（置位后 `catcher_send_*` 快速失败
    //    CATCHER_ERR_STREAM_DEAD）与 `catcher_stop_impl`（决定是否保留通道 ——
    //    死 ICE 没法 session_resume，留着只会让下一次 start 必败）。
    //    **必须是 POD**：`catcher_create` 对整个对象 memset（见下方红字）；
    //    跨线程读写是裸 int —— 与上面的 `started` 同一竞争画像（单字节旗标，
    //    最坏情形是读到旧值，下个事件周期自愈），不引入锁。
    int      conn_dead;

    // 哪些槽位上有手柄 —— 由 `catcher_send_gamepad_arrival` / `_departure` 维护，
    // 每次 `catcher_send_gamepad` 随包带出去（协议字段 `activeGamepadMask`）。
    // 🔴 宿主**不传**这个值：它是协议细节，漏进 C ABI 只会变成第二处可能算错的地方。
    // 不随会话重置（`catcher_create` 的 memset 之外没有清零点）—— 会话重启后
    // 宿主应重新 arrival，见 catcher.h 的说明。
    uint16_t active_gamepad_mask;

    catcher_stats_t stats;
    // catcher_stats_t 的口径是"自最近一次 catcher_start() 起"（见 catcher.h），
    // 所以起点必须在这里记：没有它，`fps` 只能靠调用方自己算，
    // 而头文件已经把 `fps` 声明成库该给的东西。
    // 默认值 = 未 start 过（get_stats 据此不把 fps 算成 0/0）。
    std::chrono::steady_clock::time_point stats_epoch {};

    // `stats.video_mbps` / `stats.decode_time_ms` 的**原始量**：解码层直接累加，
    // `catcher_get_stats` 负责除以时间窗/帧数换算。与 `stats.*_frames` 同一口径 ——
    // 原始量不放进 `catcher_stats_t` 是因为那两个字段是**换算过**的瞬时值。
    uint64_t video_bytes = 0;
    double   video_decode_seconds = 0.0;

    catcher_session* sess;

    // ── 协调器面（2026-10-19）────────────────────────────────────────────
    // 🔴 **全部是 POD**，因为 `catcher_create` 对这个对象做 `memset` ——
    //    往里放 mutex/atomic/std::string 会被抹掉（UB）。这条约束与
    //    `session_cross.cpp` 的 `start_control` 注释里那三条是同一件事。
    //    （`stats_epoch` 那个 time_point 是既有例外，它是平凡可复制的。）
    //
    // 信令 + 心跳的寿命从"每会话"改成了"**每客户端**"：`catcher_start()` 与
    // `catcher_list_machines()` 都走 `ensure_signaling()` 懒建，之后跨会话保留，
    // `catcher_destroy()` 收尾。理由见 catcher.h 里 `catcher_list_machines` 那段。
    nt_signaling_t* sig = nullptr;
    nt_channel_t*   chan = nullptr;         // 通道（ICE 三条连接的持有者），跨会话复用
    int             hb_running = 0;         // 心跳是否已启动（destroy 要成对停）
    char            client_id_buf[64] = {}; // 解析后的 client_id（懒建时定下，之后不变）
    char            pairing_id[64] = {};    // 最近一次已知的协调器配对 id（release 用）
    char            machine_id[64] = {};    // 配着的那台机器（state 查询用）
    int             paired = 0;             // 协调器认为我们配着一台机器
    int32_t         connection_timeout_ms = 0;   // 0 = 默认（见 catcher.h）

#ifdef __ANDROID__
    // 未 start 时由 `catcher_android_set_surface()` 保存的 Surface（已 acquire）。
    // start 时转交给解码器；destroy 时兜底释放。void* 是为了让本头不依赖 NDK。
    void* android_pending_surface = nullptr;
#endif
};

// 回调派发（在库内部线程上调用；实现里会检查指针存在）
void catcher_emit_event(catcher_client* c, int kind, const void* data);
void catcher_emit_video(catcher_client* c, const catcher_frame_t* f);
void catcher_emit_audio(catcher_client* c, const catcher_pcm_t* p);

#ifdef __ANDROID__
struct ANativeWindow;
// session_cross.cpp 实现：未 start 存 pending，已 start 热切换。
int  catcher_android_set_surface_impl(catcher_client* c, ANativeWindow* window);
void catcher_android_release_pending_surface(catcher_client* c);
#endif
