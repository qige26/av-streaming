/*
 * signaling_client.c - Coordinator signaling client
 *
 * Minimal implementation: connect, register, exchange candidates.
 * Uses ws_client for WebSocket and hand-crafted JSON for messages.
 */
#include "signaling_client.h"
#include "ws_client.h"
#include "nat_traverse_internal.h"
#include "pal/pal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ── Forward declarations ── */
static const char *nat_type_str(nt_nat_type_t t);
static nt_nat_type_t str_to_nat_type(const char *s);

/* 等待的公共件（定义在 `recv_sdp_locked` 之前，但 `wait_candidates_locked` 等
 * 更早的函数也要用 ⇒ 提前声明）。语义见各自定义处与 `docs/串流启动优化方案.md`
 * 的 SB-01 / SB-02。 */
static int      wait_bounded(uint32_t timeout_ms, uint32_t *out_deadline);
static uint32_t wait_remaining(uint32_t timeout_ms, int bounded, uint32_t deadline);
static int      ws_fail_to_err(nt_signaling_t *sig, int rlen, const char *where, int timeout_err);

/* ── Internal state ── */

/* T-02/J2：被换下、但还不能关的旧 socket。
 *
 * 为什么要一条链而不是一个槽：`signaling_try_reconnect` 会在**任意线程**上发生，
 * 而正在跑的等待可能比一次重连活得久（最长 350 s）。一个槽会被下一次重连覆盖 ⇒
 * 漏掉一条 socket。链在「在飞等待数归零」时整条关闭。 */
typedef struct signaling_retired_ws {
    ws_client_t                 *ws;
    struct signaling_retired_ws *next;
} signaling_retired_ws_t;

struct nt_signaling {
    ws_client_t     *ws;
    char             id[64];
    char             role[16];
    nt_candidates_t  local;

    /* ── ST-22（2026-10-27）：`pitcher_ready` 能力位 ──
     *
     * 由 `register_ack` 的同名字段写入（**注册成功时刷新**，重连也走同一条
     * `signaling_do_connect_locked`）。含义是"协调器支持就绪门控"。
     *
     * 🔴 **为什么必须由 ack 决定发不发**：新 golden 对着**老 LC** 时，老 LC 的
     *    `dispatch` 会把 `pitcher_ready` 当未知类型，回一条 `error(400)` ——
     *    而那条 error 会被正在等候选的 `wait_candidates_locked` 读成失败 ⇒
     *    通道每轮重建。不判 ack 就等于"升级 golden 反而把老 LC 弄坏"。
     *    老 LC 不发这个字段 ⇒ 保持 0 ⇒ 一个新字节都不多发。 */
    int              ready_signal_supported;

    /* ── SB-03 第 2 步（2026-10-30）：`pitcher_not_ready` 能力位 ──
     *
     * 由 `register_ack.not_ready_signal` 写入。含义是"协调器认识
     * `pitcher_not_ready`"，只在**单独一位**上判断（不复用 ready_signal：
     * ST-22 之后、本步之前的 LC 宣告了 ready_signal 却不认识这条消息，
     * 复用会让它在 dispatch 回 `error(400)` —— 与当年 pitcher_ready 同一个坑）。 */
    int              not_ready_signal_supported;

    /* Received from coordinator */
    nt_candidates_t  remote;
    char             session_id[64];
    uint32_t         conv_id;        /* KCP conversation ID (Phase 2) */

    /* TURN credentials from coordinator (per-session) */
    char             turn_server[128];
    char             turn_username[64];
    char             turn_password[64];

    /* Peer's reported connection mode (from hole_punch_result) */
    char             peer_mode[32];

    /* Heartbeat RTT measurement (written by heartbeat thread, read by recv loops) */
    uint32_t         heartbeat_send_time;   /* t0 when last heartbeat was sent (0 = no pending) */
    void           (*on_heartbeat_ack)(uint32_t rtt_ms, void *user_data);
    void            *hb_ack_user_data;

    /* ── Persistent signaling / reconnect support ── */
    pal_mutex_t      reconnect_mutex;        /* serializes reconnect attempts (Bug 28) */
    int              reconnect_enabled;      /* 1 = auto-reconnect on send/recv failure */
    volatile int     connected;              /* 1 = WS connected and registered */
    char             coordinator_url[256];   /* cached URL for auto-reconnect */

    /* ── T-02: 等待可取消 / 销毁收口 ── */
    volatile int     aborted;                /* 1 = 销毁已开始；新调用不再进入 */
    pal_mutex_t      wait_mutex;             /* 保护 waiter_count / retired */
    pal_cond_t       wait_cond;              /* 「在飞等待数」变化时广播 */
    int              waiter_count;           /* 在飞的等待（= 正在跑函数体）数 */
    signaling_retired_ws_t *retired;         /* J2：已 shutdown、待关的旧 socket 链 */

    /* ── T-03（Z）：取消在飞等待，但**不销毁** sig ──
     *
     * 与 aborted 的区别是"一次性"：取消窗口内禁止重连（否则被叫醒的调用会
     * 立刻重连上、再阻塞一次，见 nt_signaling_cancel_waits 的注释），
     * 窗口在**最后一个在飞等待离开**时自动关闭 ⇒ sig 恢复可用，下一次调用重连。
     * 由 wait_mutex 保护。 */
    volatile int     cancel_pending;

    /* ── 最近一次协调器 `error`（2026-10-19）──
     *
     * 🔴 **为什么需要它**：协调器的 `error` 消息是 `{type, code, message}`
     *    （`coordinator/protocol.go` 的 ErrorMsg），而本文件 6 处 `strcmp(type,"error")`
     *    原来只读 `message`、一律 `return NT_ERR_INVALID`(-1) ⇒ **三个语义完全不同的
     *    失败在调用方那里长得一模一样**，而它们的处置正好相反：
     *      · code 404「尚未申请到机器」 ⇒ 先 list_machines 触发 acquire，再重试；
     *      · code 504（acquire 失败 / 预算耗尽） ⇒ **不要重试**（重试 = 再冷启一台机器）；
     *      · 而 `channel.c` 的 "session_resume without existing video connection"
     *        也是 -1，处置是"拆通道退回全量 ICE"。
     *    ⇒ 读码侧（libcatcher）无法分辨。这里把 code 与 message 存下来供其读取。
     *
     * ⚠️ **粘性**：不因为被读一次就清空 —— 同一条 error 会在多个等待点被反复看到，
     *    清空式会让第二次读到"没有错误"，症状是偶发地把 404 判成 resume 失效去做
     *    无意义的重试。只在**创建**与**注册成功**（= 一次全新连接）时清零。 */
    volatile int     last_error_valid;
    volatile int     last_error_code;
    char             last_error_msg[256];

    /* ── S2：配对状态（协调器 `pairing_state`，2026-10-23）──
     *
     * 用途：pitcher 把它连同 `streaming` / `registered` 写进本地服务状态文件，
     * agent 读取后随心跳上报；水位用 `busy = reserved ∨ streaming`。
     *
     * 🔴 **max-age 用本端接收时刻（`pairing_seen_tick_ms`），不用 LC 的 `ts`**：
     * 跨机时钟可能偏，拿对端时间戳算过期会在时钟慢的一侧把 reserved 永久粘住
     * （或在快的一侧提前清掉）。`pairing_ts` 只作诊断。
     *
     * 由 `state_mutex` 保护：写入点在 6 个阻塞等待与 `poll_events_locked` 里，
     * 读取点在 pitcher 的心跳线程（getter）。 */
    pal_mutex_t      state_mutex;
    int              pairing_reserved;
    char             pairing_id[128];
    uint32_t         pairing_seen_tick_ms;   /* pal_get_tick_ms() 时刻，用于 max-age */
    uint64_t         pairing_ts;             /* LC 的 Unix ms，仅诊断 */

    /* ── SB-03（2026-10-29）：排空时截获的**会话建立**消息 ──
     *
     * 🔴 问题：`poll_events_locked` 是"读到就 free"的排空循环，而它同时挂在
     *    `server_wait_connection` / `client_wait_connection` 的**入口**。于是
     *    "会话分配"那条消息只要在那一刻已经落到 socket 上，就会被当垃圾丢掉 ——
     *    然后等待方等满超时（甚至按 SB-01 之前的形状永远等），症状是
     *    "第二个 catcher 连不上"（`TODO.md` §E 第 1 条）。
     *    这**不限于**串流期的 `nt_channel_poll`：进等待前那一拍同样会吃。
     *
     * 做法：三种会话消息（`session_assigned` / `candidates_exchange` /
     *      `session_resume`）**不丢**，原样存进这里（单槽，新的覆盖旧的），
     *      并让 `nt_signaling_poll_events` 返回 `NT_SIG_EVENT_SESSION_PENDING`。
     *      `wait_candidates_locked` 每轮**先取这一槽**，取不到才读 socket。
     *
     * ⚠️ 线程契约：本字段只被"当前那条 socket 的读者"写/读（单读者契约，
     *    见 `signaling_client.h`），因此不需要额外的锁。
     * ⚠️ 单槽够用：同一时刻只有一场会话在建立；旧的一条若还没被取走就已经过期，
     *    由"新的覆盖旧的"处理（与协调器"清空对端 SDP"的口径一致）。 */
    char            *pending_session_msg;
};

/* ── T-02：登记「在飞的等待」，让销毁能等到它们走光 ──
 *
 * 要解决的问题（审查报告 A2 的**生命周期那一半**）：本文件有 12 个阻塞读 API，
 * 超时最长 350 s，而 nt_signaling_disconnect() 原来直接 ws_close（内部 free(ws)）
 * 再 free(sig) —— 正停在 ws_recv_text 里的线程无从得知 ⇒ UAF。
 *
 * 本轮的做法（T-01 的库内 reader 线程已按 D3 搁置，所以没有统一的 wait_for() 可用）：
 *   - 每个**会碰 sig 或 sig->ws 的阻塞函数体**整体登记成一个「在飞的等待」；
 *   - 销毁时先置 aborted、再 ws_shutdown() 把停在 recv 上的线程踢出来，
 *     然后等计数归零，最后才 ws_close + free。
 *
 * 🔴 登记的是**整个函数体**，不是只包住 ws_recv_text：成功路径在 socket 调用
 *    返回**之后**还要写 sig->session_id / remote / turn_* / peer_mode / conv_id，
 *    只包住 socket 调用仍留着 UAF 窗口。
 */

static int signaling_wait_enter(nt_signaling_t *sig) {
    int rc = NT_OK;
    pal_mutex_lock(&sig->wait_mutex);
    /* 判定与自增必须同一把锁：否则「判完还没登记」的那一瞬间，销毁方会看到
     * 计数为 0 而放行，随后 free(sig) 打在这个刚进来的线程身上。 */
    if (sig->aborted) rc = NT_ERR_ABORTED;
    else sig->waiter_count++;
    pal_mutex_unlock(&sig->wait_mutex);
    return rc;
}

/* 摘掉整条 retired 链（**必须在持 wait_mutex 时调用**）。
 * 关闭动作由调用方在**锁外**做 —— ws_close 会做系统调用，不该占着这把锁。 */
static signaling_retired_ws_t *signaling_take_retired_locked(nt_signaling_t *sig) {
    signaling_retired_ws_t *p = sig->retired;
    sig->retired = NULL;
    return p;
}

static void signaling_close_retired_list(signaling_retired_ws_t *p) {
    while (p) {
        signaling_retired_ws_t *next = p->next;
        ws_close(p->ws);
        free(p);
        p = next;
    }
}

/* 退出登记，并把返回值归一。
 *
 * 🔴 归一必须在递减**之前**、且持锁读 aborted：
 *    - 语义上：销毁已经开始 ⇒ 本次调用拿到什么都不作数（调用方随后会拿着
 *      sig 继续走，而 sig 正要被释放）；
 *    - **成功也要归一**：否则「恰好这时收到了消息」会返回 NT_OK，调用方会
 *      拿一个已经被拆掉的连接继续用。
 * 🔴 递减到 0 时，我是最后一个还在函数体里的人 ⇒ 此刻没人再碰 retired 链。 */
static int signaling_wait_leave(nt_signaling_t *sig, int rc) {
    signaling_retired_ws_t *dead = NULL;

    pal_mutex_lock(&sig->wait_mutex);
    if (sig->aborted) rc = NT_ERR_ABORTED;
    if (--sig->waiter_count == 0) {
        /* T-03（Z）：取消窗口到此结束 —— 在飞等待都走光了，下一次调用可以重连。
         * 放在「归零」这一刻而不是 cancel 那一刻，正是为了让被取消的调用
         * **不能**在中途重连上再阻塞一次（那会让销毁方白等一整个超时）。 */
        sig->cancel_pending = 0;
        dead = signaling_take_retired_locked(sig);
        pal_cond_broadcast(&sig->wait_cond);
    }
    pal_mutex_unlock(&sig->wait_mutex);

    signaling_close_retired_list(dead);
    return rc;
}

/* J2：把一条即将被换下的 socket 交出去，等最后一个等待者离开时再关。
 *
 * 原来的写法是 signaling_try_reconnect 直接 ws_close(sig->ws)，而那条路上
 * 可能正有读者停着（心跳线程重连 + 连接线程停在 350 s 的 wait_candidates ——
 * **不需要并发销毁就能触发**）。
 *
 * 先 ws_shutdown 再延后关：停在上面的读者**本来就等不到东西了** —— 这条连接
 * 正在被换掉，协调器那侧它已经没了（原实现会立刻 ws_close 把它关掉）。
 * 让它马上出来，而不是在一个再也收不到消息的 socket 上继续等满 350 s。
 * （不丢功能：本轮**不**保证等待能跨过一次重连 —— 那是 T-01 的题目。） */
static void signaling_retire_ws(nt_signaling_t *sig, ws_client_t *old) {
    signaling_retired_ws_t *node;
    signaling_retired_ws_t *dead = NULL;

    if (!old) return;

    ws_shutdown(old);

    node = (signaling_retired_ws_t *)malloc(sizeof(*node));
    if (!node) {
        /* 宁可漏一条 socket，也不 close 一条可能还有读者的 */
        NT_LOG_ERROR("signaling: OOM retiring old socket (id=%s) — leaking it", sig->id);
        return;
    }
    node->ws = old;

    pal_mutex_lock(&sig->wait_mutex);
    node->next = sig->retired;
    sig->retired = node;
    if (sig->waiter_count == 0) dead = signaling_take_retired_locked(sig);
    pal_mutex_unlock(&sig->wait_mutex);

    signaling_close_retired_list(dead);
}

/* ── System message interceptor ── */

/**
 * Check if a received JSON message is a heartbeat_ack.
 * If so, invokes the registered RTT callback and returns 1.
 * Returns 0 if the message should be handled by the caller normally.
 */
static int try_handle_heartbeat_ack(nt_signaling_t *sig, const char *type, const char *response) {
    (void)response;
    if (!sig || strcmp(type, "heartbeat_ack") != 0) return 0;

    if (sig->on_heartbeat_ack && sig->heartbeat_send_time > 0) {
        uint32_t now = pal_get_tick_ms();
        uint32_t rtt = now - sig->heartbeat_send_time;
        sig->on_heartbeat_ack(rtt, sig->hb_ack_user_data);
        sig->heartbeat_send_time = 0;
    }
    return 1;
}

/* ── JSON helpers ── */

/* Forward declaration: escapes control chars for JSON (RFC 8259 §7).
 * Defined below after all JSON builder functions. */
static int json_escape_string(char *out, size_t out_size, const char *in);

