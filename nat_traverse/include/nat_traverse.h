/*
 * nat_traverse.h - NAT traversal library public API
 *
 * ICE-based NAT traversal: IPv6 direct + IPv4 NAT punching + TURN relay
 * Used by both Sunshine (server) and Moonlight (client)
 */
#ifndef NAT_TRAVERSE_H
#define NAT_TRAVERSE_H

#include <stdint.h>
#include <stddef.h>

#include "nt_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Version ──
 *
 * Bump MINOR for additive changes (new functions, new fields behind a `size`
 * field), MAJOR for anything that changes an existing signature or the meaning
 * of an existing return value. Consumers can compare NT_VERSION against the
 * value nt_version_num() returns at runtime to catch a header/library mismatch
 * at startup instead of at the first call that happens to disagree. */
#define NT_VERSION_MAJOR  1
#define NT_VERSION_MINOR  2
#define NT_VERSION_PATCH  0
#define NT_VERSION_STRING "1.2.0"

/** Packed numeric form: (major << 16) | (minor << 8) | patch. */
#define NT_VERSION ((NT_VERSION_MAJOR << 16) | (NT_VERSION_MINOR << 8) | NT_VERSION_PATCH)

/* ── Error codes ── */
#define NT_OK                0
#define NT_ERR_INVALID      -1  /* Invalid argument */
#define NT_ERR_NETWORK      -2  /* Network/socket error */
#define NT_ERR_TIMEOUT      -3  /* Operation timed out */
#define NT_ERR_NO_MEMORY    -4  /* Memory allocation failed */
#define NT_ERR_NOT_INIT     -5  /* Library not initialized */
#define NT_ERR_STUN         -6  /* STUN request failed */
#define NT_ERR_ICE          -7  /* ICE connection failed */
#define NT_ERR_ALREADY      -8  /* Already initialized */
#define NT_ERR_CLOSED             -9  /* Connection closed */
#define NT_ERR_PEER_DISCONNECTED -10  /* peer_disconnected from coordinator */
#define NT_ERR_ABORTED           -11  /* The handle is being destroyed:
                                       * a blocking wait was cancelled and
                                       * the caller must not use it again. */
#define NT_ERR_SDP_TIMEOUT       -12  /* 对端 SDP（或收尾的 hole_punch_ready）
                                       * 在**绝对截止时间**内没到 —— 与
                                       * NT_ERR_TIMEOUT 分开，调用方据此
                                       * 决定"归还配对 + 整链重试一次"
                                       * （ST-22，2026-10-27）。 */
#define NT_ERR_BUSY              -20  /* Local transport send queue is temporarily
                                       * full (EAGAIN/EWOULDBLOCK). The datagram
                                       * was not sent; callers may retry later.
                                       * Kept outside -1..-13: nat_traverse_internal.h
                                       * reserves -13 for NT_ERR_PEER_GONE. */

/* 🔴 NT_ERR_ABORTED is deliberately NOT NT_ERR_CLOSED.  Both can surface from
 * the same blocking wait, but they have different causes and different
 * consequences: CLOSED means the *peer* went away, ABORTED means the *owner*
 * destroyed the handle.  Folding them into one value would make the two
 * indistinguishable at every call site. */

/* ═══════════════════════════════════════════════════════════════════
 *  返回值约定（已冻结）
 * ═══════════════════════════════════════════════════════════════════
 *
 * 全库只有下面这六种返回形态，**每一类都封口**，没有第七种：
 *
 * | 形态 | 例子 | 约定 |
 * |------|------|------|
 * | **错误码** | 绝大多数 `nt_*` | `NT_OK`(0) 成功；`<0` 是 `NT_ERR_*`。**这是默认形态。** |
 * | **长度 out 参** | `nt_send(conn, data, len, &out_len)` | 需要交付"发了多少字节"这类**值**时，用 `out_len` 出参，**返回值只表错误**。 |
 * | **计数（三态）** | `nt_signaling_list_machines` | `>0` 条数；`0` **查询成功且确实为空**；`<0` 查询失败。三态是**有意**的 —— 把"查不到"与"确实没有"合并会让调用方在一次超时后误清用户数据。 |
 * | **谓词 1/0** | `nt_signaling_is_connected`、`nt_heartbeat_is_running` | `is_*` 前缀一律是**布尔谓词**，不作为错误通道。要区分"没连上"与"参数非法"请查各自的文档。 |
 * | **状态枚举** | `nt_channel_get_state` | 返回枚举值本身；`*_str()` 给出可打印形式。 |
 * | **事件码** | `nt_channel_poll`（`NT_POLL_*`）、`nt_signaling_poll_events`（`NT_SIG_EVENT_*`） | 专用码空间，**不复用** `NT_ERR_*`；`<0` 一律表示"通道/连接本身出问题"。 |
 *
 * 🔴 **不要在同一个前缀下混入新的"返回字节数"语义**。调用方只能靠读实现
 * 来分辨是不是字节数，那是接入时最难查的一类问题。
 *
 * 任何**未被这张表覆盖**的返回值形态都应当被当成缺陷报上来，而不是当成惯例照抄。 */

