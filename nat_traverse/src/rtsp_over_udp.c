/*
 * rtsp_over_udp.c - RTSP over UDP implementation using KCP
 *
 * Provides reliable UDP transport for RTSP messages.
 * KCP handles all reliability concerns (ACK, retransmit, fragmentation, ordering).
 * Application layer only needs to call ikcp_send()/ikcp_recv().
 */
#include "rtsp_over_udp.h"
#include "ikcp.h"
#include "nat_traverse_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* ── Default configuration ── */
#define DEFAULT_TOTAL_TIMEOUT_MS  5000
#define DEFAULT_RECV_POLL_MS      10
#define DEFAULT_KCP_MTU           1200
#define DEFAULT_KCP_WND_SIZE      128

/* ── Internal context ── */
struct rtsp_udp_context {
    ikcpcb           *kcp;           /* KCP instance */
    uint32_t          conv_id;       /* Conversation ID */
    int               total_timeout_ms;
    int               recv_poll_ms;

    rtsp_udp_send_func  send_func;
    rtsp_udp_recv_func  recv_func;
    void               *user_data;
};

/* ── Get current time in milliseconds (wall-clock, monotonic) ── */
static uint32_t get_current_ms(void) {
#ifdef _WIN32
    /* GetTickCount64(): system uptime in ms, monotonic, wraps after ~49 days.
     * Must NOT use clock() — it returns CPU time, not wall-clock time,
     * which breaks KCP retransmit timers and RTT calculation. */
    return (uint32_t)GetTickCount64();
#else
    /* POSIX: clock_gettime(CLOCK_MONOTONIC) for monotonic wall-clock time. */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
#endif
}

/* ── KCP output callback ── */
static int kcp_output_cb(const char *buf, int len, struct IKCPCB *kcp, void *user) {
    rtsp_udp_context_t *ctx = (rtsp_udp_context_t *)user;
    (void)kcp; /* required by the IKCP output-callback signature */
    if (!ctx || !ctx->send_func) {
        return -1;
    }
    return ctx->send_func((const uint8_t *)buf, (size_t)len, ctx->user_data);
}

/* ── Configure KCP for fast mode ── */
static void configure_kcp_fast_mode(ikcpcb *kcp) {
    /* fast mode: nodelay=1, interval=10ms, resend=2, nc=1 */
    ikcp_nodelay(kcp, 1, 10, 2, 1);

    /* window size */
    ikcp_wndsize(kcp, DEFAULT_KCP_WND_SIZE, DEFAULT_KCP_WND_SIZE);

    /* MTU */
    ikcp_setmtu(kcp, DEFAULT_KCP_MTU);
}

/* ── Pump KCP: receive data from P2P channel, feed into KCP, update KCP ── */
static rtsp_udp_error_t pump_kcp_once(rtsp_udp_context_t *ctx) {
    uint8_t buf[2048];
    int n;

    /* Receive data from P2P channel */
    n = ctx->recv_func(buf, sizeof(buf), ctx->recv_poll_ms, ctx->user_data);
    if (n < 0) {
        /* -3 (NT_ERR_TIMEOUT) is normal during polling — no data available yet.
         * Still advance KCP clock so retransmit timers fire during idle periods. */
        if (n == -3) {
            ikcp_update(ctx->kcp, get_current_ms());
            return RTSP_UDP_OK;
        }
        /* Only log non-timeout errors (connection closed, invalid state, etc.) */
        if (n != -9 /* NT_ERR_CLOSED — normal shutdown */) {
            NT_LOG_ERROR("[KCP] recv_func returned %d (error)", n);
        }
        return RTSP_UDP_ERROR_INVALID;
    }

    /* Feed received data into KCP */
    if (n > 0) {
        int ret = ikcp_input(ctx->kcp, (const char *)buf, (long)n);
        if (ret < 0) {
            /* Invalid KCP data (conv mismatch or corruption), skip.
             * Expected during session_resume: stale packets from previous session
             * or keepalive STUN data arrive on the shared ICE connection. */
            NT_LOG_INFO("[KCP] ikcp_input rejected non-KCP/stale data: %d (conv_id=0x%08x)", ret, ctx->conv_id);
            return RTSP_UDP_ERROR_KCP_INPUT;
        }
    }

    /* Update KCP state (triggers retransmit, ACK, etc.) */
    ikcp_update(ctx->kcp, get_current_ms());

    return RTSP_UDP_OK;
}

