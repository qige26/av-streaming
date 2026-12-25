/*
 * nt_api_internal.h - Declarations that used to sit in the public headers
 *                     but have no consumer outside this library.
 *
 * ── 这个文件为什么存在（2026-09-30 P1.5，SPEC §7.2 #2 的落地）──
 *
 * `nat_traverse` 的公开头过去是**"实现能写出来的东西"**，不是**"接入方需要的东西"**：
 * `nat_traverse.h` 把整套裸 ICE 原语（create/connect/gather/set_remote/wait_…）
 * 摆在外面，`signaling_client.h` 把 coordinator 的私有消息名（`nat_type_exchange`、
 * `port_prediction`、`connection_ready`…）编码进了函数名。
 * 实测（2026-09-30，逐符号 grep 两个仓库的产品代码 / tests / tools）：
 *
 *   - `nat_traverse.h` 的 13 个 ICE 原语里，**只有一个**（`nt_gather_candidates`）
 *     被产品代码调用；其余 12 个的调用方全在 `channel.c` 里 —— 即**库自己**。
 *   - `signaling_client.h` 的 29 个函数里，产品代码只用 **10** 个。
 *
 * 这些被移过来的东西**不是死代码**：`channel.c` / `heartbeat.c` 靠它们跑。
 * 它们是**机制**，不是**接口**。放在公开头里要付出真实的代价：
 * 每一个都要进导出集（`-DNAT_TRAVERSE_SHARED=ON` 时 105 个符号）、
 * 都要被当成"承诺过的 ABI"、都要被第三方当成"可以调"。
 *
 * ── 使用约定 ──
 *
 *   - 🔴 **本文件里的声明一律不带 `NT_API`。** 这是刻意的：共享构建下
 *     `C_VISIBILITY_PRESET hidden`（GCC）与"必须显式 dllexport"（MSVC）
 *     都只放行带 `NT_API` 的声明，所以这里的符号**不会进导出表**。
 *     给它们加 `NT_API` 会让 P1 那次"导出集与标注 1:1"的校验失效。
 *   - 它由 `nat_traverse_internal.h` 统一引入，库内的 .c 不必各自 include。
 *   - 库外的使用者（`tests/`、`tools/nat_test/`）可以显式加
 *     `nat_traverse/src` 到 include 路径来用 —— 上游测试一直是这么做的
 *     （见 game-anywhere 的 `tests/CMakeLists.txt` 里 `test_loopback` 那条）。
 *     这是**有意的**：测试要能测到机制，而机制不必因此变成公开承诺。
 */
#ifndef NT_API_INTERNAL_H
#define NT_API_INTERNAL_H

#include "nat_traverse.h"
#include "signaling_client.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════════════
 *  一、裸 ICE 原语（原 nat_traverse.h）
 * ═══════════════════════════════════════════════════════════════════
 *
 * 调用方只有 `channel.c`。产品（pitcher / catcher / Android）从不直接建
 * `nt_connection_t` —— 它们拿的是 `nt_channel_get_*_conn()` 返回的**非拥有**
 * 句柄，用一个 `nt_send`/`nt_recv` 就够。
 */

/** STUN probe result. 只有 nt_stun_probe 用它。 */
typedef struct {
    char mapped_addr[64];      /* "1.2.3.4:51234" */
    nt_nat_type_t nat_type;
} nt_mapped_addr_t;

/**
 * Create a connection handle without gathering candidates.
 * Use this when you need to configure TURN or set remote description
 * BEFORE gathering (e.g., the server side in ICE).
 * After configuration, call nt_gather_connection_candidates() to start gathering.
 * @return Connection handle, or NULL on failure.
 */
nt_connection_t *nt_create_connection(void);