static int json_build_register(char *buf, size_t buf_len,
                                const char *role, const char *id,
                                const nt_candidates_t *c) {
    /* Escape string fields to prevent control chars in JSON (RFC 8259 §7) */
    char esc_role[32], esc_id[128];
    char esc_v6[256], esc_v4l[256], esc_v4m[256], esc_relay[256];
    /* SB-07（2026-10-29）：返回值**必须**检查 —— 溢出时这些数组里是空串（
     * `json_escape_string` 现在保证终止），继续发出去会得到 `"id":""`，
     * 那是合法 JSON 但语义是错的（协调器会当我们没有 id）。 */
    if (json_escape_string(esc_role,  sizeof(esc_role),  role) < 0 ||
        json_escape_string(esc_id,    sizeof(esc_id),    id) < 0 ||
        json_escape_string(esc_v6,    sizeof(esc_v6),    c->ipv6_global) < 0 ||
        json_escape_string(esc_v4l,   sizeof(esc_v4l),   c->ipv4_local) < 0 ||
        json_escape_string(esc_v4m,   sizeof(esc_v4m),   c->ipv4_mapped) < 0 ||
        json_escape_string(esc_relay, sizeof(esc_relay), c->relay_addr) < 0) {
        if (buf_len) buf[0] = '\0';
        NT_LOG_ERROR("signaling: register 报文的字段转义后超长，拒绝发送"
                     "（role/id/候选里有一个超过缓冲区）");
        return -1;
    }

    /* ST-22（2026-10-27）：**只有 server 角色**声明"我会在进入等待前发
     * `pitcher_ready`"。协调器据此把该连接标为"未就绪"，在收到 ready 之前
     * 不向它下会话。
     *
     * ⚠️ **老 golden 不发这一位 ⇒ 协调器按旧行为（注册即就绪）**；这正是
     *    "新 LC + 老 golden" 仍能串流的那条 fallback。
     * ⚠️ 空串时**连逗号一起省掉**，别留下 `"id":"x",,"candidates"`。 */
    const char *ready_cap =
        (strcmp(role, "server") == 0) ? "\"ready_signal\":true," : "";

    return snprintf(buf, buf_len,
        "{"
        "\"type\":\"register\","
        "\"role\":\"%s\","
        "\"id\":\"%s\","
        "%s"
        "\"candidates\":{"
        "\"has_ipv6\":%s,"
        "\"ipv6_global\":\"%s\","
        "\"ipv4_local\":\"%s\","
        "\"has_ipv4_nat\":%s,"
        "\"ipv4_mapped\":\"%s\","
        "\"nat_type\":\"%s\","
        "\"has_relay\":%s,"
        "\"relay_addr\":\"%s\""
        "}"
        "}",
        esc_role, esc_id,
        ready_cap,
        c->has_ipv6 ? "true" : "false",
        esc_v6,
        esc_v4l,
        c->has_ipv4_nat ? "true" : "false",
        esc_v4m,
        nat_type_str(c->nat_type),
        c->has_relay ? "true" : "false",
        esc_relay
    );
}

static int json_build_request_session(char *buf, size_t buf_len,
                                       const char *target_id,
                                       const nt_candidates_t *c) {
    /* Escape string fields to prevent control chars in JSON (RFC 8259 §7) */
    char esc_tid[128], esc_v6[256], esc_v4l[256], esc_v4m[256], esc_relay[256];
    const char *tid = target_id ? target_id : "";
    /* SB-07（2026-10-29）：见 `json_build_register` 里那段说明。 */
    if (json_escape_string(esc_tid,   sizeof(esc_tid),   tid) < 0 ||
        json_escape_string(esc_v6,    sizeof(esc_v6),    c->ipv6_global) < 0 ||
        json_escape_string(esc_v4l,   sizeof(esc_v4l),   c->ipv4_local) < 0 ||
        json_escape_string(esc_v4m,   sizeof(esc_v4m),   c->ipv4_mapped) < 0 ||
        json_escape_string(esc_relay, sizeof(esc_relay), c->relay_addr) < 0) {
        if (buf_len) buf[0] = '\0';
        NT_LOG_ERROR("signaling: request_session 报文的字段转义后超长，拒绝发送");
        return -1;
    }

    return snprintf(buf, buf_len,
        "{"
        "\"type\":\"request_session\","
        "\"target_id\":\"%s\","
        "\"candidates\":{"
        "\"has_ipv6\":%s,"
        "\"ipv6_global\":\"%s\","
        "\"ipv4_local\":\"%s\","
        "\"has_ipv4_nat\":%s,"
        "\"ipv4_mapped\":\"%s\","
        "\"nat_type\":\"%s\","
        "\"has_relay\":%s,"
        "\"relay_addr\":\"%s\""
        "}"
        "}",
        esc_tid,
        c->has_ipv6 ? "true" : "false",
        esc_v6,
        esc_v4l,
        c->has_ipv4_nat ? "true" : "false",
        esc_v4m,
        nat_type_str(c->nat_type),
        c->has_relay ? "true" : "false",
        esc_relay
    );
}

static int json_build_result(char *buf, size_t buf_len,
                              const char *session_id,
                              int success, const char *mode, uint32_t rtt_ms) {
    /* Escape string fields to prevent control chars in JSON (RFC 8259 §7) */
    char esc_sid[128], esc_mode[64];
    json_escape_string(esc_sid,  sizeof(esc_sid),  session_id);
    json_escape_string(esc_mode, sizeof(esc_mode), mode);

    return snprintf(buf, buf_len,
        "{"
        "\"type\":\"hole_punch_result\","
        "\"session_id\":\"%s\","
        "\"success\":%s,"
        "\"mode\":\"%s\","
        "\"rtt_ms\":%u"
        "}",
        esc_sid,
        success ? "true" : "false",
        esc_mode,
        rtt_ms
    );
}

static int json_build_heartbeat(char *buf, size_t buf_len,
                                const nt_heartbeat_t *hb) {
    /* Escape string fields to prevent control chars in JSON (RFC 8259 §7) */
    char esc_mid[256], esc_name[256], esc_status[64];
    const char *mid  = hb->machine_id   ? hb->machine_id   : "";
    const char *name = hb->display_name ? hb->display_name : "";
    const char *stat = hb->status       ? hb->status       : "idle";
    /* SB-07（2026-10-29）：见 `json_build_register` 里那段说明。 */
    if (json_escape_string(esc_mid,    sizeof(esc_mid),    mid) < 0 ||
        json_escape_string(esc_name,   sizeof(esc_name),   name) < 0 ||
        json_escape_string(esc_status, sizeof(esc_status), stat) < 0) {
        if (buf_len) buf[0] = '\0';
        NT_LOG_ERROR("signaling: heartbeat 报文的字段转义后超长，拒绝发送");
        return -1;
    }

    return snprintf(buf, buf_len,
        "{"
        "\"type\":\"heartbeat\","
        "\"machine_id\":\"%s\","
        "\"display_name\":\"%s\","
        "\"status\":\"%s\","
        "\"cpu_usage\":%.1f,"
        "\"gpu_usage\":%.1f,"
        "\"mem_usage\":%.1f,"
        "\"network_rtt_ms\":%d"
        "}",
        esc_mid,
        esc_name,
        esc_status,
        hb->cpu_usage,
        hb->gpu_usage,
        hb->mem_usage,
        hb->network_rtt_ms
    );
}

/* ── JSON parsing helpers ── */

/* Extract the JSON object value for a given key into out_buf.
 * Handles nested objects by counting braces, and skips string literals
 * so braces inside strings are not counted.
 * Returns 0 on success, -1 if key not found or output overflows. */
static int json_find_object(const char *json, const char *key,
                             char *out_buf, size_t out_size) {
    /* Build the search pattern: "key":{ */
    char search[128];
    snprintf(search, sizeof(search), "\"%s\":{", key);

    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search) - 1; /* p now points to '{' */

    /* Count braces to find the matching '}' */
    int depth = 0;
    const char *start = p;
    const char *q = p;
    while (*q) {
        if (*q == '"') {
            /* Skip string literal */
            q++;
            while (*q && *q != '"') {
                if (*q == '\\' && q[1]) q++; /* skip escaped char */
                q++;
            }
            if (*q == '"') q++;
        } else if (*q == '{') {
            depth++;
            q++;
        } else if (*q == '}') {
            depth--;
            q++;
            if (depth == 0) {
                /* Found matching brace; copy "{...}" to output */
                size_t len = (size_t)(q - start);
                if (len >= out_size) return -1;
                memcpy(out_buf, start, len);
                out_buf[len] = '\0';
                return 0;
            }
        } else {
            q++;
        }
    }
    return -1; /* unterminated object */
}

/* Extract a string value for key from a JSON fragment.
 * Thread-safe: caller provides all storage.
 * Returns 0 on success, -1 if key not found. */
static int json_get_string(const char *json, const char *key, char *out, size_t out_len) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":\"", key);
    const char *p = strstr(json, search);
    if (!p) return -1;
    p += strlen(search);
    const char *end = strchr(p, '"');
    if (!end) return -1;
    size_t len = (size_t)(end - p);
    if (len >= out_len) len = out_len - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 0;
}

/* Extract a boolean value for key from a JSON fragment.
 * Thread-safe: no static state.
 * Returns 1 for true, 0 for false or key not found. */
static int json_get_bool(const char *json, const char *key) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ') p++;
    return strncmp(p, "true", 4) == 0;
}

/* Extract the "type" string value from a JSON message.
 * Thread-safe: caller provides buffer.
 * Returns 0 on success, -1 if not found. */
static int json_get_type(const char *json, char *out, size_t out_len) {
    return json_get_string(json, "type", out, out_len);
}

/* Extract an integer value for key from a JSON fragment.
 * Handles both "key":123 and "key":"123" formats.
 * Returns the integer value, or 0 if key not found. */
static int json_get_int(const char *json, const char *key) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ') p++;
    /* Skip opening quote if present */
    if (*p == '"') p++;
    return (int)strtoul(p, NULL, 10);
}

static uint32_t json_get_uint32(const char *json, const char *key) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ') p++;
    if (*p == '"') p++;
    return (uint32_t)strtoul(p, NULL, 10);
}

/* 64 位整数（`pairing_state.ts` 是 Unix ms，32 位装不下）。
 * 与 json_get_int 同形：键不支持时返回 0。 */
static uint64_t json_get_u64(const char *json, const char *key) {
    char search[64];
    snprintf(search, sizeof(search), "\"%s\":", key);
    const char *p = strstr(json, search);
    if (!p) return 0;
    p += strlen(search);
    while (*p == ' ') p++;
    if (*p == '"') p++;
    return (uint64_t)strtoull(p, NULL, 10);
}

/* ── S2：配对状态 ──
 *
 * 🔴 `reserved` 是**接收时刻**的事实，不是"LC 说过一次就永久有效"：60s 重发、
 * 180s max-age 都在 getter 里按 `pairing_seen_tick_ms` 判。这里只负责记下最近一条。
 *
 * `reason` 是**诊断字段**，本库不按它分支。协调器目前发三种值：
 * "listed"（配对建立）、"refresh"（60s 重发）、"idle_timeout"（空闲释放）。
 */
static void signaling_reset_pairing_state(nt_signaling_t *sig) {
    pal_mutex_lock(&sig->state_mutex);
    sig->pairing_reserved = 0;
    sig->pairing_id[0] = '\0';
    sig->pairing_seen_tick_ms = 0;
    sig->pairing_ts = 0;
    pal_mutex_unlock(&sig->state_mutex);
}

static void signaling_apply_pairing_state(nt_signaling_t *sig, const char *response) {
    int reserved = json_get_bool(response, "reserved");
    char pid[128] = {0};
    char reason[64] = {0};
    char mid[128] = {0};
    char cid[128] = {0};

    json_get_string(response, "pairing_id", pid, sizeof(pid));
    json_get_string(response, "reason", reason, sizeof(reason));
    json_get_string(response, "machine_id", mid, sizeof(mid));
    json_get_string(response, "catcher_id", cid, sizeof(cid));
    uint64_t ts = json_get_u64(response, "ts");

    pal_mutex_lock(&sig->state_mutex);
    sig->pairing_reserved = reserved ? 1 : 0;
    snprintf(sig->pairing_id, sizeof(sig->pairing_id), "%s", pid);
    sig->pairing_seen_tick_ms = pal_get_tick_ms();
    sig->pairing_ts = ts;
    pal_mutex_unlock(&sig->state_mutex);

    /* ERROR 级：reserved 的跃迁是"水位会不会关机"的直接输入，值得留痕。 */
    NT_LOG_ERROR("signaling: pairing_state reserved=%d pairing=%s reason=%s "
                 "machine=%s catcher=%s",
                 reserved, pid, reason, mid, cid);
}

/* 记下一条协调器 `error`（见 struct 里那段说明）。6 处 error 分支共用。 */
static void signaling_record_error(nt_signaling_t *sig, const char *response) {
    char msg[256] = {0};
    if (!sig || !response) return;
    json_get_string(response, "message", msg, sizeof(msg));
    sig->last_error_code = json_get_int(response, "code");
    snprintf(sig->last_error_msg, sizeof(sig->last_error_msg), "%s", msg);
    sig->last_error_valid = 1;
}

static const char *nat_type_str(nt_nat_type_t t) {
    switch (t) {
    case NT_NAT_NONE: return "none";
    case NT_NAT_CONE: return "cone";
    case NT_NAT_SYMMETRIC: return "symmetric";
    case NT_NAT_UDP_BLOCKED: return "udp_blocked";
    default: return "unknown";
    }
}

static nt_nat_type_t str_to_nat_type(const char *s) {
    if (!s) return NT_NAT_NONE;
    if (strcmp(s, "none") == 0) return NT_NAT_NONE;
    if (strcmp(s, "cone") == 0) return NT_NAT_CONE;
    if (strcmp(s, "symmetric") == 0) return NT_NAT_SYMMETRIC;
    if (strcmp(s, "udp_blocked") == 0) return NT_NAT_UDP_BLOCKED;
    /* Backward compatibility with old protocol strings */
    if (strcmp(s, "full_cone") == 0) return NT_NAT_CONE;
    if (strcmp(s, "restricted_cone") == 0) return NT_NAT_CONE;
    if (strcmp(s, "port_restricted") == 0) return NT_NAT_CONE;
    if (strcmp(s, "port_restricted_cone") == 0) return NT_NAT_CONE;
    return NT_NAT_NONE;
}

static void parse_message_candidates(const char *json, nt_candidates_t *c) {
    memset(c, 0, sizeof(*c));

    /* Try to extract the nested candidates object first.
     * Coordinator wraps candidates in "candidates":{...} or "server_candidates":{...}. */
    char obj[2048];
    const char *src = json;
    if (json_find_object(json, "candidates", obj, sizeof(obj)) == 0 ||
        json_find_object(json, "server_candidates", obj, sizeof(obj)) == 0) {
        src = obj;
    }
    /* else: fallback to flat JSON (search the whole string) */

    /* ── T-19（K1/H1，2026-09-25 修）──
     *
     * 这里原来是 `if (strstr(src, "\"ipv4_local\""))` 把**整块**解析闸住。
     * 于是「对端没有被认可的 IPv4」这一个事实，会把 has_ipv6 / ipv6_global /
     * ipv4_mapped / has_relay / relay_addr 等**另外 7 个字段**一起吞掉
     * ⇒ 整块候选读成空 ⇒ channel.c 的 is_candidates_empty() 判成 session_resume
     * ⇒ 首次连接直接失败（Android 上 channel_is_reuse == 0，重试条件进不去，
     *    见 simplejni.c 的 attempt == 0 分支）。
     *
     * 而「键不在」这件事是 Go 侧 omitempty 造成的：IPv4Local 带
     * `json:"ipv4_local,omitempty"`（protocol.go:50）⇒ 值空则整个键消失。
     * 也就是说「键不在」与「IPv4 确实是空的」在线上是同一个形状 ——
     * 而 candidate.c:31-35 只收**非 loopback、非 link-local** 的 IPv4，
     * 纯 IPv6 主机 / IPv4 只剩 169.254 的主机恰好落在这个形状里。
     *
     * 改法：**去掉那道闸，无条件解析**。
     *   · 清零不必新加 —— 本函数开头（第 483 行）早就 `memset(c, 0, ...)` 了，
     *     所以「键不在 ⇒ 字段留上一次会话的值」这条**本来就不存在**：
     *     闸门关上时是「整块被清零后跳过」，不是「沿用旧值」。
     *     ⚠️ 别把这两件事混起来：本条的缺陷**只有**「整块被吞」这一条。
     *   · 「是不是 resume」的判别权交回**消息类型本身** —— session_resume
     *     分支（本文件）根本不调本函数，它自己 memset 后返回。
     *     ⇒ 本函数只负责如实解析 candidates_exchange / session_assigned。 */
    c->has_ipv6 = json_get_bool(src, "has_ipv6");
    json_get_string(src, "ipv6_global", c->ipv6_global, sizeof(c->ipv6_global));
    json_get_string(src, "ipv4_local", c->ipv4_local, sizeof(c->ipv4_local));
    c->has_ipv4_nat = json_get_bool(src, "has_ipv4_nat");
    json_get_string(src, "ipv4_mapped", c->ipv4_mapped, sizeof(c->ipv4_mapped));
    char nat_str[32] = {0};
    json_get_string(src, "nat_type", nat_str, sizeof(nat_str));
    c->nat_type = str_to_nat_type(nat_str);
    c->has_relay = json_get_bool(src, "has_relay");
    json_get_string(src, "relay_addr", c->relay_addr, sizeof(c->relay_addr));
}