/* ── Create context (internal) ── */
static rtsp_udp_context_t *create_context(rtsp_udp_send_func send_func,
                                            rtsp_udp_recv_func recv_func,
                                            void *user_data,
                                            const rtsp_udp_config_t *config) {
    rtsp_udp_context_t *ctx;

    if (!send_func || !recv_func) {
        return NULL;
    }

    ctx = (rtsp_udp_context_t *)calloc(1, sizeof(rtsp_udp_context_t));
    if (!ctx) {
        return NULL;
    }

    /* Set configuration */
    if (config) {
        ctx->conv_id = config->conv_id;
        ctx->total_timeout_ms = (config->total_timeout_ms > 0) ?
                                 config->total_timeout_ms : DEFAULT_TOTAL_TIMEOUT_MS;
        ctx->recv_poll_ms = (config->recv_poll_ms > 0) ?
                             config->recv_poll_ms : DEFAULT_RECV_POLL_MS;
    } else {
        ctx->conv_id = 0;
        ctx->total_timeout_ms = DEFAULT_TOTAL_TIMEOUT_MS;
        ctx->recv_poll_ms = DEFAULT_RECV_POLL_MS;
    }

    ctx->send_func = send_func;
    ctx->recv_func = recv_func;
    ctx->user_data = user_data;

    /* Create KCP instance */
    ctx->kcp = ikcp_create(ctx->conv_id, ctx);
    if (!ctx->kcp) {
        free(ctx);
        return NULL;
    }

    /* Set output callback */
    ikcp_setoutput(ctx->kcp, kcp_output_cb);

    /* Configure fast mode */
    configure_kcp_fast_mode(ctx->kcp);

    return ctx;
}

/* ── Public API ── */

rtsp_udp_context_t *rtsp_udp_create(rtsp_udp_send_func send_func,
                                     rtsp_udp_recv_func recv_func,
                                     void *user_data) {
    return create_context(send_func, recv_func, user_data, NULL);
}

rtsp_udp_context_t *rtsp_udp_create_with_config(rtsp_udp_send_func send_func,
                                                  rtsp_udp_recv_func recv_func,
                                                  void *user_data,
                                                  const rtsp_udp_config_t *config) {
    return create_context(send_func, recv_func, user_data, config);
}

void rtsp_udp_destroy(rtsp_udp_context_t *ctx) {
    if (!ctx) {
        return;
    }
    if (ctx->kcp) {
        ikcp_release(ctx->kcp);
        ctx->kcp = NULL;
    }
    free(ctx);
}

