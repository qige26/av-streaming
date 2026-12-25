/*
 * signaling_client.h - Coordinator signaling client (**public subset**)
 *
 * Connects to the coordinator server via WebSocket, registers this peer,
 * and exposes the pairing / discovery / session awaits a host application
 * actually needs.
 *
 * ═══════════════════════════════════════════════════════════════════
 *  这是**公开子集**：只含宿主真正用到的 10 个函数。
 * ═══════════════════════════════════════════════════════════════════
 *
 * 其余函数（名字直接对应 coordinator 的私有消息，如 `connection_ready` /
 * `session_start`）只被库自己（channel / heartbeat）或测试与联调工具用到，
 * 已移入 `src/nt_api_internal.h`。
 * **判据是"删掉它，宿主还能不能编过"**，不是"看起来像不像内部"。
 *
 * 📌 本库**不做**抽象信令接口：只有一个信令实现（这个 coordinator 协议），
 *    给单实现做 vtable 只会多出一层所有权问题。
 *
 * 本文件的 10 个按生命周期分三段：建立（create/open/set_reconnect_enabled）、
 * 查询（is_connected/list_machines/check_pairing）、收尾（disconnect/
 * cancel_waits），加上两条会话动作（send_pairing_release / wait_start_phase2）。
 */
#ifndef SIGNALING_CLIENT_H
#define SIGNALING_CLIENT_H

#include "nat_traverse.h"
#include "nt_export.h"

/* 🔴 C++ 消费者**直接 include 本文件即可**，不需要自己包 `extern "C"`
 *    —— 守卫就在下面。少了它，这些函数会被声明成 C++ 链接，
 *    链接期全部报 `LNK2019 无法解析的外部符号`，且符号名是改写过的
 *    （`?nt_signaling_create@@YA…`），看起来像"库里根本没这个函数"。 */