/* ── Internal: connect logic (shared by one-step and two-step APIs) ── */

static int signaling_do_connect_locked(nt_signaling_t *sig, const char *coordinator_url,
                                       const char *role, const char *id,
                                       const nt_candidates_t *local) {
    ws_client_t *fresh = NULL;

    /* Cache params for reconnect */
    snprintf(sig->coordinator_url, sizeof(sig->coordinator_url), "%s", coordinator_url);
    snprintf(sig->id, sizeof(sig->id), "%s", id);
    snprintf(sig->role, sizeof(sig->role), "%s", role);
    sig->local = *local;

    /* Build WebSocket URL with /ws path (skip if URL already ends with /ws) */
    char ws_url[512];
    char clean[256];
    snprintf(clean, sizeof(clean), "%s", coordinator_url);
    size_t len = strlen(clean);
    if (len > 0 && clean[len-1] == '/') clean[len-1] = '\0';
    len = strlen(clean);
    int has_ws_suffix = (len >= 3 && strcmp(clean + len - 3, "/ws") == 0);
    snprintf(ws_url, sizeof(ws_url), "%s%s", clean, has_ws_suffix ? "" : "/ws");

    NT_LOG_ERROR("signaling: connecting to %s (from %s)", ws_url, coordinator_url);
    fresh = ws_connect(ws_url);
    if (!fresh) {
        NT_LOG("signaling: connect to %s failed", ws_url);
        NT_LOG_ERROR("Check: 1) coordinator running? 2) correct port? 3) use ws:// not wss://");
        sig->connected = 0;
        return -1;
    }

    /* 🔴 发布必须与 aborted 一起判定：销毁可能已经跑过它自己的 ws_shutdown 那一步，
     * 那样这条新连接**永远没人会去关**（也没有哪个读者会被它打断）。 */
    pal_mutex_lock(&sig->wait_mutex);
    if (sig->aborted) {
        pal_mutex_unlock(&sig->wait_mutex);
        NT_LOG_ERROR("signaling: connect finished after disconnect — dropping the new socket (id=%s)", id);
        ws_close(fresh);
        sig->connected = 0;
        return -1;
    }
    sig->ws = fresh;
    pal_mutex_unlock(&sig->wait_mutex);

    /* Send register message */
    char msg[2048];
    /* SB-07（2026-10-29）：`< 0` = 转义溢出；`>= sizeof(msg)` = 被截断（`snprintf`
     * 返回"本该写多少"）。两种都不能发：截断的 JSON 会被协调器 400 掉，
     * 而症状看起来像"连不上协调器"。 */
    int mlen = json_build_register(msg, sizeof(msg), role, id, local);
    if (mlen < 0 || (size_t)mlen >= sizeof(msg)) {
        NT_LOG_ERROR("signaling: register 报文构造失败（len=%d, 缓冲=%zu）—— 拒绝发送",
                     mlen, sizeof(msg));
        ws_close(sig->ws);
        sig->ws = NULL;
        sig->connected = 0;
        return -1;
    }
    if (ws_send_text(sig->ws, msg) != 0) {
        NT_LOG("signaling: send register failed");
        ws_close(sig->ws);
        sig->ws = NULL;
        sig->connected = 0;
        return -1;
    }

    /* Wait for register_ack */
    char *response = NULL;
    int rlen = ws_recv_text(sig->ws, &response, 5000);
    if (rlen <= 0 || !response) {
        NT_LOG("signaling: no register_ack");
        ws_close(sig->ws);
        sig->ws = NULL;
        sig->connected = 0;
        return -1;
    }

    char type[64];
    if (json_get_type(response, type, sizeof(type)) != 0 || strcmp(type, "register_ack") != 0) {
        NT_LOG("signaling: expected register_ack, got %s", type);
        free(response);
        ws_close(sig->ws);
        sig->ws = NULL;
        sig->connected = 0;
        return -1;
    }

    /* ST-22（2026-10-27）：协调器是否支持 `pitcher_ready` 门控。
     * 老 LC 的 register_ack 不带这个键 ⇒ 0 ⇒ 本端一个 ready 都不发，
     * 行为与改造前逐字一致（否则老 LC 会回 `error(400 unknown type)`，
     * 把正在等候选的调用打回）。重连会重新走到这里 ⇒ 自动刷新。 */
    sig->ready_signal_supported = json_get_bool(response, "ready_signal");
    sig->not_ready_signal_supported = json_get_bool(response, "not_ready_signal");

    /* SO-01：协调器在 register_ack 里下发 `stun_addr`。本地未显式配置时用它 ——
     * 否则两端会去撞默认的公网 STUN（封 STUN 环境下每个 ICE 连接白等 10 s）。 */
    {
        char stun_addr[256] = {0};
        if (json_get_string(response, "stun_addr", stun_addr, sizeof(stun_addr)) == 0) {
            nt_config_apply_coordinator_stun(stun_addr);
        }
    }

    free(response);
    sig->connected = 1;
    /* 一次全新连接 ⇒ 上一条 error 不再代表现状（粘性只在**同一条连接**内保持）。
     * 清零点选在"注册成功"而不是"每次调用开始"：后者会把刚记下的 404 在
     * 同一个调用链的下一跳抹掉 —— 而那正是要读它的地方。 */
    sig->last_error_valid = 0;
    sig->last_error_code = 0;
    sig->last_error_msg[0] = '\0';
    NT_LOG_ERROR("signaling: registered as %s (id=%s)", role, id);
    return 0;
}

/* T-02：把 connect 这一整段（DNS + TCP connect + 握手 + 等 register_ack）登记成
 * 一个「在飞的等待」。一处覆盖三条路：nt_signaling_open / nt_signaling_connect /
 * signaling_try_reconnect。
 *
 * ⚠️ 已知边界（R-18）：ws_connect() 这一段**不可打断** —— sig->ws 那时还是 NULL，
 * ws_shutdown() 对它无效，而 do_handshake 的读循环又没有超时（ws_client.c:510-512）
 * ⇒ 对端接受 TCP 却不回升级响应时，销毁方会一直等在这一个计数上。
 * 这是既有缺陷，不是本函数引入的。 */
static int signaling_do_connect(nt_signaling_t *sig, const char *coordinator_url,
                                const char *role, const char *id,
                                const nt_candidates_t *local) {
    if (!sig) return -1;
    if (signaling_wait_enter(sig) != NT_OK) return -1;
    return signaling_wait_leave(sig,
        signaling_do_connect_locked(sig, coordinator_url, role, id, local));
}

/* ── Internal: auto-reconnect ── */

static int signaling_try_reconnect_inner(nt_signaling_t *sig) {
    if (!sig->coordinator_url[0]) return -1;

    pal_mutex_lock(&sig->reconnect_mutex);

    /* Double-check: another thread may have reconnected while we waited
     * for the mutex. Avoid redundant (and potentially double-close) reconnect. */
    if (sig->connected && sig->ws) {
        pal_mutex_unlock(&sig->reconnect_mutex);
        return 0;
    }

    NT_LOG_ERROR("signaling: attempting reconnect to %s (id=%s)...",
                sig->coordinator_url, sig->id);

    /* Replace the old WS if any.
     * J2：不能直接 ws_close —— 这条路可能正有读者停在旧 socket 上
     * （心跳线程的 send 失败 ⇒ connected=0 ⇒ 下一拍重连，而连接线程可能
     * 正停在 350 s 的 wait_candidates 里）。交给 signaling_retire_ws。 */
    if (sig->ws) {
        ws_client_t *old = sig->ws;
        pal_mutex_lock(&sig->wait_mutex);
        sig->ws = NULL;
        pal_mutex_unlock(&sig->wait_mutex);
        signaling_retire_ws(sig, old);
    }
    sig->connected = 0;

    /* Reuse existing local candidates from initial connection.
     * Re-gathering via nt_gather_candidates() would block up to 10s on
     * STUN probes (2 × 5s timeout), which are almost certain to fail
     * during a reconnect — the network is the reason we're reconnecting.
     * Worse, a failed probe sets nat_type = NT_NAT_UDP_BLOCKED, incorrectly
     * overwriting the valid NAT type gathered when the network was up.
     * If the IP truly changed after a network switch, the next full
     * session creation will re-gather candidates. */

    /* Reconnect + re-register */
    if (signaling_do_connect(sig, sig->coordinator_url,
                             sig->role, sig->id, &sig->local) != 0) {
        NT_LOG("signaling: reconnect failed");
        pal_mutex_unlock(&sig->reconnect_mutex);
        return -1;
    }

    NT_LOG_ERROR("signaling: reconnected successfully");
    pal_mutex_unlock(&sig->reconnect_mutex);
    return 0;
}

/* 🔴 SB-09（2026-10-29）：`aborted` 的判定必须与"登记"同一把锁。
 *
 * 原来这段是：
 *     if (sig->aborted) return -1;          // ← 锁**外**的裸读
 *     pal_mutex_lock(&sig->reconnect_mutex);
 *     ... signaling_do_connect(...)         // 它内部才 signaling_wait_enter
 *
 * 而 `nt_signaling_disconnect` 的判据是「`waiter_count == 0` ⇒ 可以 free」。
 * 上面那句裸读与 `signaling_do_connect` 里的登记之间，计数仍是 0 ⇒ 销毁方
 * 会在这一瞬间放行、随后 `free(sig)` —— 之后本函数再碰 sig 就是 UAF。
 * 这与 `channel_call_enter` 注释里写的不变量（"判定与自增必须同一把锁"）
 * 是同一条，只是这里漏了。现在整段用 `signaling_wait_enter/leave` 框住。
 *
 * ⚠️ 内部 `signaling_do_connect` 会**再登记一次**（计数 +2/-2）：两次都成对，
 *    不影响"归零即无人"的判据（既有形状，不改）。
 * ⚠️ 边界：`nt_signaling_cancel_waits` 的取消窗口现在也覆盖重连 —— 取消期间
 *    重连直接失败（`signaling_wait_enter` 返回 ABORTED）而不是白等一轮。 */
static int signaling_try_reconnect(nt_signaling_t *sig) {
    if (signaling_wait_enter(sig) != NT_OK) return -1;   /* 判定 + 自增同一把锁 */
    return signaling_wait_leave(sig, signaling_try_reconnect_inner(sig));
}

static int signaling_ensure_connected(nt_signaling_t *sig) {
    /* T-02：销毁已开始就不要再建连接了 —— 新连接会没人关（ws_shutdown 那一步
     * 已经过去了），而且它会成为一条谁也打断不了的阻塞源。 */
    if (sig->aborted) return -1;
    /* T-03（Z）：取消窗口内也不重连。被取消的调用在 socket 被 shutdown 之后
     * 还会往下走几步（例如 exchange_sdp_* 里紧跟着的下一次等待），一旦放它重连，
     * 它会拿着一条**新的** socket 重新阻塞 —— 而销毁方正在等它走 ⇒ 白等一整个超时。
     * 这个窗口由「最后一个在飞等待离开」关闭（见 signaling_wait_leave）。 */
    if (sig->cancel_pending) return -1;
    if (sig->connected && sig->ws) return 0;
    if (!sig->reconnect_enabled) return -1;
    return signaling_try_reconnect(sig);
}

/* ── Public API ── */

nt_signaling_t *nt_signaling_create(void) {
    nt_signaling_t *sig = (nt_signaling_t *)calloc(1, sizeof(nt_signaling_t));
    if (sig) {
        pal_mutex_init(&sig->reconnect_mutex);
        /* T-02：这两条原语也要初始化 —— 下面每条连接失败路径都必须成对销毁 */
        pal_mutex_init(&sig->wait_mutex);
        pal_cond_init(&sig->wait_cond);
        /* S2：配对状态锁。创建即初始化，销毁在 nt_signaling_disconnect 与
         * nt_signaling_connect 的失败收尾里成对出现。 */
        pal_mutex_init(&sig->state_mutex);
        sig->reconnect_enabled = 0;
        sig->connected = 0;
    }
    return sig;
}

int nt_signaling_open(nt_signaling_t *sig, const char *coordinator_url,
                      const char *role, const char *id,
                      const nt_candidates_t *local) {
    if (!sig || !coordinator_url || !role || !id || !local) return NT_ERR_INVALID;

    /* ── SO-01b（2026-10-30）：client 的注册候选**无人读取**，别为它撞公网 STUN ──
     *
     * `register` 里的 candidates 只有 **server** 角色会被协调器用到
     * （`session_assigned` 把 pitcher 的那一份发给 catcher）；client 的那份进了
     * `ClientConn.Candidates` 之后没有任何读取方（已核对：`session.go` 只把它
     * 写进 server 的 `MachineEntry`，client 的快照无人消费）。
     *
     * 而采集它必须发生在 `register` **之前** —— 那时 `register_ack` 还没到，
     * `stun_addr` 也还没写进配置 ⇒ 只能退回默认的 `stun.l.google.com`
     * （本机 187 ms；封 STUN 的环境 5 s）。第一次打开串流的前 ~200 ms 就在这里。
     *
     * 约定：**client + 空候选 = 先注册，拿到 ack 的 stun_addr 后再采集**。
     * 非空（旧调用方 / server 角色）走原路径，行为逐字不变。 */
    int lazy_gather = (strcmp(role, "client") == 0) && nt_candidates_is_empty(local);
    int rc = signaling_do_connect(sig, coordinator_url, role, id, local);
    if (rc != 0) return NT_ERR_NETWORK;

    if (lazy_gather) {
        /* 此刻 `signaling_do_connect_locked()` 已应用 `register_ack.stun_addr`
         * （SO-01）⇒ 这次采集用的是协调器自己的 STUN。 */
        nt_candidates_t gathered;
        memset(&gathered, 0, sizeof(gathered));
        if (nt_gather_candidates(&gathered) != NT_OK) {
            /* 采集失败不把注册判成失败：让 `connect_inner()` 在真正要连时
             * 自己采集（那时网络状态才是可信的）。 */
            NT_LOG_ERROR("signaling: deferred gather failed; channel will gather on connect");
            return NT_OK;
        }
        /* `sig->local` 是 `request_session` 与**重连**的候选来源 ⇒ 必须刷新。
         * 此刻心跳线程还没起、通道还没建，不存在并发读者。 */
        sig->local = gathered;
        nt_channel_cache_seed(&gathered);
        NT_LOG_INFO("signaling: deferred gather done (client registered with empty candidates)");
    } else {
        /* ST-23：注册用的候选集就是本进程刚采集的那一份 ⇒ 顺手写进 channel 的
         * 进程级缓存，`nt_channel_connect()` 不必再采集第二次。
         *
         * 🔴 只在**注册成功**后写：失败时（协调器还没起来）我们什么都不该断言，
         *    让通道在真正连上之后自己采集 —— 那时网络状态才是可信的。
         *    另外，`nt_signaling_connect()` 那条一步式路径不需要在这里加：
         *    `connect_inner()` 已经先采集进缓存了。 */
        nt_channel_cache_seed(local);
    }
    return NT_OK;
}

void nt_signaling_set_reconnect_enabled(nt_signaling_t *sig, int enabled) {
    if (!sig) return;
    sig->reconnect_enabled = enabled;
    NT_LOG_ERROR("signaling: reconnect %s (id=%s)", enabled ? "enabled" : "disabled", sig->id);
}

int nt_signaling_is_connected(nt_signaling_t *sig) {
    return (sig && sig->connected && sig->ws) ? 1 : 0;
}

#define NT_PAIRING_RESERVED_MAX_AGE_MS (180u * 1000u)

