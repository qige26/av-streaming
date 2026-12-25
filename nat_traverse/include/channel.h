/*
 * channel.h - ICE Channel (long-lived transport layer)
 *
 * A channel holds the ICE connections (video/audio/control) and signaling
 * for communication with a remote peer. It is designed to survive across
 * multiple streaming sessions — the UDP tunnels stay open even when the
 * RTSP/KCP session is torn down.
 *
 * Lifecycle:
 *   nt_channel_create → nt_channel_connect → nt_channel_wait_connection
 *   → [streams created/destroyed on this channel]
 *   → nt_channel_destroy
 *
 * Relationship with stream:
 *   channel (ICE tunnels, long-lived) ── 1:N ──► stream (KCP/RTSP, short-lived)
 *
 * IMPORTANT: Call nt_init() before creating any channel, and nt_cleanup() when done.
 */
#ifndef CHANNEL_H
#define CHANNEL_H

#include "nat_traverse.h"
#include "signaling_client.h"
#include "nt_export.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════
 *  生命周期与线程契约
 * ═══════════════════════════════════════════════════════════════════
 *
 * ── 所有权 ──
 *   本头文件返回的裸指针**一律非拥有**，只在通道存活期间有效：
 *     nt_channel_get_video_conn / _audio_conn / _control_conn
 *     nt_channel_get_signaling
 *   通道销毁后它们全部悬垂（对方已随通道一起断开）。
 *   **没有所有权转移 API。**
 *   通道句柄本身由调用方持有，用 nt_channel_destroy 释放。
 *
 * ── 销毁顺序 ──
 *   🔴 **先销毁 stream，再销毁 channel。**
 *   nt_stream_stop / nt_stream_destroy 都会回调进通道去取 ch->mutex。
 *   反过来做，stream 持有的 s->channel 就是悬垂指针（UAF，不是理论问题）。
 *
 * ── 并发 ──
 *   ✅ 可并发调用：
 *        nt_channel_get_state / nt_channel_get_info（各自取锁）
 *        nt_channel_poll —— 就是给串流期间的轮询线程用的
 *   ⚠️ **需调用方自行串行化**：nt_channel_get_video_conn / _audio_conn /
 *      _control_conn / _get_signaling 都是无锁直读字段。它们在串流期间由同一批
 *      线程读写，实践中安全；但不要一边调它们、一边让另一个线程重建连接。
 *   ⚠️ **同一条通道上的建连序列不要并发调用**：
 *        nt_channel_wait_connection / nt_channel_wait_phase2 /
 *        nt_channel_report_rtsp_done —— 它们共用同一条信令连接，而那条连接的契约是
 *        「一个读线程」（见 signaling_client.h），并发读会互相吃掉对方的报文，
 *        表现为双方各自等满超时。
 *
 *   ✅ **下面 5 个长调用由 nt_channel_destroy 自己收口**：
 *        connect / request / wait_connection / wait_phase2 / report_rtsp_done
 *      destroy 会置 aborted、叫醒它们（借来的 signaling 走"取消在飞等待"，
 *      ICE 连接走 nt_disconnect 的广播），**等它们返回之后才 free**，
 *      它们拿到 `NT_ERR_ABORTED`(-11)。
 *      ⇒ 调用方**不需要**再为这几个调用保证"销毁时无人在途"；
 *        但**也不要**依赖它去打断等待 —— 正常收尾顺序仍是「先 join、后 destroy」。
 *   ⚠️ **短调用不在其列**（nt_channel_poll / get_* / send_*）：它们不阻塞，
 *      但仍**要求调用方不许与 destroy 并发**。它们不为"已被销毁"返回错误码
 *      （get_state 不返回 ERROR、get_video_conn 不返回 NULL）。
 *
 *   通道内部的 keepalive 线程与上述调用并发运行，且是**自持**的：
 *   它可能自己发现对端不可达、置 ERROR 并退出。
 *
 * ── 回调 ──
 *   on_state_change / on_error 由通道内部线程（keepalive）或调用线程触发，
 *   且在 keepalive 路径上是在**释放通道锁之后**触发的。**允许**在回调里调用
 *   nt_channel_destroy（keepalive 失败路径专门为此设计了不自 join 的退出），
 *   但不要在回调里再调本通道的阻塞 API。
 */

/* ── Shared role enum (used by both channel and stream) ── */

typedef enum {
    NT_ROLE_SERVER = 0,   /* Sunshine */
    NT_ROLE_CLIENT = 1    /* Moonlight */
} nt_session_role_t;

/* ── Channel state ── */