/* ── NAT types ── */
typedef enum {
    NT_NAT_NONE = 0,           /* No NAT (public IP) */
    NT_NAT_CONE,               /* Cone NAT (full/restricted/port-restricted, cannot distinguish with 2 STUN servers) */
    NT_NAT_SYMMETRIC,          /* Symmetric NAT (each destination gets a different mapping) */
    NT_NAT_UDP_BLOCKED         /* UDP blocked by firewall, STUN unreachable */
} nt_nat_type_t;

/* ── Connection mode ── */
typedef enum {
    NT_MODE_NONE = 0,
    NT_MODE_IPV6_DIRECT,       /* IPv6 direct connection */
    NT_MODE_IPV4_DIRECT,       /* IPv4 LAN direct */
    NT_MODE_IPV4_P2P,          /* IPv4 NAT hole punching */
    NT_MODE_TURN               /* TURN relay */
} nt_conn_mode_t;

/* ── Candidate address ── */
typedef struct {
    int  has_ipv6;
    char ipv6_global[64];      /* "2408:xxxx::100:47998" */

    char ipv4_local[64];       /* "192.168.1.100:47998" */

    int  has_ipv4_nat;
    char ipv4_mapped[64];      /* "1.2.3.4:51234" (from STUN server 1) */
    char ipv4_mapped2[64];     /* "1.2.3.4:51235" (from STUN server 2, for NAT type detection) */
    nt_nat_type_t nat_type;

    int  has_relay;
    char relay_addr[64];       /* "turn.example.com:50000" */
} nt_candidates_t;

/* ── Connection statistics ── */
typedef struct {
    nt_conn_mode_t mode;
    uint32_t rtt_ms;           /* Round-trip time */
    float    loss_rate;        /* Packet loss rate [0.0, 1.0] */
    uint64_t tx_bytes;         /* Total bytes sent */
    uint64_t rx_bytes;         /* Total bytes received */
    uint32_t tx_bitrate_bps;   /* Send bitrate */
    uint32_t rx_bitrate_bps;   /* Receive bitrate */
    uint64_t uptime_ms;        /* Connection uptime */
} nt_stats_t;

/* ── Configuration ── */
typedef struct {
    const char *stun_server;   /* Primary STUN server, e.g. "stun.l.google.com:19302" */
    const char *stun_server2;  /* Secondary STUN server for NAT type detection (RFC 3489) */
    const char *turn_server;   /* e.g. "turn.example.com:3479" */
    const char *turn_username;
    const char *turn_password;
    uint32_t    turn_ttl;      /* TURN credential TTL in seconds */
    uint32_t    timeout_ms;    /* ICE connection timeout (default 3000) */
    int         debug_mode;    /* Debug mode: 0=normal, 1=verbose logging */
} nt_config_t;

/* ── Connection callback ── */
typedef void (*nt_conn_cb_t)(nt_conn_mode_t mode, void *user_data);

/* ── Opaque connection handle ── */
typedef struct nt_connection nt_connection_t;

/* ── Lifecycle ── */

/**
 * Initialize the NAT traversal library.
 * Must be called before any other nt_* function.
 * @param config  Configuration (stun/turn servers). Can be NULL for defaults.
 * @return NT_OK on success, negative error code on failure.
 */
NT_API int nt_init(const nt_config_t *config);

/**
 * Cleanup and release all resources.
 * Safe to call even if not initialized.
 */
NT_API void nt_cleanup(void);

/* ── Candidate gathering ── */

/**
 * Gather local ICE candidates (IPv6, IPv4 local, IPv4 NAT via STUN).
 * @param out  Output candidates structure.
 * @return NT_OK on success.
 */
NT_API int nt_gather_candidates(nt_candidates_t *out);

/* ── Connection I/O ──
 *
 * 本头文件**不含**建连 API（`nt_create_connection` / `nt_configure_turn` /
 * `nt_set_remote_description` / `nt_wait_connected` …）—— 那些是通道内部的机制，
 * 在 `src/nt_api_internal.h` 里。
 * 接入方拿到的是 `nt_channel_get_video_conn()` 之类的**非拥有**句柄，
 * 对它们只用下面这三个函数就够了。 */