/**
 * @brief 临时把这条连接的收包**改为丢弃**（并排空已排队的报文）。
 *
 * 用途：一段会话结束、下一段还没开始的窗口。ICE 隧道在这个窗口里是**保活**的
 * （给 session_resume 用），对端仍会持续发 —— 不丢的话，队列会被上一段的残留
 * 灌满，而且**下一段会话会收到那些残留**。
 *
 * 生命周期由 `nt_recv` 自己结束：谁开始收，谁就把它复位。见 `ice_agent.c` 里的
 * `nt_connection_set_recv_discard` / `on_recv` / `nt_recv` 三处注释。
 *
 * @param conn 连接；NULL 安全（直接返回）。
 * @param on   非 0 = 丢弃并排空；0 = 恢复排队。
 */
void nt_connection_set_recv_discard(nt_connection_t *conn, int on);

/**
 * Create a connection handle without gathering candidates.
 * Use this when you need to set remote description BEFORE gathering
 * (e.g., the controlled/answerer side in ICE).
 * Call nt_gather_connection_candidates() after setting remote description.
 * @return Connection handle, or NULL on failure.
 */
nt_connection_t *nt_connect_no_gather(void);

/**
 * Gather ICE candidates for an existing connection.
 * Call this after nt_connect_no_gather + nt_set_remote_description.
 * @param conn  Connection handle.
 * @return NT_OK on success.
 */
int nt_gather_connection_candidates(nt_connection_t *conn);

/**
 * Configure TURN relay on an existing connection.
 * Call this BEFORE nt_gather_connection_candidates().
 * @param conn          Connection handle.
 * @param turn_server   TURN server address "host:port".
 * @param turn_username TURN username.
 * @param turn_password TURN password.
 * @return NT_OK on success.
 */
int nt_configure_turn(nt_connection_t *conn,
                      const char *turn_server,
                      const char *turn_username,
                      const char *turn_password);

/**
 * Set the remote description (SDP) for the connection.
 * @param conn  Connection handle.
 * @param sdp   Remote SDP string.
 * @return NT_OK on success.
 */
int nt_set_remote_description(nt_connection_t *conn, const char *sdp);

/**
 * @brief SO-02：只应用对端 SDP 的**元数据**（ufrag/pwd 等），**不应用候选行**。
 *
 * 用途：answerer（controlled）必须在 gather 之前确定角色，但又不能让对端候选
 * 提前建 pair —— 那会把本地 gather 的 STUN/TURN 请求挤到 50 ms pacing 队列的后面
 * （实测 250 ms vs 62 ms）。调用顺序：
 *
 *     nt_set_remote_description_metadata(conn, peer_sdp);
 *     nt_gather_connection_candidates(conn);
 *     nt_wait_gathering_done(conn, …);
 *     nt_add_remote_candidates(conn, peer_sdp);
 *     nt_set_remote_gathering_done(conn);
 *
 * @param conn Connection handle.
 * @param sdp  Remote SDP（原样传即可，候选行会被跳过）。
 * @return NT_OK on success.
 */
int nt_set_remote_description_metadata(nt_connection_t *conn, const char *sdp);

/**
 * @brief SO-02：把对端 SDP 里的候选行逐条应用（在本地 gather 完成之后调用）。
 * @param conn Connection handle.
 * @param sdp  Remote SDP（原样传即可，非候选行会被跳过）。
 * @return NT_OK on success.
 */
int nt_add_remote_candidates(nt_connection_t *conn, const char *sdp);

/**
 * @brief SO-02 的纯字符串件：复制 `sdp`，丢掉所有 `a=candidate:` 与
 *        `a=end-of-candidates` 行（后者是"候选集合结束"标记，会提前把
 *        libjuice 的 remote 置为 finished，使后续补候选全部被拒）。
 *
 * 单独暴露**只为可测**（`tests/test_deferred_remote_candidates.c` 用它钉住
 * "候选行真的被拿掉、其它行逐字保留、溢出必须报错"）。业务代码只经由
 * `nt_set_remote_description_metadata` 使用它。
 *
 * @return NT_OK；缓冲区不够（含终止符）时 NT_ERR_INVALID 且不保证 `out` 内容。
 */
int nt_sdp_metadata_only(const char *sdp, char *out, size_t out_size);

/**
 * Signal that remote candidate gathering is complete.
 * @param conn  Connection handle.
 * @return NT_OK on success.
 */
int nt_set_remote_gathering_done(nt_connection_t *conn);