typedef enum {
    NT_CHANNEL_IDLE = 0,
    NT_CHANNEL_CONNECTING,
    NT_CHANNEL_REGISTERED,
    NT_CHANNEL_READY,       /* ICE video ready, waiting for stream */
    NT_CHANNEL_STREAMING,   /* Active stream on this channel */
    NT_CHANNEL_ERROR
} nt_channel_state_t;

/* ── Channel config ── */

/* 🔴 下面 3 个字符串**只需要活到 nt_channel_create 返回**：
 *    通道会把它们各拷一份自己持有。所以 `some_std_string.c_str()` 这种写法是安全的。
 *
 * ⚠️ 唯一的例外是 `borrowed_signaling`：那是个**对象**，通道不拥有它，
 *    借用语义不变（见下面的生命周期契约）。
 *
 * ⚠️ **STUN 服务器是进程级的，不能按通道配** —— 它由 `nt_init(config)` 决定
 *    （读方在 ICE agent 里走 `nt_get_config()`）。要按连接配 STUN，
 *    得先给 ICE agent 加一条真正的按连接配置路径。 */
typedef struct {
    nt_session_role_t  role;
    const char        *coordinator_url;   /* "ws://host:port" */
    const char        *machine_id;        /* Server mode */
    const char        *client_id;         /* Client mode */

    /* ── 借用的 signaling（进程级持久连接）──
     *
     * 🔴 **通道不拥有它。** 有值时 nt_channel_create 直接用这条连接、不新建
     *    WebSocket，所以 nt_channel_destroy 不会销毁它、也不会替调用方断开。
     *
     * 🔴 生命周期由**调用方**负责，且调用方必须保证：
     *    1. 它在通道存活期间一直有效（悬垂 ⇒ UAF）；
     *    2. 销毁顺序是 **先 `nt_heartbeat_stop()`，再 `nt_channel_destroy()`，
     *       最后 `nt_signaling_disconnect()`** —— 发送路径没有登记进销毁侧的
     *       在飞计数，心跳线程正卡在 send/重连里时销毁它仍会 UAF。 */
    nt_signaling_t    *borrowed_signaling;

    /* Keepalive: STUN Binding interval in seconds (0 = disabled, default 15) */
    int                keepalive_interval_sec;

    /* Callbacks */
    void (*on_state_change)(nt_channel_state_t state, void *user_data);
    void (*on_error)(const char *msg, void *user_data);
    void *callback_user_data;
} nt_channel_config_t;

/* ── Channel info (populated after wait_connection) ── */

/* 🔴 **调用方必须先置 `info.size = sizeof(nt_channel_info_t)`**，再传给
 * nt_channel_get_info()。size 不符时该调用返回 NT_ERR_INVALID 且**不写任何字段**。
 *
 * 为什么要有它：这是个**值结构体**（不是句柄），字段一旦增减就是 ABI 断点。
 * 库这边按 `size` 决定写多少字节，于是"新库 + 旧调用方"和"旧库 + 新调用方"
 * 都能被显式识别，而不是静默读越界/读垃圾。 */
typedef struct {
    uint32_t  size;                 /* = sizeof(nt_channel_info_t) —— 调用方填 */
    char      session_id[64];
    uint32_t  conv_id;              /* KCP conversation ID */
    char      remote_ipv6[64];
    char      remote_ipv4_local[64];
    char      remote_ipv4_mapped[64];
    char      remote_nat_type[32];
    char      remote_relay_addr[64];

    /* TURN credentials */
    char      turn_server[128];
    char      turn_username[64];
    char      turn_password[64];

    /* Connection mode (filled after ICE). 共四种，取值由 ICE 结果决定：
     *   "ipv6"      —— IPv6 直连
     *   "ipv4_lan"  —— IPv4 直连（**同局域网，不需要打洞**）
     *   "ipv4_p2p"  —— IPv4 打洞成功
     *   "turn"      —— 中继回落
     * ⚠️ 判据：这四种就是 `src/channel.c` 的 `nt_get_conn_mode()` 映射出来的
     *    **全部**取值，别按"常见的那三种"去读。 */
    char      connection_mode[32];

    /* 🔴 **当前实现从不写入它 —— 恒为 0，不是"0 毫秒"。**
     *    2026-10-08 查实：`grep -n "rtt_ms" src/channel.c` 零命中，
     *    而 `nt_channel_t` 是 `calloc` 出来的（`nt_channel_create`），
     *    所以 `nt_channel_get_info` 交出去的这一个字段永远是 0。
     *    这里**保留**字段是为了不动已冻结的结构体布局；但**别当有效值用**。
     *    要真实 RTT：媒体侧 libjuice 的公开头不暴露 RTT；
     *    控制流那一路要用 mcc 的 `LiGetEstimatedRttInfo()`（ENet 统计）。
     *    接它之前，这里就是一个"声明了却没有生产者"的字段。 */
    uint32_t  rtt_ms;
} nt_channel_info_t;