int nt_signaling_get_pairing_state(nt_signaling_t *sig,
                                   int *reserved,
                                   char *pairing_id, size_t pairing_id_len,
                                   uint64_t *seen_tick_ms,
                                   int *registered) {
    if (!sig) return NT_ERR_INVALID;

    pal_mutex_lock(&sig->state_mutex);
    int r = sig->pairing_reserved ? 1 : 0;
    /* 🔴 max-age 用的是**接收时刻**（同一块单调时钟），不是 LC 的 `ts`。 */
    if (r && sig->pairing_seen_tick_ms != 0 &&
        (uint32_t)(pal_get_tick_ms() - sig->pairing_seen_tick_ms) > NT_PAIRING_RESERVED_MAX_AGE_MS) {
        r = 0;
    }
    if (reserved) *reserved = r;
    if (pairing_id && pairing_id_len) {
        snprintf(pairing_id, pairing_id_len, "%s", sig->pairing_id);
    }
    /* `seen_tick_ms` 是 `pal_get_tick_ms()` 的单调时刻（诊断用；与 max-age 同一原点）。
     * 0 = 从没收到过 pairing_state。 */
    if (seen_tick_ms) *seen_tick_ms = (uint64_t)sig->pairing_seen_tick_ms;
    pal_mutex_unlock(&sig->state_mutex);

    /* `registered` 只反映「WS 连上并注册过」。🔴 `connected=0` **不清 reserved**
     * （实施单 §3.2）：信令断了不代表配对没了；reserved 由 peer_disconnected、
     * 显式 false 或 180s max-age 清。 */
    if (registered) *registered = (sig->connected && sig->ws) ? 1 : 0;
    return NT_OK;
}

int nt_signaling_last_error(nt_signaling_t *sig, int *out_code,
                            char *out_msg, size_t out_msg_len) {
    if (!sig || !sig->last_error_valid) return 0;
    if (out_code) *out_code = sig->last_error_code;
    if (out_msg && out_msg_len > 0) {
        snprintf(out_msg, out_msg_len, "%s", sig->last_error_msg);
    }
    return 1;
}

static void drain_locked(nt_signaling_t *sig) {
    int drained = 0;
    if (!sig->ws) return;
    while (1) {
        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, 0); /* non-blocking */
        if (rlen <= 0 || !response) break;
        free(response);
        drained++;
    }
    if (drained > 0) {
        /* SO-00：SB-03 的现场判据 —— 这条必须在 release 产物里可见。 */
        NT_LOG_TIMING("signaling: drained %d queued messages (id=%s)", drained, sig->id);
    }
}

/* T-02：它也是 socket 读者（且就在 wait_candidates 之前，见 channel.c），
 * 所以同样要登记 —— 非阻塞只是"快"，不代表销毁时可以撞上它。 */
void nt_signaling_drain(nt_signaling_t *sig) {
    if (!sig) return;
    if (signaling_wait_enter(sig) != NT_OK) return;
    drain_locked(sig);
    (void)signaling_wait_leave(sig, NT_OK); /* void 返回：归一无处可去 */
}

/* ── Push-event interceptor ──
 *
 * Check whether a received message is an unsolicited push event that should
 * either interrupt the wait or be consumed while the wait continues.
 * Call this right after json_get_type() in every blocking read loop.
 *
 * 🔴 **三态返回（S2，2026-10-23）**：
 *
 *      0 = 不是 push 事件（调用方按原逻辑处理这条消息）
 *      1 = 终止等待（调用方 free(response) 并返回 NT_ERR_PEER_DISCONNECTED）
 *      2 = **已处理，继续等待**（调用方 free(response) 后 `continue`）
 *
 * 为什么要第三态：`pairing_state` 通常在 pitcher **阻塞在
 * `nt_channel_wait_connection`** 时到达（用户在列表页点机器）。把它当成
 * "没认出的消息"丢掉 ⇒ 状态永远进不了本地文件；当成 1 ⇒ 正在等的连接被
 * 无故打断。⇒ 必须"消费掉、但不结束等待"。
 *
 * ⚠️ **6 个调用点必须同批改成三态**（`check_push_event(` 的全部调用点）。
 * 只改一半的表现是"某条路径上 pairing_state 被丢掉"，极难归因。
 */
#define NT_PUSH_EVENT_NONE      0
#define NT_PUSH_EVENT_TERMINATE 1
#define NT_PUSH_EVENT_HANDLED   2
/* SB-18（2026-10-30）：服务端空闲等待里收到"上一场配对已释放"。
 * 与 HANDLED 的差别只在**要不要让通道层丢连接** —— 见 `check_push_event`。 */
#define NT_PUSH_EVENT_PEER_GONE 3

static int check_push_event(nt_signaling_t *sig, const char *type,
                            const char *response, int session_wait) {
    /* 🔴 必须排在 peer_disconnected **之前**（实施单 §3.3）：后者的分支会
     * 清 reserved 并终止等待 —— pairing_state 不该走上那条路。 */
    if (strcmp(type, "pairing_state") == 0) {
        signaling_apply_pairing_state(sig, response);
        return NT_PUSH_EVENT_HANDLED;
    }
    if (strcmp(type, "peer_disconnected") == 0) {
        char reason[128] = {0};
        json_get_string(response, "reason", reason, sizeof(reason));
        /* 对端走了 ⇒ 配对不再成立。C 侧的其它清零点只有显式 false 与 max-age。 */
        signaling_reset_pairing_state(sig);
        /* ── 2026-10-30（跨机复验）：**服务端等新会话时它不是故障** ──
         *
         * pitcher（server）的空闲等待等的是"任何一台机器来找我"，而这条
         * `peer_disconnected` 是**上一场配对**释放的通知（catcher 退出 ⇒
         * 协调器放配对 ⇒ 推这条）。把它当 TERMINATE ⇒ `-10` ⇒ 通道 ERROR ⇒
         * pitcher 每场都白拆一次通道（现场日志：`peer_disconnected during
         * wait_candidates` + `full teardown`，随后重连）。
         *
         * 角色不对称：catcher（client）等的是"某台机器答应我"，对端走了
         * ⇒ 这次请求不可能成功，必须立刻返回（`test_channel_wait_push` ②）。
         * 所以只有 `session_wait` 为真的调用点（server 的 wait_candidates）
         * 消费掉它继续等；其余 5 个等待点（SDP 交换 / 注册 / 心跳等）保持原语义。 */
        if (session_wait) {
            NT_LOG_ERROR("signaling: peer_disconnected while waiting for a session "
                         "(previous pairing released, reason=%s) — dropping stale ICE",
                         reason);
            /* 🔴 2026-10-30（现场回归）：**必须重发 `pitcher_ready`**。
             *
             * 协调器在推这条 `peer_disconnected` 的同时会把本连接置成"未就绪"
             * （`notifyPeerDisconnected`，ST-22 的假设是"对端接下来会拆/重建通道，
             * 重建后自己会重新宣告"）。但 SB-17 之后服务端空闲等待**不重建**、
             * 继续等 —— 不重新宣告就永远停在"未就绪"：用户退出 catcher 立刻再连，
             * 第二场要等满 30 s 空闲超时（worker 下一次 wait_connection）才被派单，
             * 现场表现就是"第二场没画面"。
             *
             * 这里本端**确实**还在等新会话（只是上一场配对被释放了）⇒ 重发 ready
             * 是陈述事实，不是补偿。失败不看返回值：下一次进入等待时会再发一次。 */
            (void)nt_signaling_send_pitcher_ready(sig);
            /* ── SB-18（2026-10-30）：还要**告诉通道层丢连接** ──
             *
             * 这条 `peer_disconnected` 的含义就是"对端没了"（catcher 退出 /
             * 归还机器 / SDP 超时）。上一场那三条 ICE 的对端已经不在，保活再发
             * 只会：① 每 15 s 三条 `nt_send: not connected`；② 三拍（~45 s）后
             * 判 peer unreachable ⇒ 通道 ERROR ⇒ 宿主销毁重建。
             *
             * 🔴 它**不**影响秒开：秒开走的是同一场配对的 `session_resume`，
             *    那条路上协调器不推这条（`--reuse` 实测 0 次）。
             * 返回一个与 HANDLED 不同的值，由通道层丢掉死连接后继续等
             * （NT_ERR_PEER_GONE 的语义见 nat_traverse_internal.h）。 */
            return NT_PUSH_EVENT_PEER_GONE;
        }
        NT_LOG_ERROR("signaling: peer_disconnected during blocking wait (reason=%s)", reason);
        return NT_PUSH_EVENT_TERMINATE;
    }
    if (strcmp(type, "session_stop_notify") == 0) {
        char reason[128] = {0};
        json_get_string(response, "reason", reason, sizeof(reason));
        /* 🔴 **不清 reserved**（R4）：停流只结束 streaming；配对还在。 */
        if (session_wait) {
            /* 同理：上一场停流的通知与下一次会话无关。 */
            NT_LOG_INFO("signaling: stale session_stop_notify while waiting for a session "
                        "(reason=%s) — ignored", reason);
            return NT_PUSH_EVENT_HANDLED;
        }
        NT_LOG_ERROR("signaling: session_stop_notify during blocking wait (reason=%s)", reason);
        return NT_PUSH_EVENT_TERMINATE;
    }
    return NT_PUSH_EVENT_NONE;
}

static int poll_events_locked(nt_signaling_t *sig) {
    int best_event = NT_SIG_EVENT_NOTHING;

    while (1) {
        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, 0); /* non-blocking */
        if (rlen == WS_RECV_CLOSED) {
            sig->connected = 0;
            if (best_event == NT_SIG_EVENT_NOTHING) best_event = NT_SIG_EVENT_CLOSED;
            break;
        }
        if (rlen == WS_RECV_ERROR) {
            /* 🔴 2026-10-29（SB-02）：socket 出错必须**报出去**。
             * 以前它和"这一拍没数据"走同一支，于是 `nt_channel_poll` 只看到
             * `NT_SIG_EVENT_NOTHING` ⇒ 上层既不重连、也不知道数据面/信令面已经坏了。
             * `connected=0` 交给心跳线程的下一拍去重连（既有自愈路径）。 */
            NT_LOG_ERROR("signaling: poll_events: socket error — connected=0, will reconnect");
            sig->connected = 0;
            if (best_event == NT_SIG_EVENT_NOTHING) best_event = NT_SIG_EVENT_CLOSED;
            break;
        }
        if (rlen < 0 || !response) {
            /* No more messages (non-blocking read timed out) */
            break;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        /* Dispatch heartbeat_ack internally */
        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            if (best_event < NT_SIG_EVENT_HEARTBEAT_ACK)
                best_event = NT_SIG_EVENT_HEARTBEAT_ACK;
            continue;
        }

        /* S2：配对状态（reserved=true/false）。它是状态更新，不是终止事件 ——
         * 排空循环本来就是"读掉就丢"，这里必须**先处理再丢**。 */
        if (strcmp(type, "pairing_state") == 0) {
            signaling_apply_pairing_state(sig, response);
            free(response);
            continue;
        }

        /* Detect peer_disconnected from coordinator -- highest-priority event.
         * Unlike session_stop_notify (stop stream, keep channel), this tells
         * the pitcher to also destroy the channel (full teardown). */
        if (strcmp(type, "peer_disconnected") == 0) {
            char reason[128] = {0};
            json_get_string(response, "reason", reason, sizeof(reason));
            NT_LOG_ERROR("signaling: peer_disconnected received (reason=%s)", reason);
            /* 🔴 ST-21（2026-10-27）：与 `check_push_event` 同口径 —— 对端走了
             * ⇒ 配对不再成立，`reserved` 必须当场清。
             *
             * 这里是 pitcher 的**普通轮询**路径（`nt_channel_poll` →
             * `nt_signaling_poll_events`）。原来它只打日志、不碰配对状态，
             * 于是「不在阻塞等待里」收到 `peer_disconnected` 时 reserved 只能等
             * 180s max-age（真机实测约 3m47s 才从 busy 变 idle）。
             * 同一个事件有两个消费路径时，**两条都要清** —— 只写在
             * `check_push_event` 里不等于两条路径都实现。
             * ⚠️ `session_stop_notify` **不**清（R4：停流只结束 streaming）。 */
            signaling_reset_pairing_state(sig);
            free(response);
            return NT_SIG_EVENT_PEER_DISCONNECTED;
        }

        /* Detect session_stop_notify from coordinator */
        if (strcmp(type, "session_stop_notify") == 0) {
            char reason[128] = {0};
            json_get_string(response, "reason", reason, sizeof(reason));
            NT_LOG_ERROR("signaling: session_stop_notify received (reason=%s)", reason);
            free(response);
            /* SESSION_STOP_NOTIFY is the highest-priority event —
             * return immediately so the caller can act on it. */
            return NT_SIG_EVENT_SESSION_STOP_NOTIFY;
        }

        /* 🔴 协调器的 `error` **必须记下来再丢**（2026-10-19）。
         *
         * 本函数是"读到就 free"的排空循环，而 `error` 不属于任何事件类型 ⇒
         * 它会和 sdp_peer / hole_punch_ready 一样被静默丢掉。后果是
         * **调用方看到的是"等满超时"，而不是协调器说的那句话**：
         * `client_wait_connection` 开头就调本函数排空，而 404/504 完全可能
         * 恰好落在"发完 request_session"与"进等待"之间 —— 实测就是这样
         * （catcher 的 `test_machine_list` ⑥：504 被吃掉 ⇒ 报超时）。
         * ⇒ 记进 last_error（**不改变本函数的返回值语义**），由
         *   `nt_signaling_last_error()` 供调用方读取。 */
        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error (drained by poll_events): %s", errmsg);
            signaling_record_error(sig, response);
            free(response);
            continue;
        }

        /* 🔴 SB-03（2026-10-29）：**会话建立消息不丢**。
         *
         * 本函数是"读到就 free"的排空循环，而它挂在两个 `*_wait_connection` 的
         * **入口**。这三种消息只要落在那一刻就会被后面那行
         * `Ignore other messages (stale sdp_peer, hole_punch_ready, etc.)` 吃掉，
         * 于是等待方等满超时 —— 而协调器那边会话已经建好了。
         * 现场样本：`TODO.md` §E 第 1 条（"第二个 catcher 连不上"）。
         *
         * 存单槽、由 `wait_candidates_locked` 优先取走。 */
        if (strcmp(type, "session_assigned") == 0 ||
            strcmp(type, "candidates_exchange") == 0 ||
            strcmp(type, "session_resume") == 0) {
            size_t need = strlen(response) + 1;
            char  *copy = (char *)malloc(need);
            if (copy != NULL) {
                memcpy(copy, response, need);
                free(sig->pending_session_msg);   /* 单槽：新的覆盖旧的 */
                sig->pending_session_msg = copy;
                NT_LOG_ERROR("signaling: %s intercepted during drain — kept for the next wait",
                             type);
                if (best_event < NT_SIG_EVENT_SESSION_PENDING) {
                    best_event = NT_SIG_EVENT_SESSION_PENDING;
                }
            }
            else {
                /* 分配不出来也不能丢：**不 free** 也做不到（response 由本函数持有），
                 * 至少把这件事喊出来 —— 否则又是"静默丢消息"。 */
                NT_LOG_ERROR("signaling: %s encountered during drain but out of memory — LOST",
                             type);
            }
            free(response);
            continue;
        }

        /* Ignore other messages (stale sdp_peer, hole_punch_ready, etc.) */
        free(response);
    }

    return best_event;
}

/* T-02：它写 sig->connected、读 sig->ws，和 drain 同属"同样是读者"那一类
 * （nt_channel_poll 会调它），所以一并登记。 */
int nt_signaling_poll_events(nt_signaling_t *sig) {
    int rc;
    if (!sig) return NT_SIG_EVENT_ERROR;
    if (signaling_wait_enter(sig) != NT_OK) return NT_SIG_EVENT_ERROR;
    if (!sig->ws || !sig->connected) rc = NT_SIG_EVENT_ERROR;
    else                             rc = poll_events_locked(sig);
    rc = signaling_wait_leave(sig, rc);
    /* signaling_wait_leave 把「已 aborted」归一成 NT_ERR_ABORTED，但本函数的
     * 取值域是 NT_SIG_EVENT_*；不翻译的话它会落到 nt_channel_poll 的 default
     * 分支被当成"什么都没发生"—— 那正是本项目最不想要的静默降级。 */
    return (rc == NT_ERR_ABORTED) ? NT_SIG_EVENT_ERROR : rc;
}