rtsp_udp_error_t rtsp_udp_client_request(rtsp_udp_context_t *ctx,
                                          const char *request,
                                          char *response,
                                          size_t response_size) {
    uint32_t start_ms, elapsed;
    int ret;

    if (!ctx || !ctx->kcp || !request || !response || response_size == 0) {
        return RTSP_UDP_ERROR_INVALID;
    }

    /* Send request via KCP */
    ret = ikcp_send(ctx->kcp, request, (int)strlen(request));
    if (ret < 0) {
        NT_LOG_ERROR("[KCP] ikcp_send failed: %d", ret);
        return RTSP_UDP_ERROR_KCP_SEND;
    }

    /* Update KCP clock first, then flush to send immediately */
    ikcp_update(ctx->kcp, get_current_ms());
    ikcp_flush(ctx->kcp);

    /* Loop: pump KCP until we receive a complete response or timeout */
    start_ms = get_current_ms();
    for (;;) {
        /* Pump KCP — check for hard errors (connection closed, etc.)
         * RTSP_UDP_ERROR_KCP_INPUT (stale data with wrong conv_id) is non-fatal. */
        rtsp_udp_error_t pump_err = pump_kcp_once(ctx);
        if (pump_err == RTSP_UDP_ERROR_INVALID) {
            return pump_err;
        }

        /* Try to receive complete message from KCP */
        ret = ikcp_recv(ctx->kcp, response, (int)response_size);
        if (ret > 0) {
            /* Success: null-terminate */
            if ((size_t)ret < response_size) {
                response[ret] = '\0';
            } else {
                response[response_size - 1] = '\0';
            }
            return RTSP_UDP_OK;
        }

        /* Check timeout */
        elapsed = get_current_ms() - start_ms;
        if (elapsed >= (uint32_t)ctx->total_timeout_ms) {
            return RTSP_UDP_ERROR_TIMEOUT;
        }
    }
}

rtsp_udp_error_t rtsp_udp_server_wait_request(rtsp_udp_context_t *ctx,
                                               char *request,
                                               size_t request_size,
                                               int timeout_ms) {
    uint32_t start_ms, elapsed;
    uint32_t effective_timeout;
    int ret;

    if (!ctx || !ctx->kcp || !request || request_size == 0) {
        return RTSP_UDP_ERROR_INVALID;
    }

    effective_timeout = (timeout_ms > 0) ? (uint32_t)timeout_ms :
                        (uint32_t)ctx->total_timeout_ms;

    /* Loop: pump KCP until we receive a complete request or timeout */
    start_ms = get_current_ms();
    for (;;) {
        /* Pump KCP — check for hard errors (connection closed, etc.)
         * RTSP_UDP_ERROR_KCP_INPUT (stale data with wrong conv_id) is non-fatal. */
        rtsp_udp_error_t pump_err = pump_kcp_once(ctx);
        if (pump_err == RTSP_UDP_ERROR_INVALID) {
            return pump_err;
        }

        /* Try to receive complete message from KCP */
        ret = ikcp_recv(ctx->kcp, request, (int)request_size);
        if (ret > 0) {
            /* Success: null-terminate */
            if ((size_t)ret < request_size) {
                request[ret] = '\0';
            } else {
                request[request_size - 1] = '\0';
            }
            return RTSP_UDP_OK;
        }

        /* Check timeout */
        elapsed = get_current_ms() - start_ms;
        if (elapsed >= effective_timeout) {
            return RTSP_UDP_ERROR_TIMEOUT;
        }
    }
}

rtsp_udp_error_t rtsp_udp_server_send_response(rtsp_udp_context_t *ctx,
                                                const char *response) {
    int ret;

    if (!ctx || !ctx->kcp || !response) {
        return RTSP_UDP_ERROR_INVALID;
    }

    /* Send response via KCP */
    ret = ikcp_send(ctx->kcp, response, (int)strlen(response));
    if (ret < 0) {
        return RTSP_UDP_ERROR_KCP_SEND;
    }

    /* Update KCP clock first, then flush to send immediately */
    ikcp_update(ctx->kcp, get_current_ms());
    ikcp_flush(ctx->kcp);

    return RTSP_UDP_OK;
}

int rtsp_udp_is_kcp_packet(rtsp_udp_context_t *ctx, const uint8_t *data, size_t len) {
    uint32_t conv;

    if (!ctx || !data || len < 4) {
        return 0;
    }

    /* Read first 4 bytes as conv_id (little-endian) */
    conv = (uint32_t)data[0] |
           ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);

    return (conv == ctx->conv_id) ? 1 : 0;
}

uint32_t rtsp_udp_get_conv_id(rtsp_udp_context_t *ctx) {
    if (!ctx) {
        return 0;
    }
    return ctx->conv_id;
}
