/*
 * ws_client.h - Minimal WebSocket client (RFC 6455)
 *
 * Supports ws:// only (no TLS). Intended for signaling with coordinator.
 * Single-connection, blocking I/O.
 */
#ifndef WS_CLIENT_H
#define WS_CLIENT_H

#include <stdint.h>
#include <stddef.h>

/* ── Timeout constants for ws_recv_text / recv_exact ── */
#define NT_TIMEOUT_NONBLOCK   0           /* Return immediately if no data available */
#define NT_TIMEOUT_INFINITE   0xFFFFFFFF  /* Block indefinitely (no timeout)        */

/* ── ws_recv_text return values ──
 *
 * 🔴 **`WS_RECV_TIMEOUT` 与 `WS_RECV_ERROR` 必须分开**（2026-10-29，SB-02）。
 *    以前两者都是 `-1`，于是"对端把连接复位了"与"这一拍没人说话"在调用方
 *    看起来一模一样：`wait_candidates_locked` 把 10054（WSAECONNRESET）报成
 *    `wait_candidates timeout`，上层既不重连、也不报连接已死 ——
 *    日志里只剩一条假超时（现场证据见 `docs/串流启动优化方案.md` 的 SB-02）。
 *    ⇒ 超时 = 连接还好、只是没人说话（**不得**清 `connected`）；
 *      错误 = 连接不可信（调用方要清 `connected` 并走重连）。 */
#define WS_RECV_CLOSED   0    /* Connection closed (close frame or TCP FIN) */
#define WS_RECV_ERROR   -1    /* Socket error (reset / select error / …)   */
#define WS_RECV_PING    -2    /* Ping handled internally; caller retry     */
#define WS_RECV_TIMEOUT -3    /* Read timed out; connection still alive    */

typedef struct ws_client ws_client_t;

/* Connect to a ws:// URL. Returns handle or NULL on failure. */
ws_client_t *ws_connect(const char *url);

/* Send a text frame. Returns 0 on success. */
int ws_send_text(ws_client_t *ws, const char *text);

/* Receive a text frame. Caller must free *out_text.
 * Returns length on success, 0 on close, negative on error. */
int ws_recv_text(ws_client_t *ws, char **out_text, uint32_t timeout_ms);

/* Interrupt a receive that is blocked in another thread.
 *
 * Safe to call at any time from any thread.  It only stops this one
 * connection's **read** direction — the descriptor is *not* released, so:
 *   - `ws` stays valid until ws_close(); a thread already inside
 *     ws_recv_text() returns promptly instead of touching freed memory;
 *   - the write direction is untouched, so a concurrent ws_send_text()
 *     cannot raise SIGPIPE on POSIX (send_all uses a plain send() with no
 *     MSG_NOSIGNAL — see the comment in ws_client.c).
 *
 * The WebSocket is considered unusable afterwards: connected is cleared so
 * ws_close() will not try to send a close frame.  ws_close() is what frees
 * it, and it must be called only once no reader is left. */
void ws_shutdown(ws_client_t *ws);

/* Close the connection. */
void ws_close(ws_client_t *ws);

#endif /* WS_CLIENT_H */