nt_signaling_t *nt_signaling_connect(const char *coordinator_url,
                                     const char *role,
                                     const char *id,
                                     const nt_candidates_t *local) {
    if (!coordinator_url || !role || !id || !local) return NULL;

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) return NULL;

    if (signaling_do_connect(sig, coordinator_url, role, id, local) != 0) {
        /* T-15: nt_signaling_create() initialised this; freeing without
         * destroying it leaks a CRITICAL_SECTION on every failed connect.
         * T-02: 同理，wait_mutex / wait_cond 也必须成对销毁。 */
        pal_mutex_destroy(&sig->reconnect_mutex);
        pal_cond_destroy(&sig->wait_cond);
        pal_mutex_destroy(&sig->wait_mutex);
        pal_mutex_destroy(&sig->state_mutex);
        free(sig);
        return NULL;
    }

    return sig;
}

int nt_signaling_request_session(nt_signaling_t *sig, const char *target_id) {
    if (!sig) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    char msg[2048];
    /* SO-01b：client 的候选是**注册之后**才采集的（见 nt_signaling_open）。
     * 那次采集万一失败（极端情况），退回通道缓存里的那一份 —— 发一份空候选
     * 出去等于让对端没有任何候选可用，表现为"连不上"，而不是"慢一点"。 */
    const nt_candidates_t *cand = &sig->local;
    nt_candidates_t cached;
    if (nt_candidates_is_empty(cand) && nt_channel_cache_peek(&cached)) {
        cand = &cached;
    }
    /* SB-07：见 register 那一处 */
    int mlen = json_build_request_session(msg, sizeof(msg), target_id, cand);
    if (mlen < 0 || (size_t)mlen >= sizeof(msg)) {
        NT_LOG_ERROR("signaling: request_session 报文构造失败（len=%d）", mlen);
        return NT_ERR_INVALID;
    }

    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }

    NT_LOG_INFO("signaling: requested session (target=%s)", target_id ? target_id : "any");
    return NT_OK;
}

/* ── TURN 三件套的解析（🔴 必须先清零） ──

 * **为什么要有这个函数，而不是两处各写三行**（2026-09-24 修一个真缺陷）：
 * `json_get_string` 在**键不存在**时返回 -1，但**不碰输出缓冲区**；而这里的输出目标
 * 是**常驻字段** `sig->turn_server` / `_username` / `_password`。两条携带凭证的消息
 * 线格式又**不对称**（都是 Go 侧的 `omitempty` 决定的）：
 *
 *	session_assigned   （→ catcher）  无 omitempty ⇒ 空值是 `"turn_server":""` ⇒ 覆盖成空串 ✅
 *	candidates_exchange（→ pitcher）  有 omitempty ⇒ 空值时**整键省略**     ⇒ 旧值留下 ❌
 *
 * ⇒ pitcher 会拿着**上一次会话**的中继地址去申请分配。libjuice 只要 relay 条目还 PENDING
 * 就不算 gathering 完成（`src/agent.c: agent_update_gathering_done`）⇒ 端侧发 SDP 前的
 * `nt_wait_gathering_done(conn, 10000)`（`channel.c` 的 `:300`/`:354`）**每通道白等满 10 秒** ——
 * 与《级联实施方案》§9.4 的症状一模一样，只是触发者是"地址变过"而不是"地址是空的"。
 * 实测（2026-09-24）：pitcher 进程跨两次会话没重启 ⇒ 第二次 LC **一个字段都没下发**，
 * 它仍指着第一次那个死地址 ⇒ 仍是 10.37s（真机证据 `tools/lcdrv/evidence/真机级联-20260924/`）。
 *
 * ⚠️ 判据：**"消息没带凭证" = "没有凭证"**，绝不是"沿用上一份"。
 * ⚠️ 只清零再赋值，**不改线格式** —— `candidates_exchange` 的 `omitempty` 是既有形态，
 *    动它会让"不配 -upstream 时与改造前逐字一致"（判据 12）失效。
 *
 * ⚠️ **它为什么不是 `static`、又为什么收缓冲区而不是收 `sig`**：清零这件事**必须能被测到** ——
 *    上一个版本就是因为"只有读码能看"才活了两天。收三个缓冲区（而不是 `nt_signaling_t*`）
 *    使 `tests/test_turn_parse.c` 无需看见结构体定义就能直接喂 JSON 断言；
 *    它**不进公开头**（`signaling_client.h`），只在 `nat_traverse_internal.h` 里声明。 */
void nt_parse_turn_fields(const char *response,
                          char *server, size_t server_len,
                          char *user, size_t user_len,
                          char *pass, size_t pass_len) {
    if (server && server_len) server[0] = '\0';
    if (user && user_len) user[0] = '\0';
    if (pass && pass_len) pass[0] = '\0';
    if (!response) return;
    if (server && server_len) json_get_string(response, "turn_server", server, server_len);
    if (user && user_len) json_get_string(response, "turn_username", user, user_len);
    if (pass && pass_len) json_get_string(response, "turn_password", pass, pass_len);
}

/* ── SB-03（2026-10-29）：会话建立消息的**统一处理入口** ──
 *
 * 为什么抽出来：同一条消息现在有两个来源 ——
 *   ① socket 上直接读到的；
 *   ② `poll_events_locked` 排空时**截获存进** `pending_session_msg` 的
 *      （它挂在两个 `*_wait_connection` 的入口，那一拍的消息以前会被当垃圾丢掉）。
 * 两条路必须**逐字同形**地解析，否则"截获那条"会以另一套语义生效 ——
 * 那正是本项目反复踩的"同一个事件两条消费路径只改了一条"。
 *
 * 返回 1 = 已处理（`sig` 的会话字段已更新，`out_remote` / `out_session` 已给出结果），
 *      0 = 这条不是会话建立消息。 */
static int apply_session_msg(nt_signaling_t *sig, const char *response, const char *type,
                             nt_candidates_t *out_remote, const char **out_session) {
    int assigned   = (strcmp(type, "session_assigned") == 0);
    int candidates = (strcmp(type, "candidates_exchange") == 0);
    int resume     = (strcmp(type, "session_resume") == 0);
    if (!assigned && !candidates && !resume) return 0;

    if (resume) {
        /* 通道复用：协调器告诉两端在既有 ICE 通道上直接新建一条流。
         * **没有候选** —— 调用方（`channel.c`）看到空候选就跳过 ICE 直接 READY。 */
        json_get_string(response, "session_id", sig->session_id, sizeof(sig->session_id));
        sig->conv_id = json_get_uint32(response, "conv_id");
        NT_LOG_ERROR("signaling: session_resume (session=%s, conv_id=0x%08X) — skip ICE, reuse channel",
                     sig->session_id, sig->conv_id);
        memset(out_remote, 0, sizeof(*out_remote));
    }
    else {
        parse_message_candidates(response, &sig->remote);
        json_get_string(response, "session_id", sig->session_id, sizeof(sig->session_id));
        nt_parse_turn_fields(response,
                             sig->turn_server, sizeof(sig->turn_server),
                             sig->turn_username, sizeof(sig->turn_username),
                             sig->turn_password, sizeof(sig->turn_password));
        /* SO-01：见 register_ack 同一处。会话消息是**第二条**刷新点（重连后
         * 协调器可能换了地址；本地未显式配置才生效）。 */
        {
            char stun_addr[256] = {0};
            if (json_get_string(response, "stun_addr", stun_addr, sizeof(stun_addr)) == 0) {
                nt_config_apply_coordinator_stun(stun_addr);
            }
        }
        sig->conv_id = json_get_uint32(response, "conv_id");
        NT_LOG_ERROR("signaling: %s (session=%s, conv_id=0x%08X, turn=%s)", type,
                     sig->session_id, sig->conv_id,
                     sig->turn_server[0] ? sig->turn_server : "(none)");
        *out_remote = sig->remote;
    }

    if (out_session) *out_session = sig->session_id;
    return 1;
}

static int wait_candidates_locked(nt_signaling_t *sig,
                                  nt_candidates_t *out_remote,
                                  const char **out_session,
                                  uint32_t timeout_ms,
                                  int ignore_session_push) {
    if (!sig || !out_remote) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    /* ── ST-22（2026-10-27）：服务端在**进入阻塞读之前**宣告就绪 ──
     *
     * 时序是全部要点：调用方 `server_wait_connection()` 已经先做完了
     * `poll_events` 排空（那是"读到就 free"的循环），从这里往下读到的东西
     * 不会再经过它。⇒ 协调器收到 `pitcher_ready` 之后才下发的
     * `candidates_exchange` 一定会被下面的 `ws_recv_text` 读到。
     *
     * 🔴 失败**不能**继续等：没宣告出去，协调器不会下发会话，等满超时也等不到。
     *    返回错误 ⇒ 通道进 ERROR ⇒ worker 下一轮重建并重新宣告。 */
    if (strcmp(sig->role, "server") == 0) {
        int ready_ret = nt_signaling_send_pitcher_ready(sig);
        if (ready_ret != NT_OK) {
            NT_LOG("signaling: pitcher_ready not sent (%d) — refusing to wait", ready_ret);
            return ready_ret;
        }
    }

    /* 🔴 2026-10-29（SB-01）：**绝对截止**。这里原来是"每读到一条消息就重给满
     * `timeout_ms`"，而 catcher 的心跳每 10 s 让协调器回一条 `heartbeat_ack` ⇒
     * 每一轮都 `continue` 并重新给满 350 s ⇒ `kDefaultWaitConnectionTimeoutMs`
     * 那句注释写的"350 s 只是兜底"**永远到不了**（现场表现：catcher 停在
     * `channel: assigned`，不失败也不前进）。与 ST-22 修的三个 SDP 等待同形。 */
    uint32_t deadline = 0;
    int bounded = wait_bounded(timeout_ms, &deadline);

    while (1) {
        /* 🔴 SB-03（2026-10-29）：**先取排空阶段截获的那条**。
         * 它来自 `poll_events_locked` —— 那个函数的调用点在两个
         * `*_wait_connection` 的**入口**，所以"会话已分配"完全可能在我们开始
         * 阻塞之前就到了。以前它会被排空当垃圾 free 掉，然后这里等满超时。 */
        if (sig->pending_session_msg != NULL) {
            char *pending = sig->pending_session_msg;
            sig->pending_session_msg = NULL;
            char ptype[64];
            int handled = (json_get_type(pending, ptype, sizeof(ptype)) == 0) &&
                          apply_session_msg(sig, pending, ptype, out_remote, out_session);
            free(pending);
            if (handled) return NT_OK;
            /* 不该发生（槽里只存那三种）；真发生也不当判据，继续等。 */
            NT_LOG("signaling: pending message was not a session message — dropped");
        }

        uint32_t chunk = wait_remaining(timeout_ms, bounded, deadline);
        if (bounded && chunk == 0) {
            NT_LOG("signaling: timeout waiting for candidates (absolute deadline)");
            return NT_ERR_TIMEOUT;
        }

        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, chunk);
        if (rlen == WS_RECV_PING) {
            /* Ping handled, retry */
            continue;
        }
        if (rlen < 0) {
            /* 超时 - 连接还活着，不要标 disconnected。
             * 顺序仍然要紧：!response 对负返回值同样成立，所以这一支必须排在
             * close 分支**之前**（Bug 27）。
             * 🔴 2026-10-29（SB-02）：原来这里一律返回 `NT_ERR_TIMEOUT`，于是
             * socket 复位（10054）被报成"超时" —— 见 `ws_fail_to_err`。 */
            return ws_fail_to_err(sig, rlen, "waiting for candidates", NT_ERR_TIMEOUT);
        }
        if (rlen == WS_RECV_CLOSED || !response) {
            sig->connected = 0;
            /* Connection closed */
            return NT_ERR_NETWORK;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            continue;
        }

        int ev = check_push_event(sig, type, response, ignore_session_push);
        if (ev == NT_PUSH_EVENT_HANDLED) {
            /* pairing_state / 上一场停流的通知已消费；本次等待继续（S2） */
            free(response);
            continue;
        }
        if (ev == NT_PUSH_EVENT_PEER_GONE) {
            /* SB-18：上一场配对已释放 ⇒ 手里的 ICE 没对端了。交给通道层丢掉
             * 死连接后**继续等**（不是失败，见 NT_ERR_PEER_GONE 的注释）。 */
            free(response);
            return NT_ERR_PEER_GONE;
        }
        if (ev == NT_PUSH_EVENT_TERMINATE) {
            free(response);
            return NT_ERR_PEER_DISCONNECTED;
        }

        if (apply_session_msg(sig, response, type, out_remote, out_session)) {
            free(response);
            return NT_OK;
        }

        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error: %s", errmsg);
            signaling_record_error(sig, response);   /* 🔴 必须在 free 之前读 */
            free(response);
            return NT_ERR_INVALID;
        }

        free(response);
    }
}

int nt_signaling_wait_candidates(nt_signaling_t *sig,
                                 nt_candidates_t *out_remote,
                                 const char **out_session,
                                 uint32_t timeout_ms,
                                 int ignore_session_push) {
    if (!sig || !out_remote) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    const uint32_t t0 = pal_get_tick_ms();
    int ret = wait_candidates_locked(sig, out_remote, out_session, timeout_ms,
                                     ignore_session_push);
    /* SO-00：会话分配（session_assigned）的等待耗时 —— §2.1 第一段的起点。
     *
     * 服务端的 `NT_ERR_TIMEOUT` **不测**：pitcher 的 30 s 等不到人是**空闲**，
     * 不是一段被测量的等待（它每 30 s 循环一次，一天几千行，而信息量为零）。
     * 真正的测量点在"有人来找我"之后的那几段 —— 那些照样打。 */
    if (!(ret == NT_ERR_TIMEOUT && strcmp(sig->role, "server") == 0)) {
        NT_LOG_TIMING("signaling: wait_candidates returned %d after %u ms (budget=%u ms)",
                      ret, pal_get_tick_ms() - t0, timeout_ms);
    }
    return signaling_wait_leave(sig, ret);
}

/* Escape a string for JSON (RFC 8259 §7).
 * Handles: \\, \", \b, \f, \n, \r, \t, and \u00XX for all other control chars.
 * Returns number of bytes written to out (excluding null terminator), or -1 on overflow. */
/* ── SB-07（2026-10-29）：转义失败**必须**留下一个合法的空串 ──
 *
 * 原来溢出的三条 `return -1` 之前**没有写 `out[out_size-1] = '\0'`**，而四个
 * `json_build_*` 都不检查返回值、接着把这块栈数组当 C 字符串交给 `snprintf("%s")`
 * ⇒ **栈上越界读**（还会把脏数据塞进 JSON 发出去）。
 * `nt_signaling_send_sdp` 检查了返回值 —— 说明契约本来就存在，只是另外四处没守。
 *
 * 现在：溢出时先把缓冲区置成空串，再返回 -1。调用方**仍然**必须检查返回值
 * （空串进 JSON 会得到 `"id":""`，那是合法 JSON，但语义是错的）。 */
#define JSON_ESC_FAIL(out, out_size)                        \
    do {                                                    \
        if ((out) != NULL && (out_size) > 0) {              \
            (out)[0] = '\0';                                \
        }                                                   \
        return -1;                                          \
    } while (0)

static int json_escape_string(char *out, size_t out_size, const char *in) {
    size_t oi = 0;
    if (out == NULL || out_size == 0) return -1;
    if (in == NULL) { out[0] = '\0'; return 0; }
    for (size_t i = 0; in[i]; i++) {
        unsigned char c = (unsigned char)in[i];
        const char *esc = NULL;
        switch (c) {
        case '\\': esc = "\\\\"; break;
        case '"':  esc = "\\\""; break;
        case '\b': esc = "\\b";  break;
        case '\f': esc = "\\f";  break;
        case '\n': esc = "\\n";  break;
        case '\r': esc = "\\r";  break;
        case '\t': esc = "\\t";  break;
        default:   break;
        }
        if (esc) {
            size_t elen = strlen(esc);
            if (oi + elen >= out_size) JSON_ESC_FAIL(out, out_size);
            memcpy(out + oi, esc, elen);
            oi += elen;
        } else if (c < 0x20) {
            /* \u00XX escape for remaining control characters (0x00-0x1F) */
            if (oi + 7 >= out_size) JSON_ESC_FAIL(out, out_size);
            int n = snprintf(out + oi, 7, "\\u%04x", c);
            oi += (size_t)n;
        } else {
            if (oi + 1 >= out_size) JSON_ESC_FAIL(out, out_size);
            out[oi++] = (char)c;
        }
    }
    if (oi >= out_size) JSON_ESC_FAIL(out, out_size);
    out[oi] = '\0';
    return (int)oi;
}