/**
 * Send one datagram through the established connection.
 *
 * 🔴 **这是不可靠 UDP 数据报**（直通 juice_send / juice_recv），不是流。
 *    应用层往 video 通道直接发 RTP **没有可靠性保证** —— 该保证由 KCP 提供，
 *    而 KCP 只跑在 video 通道上（见 rtsp_over_udp.h）。
 *
 * 🔴 **返回值只表错误，字节数走 `out_len`**（全库返回值约定见本文件顶部）。
 *
 * @param conn     Connection handle.
 * @param data     Data to send.
 * @param len      Data length.
 * @param out_len  Optional (may be NULL). On `NT_OK` receives the number of bytes
 *                 handed to the transport (== `len`). Unmodified on failure.
 * @return NT_OK on success; NT_ERR_INVALID if conn/data is NULL;
 *         NT_ERR_CLOSED if the peer is gone (this is what a dead link looks like);
 *         NT_ERR_BUSY if the local send queue is temporarily full (retry later);
 *         NT_ERR_NETWORK if the transport rejected the datagram.
 */
NT_API int nt_send(nt_connection_t *conn, const void *data, size_t len, uint32_t *out_len);

/**
 * Receive data from the connection.
 *
 * 返回值沿用"字节数"形态（见本文件顶部的返回值约定表）：`>0` 收到多少字节；
 * `0` **只在 `timeout_ms == 0` 时**出现，表示"此刻没有数据"（不是错误）；
 * `<0` 是 `NT_ERR_*`（`NT_ERR_TIMEOUT` = 非阻塞以外的等待超时）。
 *
 * ⚠️ 与 `nt_send` 不对称是**有意保留**的：接收侧"读了多少字节"是一等公民，
 * 调用方每个循环都要用它；发送侧不需要。把每个 recv 都改成 `(int, &len)`
 * 只会给所有调用方加一行样板。
 *
 * @param conn      Connection handle.
 * @param buf       Output buffer.
 * @param buf_len   Buffer size.
 * @param timeout_ms  0 = non-blocking, >0 = wait up to N ms.
 * @return Bytes received, 0 if no data, or negative error code.
 */
NT_API int nt_recv(nt_connection_t *conn, void *buf, size_t buf_len, uint32_t timeout_ms);

/**
 * Get connection statistics.
 * @param conn  Connection handle.
 * @param out   Output statistics.
 * @return NT_OK on success.
 */
NT_API int nt_get_stats(nt_connection_t *conn, nt_stats_t *out);

/**
 * Disconnect and free connection resources.
 * @param conn  Connection handle (can be NULL).
 */
NT_API void nt_disconnect(nt_connection_t *conn);

/* ── Log serialization ──
 *
 * nat_traverse writes NT_LOG_* lines from several threads. When the embedder
 * also writes to the same destination (e.g. Boost.Log on stdout while the
 * library uses stderr, and the Windows service maps both handles to one file),
 * independently buffered streams can split a line around another writer's
 * output. Register a process-wide lock here; nat_traverse takes it around each
 * complete line, and the embedder takes the same lock around its own writes.
 *
 * Install the hooks before starting worker threads. Either callback may be
 * NULL; passing NULL for both unregisters. The callbacks must not call back
 * into nat_traverse logging (that would recurse).
 */
typedef void (*nt_log_lock_fn)(void);
NT_API void nt_log_set_lock_hooks(nt_log_lock_fn lock, nt_log_lock_fn unlock);
NT_API void nt_log_lock(void);
NT_API void nt_log_unlock(void);

/* ── Diagnostics ── */

/**
 * Human-readable text for an NT_ERR_* code.
 *
 * Never returns NULL: an unrecognised code yields a stable "unknown error"
 * string rather than a NULL the caller has to guard against. The returned
 * pointer refers to static storage and must not be freed.
 *
 * @param code  An NT_ERR_* value (passing NT_OK returns the success string).
 * @return Static, NUL-terminated, never-NULL string.
 */
NT_API const char *nt_strerror(int code);

/**
 * The version this **binary** was built as, in the packed NT_VERSION form.
 *
 * Compare it against the compile-time NT_VERSION to detect a header/library
 * mismatch (a stale .lib/.dll against new headers is otherwise invisible until
 * some call starts misbehaving):
 *
 *   if (nt_version_num() != NT_VERSION) { ... refuse to start ... }
 */
NT_API int nt_version_num(void);

/**
 * The version this binary was built as, as "major.minor.patch".
 * Static storage; do not free.
 */
NT_API const char *nt_version_string(void);

#ifdef __cplusplus
}
#endif

#endif /* NAT_TRAVERSE_H */
