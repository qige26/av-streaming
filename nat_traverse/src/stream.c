/*
 * stream.c - Stream implementation (short-lived RTSP/KCP session)
 *
 * A stream represents one streaming session: KCP reliable transport
 * and RTSP handshake context. Created on an existing channel (ICE tunnels),
 * destroyed when streaming stops. The channel survives for reuse.
 */
#include "nt_stream.h"
#include "signaling_client.h"
#include "nat_traverse_internal.h"
#include "pal/pal.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ── Internal state ── */

struct nt_stream {
    nt_channel_t       *channel;    /* Non-owning pointer to parent channel */
    rtsp_udp_context_t *rtsp_ctx;
    nt_stream_state_t   state;
    nt_stream_info_t    info;
    pal_mutex_t         mutex;
};

/* ── RTSP callback wrappers (bridge rtsp_over_udp ↔ ICE connection) ── */

static int rtsp_send_cb(const uint8_t *data, size_t len, void *user_data) {
    nt_connection_t *conn = (nt_connection_t *)user_data;
    /* KCP's output callback only distinguishes success from failure, so the
     * byte count is not needed here (P1: nt_send returns a status code now). */
    return (nt_send(conn, data, len, NULL) == NT_OK) ? 0 : -1;
}

static int rtsp_recv_cb(uint8_t *data, size_t len, int timeout_ms, void *user_data) {
    nt_connection_t *conn = (nt_connection_t *)user_data;
    return nt_recv(conn, data, len, (uint32_t)timeout_ms);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Public API
 * ═══════════════════════════════════════════════════════════════════ */

nt_stream_t *nt_stream_create(const nt_stream_config_t *config) {
    if (!config || !config->channel) return NULL;

    nt_channel_t *ch = config->channel;

    /* Channel must have video ICE ready */
    nt_channel_state_t ch_state = nt_channel_get_state(ch);
    if (ch_state != NT_CHANNEL_READY && ch_state != NT_CHANNEL_STREAMING) {
        NT_LOG_ERROR("stream: channel not ready (state=%s)", nt_channel_state_str(ch_state));
        return NULL;
    }

    nt_connection_t *video_conn = nt_channel_get_video_conn(ch);
    if (!video_conn) {
        NT_LOG_ERROR("stream: channel has no video connection");
        return NULL;
    }

    nt_stream_t *s = (nt_stream_t *)calloc(1, sizeof(nt_stream_t));
    if (!s) return NULL;

    s->channel = ch;
    s->state = NT_STREAM_IDLE;

    if (pal_mutex_init(&s->mutex) != NT_OK) {
        free(s);
        return NULL;
    }

    /* Fill stream info */
    nt_channel_info_t ch_info;
    /* 🔴 2026-09-30 P1.5：这一行是 P1 遗漏的**库内部调用点**。
     * `nt_channel_get_info` 自 P1 起要求调用方先置 `size`，不满足就返回
     * NT_ERR_INVALID 且**一个字段都不写**；而这里的 ch_info 是栈上未初始化值
     * ⇒ 这次调用**自 P1 起就一直失败**（实测日志：`get_info rejected — info->size=152`），
     * 下面那两行赋值永远不执行。产品上被 79-84 行的显式 session_id/conv_id 盖住了，
     * 所以一直没暴露 —— 一旦有调用方不显式给这两个值，`s->info` 就会是空的。
     * 判据：跑 tools/nat_test 的 channel_test 角色，TC3 之前会打出 reject 行。 */
    ch_info.size = sizeof(ch_info);
    if (nt_channel_get_info(ch, &ch_info) == NT_OK) {
        snprintf(s->info.session_id, sizeof(s->info.session_id), "%s", ch_info.session_id);
        s->info.conv_id = ch_info.conv_id;
    }
    if (config->session_id && config->session_id[0]) {
        snprintf(s->info.session_id, sizeof(s->info.session_id), "%s", config->session_id);
    }
    if (config->conv_id != 0) {
        s->info.conv_id = config->conv_id;
    }

    /* Drain stale data from video connection before creating KCP.
     * During channel reuse (session_resume), keepalive bytes (0xFE) and
     * residual packets from previous sessions accumulate in the ICE recv
     * buffer.  Drain them with non-blocking reads so the new KCP instance
     * doesn't reject them as invalid. */
    {
        uint8_t drain[256];
        int drained_total = 0, drained;
        while ((drained = nt_recv(video_conn, drain, sizeof(drain), 0)) > 0) {
            drained_total += drained;
        }
        if (drained_total > 0) {
            NT_LOG_INFO("stream: drained %d stale bytes from video ICE buffer before KCP init",
                        drained_total);
        }
    }

    /* Create RTSP-over-UDP context on video channel */
    rtsp_udp_config_t rtsp_config = {0};
    rtsp_config.conv_id = s->info.conv_id;
    rtsp_config.total_timeout_ms = config->total_timeout_ms > 0 ? config->total_timeout_ms : 10000;
    rtsp_config.recv_poll_ms = 10;

    s->rtsp_ctx = rtsp_udp_create_with_config(rtsp_send_cb, rtsp_recv_cb,
                                               video_conn, &rtsp_config);
    if (!s->rtsp_ctx) {
        NT_LOG_ERROR("stream: create RTSP context failed");
        pal_mutex_destroy(&s->mutex);
        free(s);
        return NULL;
    }

    s->state = NT_STREAM_RTSP_HANDSHAKE;

    /* Notify channel that a stream is now active on it */
    nt_channel_internal_on_stream_started(ch);

    NT_LOG_ERROR("stream: created (session=%s, conv_id=0x%08X)",
                 s->info.session_id, s->info.conv_id);
    return s;
}

rtsp_udp_context_t *nt_stream_get_rtsp_ctx(nt_stream_t *s) {
    return s ? s->rtsp_ctx : NULL;
}

int nt_stream_stop(nt_stream_t *s) {
    if (!s) return NT_ERR_INVALID;

    NT_LOG_ERROR("stream: soft-stop (session=%s)", s->info.session_id);

    if (s->rtsp_ctx) {
        rtsp_udp_destroy(s->rtsp_ctx);
        s->rtsp_ctx = NULL;
    }

    /* Notify channel that the stream has stopped — ICE connections survive */
    nt_channel_internal_on_stream_stopped(s->channel);

    pal_mutex_destroy(&s->mutex);
    free(s);
    return NT_OK;
}

void nt_stream_destroy(nt_stream_t *s) {
    if (!s) return;

    NT_LOG_ERROR("stream: destroy (session=%s)", s->info.session_id);

    if (s->rtsp_ctx) {
        rtsp_udp_destroy(s->rtsp_ctx);
    }

    /* Notify channel that the stream has stopped — ICE connections survive */
    nt_channel_internal_on_stream_stopped(s->channel);

    pal_mutex_destroy(&s->mutex);
    free(s);
}