/* Unescape a JSON string in-place: \\n → \n, \\r → \r, \\t → \t, \\" → ", \\\\ → \\ */
static void json_unescape_inplace(char *s) {
    size_t wi = 0;
    for (size_t ri = 0; s[ri]; ri++) {
        if (s[ri] == '\\' && s[ri + 1]) {
            char next = s[++ri];
            switch (next) {
            case 'n':  s[wi++] = '\n'; break;
            case 'r':  s[wi++] = '\r'; break;
            case 't':  s[wi++] = '\t'; break;
            case '"':  s[wi++] = '"';  break;
            case '\\': s[wi++] = '\\'; break;
            default:   s[wi++] = '\\'; s[wi++] = next; break;
            }
        } else {
            s[wi++] = s[ri];
        }
    }
    s[wi] = '\0';
}

int nt_signaling_send_sdp(nt_signaling_t *sig, const char *local_sdp) {
    if (!sig || !local_sdp) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    char escaped_sdp[8192];
    if (json_escape_string(escaped_sdp, sizeof(escaped_sdp), local_sdp) < 0) {
        NT_LOG("signaling: SDP too large to escape");
        return NT_ERR_INVALID;
    }

    char msg[8192];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"sdp_report\","
        "\"session_id\":\"%s\","
        "\"sdp\":\"%s\""
        "}",
        sig->session_id, escaped_sdp);

    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        NT_LOG("signaling: send sdp_report failed");
        return NT_ERR_NETWORK;
    }

    NT_LOG_INFO("signaling: sent sdp_report (session=%s, %zu bytes)",
           sig->session_id, strlen(local_sdp));
    return NT_OK;
}

/* ── ST-22（2026-10-27）：等待的**绝对截止** ──
 *
 * 🔴 原来的三个 SDP 等待都是 `ws_recv_text(sig->ws, &response, timeout_ms)`：
 *    每读到**一条**消息（心跳 ack、pairing_state、ping …）就重新给满 30s。
 *    只要消息流不停，等待**永不超时** —— 2026-10-27 现场 catcher 停在
 *    `channel: assigned` 一直没干净失败（用户手动退出才结束），就是这条。
 *
 * 现在在入口算一次 `deadline = now + timeout_ms`，每一轮只读"剩余时间"。
 * `pal_get_tick_ms()` 是 **uint32 单调毫秒**，所以剩余量用**无符号减法**
 * （`deadline - now`）在 32 位回绕时仍然正确（~49.7 天一次）。
 *
 * 🔴 **2026-10-29（SB-01）：`wait_bounded` 从"SDP 专用"改成**所有**阻塞等待共用。**
 *    ST-22 当年只修了三处 SDP 等待，**主等待 `wait_candidates_locked` 没修** ——
 *    而它正是最长的那一个（默认 350 s）：catcher 的心跳每 10 s 让协调器回一条
 *    `heartbeat_ack`，每一轮都 `continue` 并重给满 350 s ⇒ **兜底永远不到**。
 *    现在 `wait_candidates_locked` / `wait_ready_locked` / `wait_start_phase2_locked` /
 *    `recv_message_of_type` 全部走同一对 helper。
 *
 * ⚠️ `NT_TIMEOUT_INFINITE` / `NT_TIMEOUT_NONBLOCK` 保持原语义：不设截止。
 */
static int wait_bounded(uint32_t timeout_ms, uint32_t *out_deadline) {
    if (timeout_ms == NT_TIMEOUT_INFINITE || timeout_ms == NT_TIMEOUT_NONBLOCK) {
        *out_deadline = 0;
        return 0;
    }
    *out_deadline = pal_get_tick_ms() + timeout_ms;
    return 1;
}

/* 这一轮该读多少毫秒。返回 0 = **已到截止**（调用方按超时收场，不得再读）。
 *
 * 🔴 两个判据缺一不可：`left == 0` 是"正好到点"；`left > 0x7FFFFFFF` 是
 *    "已经被越过（或刚好绕过回绕）" —— 只看 `== 0` 时，一次迟到的唤醒会让
 *    剩余量变成约 42 亿毫秒，等于又给了一次无限等待。 */
static uint32_t wait_remaining(uint32_t timeout_ms, int bounded, uint32_t deadline) {
    if (!bounded) return timeout_ms;
    uint32_t left = deadline - pal_get_tick_ms();
    if (left == 0 || left > 0x7FFFFFFFu) return 0;
    return left;
}

/* ── 2026-10-29（SB-02）：ws_recv_text 的失败**不得**被压成一个错误码 ──
 *
 * `ws_recv_text` 现在区分 `WS_RECV_TIMEOUT`（没人说话，连接还好）与
 * `WS_RECV_ERROR`（socket 出错/复位）。这里把它翻译成本库的错误码，并保证：
 *
 *   · 超时 ⇒ 返回调用方指定的超时码（`timeout_err`，可以是
 *     `NT_ERR_TIMEOUT` 或 `NT_ERR_SDP_TIMEOUT`，取决于调用点的语义），
 *     **不动 `sig->connected`**；
 *   · 错误 ⇒ **清 `sig->connected`** 并返回 `NT_ERR_NETWORK` —— 心跳线程下一次
 *     发送失败就会重连，这是本库既有的自愈路径。
 *
 * 现场依据（pitcher 日志）：`recv_exact: recv returned -1 (err=10054)` 之后
 * 上层报的是 `wait_candidates timeout`，于是一次真实的连接复位被记成"没人说话"，
 * 既没重连、也没有一条能看出"连接死了"的日志。 */
static int ws_fail_to_err(nt_signaling_t *sig, int rlen, const char *where, int timeout_err) {
    if (rlen == WS_RECV_TIMEOUT) {
        NT_LOG_INFO("signaling: timeout while %s", where);
        return timeout_err;
    }
    NT_LOG_ERROR("signaling: connection unusable while %s (ws_ret=%d) — connected=0, will reconnect",
                 where, rlen);
    sig->connected = 0;
    return NT_ERR_NETWORK;
}

static int recv_sdp_locked(nt_signaling_t *sig,
                           char *out_peer_sdp, size_t peer_sdp_size,
                           uint32_t timeout_ms) {
    if (!sig || !out_peer_sdp) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    uint32_t deadline = 0;
    int bounded = wait_bounded(timeout_ms, &deadline);

    while (1) {
        uint32_t chunk = wait_remaining(timeout_ms, bounded, deadline);
        if (bounded && chunk == 0) {
            NT_LOG("signaling: timeout waiting for peer SDP (absolute deadline)");
            return NT_ERR_SDP_TIMEOUT;
        }

        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, chunk);
        if (rlen == WS_RECV_PING) continue;
        if (rlen < 0) {
            /* 超时 vs 连接坏了：见 ws_fail_to_err（SB-02）。
             * 顺序仍有意义：!response 对负返回值同样成立，所以这一支必须排在
             * close 分支**之前**（Bug 27）。 */
            return ws_fail_to_err(sig, rlen, "waiting for peer SDP", NT_ERR_SDP_TIMEOUT);
        }
        if (rlen == WS_RECV_CLOSED || !response) {
            sig->connected = 0; /* actual close frame from peer */
            return NT_ERR_NETWORK;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            continue;
        }

        int ev = check_push_event(sig, type, response, 0);
        if (ev == NT_PUSH_EVENT_HANDLED) {
            /* pairing_state 已消费；本次等待继续（S2） */
            free(response);
            continue;
        }
        if (ev == NT_PUSH_EVENT_TERMINATE) {
            free(response);
            return NT_ERR_PEER_DISCONNECTED;
        }

        if (strcmp(type, "sdp_peer") == 0) {
            if (json_get_string(response, "sdp", out_peer_sdp, peer_sdp_size) != 0) {
                NT_LOG("signaling: sdp_peer missing sdp field");
                free(response);
                return NT_ERR_INVALID;
            }
            json_unescape_inplace(out_peer_sdp);
            NT_LOG_INFO("signaling: received peer SDP (%zu bytes)", strlen(out_peer_sdp));
            free(response);
            return NT_OK;
        }

        if (strcmp(type, "hole_punch_ready") == 0) {
            /* Also accept hole_punch_ready as SDP source (backwards compat) */
            if (json_get_string(response, "peer_sdp", out_peer_sdp, peer_sdp_size) != 0) {
                NT_LOG("signaling: hole_punch_ready missing peer_sdp");
                free(response);
                return NT_ERR_INVALID;
            }
            json_unescape_inplace(out_peer_sdp);
            NT_LOG_INFO("signaling: hole_punch_ready with peer SDP (%zu bytes)",
                   strlen(out_peer_sdp));
            free(response);
            return NT_OK;
        }

        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error: %s", errmsg);
            signaling_record_error(sig, response);   /* 🔴 必须在 free 之前读 */
            free(response);
            return NT_ERR_INVALID;
        }

        free(response);
    }
}

int nt_signaling_recv_sdp(nt_signaling_t *sig,
                          char *out_peer_sdp, size_t peer_sdp_size,
                          uint32_t timeout_ms) {
    if (!sig || !out_peer_sdp) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    const uint32_t t0 = pal_get_tick_ms();
    int ret = recv_sdp_locked(sig, out_peer_sdp, peer_sdp_size, timeout_ms);
    /* SO-00：对端 SDP 的到达耗时（SDP 交换的一半，另一半是本地 gather）。 */
    NT_LOG_TIMING("signaling: recv_sdp(video) returned %d after %u ms (budget=%u ms)",
                  ret, pal_get_tick_ms() - t0, timeout_ms);
    return signaling_wait_leave(sig, ret);
}

int nt_signaling_send_sdp_ch(nt_signaling_t *sig, const char *local_sdp,
                              const char *channel) {
    if (!sig || !local_sdp || !channel) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    char escaped_sdp[8192];
    if (json_escape_string(escaped_sdp, sizeof(escaped_sdp), local_sdp) < 0) {
        NT_LOG("signaling: SDP too large to escape");
        return NT_ERR_INVALID;
    }

    char msg[8192];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"sdp_report\","
        "\"session_id\":\"%s\","
        "\"sdp\":\"%s\","
        "\"channel\":\"%s\""
        "}",
        sig->session_id, escaped_sdp, channel);

    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        NT_LOG("signaling: send sdp_report (channel=%s) failed", channel);
        return NT_ERR_NETWORK;
    }

    NT_LOG_INFO("signaling: sent sdp_report (session=%s, channel=%s, %zu bytes)",
           sig->session_id, channel, strlen(local_sdp));
    return NT_OK;
}

static int recv_sdp_ch_locked(nt_signaling_t *sig,
                              char *out_peer_sdp, size_t peer_sdp_size,
                              const char *channel, uint32_t timeout_ms) {
    if (!sig || !out_peer_sdp || !channel) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    /* ST-22：与 recv_sdp_locked 同一处绝对截止。返回值**保持** NT_ERR_TIMEOUT ——
     * 这是 phase-2（audio/control）的收尾等待，不参与 catcher_start 的
     * "归还配对 + 整链重试"决策（视频那时已经在流了）。 */
    uint32_t deadline = 0;
    int bounded = wait_bounded(timeout_ms, &deadline);

    while (1) {
        uint32_t chunk = wait_remaining(timeout_ms, bounded, deadline);
        if (bounded && chunk == 0) {
            NT_LOG("signaling: timeout waiting for peer SDP (channel=%s, absolute deadline)",
                   channel);
            return NT_ERR_TIMEOUT;
        }

        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, chunk);
        if (rlen == WS_RECV_PING) continue;
        if (rlen < 0) {
            /* 见 ws_fail_to_err（SB-02）：超时与连接损坏必须分开。 */
            return ws_fail_to_err(sig, rlen, "waiting for peer SDP (phase 2)", NT_ERR_TIMEOUT);
        }
        if (rlen == WS_RECV_CLOSED || !response) {
            sig->connected = 0; /* actual close frame from peer */
            return NT_ERR_NETWORK;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            continue;
        }

        /* 🔴 push 事件补齐（2026-09-25）：与 recv_message_of_type 里那一处同因
         * —— 等待循环缺了 check_push_event ⇒ 等待者收不到 peer_disconnected，
         * 对端走了却要等满超时。本条影响的正是**跨网音频通道**的 SDP 交换。
         * （原文写「原因同 exchange_sdp_locked」，该函数随端口预测特性于
         * 2026-09-30 P1.5 删除；引用改为仍在的那个底座。） */
        int ev = check_push_event(sig, type, response, 0);
        if (ev == NT_PUSH_EVENT_HANDLED) {
            /* pairing_state 已消费；本次等待继续（S2） */
            free(response);
            continue;
        }
        if (ev == NT_PUSH_EVENT_TERMINATE) {
            free(response);
            return NT_ERR_PEER_DISCONNECTED;
        }

        if (strcmp(type, "sdp_peer") == 0) {
            /* Filter by channel */
            char msg_ch[32] = {0};
            json_get_string(response, "channel", msg_ch, sizeof(msg_ch));
            /* Default to "video" if channel field is missing */
            const char *effective_ch = msg_ch[0] ? msg_ch : "video";
            if (strcmp(effective_ch, channel) != 0) {
                /* Not the channel we're waiting for — skip */
                free(response);
                continue;
            }

            if (json_get_string(response, "sdp", out_peer_sdp, peer_sdp_size) != 0) {
                NT_LOG("signaling: sdp_peer missing sdp field");
                free(response);
                return NT_ERR_INVALID;
            }
            json_unescape_inplace(out_peer_sdp);
            NT_LOG_INFO("signaling: received peer SDP (channel=%s, %zu bytes)",
                   channel, strlen(out_peer_sdp));
            free(response);
            return NT_OK;
        }

        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error: %s", errmsg);
            signaling_record_error(sig, response);   /* 🔴 必须在 free 之前读 */
            free(response);
            return NT_ERR_INVALID;
        }

        free(response);
    }
}

int nt_signaling_recv_sdp_ch(nt_signaling_t *sig,
                             char *out_peer_sdp, size_t peer_sdp_size,
                             const char *channel, uint32_t timeout_ms) {
    if (!sig || !out_peer_sdp || !channel) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    const uint32_t t0 = pal_get_tick_ms();
    int ret = recv_sdp_ch_locked(sig, out_peer_sdp, peer_sdp_size, channel, timeout_ms);
    /* SO-00：audio/control 的对端 SDP 到达耗时。 */
    NT_LOG_TIMING("signaling: recv_sdp(%s) returned %d after %u ms (budget=%u ms)",
                  channel, ret, pal_get_tick_ms() - t0, timeout_ms);
    return signaling_wait_leave(sig, ret);
}

static int wait_ready_locked(nt_signaling_t *sig, uint32_t timeout_ms) {
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    /* ST-22：hole_punch_ready 是 SDP 交换的收尾阶段（双方 SDP 都到了协调器才发），
     * 所以它超时与"对端 SDP 没到"是同一类失败，统一用 NT_ERR_SDP_TIMEOUT，
     * 让 catcher_start 走"归还配对 + 整链重试一次"。 */
    uint32_t deadline = 0;
    int bounded = wait_bounded(timeout_ms, &deadline);

    while (1) {
        uint32_t chunk = wait_remaining(timeout_ms, bounded, deadline);
        if (bounded && chunk == 0) {
            NT_LOG("signaling: timeout waiting for hole_punch_ready (absolute deadline)");
            return NT_ERR_SDP_TIMEOUT;
        }

        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, chunk);
        if (rlen == WS_RECV_PING) continue;
        if (rlen < 0) {
            /* 见 ws_fail_to_err（SB-02）。 */
            return ws_fail_to_err(sig, rlen, "waiting for hole_punch_ready", NT_ERR_SDP_TIMEOUT);
        }
        if (rlen == WS_RECV_CLOSED || !response) {
            sig->connected = 0; /* actual close frame from peer */
            return NT_ERR_NETWORK;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            continue;
        }

        int ev = check_push_event(sig, type, response, 0);
        if (ev == NT_PUSH_EVENT_HANDLED) {
            /* pairing_state 已消费；本次等待继续（S2） */
            free(response);
            continue;
        }
        if (ev == NT_PUSH_EVENT_TERMINATE) {
            free(response);
            return NT_ERR_PEER_DISCONNECTED;
        }

        if (strcmp(type, "hole_punch_ready") == 0) {
            NT_LOG_ERROR("signaling: hole_punch_ready received");
            free(response);
            return NT_OK;
        }

        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error: %s", errmsg);
            signaling_record_error(sig, response);   /* 🔴 必须在 free 之前读 */
            free(response);
            return NT_ERR_INVALID;
        }

        free(response);
    }
}