/**
 * Wait for local candidate gathering to complete.
 * Call this after nt_gather_connection_candidates() and BEFORE
 * nt_get_local_description() to ensure the SDP includes srflx/relay candidates.
 * @param conn       Connection handle.
 * @param timeout_ms Maximum wait time in milliseconds.
 * @return NT_OK if gathering done, NT_ERR_TIMEOUT if timed out.
 */
int nt_wait_gathering_done(nt_connection_t *conn, uint32_t timeout_ms);

/**
 * Get the local SDP description (to send to remote peer).
 * @param conn    Connection handle.
 * @param buffer  Output buffer.
 * @param size    Buffer size.
 * @return NT_OK on success.
 */
int nt_get_local_description(nt_connection_t *conn, char *buffer, size_t size);

/**
 * Wait for the connection to be established.
 * @param conn       Connection handle.
 * @param timeout_ms Maximum wait time in milliseconds.
 * @return NT_OK if connected, NT_ERR_TIMEOUT if timed out, NT_ERR_ICE if failed.
 */
int nt_wait_connected(nt_connection_t *conn, uint32_t timeout_ms);

/**
 * Get the connection mode (IPv6, IPv4 P2P, TURN).
 * Only valid after nt_wait_connected succeeds.
 * @param conn  Connection handle.
 * @return Connection mode.
 */
nt_conn_mode_t nt_get_conn_mode(nt_connection_t *conn);

/**
 * Check if a connection is still healthy (connected and not failed).
 * @param conn  Connection handle.
 * @return 1 if healthy, 0 if disconnected/failed or NULL.
 */
int nt_connection_is_connected(nt_connection_t *conn);

/**
 * Send a STUN Binding Request to discover NAT-mapped address.
 *
 * 保留为**内部件**而不是删掉：它在原项目的 `tests/test_stun.c` 与
 * `tests/test_candidate_nat_type.c` 里有真实用例（恢复测试时会带回来），
 * 是 STUN 路径唯一能单独测到的入口。
 *
 * @param stun_server  "host:port" string.
 * @param out          Output mapped address and NAT type.
 * @return NT_OK on success.
 */
int nt_stun_probe(const char *stun_server, nt_mapped_addr_t *out);

/* ═══════════════════════════════════════════════════════════════════
 *  二、信令内部件（原 signaling_client.h）
 * ═══════════════════════════════════════════════════════════════════
 *
 * 产品代码只用 `signaling_client.h` 里留下的那 10 个。下面这些由
 * `channel.c` / `heartbeat.c` 驱动 —— 它们是**会话编排的实现细节**，
 * 不是接入方的接口。典型例子：`nt_signaling_send_session_start`
 * 这个名字把 coordinator 的 `session_start` 消息暴露成了公开 API，
 * 而真正该由接入方决定的是"开始/停止串流"，那是 `nt_channel_*` 的层次。
 */

/** Heartbeat data for status reporting. */
typedef struct {
    const char *machine_id;
    const char *display_name;  /* user-defined machine name (optional, can be NULL) */
    const char *status;        /* "idle", "busy", "offline" */
    float       cpu_usage;     /* 0.0 - 100.0 */
    float       gpu_usage;     /* 0.0 - 100.0 */
    float       mem_usage;     /* 0.0 - 100.0 */
    int         network_rtt_ms;
} nt_heartbeat_t;

/* ── Signaling poll events (non-blocking message dispatch) ── */

#define NT_SIG_EVENT_NOTHING            0  /* no message available */
#define NT_SIG_EVENT_HEARTBEAT_ACK      1  /* heartbeat_ack received (handled internally) */
#define NT_SIG_EVENT_SESSION_STOP_NOTIFY 2 /* session_stop_notify from coordinator */
#define NT_SIG_EVENT_PEER_DISCONNECTED  3  /* peer_disconnected from coordinator: full teardown */
/* 2026-10-29（SB-03）：排空时撞上一条**会话建立**消息（`session_assigned` /
 * `candidates_exchange` / `session_resume`），已**存下**（不再丢弃）。
 * 下一次 `nt_signaling_wait_candidates` 会先取它 —— 见 signaling_client.c 的
 * `pending_session_msg`。 */