/* ── Opaque handles ── */

typedef struct nt_channel nt_channel_t;

/* ═══════════════════════════════════════════════════════════════════
 *  Channel API
 * ═══════════════════════════════════════════════════════════════════ */

/* ── Lifecycle ── */

NT_API nt_channel_t *nt_channel_create(const nt_channel_config_t *config);

/**
 * Connect to coordinator via signaling.
 * If borrowed_signaling is provided, reuses it (no new WebSocket).
 * Otherwise creates a new signaling connection internally.
 * Gathers local candidates (cached process-wide).
 */
NT_API int nt_channel_connect(nt_channel_t *ch);

/**
 * (Client only) Request pairing with a specific server machine.
 */
NT_API int nt_channel_request(nt_channel_t *ch, const char *target_id);

/**
 * Wait for Phase 1: session assignment + video ICE establishment.
 * After return, video channel is connected and channel info is populated.
 * Server: blocks until a client connects.
 * Client: blocks until session_assigned + video ICE ready.
 */
NT_API int nt_channel_wait_connection(nt_channel_t *ch, uint32_t timeout_ms);

/**
 * (Server only) Wait for Phase 2: audio + control ICE establishment.
 * Must be called after RTSP handshake is complete.
 * Internally waits for start_phase2 signal, then establishes audio+control ICE.
 */
NT_API int nt_channel_wait_phase2(nt_channel_t *ch, uint32_t timeout_ms);

/**
 * (Client only) Report RTSP handshake complete and trigger Phase 2.
 * Sends report_rtsp_done to coordinator, waits for start_phase2,
 * then establishes audio + control ICE.
 */
NT_API int nt_channel_report_rtsp_done(nt_channel_t *ch, int audio_port, int control_port);

/* ── Connection handles ── */

NT_API nt_connection_t *nt_channel_get_video_conn(nt_channel_t *ch);
NT_API nt_connection_t *nt_channel_get_audio_conn(nt_channel_t *ch);
NT_API nt_connection_t *nt_channel_get_control_conn(nt_channel_t *ch);

/* ── Info & State ── */

/**
 * Fill `info` with the channel's session/connection details.
 *
 * 🔴 `info->size` **必须**先被置成 `sizeof(nt_channel_info_t)`。不符时返回
 *    NT_ERR_INVALID，且**一个字段都不写**（让"忘了置 size"变成一个响的错误，
 *    而不是一个静默的半填结构体）。
 *
 * @param ch    Channel handle.
 * @param info  Output; `info->size` must be pre-set by the caller.
 * @return NT_OK, or NT_ERR_INVALID on a NULL handle / bad `size`.
 */
NT_API int nt_channel_get_info(nt_channel_t *ch, nt_channel_info_t *info);
NT_API nt_channel_state_t nt_channel_get_state(nt_channel_t *ch);
NT_API const char *nt_channel_state_str(nt_channel_state_t state);

/* ── Signaling ── */

NT_API nt_signaling_t *nt_channel_get_signaling(nt_channel_t *ch);

/* ── Session lifecycle events (→ coordinator) ── */

NT_API int nt_channel_send_session_start(nt_channel_t *ch);
NT_API int nt_channel_send_session_stop(nt_channel_t *ch, const char *reason);
NT_API int nt_channel_send_pairing_release(nt_channel_t *ch);

/* ── Event polling (non-blocking, for use during streaming) ── */

#define NT_POLL_NOTHING           0  /* no event */
#define NT_POLL_REMOTE_STOP       1  /* session_stop_notify from coordinator: stop stream, keep channel */
#define NT_POLL_REMOTE_DISCONNECT 2  /* peer_disconnected from coordinator: stop stream + destroy channel */
#define NT_POLL_TRANSPORT_DEAD    3  /* 🔴 DATA plane: this end ↔ peer is gone. Not a signaling event. */
#define NT_POLL_CLOSED            -1 /* 🔴 SIGNALING plane only: WebSocket closed */
#define NT_POLL_ERROR             -2 /* error */