int nt_signaling_wait_ready(nt_signaling_t *sig, uint32_t timeout_ms) {
    if (!sig) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    const uint32_t t0 = pal_get_tick_ms();
    int ret = wait_ready_locked(sig, timeout_ms);
    /* SO-00：hole_punch_ready 的等待耗时（对端 gather 完才发，是 ICE 段的尾巴）。 */
    NT_LOG_TIMING("signaling: wait_ready returned %d after %u ms (budget=%u ms)",
                  ret, pal_get_tick_ms() - t0, timeout_ms);
    return signaling_wait_leave(sig, ret);
}

int nt_signaling_report_result(nt_signaling_t *sig, const char *session_id,
                                int success, const char *mode, uint32_t rtt_ms) {
    if (!sig) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    char msg[512];
    json_build_result(msg, sizeof(msg), session_id, success, mode, rtt_ms);

    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

int nt_signaling_send_heartbeat(nt_signaling_t *sig, const nt_heartbeat_t *hb) {
    if (!sig || !hb) return NT_ERR_INVALID;

    /* If already disconnected, attempt reconnect inline (serialized by
     * reconnect_mutex to avoid racing with application-thread reconnect).
     * On send failure below: only mark disconnected — the next heartbeat
     * beat will trigger reconnect. This avoids blocking the heartbeat
     * thread for seconds on every send-failure retry. */
    if (!sig->connected || !sig->ws) {
        if (sig->reconnect_enabled) {
            signaling_try_reconnect(sig);
        }
        if (!sig->connected) return NT_ERR_NETWORK;
    }

    char msg[512];
    /* SB-07：心跳的缓冲是 512，而三个转义源上限合计 576 ⇒ 长名字真的会被截断。
     * 截断的 JSON 会被协调器 400 掉并可能断开连接 —— 不如不发，把原因喊出来。 */
    int mlen = json_build_heartbeat(msg, sizeof(msg), hb);
    if (mlen < 0 || (size_t)mlen >= sizeof(msg)) {
        NT_LOG_ERROR("signaling: heartbeat 报文构造失败（len=%d, 缓冲=%zu）—— 本拍不发",
                     mlen, sizeof(msg));
        return NT_ERR_INVALID;
    }

    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

int nt_signaling_get_turn(nt_signaling_t *sig,
                          char *turn_server, size_t server_len,
                          char *turn_user, size_t user_len,
                          char *turn_pass, size_t pass_len) {
    if (!sig) return NT_ERR_INVALID;
    if (!sig->turn_server[0]) return NT_ERR_NETWORK; /* No TURN credentials */

    if (turn_server) snprintf(turn_server, server_len, "%s", sig->turn_server);
    if (turn_user)    snprintf(turn_user, user_len, "%s", sig->turn_username);
    if (turn_pass)    snprintf(turn_pass, pass_len, "%s", sig->turn_password);
    return NT_OK;
}

/* ── ST-22（2026-10-27）：就绪宣告 `pitcher_ready` ──
 *
 * 语义：本端（pitcher）**已经排空完陈旧消息、马上进入 `wait_candidates` 的阻塞读**，
 * 协调器现在下发的会话不会被 `server_wait_connection()` 开头那次排空丢掉。
 *
 * 🔴 **唯一调用点是 `wait_candidates_locked()`**，而且必须在
 *    `signaling_ensure_connected()` 之后、`ws_recv_text()` 之前。
 *    挪到 channel 层（`ensure_channel_ready()` 之后）会留一段
 *    "已宣告就绪、还没进入等待"的窗口 —— 落在那段窗口里的 `candidates_exchange`
 *    正好会被排空（`poll_events_locked` 末尾的 `free`）丢掉，ST-22 原样复发。
 *
 * 三种空操作/失败：
 *   · 非 server 角色            ⇒ `NT_OK` 空操作（catcher 不宣告就绪）；
 *   · 协调器不支持（老 LC）      ⇒ `NT_OK` 空操作（见 struct 里 `ready_signal_supported`）；
 *   · 连不上 / 发不出去          ⇒ `NT_ERR_NETWORK`，调用方**不得进入等待** ——
 *     没宣告就绪还阻塞等，等到的只能是超时。
 */
int nt_signaling_send_pitcher_ready(nt_signaling_t *sig) {
    if (!sig) return NT_ERR_INVALID;
    if (strcmp(sig->role, "server") != 0) return NT_OK;
    if (!sig->ready_signal_supported) return NT_OK;

    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    char esc_mid[256];
    json_escape_string(esc_mid, sizeof(esc_mid), sig->id);

    char msg[512];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"pitcher_ready\","
        "\"machine_id\":\"%s\""
        "}", esc_mid);

    NT_LOG_INFO("signaling: sending pitcher_ready (machine=%s)", sig->id);
    if (ws_send_text(sig->ws, msg) != 0) {
        NT_LOG("signaling: pitcher_ready send failed");
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

/* ── SB-03 第 2 步（2026-10-30）：撤回就绪 `pitcher_not_ready` ──
 *
 * 语义：本端**已经离开** `wait_candidates` 的阻塞读 —— 会话已分配（马上拆流/
 * 建流），或等待失败（即将退避/重建通道）。协调器收到后把本连接标成未就绪，
 * 直到下一次 `pitcher_ready`。
 *
 * 🔴 为什么必须有：`Ready` 原来只在 `notifyPeerDisconnected` 里置假。正常停流
 *    （`session_stop`）不置假 ⇒ 用户立刻再点「开始」时，协调器在 pitcher 还在
 *    拆上一段流（KCP/ENet 已停、RTSP 还没重新监听）时就下发 `session_resume`，
 *    第一条 ANNOUNCE 落进空窗被丢，KCP 与 ENet 各等一次 ~500 ms 重传
 *    （本机实测秒开 1146 ms，其中 ~1.0 s 是这两次重传）。
 *
 * 🔴 唯一调用点是 `channel.c` 的 `server_wait_connection()`：`wait_candidates`
 *    返回后、且结果不是 TIMEOUT / ABORTED 时。TIMEOUT 时 worker 会立刻重新进入
 *    等待（下一次调用会重发 `pitcher_ready`），多发一条只会制造噪声。
 *
 * 三种空操作/失败（与 `pitcher_ready` 同形）：
 *   · 非 server 角色            ⇒ `NT_OK` 空操作；
 *   · 协调器不支持（老 LC）      ⇒ `NT_OK` 空操作；
 *   · 连不上 / 发不出去          ⇒ `NT_ERR_NETWORK`（**best-effort**：不重连，
 *     调用方不看返回值 —— 此刻本端正要拆流，为一条状态通知去重连不值得）。
 */
int nt_signaling_send_pitcher_not_ready(nt_signaling_t *sig) {
    if (!sig) return NT_ERR_INVALID;
    if (strcmp(sig->role, "server") != 0) return NT_OK;
    if (!sig->not_ready_signal_supported) return NT_OK;
    if (!sig->connected || !sig->ws) return NT_ERR_NETWORK;

    char esc_mid[256];
    json_escape_string(esc_mid, sizeof(esc_mid), sig->id);

    char msg[512];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"pitcher_not_ready\","
        "\"machine_id\":\"%s\""
        "}", esc_mid);

    NT_LOG_INFO("signaling: sending pitcher_not_ready (machine=%s)", sig->id);
    if (ws_send_text(sig->ws, msg) != 0) {
        NT_LOG("signaling: pitcher_not_ready send failed");
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

/* ── Session lifecycle events (Phase B) ── */

int nt_signaling_send_session_start(nt_signaling_t *sig, const char *machine_id) {
    if (!sig || !machine_id) return NT_ERR_INVALID;
    /* Best-effort: don't reconnect just for session_start */
    if (!sig->connected) return NT_ERR_NETWORK;

    char esc_mid[256];
    json_escape_string(esc_mid, sizeof(esc_mid), machine_id);

    char msg[512];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"session_start\","
        "\"machine_id\":\"%s\""
        "}", esc_mid);

    NT_LOG_INFO("signaling: sending session_start (machine=%s)", machine_id);
    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

int nt_signaling_send_session_stop(nt_signaling_t *sig,
                                    const char *machine_id,
                                    const char *reason) {
    if (!sig || !machine_id || !reason) return NT_ERR_INVALID;

    /* Attempt reconnect if needed — session_stop is important for coordinator
     * session tracking. Same pattern as send_pairing_release. */
    if (!sig->connected || !sig->ws) {
        if (sig->reconnect_enabled) {
            signaling_try_reconnect(sig);
        }
        if (!sig->connected) {
            NT_LOG_INFO("signaling: session_stop skipped (reconnect failed)");
            return NT_ERR_NETWORK;
        }
    }

    /* Escape string fields to prevent control chars in JSON (RFC 8259 §7) */
    char esc_mid[256], esc_reason[128];
    json_escape_string(esc_mid,    sizeof(esc_mid),    machine_id);
    json_escape_string(esc_reason, sizeof(esc_reason), reason);

    char msg[512];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"session_stop\","
        "\"machine_id\":\"%s\","
        "\"reason\":\"%s\""
        "}", esc_mid, esc_reason);

    NT_LOG_INFO("signaling: sending session_stop (machine=%s, reason=%s)", machine_id, reason);
    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

int nt_signaling_send_pairing_release(nt_signaling_t *sig, const char *pairing_id) {
    if (!sig || !pairing_id) return NT_ERR_INVALID;

    /* pairing_release is critical — if skipped, the server stays Occupied=true
     * and no new catcher can connect. Attempt reconnect if needed. */
    if (!sig->connected || !sig->ws) {
        if (sig->reconnect_enabled) {
            signaling_try_reconnect(sig);
        }
        if (!sig->connected) {
            NT_LOG_INFO("signaling: pairing_release skipped (reconnect failed)");
            return NT_ERR_NETWORK;
        }
    }

    /* Escape string fields to prevent control chars in JSON (RFC 8259 §7) */
    char esc_pid[256];
    json_escape_string(esc_pid, sizeof(esc_pid), pairing_id);

    char msg[512];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"pairing_release\","
        "\"pairing_id\":\"%s\""
        "}", esc_pid);

    NT_LOG_INFO("signaling: sending pairing_release (pairing=%s)", pairing_id);
    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

/* ── Heartbeat RTT measurement hooks ── */

void nt_signaling_set_heartbeat_ack_callback(nt_signaling_t *sig,
    void (*cb)(uint32_t rtt_ms, void *user_data), void *user_data) {
    if (!sig) return;
    sig->on_heartbeat_ack = cb;
    sig->hb_ack_user_data = user_data;
}

void nt_signaling_mark_heartbeat_sent(nt_signaling_t *sig) {
    if (!sig) return;
    sig->heartbeat_send_time = pal_get_tick_ms();
}

/* Helper: receive a specific message type from coordinator (blocking).
 * Skips all other message types. Returns the matched message in *out_msg. */
static int recv_message_of_type(nt_signaling_t *sig, const char *expected_type,
                                char **out_msg, uint32_t timeout_ms) {
    /* SB-01：`list_machines` / `pairing_check` 的底座也是这个形状（每读到一条
     * 心跳 ack 就重给满超时）。同一轮一起修 —— 否则"刷新列表会卡住"永远查不出来。 */
    uint32_t deadline = 0;
    int bounded = wait_bounded(timeout_ms, &deadline);

    while (1) {
        uint32_t chunk = wait_remaining(timeout_ms, bounded, deadline);
        if (bounded && chunk == 0) {
            NT_LOG("signaling: timeout waiting for %s (absolute deadline)", expected_type);
            return NT_ERR_TIMEOUT;
        }

        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, chunk);
        if (rlen == WS_RECV_PING) continue; /* Ping handled */
        if (rlen < 0) {
            /* 超时 vs 连接坏了：见 ws_fail_to_err（SB-02）。
             * 顺序仍然要紧：!response 对负返回值同样成立，所以这一支必须排在
             * close 分支**之前**（Bug 27）。 */
            return ws_fail_to_err(sig, rlen, expected_type, NT_ERR_TIMEOUT);
        }
        if (rlen == WS_RECV_CLOSED || !response) {
            sig->connected = 0; /* actual close frame from peer */
            return NT_ERR_NETWORK;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            continue;
        }

        /* 🔴 push 事件补齐（2026-09-25）：本条是**四个上层等待的共同底座** ——
         * `list_machines` / `check_pairing`（原文还列了 `recv_nat_type` /
         * `recv_port_prediction`，二者随端口预测特性于 2026-09-30 P1.5 删除）
         * 都排到这里，而本循环此前没有 check_push_event ⇒ 那四个等待者也全都
         * 收不到 `peer_disconnected`（方案 §3.2 的 C7 只点了"5 个函数"，
         * 实际漏的是这条链上的 4 个）。 */
        int ev = check_push_event(sig, type, response, 0);
        if (ev == NT_PUSH_EVENT_HANDLED) {
            /* pairing_state 已消费；本次等待继续（S2） */
            free(response);
            continue;
        }
        if (ev == NT_PUSH_EVENT_TERMINATE) {
            free(response);
            return NT_ERR_PEER_DISCONNECTED;
        }

        if (strcmp(type, expected_type) == 0) {
            *out_msg = response;
            return NT_OK;
        }

        /* Not the expected type — check for error */
        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error while waiting for %s: %s", expected_type, errmsg);
            signaling_record_error(sig, response);   /* 🔴 必须在 free 之前读 */
            free(response);
            return NT_ERR_INVALID;
        }

        /* Other message — skip */
        free(response);
    }
}

/* T-03（Z）：取消在飞等待，**但保留 sig 对象**。
 *
 * 谁需要它：`nt_channel_destroy`。通道可以借一条**别人的** signaling 用
 * （`borrowed_signaling`，catcher / Android / pitcher 的常态），销毁通道时
 * 它无权销毁那条 signaling —— 对象归调用方，下一次会话还要复用 ——
 * 但通道自己的在飞调用正停在 socket 上（最长 350 s）。
 * ⇒ 需要一个"打得断、但不销毁"的取消。
 *
 * 🔴 为什么不能只做 `ws_shutdown`：被叫醒的调用并不一定立刻收工 ——
 *    `exchange_sdp_server` 这一类函数体里**顺序有两次等待**，第一次被叫醒后
 *    会走到第二次。若不拦住重连，第二次会建一条新连接重新阻塞，销毁方就白等了。
 *    ⇒ 取消窗口内 `signaling_ensure_connected` 一律失败（cancel_pending），
 *      窗口由「最后一个在飞等待离开」关闭（`signaling_wait_leave`）。
 *
 * 🔴 代价（要写进契约）：这是"重置这条信令连接"—— 同一 sig 上的**其他**在飞调用
 *    （catcher 主线程的列表查询、心跳发送）也会被一起打断。下一次调用会重连
 *    （三个平台都 set_reconnect_enabled(...,1)），但那是一次真实的往返。
 *    ⇒ 调用方应只在"确有在飞等待"时才调它（`nt_channel_destroy` 就是先看计数再调的）。
 *
 * 与 `nt_signaling_disconnect` 的分工：
 *   disconnect = 关闸 + 打断 + 等走光 + **销毁**（sig 之后不可再用）
 *   cancel     = 打断 + 禁重连，等走光后**自动解禁**（sig 继续可用）
 *
 * ⚠️ 打不断的那个窗口：若在飞调用正卡在 `ws_connect()` 里（TCP connect / HTTP 升级
 *    无超时 —— 见方案 §10.16 的 R-18），此刻 `sig->ws` 还没发布，本函数无从 shutdown
 *    ⇒ 那个调用不会被叫醒。这是 R-18 的后果，不是本函数的，R-18 单独一轮处理。 */
void nt_signaling_cancel_waits(nt_signaling_t *sig) {
    ws_client_t *ws;
    int waiting;

    if (!sig) return;

    pal_mutex_lock(&sig->wait_mutex);
    /* 没有在飞的等待 ⇒ 没什么可取消的。**也不要**置 cancel_pending ——
     * 那个标志由「最后一个等待者离开」来清，没有等待者时它永远不会被清，
     * 于是接下来的每一次调用都会被拒（把一次无害的调用变成一条死连接）。 */
    if (sig->aborted || sig->waiter_count == 0) {
        waiting = sig->waiter_count;
        pal_mutex_unlock(&sig->wait_mutex);
        NT_LOG_INFO("signaling: cancel_waits — nothing in flight (id=%s, aborted=%d, waiters=%d)",
                    sig->id, sig->aborted, waiting);
        return;
    }
    sig->cancel_pending = 1;
    waiting = sig->waiter_count;
    ws = sig->ws;
    pal_mutex_unlock(&sig->wait_mutex);

    /* 与 nt_signaling_disconnect 第 2 步同一个手法：**只 shutdown 读方向**，
     * 不 close（close 会释放 fd 号，可能被别的 socket 复用）。ws 对象本身仍归
     * sig 所有，由下一次重连挂进 retired 链后关闭（J2 的机制）。 */
    sig->connected = 0;
    if (ws) ws_shutdown(ws);

    NT_LOG_ERROR("signaling: cancelled in-flight wait(s) (id=%s, waiters=%d)",
                 sig->id, waiting);
}

/* T-02：停止顺序（《nat_traverse 稳定性提升实施方案》§4.2 的 1~5 步；
 * 第 4 步的 join(reader) 因 T-01 搁置而不存在，等价物是下面第 5 步的计数）。
 *
 *   1. aborted = 1                  —— 新调用不再进入（并让在飞的等待把返回值归一）
 *   2. ws_shutdown(sig->ws)         —— 把停在 recv 上的线程踢出来。**不是 ws_close**：
 *                                      close 会释放 fd 号，可能被别的 socket 复用
 *   3. pal_cond_broadcast           —— 唤醒等在这把条件变量上的人
 *   4. 等 waiter_count == 0          —— **不能省**：被唤醒的线程还要再取一次锁才
 *                                      能返回，那时对象若已 free，就还是 UAF
 *   5. 关 ws（含期间被换下的 retired 链）→ destroy → free
 *
 * ⚠️ 调用方仍要守两条（见 signaling_client.h「销毁」一节）：
 *    ① 销毁开始后不得再发起新调用；② 销毁前必须已 nt_heartbeat_stop()。 */
void nt_signaling_disconnect(nt_signaling_t *sig) {
    signaling_retired_ws_t *dead = NULL;
    ws_client_t *ws;

    if (!sig) return;
    NT_LOG_ERROR("signaling: disconnect called (id=%s)", sig->id);

    /* 1. 关闸。持锁写，才能与 signaling_wait_enter 的「判定 + 自增」互斥。 */
    pal_mutex_lock(&sig->wait_mutex);
    sig->aborted = 1;
    ws = sig->ws;
    sig->ws = NULL;
    pal_mutex_unlock(&sig->wait_mutex);

    sig->connected = 0;
    sig->reconnect_enabled = 0; /* prevent reconnect during shutdown */

    /* SB-03：截获但还没被取走的那条会话消息也要释放 —— 它属于这条连接，
     * 留着只会在 `free(sig)` 之前漏掉（而且下一次会话不该看到上一条的）。 */
    free(sig->pending_session_msg);
    sig->pending_session_msg = NULL;

    /* 2. 打断停在 recv 上的等待者（对象仍然有效，直到下面的 ws_close） */
    if (ws) ws_shutdown(ws);

    /* 3. 唤醒等在这把条件变量上的人 */
    pal_cond_broadcast(&sig->wait_cond);

    /* 4. 等在飞的等待走光（SB-06：**有总预算**，见 nat_traverse_internal.h） */
    pal_mutex_lock(&sig->wait_mutex);
    if (sig->waiter_count > 0) {
        NT_LOG_ERROR("signaling: disconnect waiting for %d in-flight wait(s) (id=%s)",
                     sig->waiter_count, sig->id);
        uint32_t budget_start = pal_get_tick_ms();
        int leaked = 0;
        while (sig->waiter_count > 0) {
            if (pal_get_tick_ms() - budget_start >= NT_TEARDOWN_BUDGET_MS) { leaked = 1; break; }
            pal_cond_timedwait(&sig->wait_cond, &sig->wait_mutex, 50);
        }
        if (leaked) {
            /* 🔴 超预算 ⇒ **不释放**（释放 = 对那个还在里面的线程 UAF）。
             *    泄漏这一次的 sig + ws，下一次收尾照常。 */
            NT_LOG_ERROR("signaling: 放弃等待 %d 个在飞调用（已超 %u ms）—— 本次**不释放**该句柄"
                         "（按设计泄漏，避免 UAF；见 SB-06）",
                         sig->waiter_count, NT_TEARDOWN_BUDGET_MS);
            pal_mutex_unlock(&sig->wait_mutex);
            return;
        }
    }
    /* 5. 计数已归零 ⇒ 没有人在函数体里，也没有人会再取 retired 链 */
    dead = signaling_take_retired_locked(sig);
    pal_mutex_unlock(&sig->wait_mutex);

    signaling_close_retired_list(dead);
    if (ws) ws_close(ws);

    pal_cond_destroy(&sig->wait_cond);
    pal_mutex_destroy(&sig->state_mutex);
    pal_mutex_destroy(&sig->wait_mutex);
    pal_mutex_destroy(&sig->reconnect_mutex);
    free(sig);
}

/* ── Phase 2: RTSP over UDP support ── */

uint32_t nt_signaling_get_conv_id(nt_signaling_t *sig) {
    if (!sig) return 0;
    return sig->conv_id;
}

int nt_signaling_report_rtsp_done(nt_signaling_t *sig, const char *session_id,
                                  int audio_port, int control_port) {
    if (!sig || !session_id) return NT_ERR_INVALID;
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    char msg[512];
    snprintf(msg, sizeof(msg),
        "{"
        "\"type\":\"rtsp_done\","
        "\"session_id\":\"%s\","
        "\"audio_port\":%d,"
        "\"control_port\":%d"
        "}",
        session_id, audio_port, control_port);

    NT_LOG_INFO("signaling: sending rtsp_done (session=%s, audio=%d, control=%d)",
           session_id, audio_port, control_port);
    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }
    return NT_OK;
}

static int wait_start_phase2_locked(nt_signaling_t *sig,
                                    int *out_audio, int *out_control,
                                    uint32_t timeout_ms) {
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    /* SB-01：这里与 `wait_candidates_locked` 同一形状 —— 每读到一条心跳 ack 就
     * 重给满超时，30 s 兜底同样到不了。同一轮一起修。 */
    uint32_t deadline = 0;
    int bounded = wait_bounded(timeout_ms, &deadline);

    while (1) {
        uint32_t chunk = wait_remaining(timeout_ms, bounded, deadline);
        if (bounded && chunk == 0) {
            NT_LOG("signaling: timeout waiting for start_phase2 (absolute deadline)");
            return NT_ERR_TIMEOUT;
        }

        char *response = NULL;
        int rlen = ws_recv_text(sig->ws, &response, chunk);
        if (rlen == WS_RECV_PING) continue; /* Ping handled */
        if (rlen < 0) {
            /* 超时 vs 连接坏了：见 ws_fail_to_err（SB-02）。 */
            return ws_fail_to_err(sig, rlen, "waiting for start_phase2", NT_ERR_TIMEOUT);
        }
        if (rlen == WS_RECV_CLOSED || !response) {
            sig->connected = 0; /* actual close frame from peer */
            return NT_ERR_NETWORK;
        }

        char type[64];
        if (json_get_type(response, type, sizeof(type)) != 0) {
            free(response);
            continue;
        }

        if (try_handle_heartbeat_ack(sig, type, response)) {
            free(response);
            continue;
        }

        int ev = check_push_event(sig, type, response, 0);
        if (ev == NT_PUSH_EVENT_HANDLED) {
            /* pairing_state 已消费；本次等待继续（S2） */
            free(response);
            continue;
        }
        if (ev == NT_PUSH_EVENT_TERMINATE) {
            free(response);
            return NT_ERR_PEER_DISCONNECTED;
        }

        if (strcmp(type, "start_phase2") == 0) {
            *out_audio = json_get_int(response, "audio_port");
            *out_control = json_get_int(response, "control_port");

            /* Update TURN credentials if present */
            char turn_server[128] = {0};
            if (json_get_string(response, "turn_server", turn_server, sizeof(turn_server)) == 0) {
                snprintf(sig->turn_server, sizeof(sig->turn_server), "%s", turn_server);
            }
            /* SO-01：start_phase2 是**第三条**下发点；它之后马上要建 audio/control
             * 的 ICE agent，所以这一处不能漏（见 register_ack 同一处）。 */
            {
                char stun_addr[256] = {0};
                if (json_get_string(response, "stun_addr", stun_addr, sizeof(stun_addr)) == 0) {
                    nt_config_apply_coordinator_stun(stun_addr);
                }
            }

            NT_LOG_ERROR("signaling: start_phase2 (audio=%d, control=%d)", *out_audio, *out_control);
            free(response);
            return NT_OK;
        }

        if (strcmp(type, "error") == 0) {
            char errmsg[256] = {0};
            json_get_string(response, "message", errmsg, sizeof(errmsg));
            NT_LOG("signaling: error: %s", errmsg);
            signaling_record_error(sig, response);   /* 🔴 必须在 free 之前读 */
            free(response);
            return NT_ERR_INVALID;
        }

        /* Ignore other messages */
        free(response);
    }
}

int nt_signaling_wait_start_phase2(nt_signaling_t *sig,
                                   int *out_audio, int *out_control,
                                   uint32_t timeout_ms) {
    if (!sig || !out_audio || !out_control) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    const uint32_t t0 = pal_get_tick_ms();
    int ret = wait_start_phase2_locked(sig, out_audio, out_control, timeout_ms);
    /* SO-00：协调器下发 start_phase2 的等待耗时（§2.1 的 865–900 ms 里含这一段）。 */
    NT_LOG_TIMING("signaling: wait_start_phase2 returned %d after %u ms (budget=%u ms)",
                  ret, pal_get_tick_ms() - t0, timeout_ms);
    return signaling_wait_leave(sig, ret);
}

/* ── Machine discovery ── */

static int json_build_list_machines(char *buf, size_t buf_len) {
    return snprintf(buf, buf_len, "{\"type\":\"list_machines\"}");
}

/* 🔴 返回值三态：>0 台数 / 0 成功但空 / <0 失败。见 signaling_client.h 的 @return 块 ——
 * 调用方把「查不到」当成「确实没有」会删掉用户本地的机器列表（稳定性方案 §3.9）。*/
static int list_machines_locked(nt_signaling_t *sig,
                                nt_machine_entry_t *out, int max_entries,
                                uint32_t timeout_ms) {
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    /* Send list_machines */
    char msg[128];
    json_build_list_machines(msg, sizeof(msg));
    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }

    /* Wait for machine_list response from coordinator */
    char *response = NULL;
    int ret = recv_message_of_type(sig, "machine_list", &response, timeout_ms);
    if (ret != NT_OK) return ret;  /* NT_ERR_TIMEOUT / NT_ERR_NETWORK / NT_ERR_INVALID */

    /* Parse machines array: find "machines":[...] */
    int count = 0;
    const char *p = strstr(response, "\"machines\":");
    if (!p) {
        NT_LOG_ERROR("signaling: list_machines response has no machines field");
        free(response);
        return NT_ERR_INVALID;
    }
    p += 11; /* skip "machines": */
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '[') {
        /* "machines":null —— 协调器在「池里没有可用机器」时发的形状。
         * 🔴 它是「成功但 0 台」，不是失败：判成失败的话调用方会保留旧列表，
         *    于是「池空」永远显示不出来。 */
        int empty = strncmp(p, "null", 4) == 0;
        free(response);
        if (empty) {
            NT_LOG_ERROR("signaling: list_machines returned 0 machine(s)");
            return 0;
        }
        NT_LOG_ERROR("signaling: list_machines machines field is neither an array nor null");
        return NT_ERR_INVALID;
    }
    p++; /* skip '[' */

    while (count < max_entries) {
        /* Skip whitespace and commas */
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',') p++;
        if (*p == ']' || *p == '\0') break;
        if (*p != '{') break;

        /* Find matching '}' — handles nested objects like candidates */
        int depth = 0;
        const char *start = p;
        const char *q = p;
        while (*q) {
            if (*q == '"') {
                q++;
                while (*q && *q != '"') {
                    if (*q == '\\' && q[1]) q++; /* skip escaped char */
                    q++;
                }
                if (*q == '"') q++;
            } else if (*q == '{') {
                depth++;
                q++;
            } else if (*q == '}') {
                depth--;
                q++;
                if (depth == 0) break;
            } else {
                q++;
            }
        }
        if (depth != 0) break; /* unterminated object */

        /* Extract this machine entry object */
        size_t len = (size_t)(q - start);
        char obj[2048];
        if (len >= sizeof(obj)) len = sizeof(obj) - 1;
        memcpy(obj, start, len);
        obj[len] = '\0';

        /* Parse fields */
        memset(&out[count], 0, sizeof(nt_machine_entry_t));
        json_get_string(obj, "machine_id", out[count].machine_id,
                        sizeof(out[count].machine_id));
        json_get_string(obj, "display_name", out[count].display_name,
                        sizeof(out[count].display_name));
        json_get_string(obj, "status", out[count].status,
                        sizeof(out[count].status));
        out[count].occupied = json_get_bool(obj, "occupied");
        /* 平台模式的「开机中」标记。
         * 加字段是安全的：老协调器不返回它们，json_get_* 分别退回 0 / 空串，
         * 即「不在开机中」—— 与非平台模式的行为完全一致。
         * ⚠️ 改既有字段的语义不安全（见 signaling_client.h 的注释）。 */
        out[count].booting = json_get_bool(obj, "booting");
        out[count].eta_seconds = json_get_int(obj, "eta_seconds");
        json_get_string(obj, "request_id", out[count].request_id,
                        sizeof(out[count].request_id));
        count++;

        p = q;
    }

    free(response);
    NT_LOG_ERROR("signaling: list_machines returned %d machine(s)", count);
    return count;
}