#define NT_SIG_EVENT_SESSION_PENDING    4
#define NT_SIG_EVENT_CLOSED             -1 /* WebSocket closed */
#define NT_SIG_EVENT_ERROR              -2 /* read error */

/**
 * Connect to coordinator and register as a peer.  (One-step form; the
 * persistent form used by the products is nt_signaling_create + _open.)
 */
nt_signaling_t *nt_signaling_connect(const char *coordinator_url,
                                     const char *role,
                                     const char *id,
                                     const nt_candidates_t *local);

/**
 * Drain (non-blocking read and discard) all queued messages from the WebSocket.
 *
 * ⚠️ **它把推送事件也一并丢掉。** `peer_disconnected` / `session_stop_notify`
 *    在 drain 里和普通陈旧消息没有区别 —— 读到就 `free`。
 *    ⇒ **不要在"马上要等一条消息"之前用它**。要保留推送事件请改用
 *    `nt_signaling_poll_events()`（channel.c 的客户端等待路径已改为 poll_events）。
 */
void nt_signaling_drain(nt_signaling_t *sig);

/**
 * Non-blocking poll: read and dispatch all queued signaling messages.
 * Returns the highest-priority event seen.
 * @return Event code (NT_SIG_EVENT_*).
 */
int nt_signaling_poll_events(nt_signaling_t *sig);

/**
 * Request a session (client mode).
 * @param sig         Signaling handle.
 * @param target_id   Target server ID, or NULL for any.
 * @return NT_OK on success.
 */
int nt_signaling_request_session(nt_signaling_t *sig, const char *target_id);

/**
 * Wait for remote candidates from the coordinator (blocking).
 * @param ignore_session_push  1 = consume (and ignore) session-scoped push
 *        events (`peer_disconnected` / `session_stop_notify`) that belong to
 *        the **previous** pairing. Server (pitcher) passes 1: it waits for any
 *        client, so a released previous pairing is not a failure. Client
 *        (catcher) passes 0: the peer leaving means the request cannot succeed.
 * @return NT_OK if candidates received, NT_ERR_TIMEOUT on timeout.
 */
int nt_signaling_wait_candidates(nt_signaling_t *sig,
                                 nt_candidates_t *out_remote,
                                 const char **out_session,
                                 uint32_t timeout_ms,
                                 int ignore_session_push);

/** Send local SDP to coordinator (non-blocking). */
int nt_signaling_send_sdp(nt_signaling_t *sig, const char *local_sdp);

/** Receive peer's SDP from coordinator (blocking). */
int nt_signaling_recv_sdp(nt_signaling_t *sig,
                          char *out_peer_sdp, size_t peer_sdp_size,
                          uint32_t timeout_ms);

/** Send local SDP with channel identifier ("video" / "audio" / "control"). */
int nt_signaling_send_sdp_ch(nt_signaling_t *sig, const char *local_sdp,
                             const char *channel);

/** Receive peer's SDP for a specific channel (blocking). */
int nt_signaling_recv_sdp_ch(nt_signaling_t *sig,
                             char *out_peer_sdp, size_t peer_sdp_size,
                             const char *channel, uint32_t timeout_ms);

/** Wait for hole_punch_ready signal from coordinator (blocking). */
int nt_signaling_wait_ready(nt_signaling_t *sig, uint32_t timeout_ms);

/** Notify coordinator of hole punch result. */
int nt_signaling_report_result(nt_signaling_t *sig, const char *session_id,
                               int success, const char *mode, uint32_t rtt_ms);

/** Send heartbeat to coordinator (Sunshine status reporting). */
int nt_signaling_send_heartbeat(nt_signaling_t *sig, const nt_heartbeat_t *hb);

/** Get TURN credentials received from coordinator. */
int nt_signaling_get_turn(nt_signaling_t *sig,
                          char *turn_server, size_t server_len,
                          char *turn_user, size_t user_len,
                          char *turn_pass, size_t pass_len);

