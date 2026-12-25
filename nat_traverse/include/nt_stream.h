/*
 * nt_stream.h - Stream (short-lived RTSP/KCP session)
 *
 * A stream represents one streaming session: KCP reliable transport
 * and RTSP handshake context. It is created on an existing channel
 * (ICE tunnels) and destroyed when streaming stops, while the
 * underlying channel survives for reuse.
 *
 * 📌 文件名带 `nt_` 前缀是**有意的**：公开头的名字不能可能被使用方自己的
 *    同名头遮住（引号 include 先搜当前目录，被遮住时**不报错**，
 *    只是悄悄 include 了另一个文件）。
 *
 * Lifecycle:
 *   nt_stream_create(on channel) → [RTSP handshake via rtsp_ctx]
 *   → nt_stream_stop (soft) or nt_stream_destroy (hard)
 *
 * Relationship with channel:
 *   channel (ICE tunnels, long-lived) ── 1:N ──► stream (KCP/RTSP, short-lived)
 *
 * IMPORTANT: The channel must be in READY or STREAMING state before
 * creating a stream.
 */
#ifndef NT_STREAM_H
#define NT_STREAM_H

#include "channel.h"
#include "rtsp_over_udp.h"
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
 *   nt_stream_get_rtsp_ctx 返回**非拥有**裸指针：它指向 stream 内部的 KCP
 *   上下文。stream 一旦 stop/destroy，该指针立即悬垂，不要留存。
 *   nt_stream_config_t.channel 同样非拥有 —— 见销毁顺序。
 *
 * ── 销毁顺序（违反即 UAF）──
 *   🔴 **先销毁 stream，再销毁 channel。**
 *   两个销毁函数都会回调进通道去取通道锁。channel 先走了，这一步就是 UAF。
 *
 * ── nt_stream_stop 与 nt_stream_destroy 的区别 ──
 *   🔴 **两者都释放 stream 句柄**（内部 free），调用后都不得再用 —— 名字里的
 *   "stop"/"destroy" 说的是对**通道**的影响面不同，不是对句柄：
 *     nt_stream_stop    拆掉 KCP/RTSP 上下文，通道从 STREAMING 回到 READY，
 *                       **ICE 隧道保留**（这是通道复用的关键），返回 NT_OK。
 *     nt_stream_destroy 同上，但没有返回值，接受 NULL。
 *   ⇒ 想保留通道复用就走 stop；只关心句柄释放就用 destroy。两者都不动通道本身。
 *
 * ── 并发 ──
 *   nt_stream_get_rtsp_ctx 无锁直读，仅在不与销毁并发时安全。
 *   销毁与任何在途调用之间，由调用方保证不发生。
 */

/* ── Stream config ── */

typedef struct {
    nt_channel_t      *channel;           /* Bound channel (must be READY) */
    uint32_t            conv_id;          /* KCP conversation ID */
    const char         *session_id;       /* Coordinator-assigned session ID */
    int                 total_timeout_ms; /* RTSP handshake timeout (default 10000) */
} nt_stream_config_t;

/* ── Opaque handle ── */

typedef struct nt_stream nt_stream_t;

/* ═══════════════════════════════════════════════════════════════════
 *  Stream API
 * ═══════════════════════════════════════════════════════════════════ */

/**
 * Create a stream on an existing channel.
 * The channel must be in READY or STREAMING state.
 * Creates KCP/RTSP context on the channel's video connection.
 *
 * @param config  Stream configuration (channel must be non-NULL and READY).
 * @return Stream handle, or NULL on failure.
 */
NT_API nt_stream_t *nt_stream_create(const nt_stream_config_t *config);

/**
 * Get the RTSP-over-UDP context for RTSP message exchange.
 * Available after nt_stream_create() succeeds.
 */
NT_API rtsp_udp_context_t *nt_stream_get_rtsp_ctx(nt_stream_t *s);

/* ── Lifecycle ── */

/**
 * Soft-stop: destroy KCP/RTSP context, keep ICE connections alive.
 * Channel transitions from STREAMING back to READY.
 * After this call, the stream handle is invalid (freed).
 *
 * @param s  Stream handle.
 * @return NT_OK on success.
 */
NT_API int nt_stream_stop(nt_stream_t *s);

/**
 * Hard-stop: destroy stream (equivalent to stream_stop + free).
 * Does NOT destroy the channel.
 * Safe to call with NULL.
 */
NT_API void nt_stream_destroy(nt_stream_t *s);

#ifdef __cplusplus
}
#endif

#endif /* NT_STREAM_H */