int nt_signaling_list_machines(nt_signaling_t *sig,
                               nt_machine_entry_t *out, int max_entries,
                               uint32_t timeout_ms) {
    if (!sig || !out || max_entries <= 0) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    return signaling_wait_leave(sig,
        list_machines_locked(sig, out, max_entries, timeout_ms));
}

/* ── Pairing status query ── */

static int json_build_pairing_check(char *buf, size_t buf_len) {
    return snprintf(buf, buf_len, "{\"type\":\"pairing_check\"}");
}

static int check_pairing_locked(nt_signaling_t *sig,
                                nt_pairing_status_t *out,
                                uint32_t timeout_ms) {
    if (signaling_ensure_connected(sig) != 0) return NT_ERR_NETWORK;

    /* Send pairing_check — coordinator replies with pairing status.
     * This is a side-effect-free read: no auto-assignment, no state change. */
    char msg[128];
    json_build_pairing_check(msg, sizeof(msg));
    if (ws_send_text(sig->ws, msg) != 0) {
        sig->connected = 0;
        return NT_ERR_NETWORK;
    }

    /* Wait for pairing_check_ack */
    char *response = NULL;
    int ret = recv_message_of_type(sig, "pairing_check_ack", &response, timeout_ms);
    if (ret != NT_OK) return ret;

    /* Parse response */
    memset(out, 0, sizeof(*out));
    out->paired = json_get_bool(response, "paired");
    json_get_string(response, "server_id", out->server_id, sizeof(out->server_id));
    json_get_string(response, "pairing_id", out->pairing_id, sizeof(out->pairing_id));

    free(response);
    NT_LOG_ERROR("signaling: pairing_check result: paired=%d server=%s pairing=%s",
                 out->paired, out->server_id, out->pairing_id);
    return NT_OK;
}

int nt_signaling_check_pairing(nt_signaling_t *sig,
                               nt_pairing_status_t *out,
                               uint32_t timeout_ms) {
    if (!sig || !out) return NT_ERR_INVALID;
    if (signaling_wait_enter(sig) != NT_OK) return NT_ERR_ABORTED;
    return signaling_wait_leave(sig, check_pairing_locked(sig, out, timeout_ms));
}