/** Report RTSP handshake complete to coordinator (Phase 2). */
int nt_signaling_report_rtsp_done(nt_signaling_t *sig, const char *session_id,
                                  int audio_port, int control_port);

/**
 * ST-22（2026-10-27）：向协调器宣告"本端已就绪，可以下会话"。
 *
 * 🔴 唯一调用点是 `signaling_client.c` 的 `wait_candidates_locked()` ——
 *    必须紧跟在 `signaling_ensure_connected()` 之后、进入阻塞读之前。
 *    它的正确性完全依赖这个位置（排空已做完、会话消息只会落在等待开始之后），
 *    所以**不要**从宿主（`nat_server.cpp`）直接调它。
 *
 * 空操作：非 server 角色、或协调器的 register_ack 未声明支持该门控（老 LC）。
 * 返回 NT_ERR_NETWORK 时调用方**不得**进入等待。
 */
int nt_signaling_send_pitcher_ready(nt_signaling_t *sig);

/**
 * SB-03 第 2 步（2026-10-30）：撤回"可下会话"状态。
 *
 * 🔴 唯一调用点是 `channel.c` 的 `server_wait_connection()`：`wait_candidates`
 *    返回后、结果不是 `NT_ERR_TIMEOUT` / `NT_ERR_ABORTED` 时。TIMEOUT 时 worker
 *    会立刻重新进入等待（重发 `pitcher_ready`），不发这条。
 *
 * 空操作：非 server 角色、或协调器未声明 `not_ready_signal`（老 LC）。
 * **best-effort**：连不上直接返回 `NT_ERR_NETWORK`，不重连、调用方不看返回值。
 */
int nt_signaling_send_pitcher_not_ready(nt_signaling_t *sig);

/** Get the conv_id from the last session_assigned message. */
uint32_t nt_signaling_get_conv_id(nt_signaling_t *sig);

/* nt_signaling_send_session_start 已升公开 API（续播段记账消费者需要链接它），
 * 声明单一出处 = include/signaling_client.h。 */

/** Send session_stop to coordinator. */
int nt_signaling_send_session_stop(nt_signaling_t *sig, const char *machine_id,
                                   const char *reason);

/* ═══════════════════════════════════════════════════════════════════
 *  三、channel 的进程级候选缓存（内部件）
 * ═══════════════════════════════════════════════════════════════════
 *
 * `nt_channel_connect()` 懒采集一次候选并缓存；而产品在 `nt_signaling_open()`
 * 之前**已经采集过一遍**（`register` 消息里带的就是那一份）。
 * ST-23：把调用方那一份灌进缓存 ⇒ 通道侧不再采集第二次。
 *
 * 🔴 为什么这不是"省一次可有可无的工作"：第二次采集落在冷启关键路径上
 * （`register` 之后、第一次 `wait_candidates` 之前），而单次采集的耗时
 * **不只有 `stun_probe_once()` 那 5s 上限** —— 它末尾的 `juice_destroy()`
 * 会 join libjuice 的解析线程，那个 `getaddrinfo` 没有超时。冷启的
 * diskless 机器上 DNS 可能还没起来（见 `candidate.c` 的 stun_probe_once）。
 *
 * 注意：它们**不带 NT_API**，不进导出表（理由见本文件开头）。
 */
void nt_channel_cache_seed(const nt_candidates_t *candidates);

/** 只读诊断/测试入口：返回 1 表示缓存有效，并把内容拷到 out（可为 NULL）。 */
int nt_channel_cache_peek(nt_candidates_t *out);

/**
 * Set a callback for heartbeat_ack RTT measurement.
 * Called by the heartbeat module to register its RTT tracking callback.
 */
void nt_signaling_set_heartbeat_ack_callback(nt_signaling_t *sig,
    void (*cb)(uint32_t rtt_ms, void *user_data), void *user_data);

/** Mark the heartbeat send time for RTT measurement. */
void nt_signaling_mark_heartbeat_sent(nt_signaling_t *sig);

#ifdef __cplusplus
}
#endif

#endif /* NT_API_INTERNAL_H */