/**
 * Non-blocking poll for unsolicited events.
 *
 * 🔴 两个平面，语义互不蕴含 —— 这是本 API 的**头号契约**：
 *
 *	数据面（DATA）    本端 ↔ 对端的 ICE 通道是否还活着。
 *	                  只有数据面死了才意味着「用户真的走了」。
 *	信令面（SIGNALING）本端 ↔ 协调器的 WebSocket 是否还连着。
 *	                  它断了只说明「收不到协调器的通知」，**不说明用户走了**。
 *
 * ⇒ **收到信令面事件（NT_POLL_CLOSED / NT_POLL_ERROR）不得拆流，只应重连**，
 *    把「用户走了没」交给数据面（`NT_POLL_TRANSPORT_DEAD`）回答。
 *    ⚠️ 这条不是风格建议：把 WS 断开当成拆流信号，协调器一重启就会踢掉
 *    正在串流的用户。
 *
 * 数据面判据取「`NT_CHANNEL_STREAMING` 且 video/audio/control **三条全死**」（保守：
 * 宁可少拆一次）。串流之间的 READY 状态不判 —— 那一段由 keepalive 线程负责
 * （连续 3 次发送失败 ⇒ ERROR），两个机制不重叠。
 *
 * 数据面判据**先于**信令面求值：数据面死时立即返回，不再排空信令队列 ——
 * 调用方收到它就会拆掉整条通道（含 signaling），不存在「漏掉的事件没人看」。
 *
 * 语义**通用**（不特指服务端）：C 与 S 两端都可以用它做「断线不踢人」。
 *
 * Drains all queued signaling messages and returns the highest-priority
 * event.  heartbeat_ack messages are dispatched internally to the
 * heartbeat module's RTT callback.
 *
 * Call this periodically during streaming (e.g. every 500ms from the
 * worker thread's polling loop) so that coordinator-pushed notifications
 * are acted on without transport-layer timeout delay.
 *
 * @param ch  Channel handle.
 * @return Event code (NT_POLL_*).
 */
NT_API int nt_channel_poll(nt_channel_t *ch);

/* ── Cleanup ── */

/**
 * 关闸 + 叫醒在飞的长调用，**但不释放对象** —— `nt_channel_destroy()` 的前两步。
 *
 * 宿主收尾时要用它：它必须**先 join 自己的工作线程、再 destroy**（T-03 的顺序，
 * 反过来是 A5 那个 UAF），而那条线程可能正停在
 * `nt_channel_wait_connection(ch, 30000)` / `_wait_phase2(ch, 60000)` 里 ——
 * 那条等待的主体是一次 socket 读，只有本函数能叫醒它。少了它，空闲状态下关掉
 * pitcher 要等满整个 30 s 窗口（2026-10-19 实测 27.1 s）。
 *
 * 调过之后：上面那 5 个长调用一律立刻返回 `NT_ERR_ABORTED`(-11)，
 * 在飞的那一个也会被叫醒（实测 < 1 s，见 `test_channel_cancel.c` 用例 ④）。
 *
 * ⚠️ 一个**亚微秒**窗口没有关死：在飞的那个若恰好卡在"刚过 `channel_call_enter`、
 *    还没进信令等待"这一瞬间，叫醒它的那次 cancel 会空转，它会照旧阻塞整个超时。
 *    代价与取舍写在 `channel.c` 的 `nt_channel_abort()` 注释里 —— 这里写出来是为了
 *    别让调用方以为它是 100% 的。
 *
 * ⚠️ 本函数**不碰 ICE 连接** —— 串流期间 video/audio/control 三条正被 stream 层
 *    按裸指针使用，从另一个线程断开它们是 UAF。停在 ICE 等待上的调用由随后的
 *    `nt_channel_destroy()` 处理。
 *
 * ⚠️ 本函数不是 destroy 的替代品：调过之后这条通道就废了（新调用一律拒），
 *    必须再调 `nt_channel_destroy()` 才会释放。幂等，可以连调两次。
 *
 * @param ch  Channel handle.
 */
NT_API void nt_channel_abort(nt_channel_t *ch);

/**
 * Destroy the channel: stop keepalive, disconnect video/audio/control ICE,
 * (if owned) disconnect signaling, free the handle.
 *
 * 对下面 5 个长调用，本函数负责把在飞的那一个叫醒、并**等它返回之后才 free**：
 *     nt_channel_connect / _request / _wait_connection / _wait_phase2 /
 *     _report_rtsp_done
 * 它们会拿到 `NT_ERR_ABORTED`（-11）。借来的 signaling（borrowed_signaling）
 * **不会被销毁**，只会在确有在飞调用时被"取消在飞等待"——那会重置这条信令
 * 连接（下一次调用自动重连）。
 *
 * ⚠️ 两条仍在调用方这边：
 *   1. **短调用**（poll / get_* / send_*）不在那个名单里，见上面的「并发」一节；
 *   2. **不要在由那 5 个长调用触发的回调里调本函数**（会自等：销毁方自己也在
 *      计数里）。keepalive 线程触发的回调不受影响。
 */
NT_API void nt_channel_destroy(nt_channel_t *ch);

#ifdef __cplusplus
}
#endif

#endif /* CHANNEL_H */
