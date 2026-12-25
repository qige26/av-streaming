/*
 * rtsp_over_udp.h - RTSP over UDP (KCP-based reliable transport)
 *
 * Extension module for nat_traverse library.
 * Provides reliable UDP transport for RTSP messages using KCP protocol.
 * RTSP messages are transmitted over the P2P channel established by ICE.
 */
#ifndef RTSP_OVER_UDP_H
#define RTSP_OVER_UDP_H

#include <stdint.h>
#include <stddef.h>

#include "nt_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Error codes ── */
typedef enum {
    RTSP_UDP_OK = 0,
    RTSP_UDP_ERROR_TIMEOUT = -1,      /* Total timeout (5 seconds) */
    RTSP_UDP_ERROR_INVALID = -2,      /* Invalid parameters */
    RTSP_UDP_ERROR_KCP_SEND = -3,     /* KCP send failed */
    RTSP_UDP_ERROR_BUFFER_TOO_SMALL = -4,
    RTSP_UDP_ERROR_KCP_INPUT = -5,    /* KCP input failed (data corruption) */
} rtsp_udp_error_t;

/* ── Configuration ── */
typedef struct {
    uint32_t conv_id;       /* KCP conversation ID (must match on both sides, assigned by coordinator) */
    int total_timeout_ms;   /* RTSP handshake total timeout (default 5000ms) */
    int recv_poll_ms;       /* Receive polling interval (default 10ms, passed to recv_func timeout) */
} rtsp_udp_config_t;

/* ── Callbacks ── */

/**
 * Send callback (used by KCP output to send data via P2P channel).
 * @param data     Data to send.
 * @param len      Data length.
 * @param user_data User data (typically nt_connection_t*).
 * @return 0 on success, negative on failure.
 */
typedef int (*rtsp_udp_send_func)(const uint8_t *data, size_t len, void *user_data);

/**
 * Receive callback (used to read data from P2P channel into KCP).
 * @param data      Output buffer.
 * @param len       Buffer size.
 * @param timeout_ms Timeout in milliseconds (0 = non-blocking).
 * @param user_data User data (typically nt_connection_t*).
 * @return Bytes received (>= 0), 0 if no data/timeout, negative on error.
 */
typedef int (*rtsp_udp_recv_func)(uint8_t *data, size_t len, int timeout_ms, void *user_data);

/* ── Opaque context handle ── */
typedef struct rtsp_udp_context rtsp_udp_context_t;

/* ── Lifecycle ── */

/**
 * Create RTSP over UDP context with default configuration.
 *
 * Internally creates a KCP instance configured for fast mode,
 * and binds the P2P channel send/receive callbacks.
 *
 * @param send_func  Send callback (corresponds to nt_send).
 * @param recv_func  Receive callback (corresponds to nt_recv).
 * @param user_data  User data passed to callbacks.
 * @return Context handle, or NULL on failure.
 */
NT_API rtsp_udp_context_t *rtsp_udp_create(rtsp_udp_send_func send_func,
                                     rtsp_udp_recv_func recv_func,
                                     void *user_data);

/**
 * Create RTSP over UDP context with custom configuration.
 *
 * @param send_func  Send callback.
 * @param recv_func  Receive callback.
 * @param user_data  User data passed to callbacks.
 * @param config     Configuration (NULL for defaults: conv_id=0, timeout=5000ms, poll=10ms).
 * @return Context handle, or NULL on failure.
 */
NT_API rtsp_udp_context_t *rtsp_udp_create_with_config(rtsp_udp_send_func send_func,
                                                  rtsp_udp_recv_func recv_func,
                                                  void *user_data,
                                                  const rtsp_udp_config_t *config);

/**
 * Destroy context and release all resources.
 * Internally destroys the KCP instance.
 *
 * @param ctx Context handle (can be NULL).
 */
NT_API void rtsp_udp_destroy(rtsp_udp_context_t *ctx);

/* ── Client API (Moonlight side) ── */

/**
 * Client: send RTSP request and wait for response.
 *
 * Internal flow:
 *   1. ikcp_send(request) — KCP auto-fragments
 *   2. Loop: recv_func → ikcp_input → ikcp_update → ikcp_recv
 *   3. Receive complete response or timeout
 *
 * @param ctx            Context handle.
 * @param request        RTSP request string.
 * @param response       Response buffer.
 * @param response_size  Buffer size.
 * @return RTSP_UDP_OK on success, error code on failure.
 */
NT_API rtsp_udp_error_t rtsp_udp_client_request(rtsp_udp_context_t *ctx,
                                          const char *request,
                                          char *response,
                                          size_t response_size);

/* ── Server API (Sunshine side) ── */

/**
 * Server: wait for and receive an RTSP request.
 *
 * Internal flow:
 *   1. Loop: recv_func → ikcp_input → ikcp_update → ikcp_recv
 *   2. Receive complete request or timeout
 *
 * @param ctx          Context handle.
 * @param request      Request buffer.
 * @param request_size Buffer size.
 * @param timeout_ms   Timeout in ms (-1 uses default total timeout).
 * @return RTSP_UDP_OK on success, RTSP_UDP_ERROR_TIMEOUT on timeout.
 */
NT_API rtsp_udp_error_t rtsp_udp_server_wait_request(rtsp_udp_context_t *ctx,
                                               char *request,
                                               size_t request_size,
                                               int timeout_ms);

/**
 * Server: send RTSP response.
 *
 * Internal flow: ikcp_send(response) — KCP auto-fragments and reliable transport.
 *
 * @param ctx      Context handle.
 * @param response RTSP response string.
 * @return RTSP_UDP_OK on success, error code on failure.
 */
NT_API rtsp_udp_error_t rtsp_udp_server_send_response(rtsp_udp_context_t *ctx,
                                                const char *response);

/* ── Packet discrimination ── */

/**
 * Check if data is a KCP packet (conv_id matches).
 *
 * Used for video channel data dispatch: distinguish KCP data from RTP video data.
 * Check method: read first 4 bytes as conv_id, compare with context's conv_id.
 *
 * @param ctx  Context handle.
 * @param data Data to check.
 * @param len  Data length.
 * @return 1 if this is a KCP packet for this session, 0 otherwise.
 */
NT_API int rtsp_udp_is_kcp_packet(rtsp_udp_context_t *ctx, const uint8_t *data, size_t len);

/**
 * Get the conv_id from the context.
 *
 * @param ctx Context handle.
 * @return The conv_id configured for this context.
 */
NT_API uint32_t rtsp_udp_get_conv_id(rtsp_udp_context_t *ctx);

#ifdef __cplusplus
}
#endif

#endif /* RTSP_OVER_UDP_H */