#ifdef __cplusplus
extern "C" {
#endif

/* Opaque signaling handle */
typedef struct nt_signaling nt_signaling_t;

/* ═══════════════════════════════════════════════════════════════════
 *  线程契约
 * ═══════════════════════════════════════════════════════════════════
 *
 * 🔴 **一条信令连接 = 一个读线程。**
 *   所有**阻塞接收** API 都由调用线程直接 ws_recv_text 读同一条 socket：
 *     本文件：_wait_start_phase2 / _list_machines / _check_pairing
 *     内部件：_recv_sdp / _recv_sdp_ch / _wait_ready / _wait_candidates
 *             （见 src/nt_api_internal.h）
 *   两个线程同时调它们，**帧状态（buf_pos/buf_len）会互相踩**，并且各自会
 *   丢弃"不属于自己类型"的消息 —— 表现为一方的消息被另一方吃掉、双方各自
 *   等满超时。⇒ **同一个句柄上的阻塞接收调用必须由调用方串行化。**
 *
 * ✅ 这条契约有运行期探针（`ws_client.c` 的 `ws_recv_text`）：只要有**两个线程
 *   同时读同一个 `ws_client_t`**，日志里就会出现
 *   `ws: **两个线程同时在读同一条连接**`。它是**检测器不是锁** —— 故意不加锁：
 *   持锁会把 payload 读超时扩散到所有 recv。
 *   ⇒ **看到这行 = 有调用方违约**，去查谁起了第二个读线程。
 *
 * ✅ 发送侧是安全的：ws_client 内部有 send_mutex 串行化所有 ws_send_text，
 *    所以 `nt_signaling_send_pairing_release` 等可以从任意线程调。
 * ✅ nt_signaling_is_connected 只是读标志位，任意线程可调。
 *
 * ── 销毁 ──
 *   nt_signaling_disconnect 的停止顺序是：
 *      ① 置 aborted（新调用不再进入）
 *      ② ws_shutdown(ws)   —— 打断停在 recv 上的线程，**不释放 fd 号**
 *      ③ 广播条件变量
 *      ④ **等所有在飞的等待退出**（计数归零）
 *      ⑤ 才 ws_close + destroy + free
 *   ⇒ **「销毁时另一个线程正阻塞在接收 API 里」这一种，由库负责**：
 *     那条线程会**立刻**返回 `NT_ERR_ABORTED`（-11），不会 UAF。
 *
 *   🔴 **但下面两条仍然是调用方的责任**（上面这套只把窗口压到微秒级，
 *      没有、也不可能消除它）：
 *     1. **销毁开始之后不得再发起新调用。** `aborted` 标志长在正要被释放的
 *        对象里 —— 一个在 free 之后才进入的调用，读到的还是那块已释放的内存。
 *     2. **销毁前必须先 `nt_heartbeat_stop()`。** 发送路径（`nt_signaling_send_*`）
 *        没有登记进那个计数；心跳线程正卡在 `send`/重连里时销毁它，仍会 UAF。
 *
 *   ⚠️ **已知边界（未修）**：连接建立那一段**不可打断**。
 *      `ws_connect()` 里 `sig->ws` 还是 NULL（`ws_shutdown` 无从下手），
 *      而握手读循环是裸 `recv`、**没有任何超时** ⇒ 对端接受 TCP 却不回升级
 *      响应时，第 ④ 步会一直等下去。
 *
 * ── 重连与所有权 ──
 *   只有 reconnect_enabled=1 的 persistent signaling 会自愈重连；一步式的
 *   nt_signaling_connect（已移入内部件）建出来的不会。
 *   所有返回的 nt_signaling_t* 由调用方拥有，用 nt_signaling_disconnect 释放；
 *   但作为 nt_channel_config_t.borrowed_signaling 交给 channel 时，
 *   channel 不拥有它（见 channel.h 的同名字段）。
 *
 *   🔴 **自愈重连会换掉底层 socket**：换的时候旧 socket 先被 `ws_shutdown`、
 *      交给"最后一个离开的等待者"关闭，所以**停在那条旧 socket 上的等待会立刻
 *      返回错误**（`NT_ERR_NETWORK` / `NT_ERR_TIMEOUT`），而不会自动续到新连接上。
 *      **本库不保证等待能跨过一次重连。**
 */

/* ── 建立 ── */

/**
 * Create an empty signaling handle (no connection yet).
 * Use nt_signaling_open() to connect it yourself, or hand it to a channel as
 * nt_channel_config_t.borrowed_signaling and let nt_channel_connect() drive it.
 * Caller must call nt_signaling_disconnect() to free.
 */
NT_API nt_signaling_t *nt_signaling_create(void);

/**
 * Connect an existing signaling handle to the coordinator.
 * Can be called on a handle from nt_signaling_create().
 * On success the handle is connected and registered.
 * @return NT_OK on success, NT_ERR_NETWORK on failure.
 */
NT_API int nt_signaling_open(nt_signaling_t *sig, const char *coordinator_url,
                      const char *role, const char *id,
                      const nt_candidates_t *local);

/**
 * Enable or disable internal auto-reconnect.
 * When enabled, send/recv failures trigger an automatic reconnect
 * on the next API call (synchronous, transparent to caller).
 * Only meaningful for persistent signaling handles.
 */
NT_API void nt_signaling_set_reconnect_enabled(nt_signaling_t *sig, int enabled);

/* ── 查询 ── */

/**
 * Check whether the signaling WebSocket is currently connected.
 * Returns 1 if connected and registered, 0 otherwise.
 */
NT_API int nt_signaling_is_connected(nt_signaling_t *sig);

/**
 * 读取协调器下发的**配对状态**（`pairing_state`，S2 / 2026-10-23）。
 *
 * 用途：pitcher 把它连同 `streaming` 写进本地服务状态文件
 * （`C:\ProgramData\Pitcher\pitcher-state.json`），agent 读取后随心跳上报；
 * 水位用 `busy = reserved ∨ streaming`，配对窗口因此不会被关机。
 *
 * 🔴 **`reserved` 有 180s max-age**：协调器每 60s 重发一次，单次丢失可在 180s 内
 *    恢复；超过 180s 没收到新消息 ⇒ 本函数返回的 `reserved` 为 0（文件里也别再写 true）。
 *    max-age 用的是**本端接收时刻**（`pal_get_tick_ms()` 的单调时钟），
 *    **不用**协调器的 `ts`（跨机时钟可能偏）。
 *
 * 🔴 **`registered` 与 `reserved` 是两件事**：信令断开（`connected=0`）只让
 *    `registered` 变 0，**不清 reserved** —— 那条连接可能只是断了，配对还在。
 *    reserved 只由 `peer_disconnected`、协调器显式 `reserved:false`、或 max-age 清。
 *    ⚠️ `peer_disconnected` 有**两条**消费路径：阻塞等待的 `check_push_event()`
 *    与普通轮询的 `poll_events_locked()` —— 两条都清（ST-21，2026-10-27 补齐后者）。
 *
 * @param sig            Signaling handle.
 * @param reserved       Output: 1 = 当前处于「已配对、可能未开始串流」窗口。
 * @param pairing_id     Output buffer（可 NULL）。
 * @param pairing_id_len Size of pairing_id.
 * @param seen_tick_ms   Output: 最近一次收到 `pairing_state` 的 `pal_get_tick_ms()`
 *                       时刻（0 = 从没收到过）。诊断用，与 max-age 同一原点。
 * @param registered     Output: 1 = WS 已连接并注册。
 * @return NT_OK；NT_ERR_INVALID = sig 为 NULL。
 */
NT_API int nt_signaling_get_pairing_state(nt_signaling_t *sig,
                                          int *reserved,
                                          char *pairing_id, size_t pairing_id_len,
                                          uint64_t *seen_tick_ms,
                                          int *registered);

/**
 * Read the most recent coordinator `error` message seen on this handle.
 *
 * 🔴 **为什么需要它**：协调器的 `error` 是 `{type, code, message}`
 *    （`coordinator/protocol.go` 的 ErrorMsg），而本库的 6 处 error 分支一律
 *    `return NT_ERR_INVALID`(-1) —— **三种语义相反的失败在调用方那里长得一样**：
 *      · `code 404`「尚未申请到机器」   ⇒ 先 list_machines 触发 acquire 再重试；
 *      · `code 504`（acquire 失败/超预算）⇒ **不得重试**（重试 = 再冷启一台机器）；
 *      · 而 `channel.c` 的 "session_resume without existing video connection"
 *        同样是 -1，处置却是"拆通道、退回全量 ICE"。
 *    没有这个读取口，调用方只能靠猜（libcatcher 正是因此才加的它）。
 *
 * ⚠️ **粘性**：读它**不会清空** —— 同一条 error 会在多个等待点被反复看到，
 *    清空式会让第二次读到"没有错误"。只在**注册成功**（= 一次全新连接）时清零。
 * ⚠️ **不改变任何既有返回值**：那 6 处仍然返回 `NT_ERR_INVALID`。
 *
 * @param sig         Signaling handle.
 * @param out_code    Output: coordinator's `code` (0 if the message carried none).
 * @param out_msg     Output buffer for the message text (optional, may be NULL).
 * @param out_msg_len Size of out_msg.
 * @return 1 = 有值（输出已写）；0 = 从未收到过 error（**输出未被触碰**）。
 */
NT_API int nt_signaling_last_error(nt_signaling_t *sig, int *out_code,
                                   char *out_msg, size_t out_msg_len);

/**
 * Machine entry returned by nt_signaling_list_machines().
 */
typedef struct {
    char machine_id[64];
    char display_name[128];
    char status[16];         /* "online", "offline" */
    int  occupied;           /* 1 if currently paired with a catcher */

    /* ── 平台模式的「开机中」标记 ──
     *
     * 🔴 booting 是**展示用**标记，不是**禁用判据** —— 条目仍可点，
     * 点击后进入会话阶段等待，开机失败由协调器发来的 error 提前中断。
     *
     * 🔴 status 仍报 "online"：宿主普遍把非 online 一律判为离线，
     * 给 status 加第三个值会让条目在 UI 上直接变成离线。 */
    int  booting;            /* 1 = 该机器正在开机 */
    int  eta_seconds;        /* 预计剩余秒数；⚠️ 仅供参考，不得当截止时间；0 = 未知 */
    char request_id[64];     /* 平台 acquire 的关联 ID，纯诊断用 */
} nt_machine_entry_t;

/**
 * Query the coordinator for registered machines (catcher only).
 * Sends list_machines, waits for machine_list response.
 *
 * 🔴 **返回值是三态，调用方必须把「查不到」与「确实没有」分开**：
 * 把失败也当成"空列表"，会让宿主的「不在列表里 = 已失效 ⇒ 删掉」逻辑
 * 抹掉用户已保存的主机列表 —— 而且一次超时就够。
 *
 * @param sig           Signaling handle (must be connected and registered).
 * @param out           Output array for machine entries.
 * @param max_entries   Maximum number of entries to return.
 * @param timeout_ms    Timeout in milliseconds.
 * @return >0 = 台数；
 *         0 = **查询成功，但池里确实一台都没有**（`out` 未被写入）；
 *         <0 = **查询失败**（NT_ERR_*：连接不可用 / 发送失败 / 超时 / 连接关闭 /
 *              协调器回 error / 响应里的 machines 字段无法识别）。`out` 同样未被写入。
 *         🔴 **失败（<0）时不得据此清理本地已保存的机器列表** —— 那会把「查不到」
 *            误当成「确实没有」。
 */
NT_API int nt_signaling_list_machines(nt_signaling_t *sig,
                               nt_machine_entry_t *out, int max_entries,
                               uint32_t timeout_ms);

/**
 * Result of a pairing_check query to the coordinator.
 */
typedef struct {
    int  paired;            /* 1 if currently paired with a server, 0 otherwise */
    char server_id[64];     /* paired server's machine_id (valid only when paired==1) */
    char pairing_id[64];    /* current pairing ID (valid only when paired==1) */
} nt_pairing_status_t;

/**
 * Query the coordinator for current pairing status (side-effect-free read).
 *
 * Sends pairing_check and waits for pairing_check_ack.
 * Unlike list_machines, this does NOT trigger auto-assignment when no
 * pairing exists — it is a pure read of coordinator's internal state.
 *
 * Internally calls signaling_ensure_connected() to trigger WebSocket
 * reconnect if needed, so this also serves as a connectivity check.
 *
 * @param sig         Signaling handle (must be open, reconnect-enabled).
 * @param out         Output: pairing status filled by this call.
 * @param timeout_ms  Timeout in milliseconds for the request-response round-trip.
 * @return NT_OK on success, NT_ERR_NETWORK on connection error, NT_ERR_TIMEOUT on timeout.
 */
NT_API int nt_signaling_check_pairing(nt_signaling_t *sig,
                               nt_pairing_status_t *out,
                               uint32_t timeout_ms);

/* ── 会话动作 ── */

/**
 * Send pairing_release to coordinator (catcher only).
 * Releases the machine reservation for both pitcher and catcher.
 * @param sig        Signaling handle.
 * @param pairing_id The pairing ID to release.
 * @return NT_OK on success.
 */
NT_API int nt_signaling_send_pairing_release(nt_signaling_t *sig, const char *pairing_id);

/**
 * Send session_start to coordinator (best-effort, any role).
 *
 * 消费者：libcatcher 的「信令重连重放」（续播段记账，2026-11-13）—— LC 重启后
 * catcher 补发一条 session_start，让新协调器实例把恢复后的那段流记成一场
 * 新台账会话（契约《串流会话监控与计费对接方案》§5.3 续播段）。
 * channel.c 的 nt_channel_send_session_start 在 client 角色下发的是 **client_id**
 * （那套线上惯例），不适合点名场景，所以这里暴露直发口：machine_id 由调用方给
 * （点名对端机器）。
 *
 * 🔴 best-effort：**不重连**（同 send_pitcher_not_ready）；未连接 ⇒ NT_ERR_NETWORK。
 * 线程安全：ws_client 内部 send_mutex 串行化，任意线程可调。
 *
 * @param sig         Signaling handle (must be open and connected).
 * @param machine_id  The peer machine id to name in the message.
 * @return NT_OK on success, NT_ERR_NETWORK when not connected.
 */
NT_API int nt_signaling_send_session_start(nt_signaling_t *sig, const char *machine_id);

/**
 * Wait for start_phase2 message from coordinator (Phase 2).
 * This message tells Moonlight to start audio+control ICE.
 * @param sig           Signaling handle.
 * @param out_audio     Output: audio port.
 * @param out_control   Output: control port.
 * @param timeout_ms    Timeout in milliseconds.
 * @return NT_OK on success.
 */
NT_API int nt_signaling_wait_start_phase2(nt_signaling_t *sig,
                                   int *out_audio, int *out_control,
                                   uint32_t timeout_ms);

/* ── 收尾 ── */

/**
 * Disconnect from coordinator and free the handle.
 *
 * This **waits for any in-flight blocking wait to leave** before freeing
 * (see the 销毁 section at the top of this header).  Those threads return
 * NT_ERR_ABORTED (-11) from their wait — not NT_ERR_TIMEOUT, not
 * NT_ERR_CLOSED.  It does NOT wait for concurrent *sends*, so
 * nt_heartbeat_stop() must already have been called.
 */
NT_API void nt_signaling_disconnect(nt_signaling_t *sig);

/**
 * Cancel any in-flight blocking wait on this handle, **without destroying it**.
 *
 * Needed by nt_channel_destroy() when the channel is *borrowing* this signaling
 * (nt_channel_config_t.borrowed_signaling — the normal shape on catcher /
 * Android / pitcher): the channel may not free a handle it does not own, but
 * its own in-flight call is parked on the socket.
 *
 * What it does — and this is deliberately destructive to the *connection*:
 *   1. shuts down the current socket's read direction (the blocked wait returns);
 *   2. refuses to reconnect **until every in-flight wait has left**
 *      (otherwise a caller woken mid-function would reconnect and block again,
 *      and the destroying side would wait out a whole timeout);
 *   3. afterwards the handle is usable again — the next call reconnects
 *      (all three platforms enable reconnect).
 *
 * 🔴 Side effect to be aware of: this resets the **shared** connection.  Any
 * other in-flight call on the same handle (e.g. catcher's machine-list query,
 * a heartbeat send) is interrupted too.  So call it only when there really is
 * something in flight — nt_channel_destroy() checks its own counter first.
 *
 * No-op when nothing is in flight, and when the handle is already being
 * destroyed (nt_signaling_disconnect does the same thing plus the teardown).
 */
NT_API void nt_signaling_cancel_waits(nt_signaling_t *sig);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SIGNALING_CLIENT_H */
