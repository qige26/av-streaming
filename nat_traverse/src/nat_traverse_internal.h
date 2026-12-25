/*
 * nat_traverse_internal.h - Internal shared definitions
 */
#ifndef NAT_TRAVERSE_INTERNAL_H
#define NAT_TRAVERSE_INTERNAL_H

#include "nat_traverse.h"
#include "nt_api_internal.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

/* ── SB-18（2026-10-30）：等待期间「上一场配对已经释放」 ──
 *
 * `nt_signaling_wait_candidates(..., ignore_session_push=1)`（服务端那条路）
 * 收到 `peer_disconnected` 时的返回码。它**不是失败**，与
 * `NT_ERR_PEER_DISCONNECTED`（-10）的语义正好相反：
 *
 *   · -10：本次等待作废，调用方必须收尾（client 角色用）；
 *   · -13：本端**仍在等新会话**，但手里那三条 ICE 的对端已经走了 ——
 *          通道层据此丢弃死连接后**继续**等待，不向上抛错。
 *
 * 🔴 为什么不能沿用 -10：服务端如果把它抛给宿主，宿主会 `set_error` ⇒
 *    通道 ERROR ⇒ 销毁重建（SB-17 修掉的就是这个"每场白拆一次"）。
 *    ⇒ 只在 lib 内部流转，**不进公开头**（nat_traverse.h 的错误码表是给宿主的）。 */
#define NT_ERR_PEER_GONE -13

/* ── 「候选集为空」的唯一判据 ──
 *
 * 两处需要它，且必须同义：
 *   · `channel.c`：`session_resume` 的判据（协调器没下发任何候选 ⇒ 复用通道）；
 *   · `signaling_client.c`：client 角色的 `nt_signaling_open()` 用**空候选**
 *     表示"先注册、拿到 `register_ack.stun_addr` 之后再采集"（SO-01b）。
 *
 * 放在内部头里而不是各写一份：这两个判据一旦分叉，"空"的含义就会在两条
 * 消费路径上不同 —— 本项目反复踩过的那类缺陷。 */
static inline int nt_candidates_is_empty(const nt_candidates_t *c) {
    return !c || (!c->has_ipv6 && !c->has_ipv4_nat && !c->has_relay &&
                  c->ipv4_local[0] == '\0');
}

/* ── SB-06（2026-10-29）：收尾等待的**总预算** ──
 *
 * 三个析构（signaling / channel / conn）都要"等在飞调用走光"才能释放对象。
 * 原来是 `while (waiter_count > 0) pal_cond_timedwait(…, 50);` —— **无总时限、
 * 忽略返回值**，而"在飞调用能不能被叫醒"取决于对端（`ws_shutdown` 打断不了
 * 卡在 `connect`/`getaddrinfo` 里的线程，见 SB-05）。⇒ 一旦撞上，宿主
 * （`catcher_destroy()` / pitcher 的 `shutdown()`）**永不返回**，日志停在
 * "waiting for N in-flight call(s)" 之后就没了 —— 看起来像冻结，不是失败。
 *
 * 现在的语义（用户 2026-10-29 拍板：**宁可泄漏，也不挂死宿主**）：
 *   超预算 ⇒ 打一条 ERROR 并**放弃释放**（跳过 close/free）后返回 ——
 *   **不是**"继续硬释放"（那是 UAF），**也不是**"继续无限等"。
 *   泄漏的是这一次的句柄，每次收尾最多一次。
 */
#define NT_TEARDOWN_BUDGET_MS   10000u

/* ── Logging (four-tier) ──
 *
 *  NT_LOG_ERROR   — always on (even in Release).  Use for errors, failures, timeouts.
 *  NT_LOG_TIMING  — always on (even in Release).  Use **only** for the startup
 *                   timing anchors (SO-00).  Not an error: it is the measurement
 *                   surface that must exist in the shipped binary, because
 *                   NT_LOG_INFO compiles to nothing under NDEBUG.
 *  NT_LOG_INFO    — NDEBUG-gated.  Use for status, lifecycle, progress, non-error events.
 *  NT_DEBUG_LOG   — NDEBUG-gated + debug_mode check.  Use for detailed trace / per-packet logs.
 *
 *  NT_LOG is kept as an alias for NT_LOG_ERROR so existing error calls don't break.
 *
 *  On Android, output goes to __android_log_print (visible in logcat).
 *  On other platforms, output goes to stderr.
 *
 * ── SO-00（2026-10-30）：每一行都带本地墙钟毫秒时间戳 ──
 * 格式与 pitcher 的 Boost 日志**逐字一致**（`[YYYY-MM-DD HH:MM:SS.mmm]`），
 * 这样两边的行可以直接按时间排序、相减，不需要外部轮询打点。
 * ⚠️ 时间戳在**打日志这一刻**取，不是事件发生那一刻；日志本身是同步写 stderr 的
 *    （无缓冲队列），所以偏差是函数调用级的，远小于 §2 表里的 20 ms 判据。
 * 为什么用 `timespec_get` 而不是 `GetLocalTime`：本头文件被 ws_client.c **先于**
 * winsock2.h 包含，把 windows.h 拖进来会破坏 winsock 的包含顺序。`timespec_get`
 * 是 C11，MinGW-w64 与 MSVC 都提供（本机实测过，见 SO-00 的进度记录）。
 * ⚠️ Android 例外：Bionic 把 `timespec_get` 标成 `__INTRODUCED_IN(29)`，
 *    `APP_PLATFORM=android-24` 下不可见。Android 分支改用 `clock_gettime`
 *    （API 21+，同一个 CLOCK_REALTIME），Windows/Linux 分支不动。 */
#include <time.h>

static inline void nt_log_stamp(char *buf, size_t len) {
    struct timespec ts;
    struct tm tmv;
    if (buf == NULL || len == 0) return;
#if defined(__ANDROID__)
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) { buf[0] = '\0'; return; }
#else
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC) { buf[0] = '\0'; return; }
#endif
#ifdef _WIN32
    if (localtime_s(&tmv, &ts.tv_sec) != 0) { buf[0] = '\0'; return; }
#else
    if (localtime_r(&ts.tv_sec, &tmv) == NULL) { buf[0] = '\0'; return; }
#endif
    snprintf(buf, len, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
             (int)(ts.tv_nsec / 1000000));
}

#ifdef __ANDROID__
#define NT_LOG_ERROR(fmt, ...) \
    do { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        __android_log_print(ANDROID_LOG_ERROR, "nat_traverse", "[%s] " fmt, _nt_ts, ##__VA_ARGS__); \
    } while (0)

#define NT_LOG_TIMING(fmt, ...) \
    do { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        __android_log_print(ANDROID_LOG_INFO, "nat_traverse", "[%s] [timing] " fmt, _nt_ts, ##__VA_ARGS__); \
    } while (0)

#ifdef NDEBUG
#define NT_LOG_INFO(fmt, ...)  ((void)0)
#define NT_DEBUG_LOG(fmt, ...) ((void)0)
#else
#define NT_LOG_INFO(fmt, ...) \
    do { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        __android_log_print(ANDROID_LOG_INFO, "nat_traverse", "[%s] " fmt, _nt_ts, ##__VA_ARGS__); \
    } while (0)
#define NT_DEBUG_LOG(fmt, ...) \
    do { if (nt_is_debug_mode()) { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        __android_log_print(ANDROID_LOG_DEBUG, "nat_traverse", "[%s] " fmt, _nt_ts, ##__VA_ARGS__); } \
    } while(0)
#endif

#else /* !__ANDROID__ — stderr */
/* One lock per complete line: the embedder may write to the same destination
 * through a different buffered stream (see nt_log_set_lock_hooks). */
#define NT_LOG_ERROR(fmt, ...) \
    do { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        nt_log_lock(); \
        fprintf(stderr, "[%s] [nat_traverse] " fmt "\n", _nt_ts, ##__VA_ARGS__); \
        nt_log_unlock(); \
    } while (0)

#define NT_LOG_TIMING(fmt, ...) \
    do { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        nt_log_lock(); \
        fprintf(stderr, "[%s] [nat_traverse][timing] " fmt "\n", _nt_ts, ##__VA_ARGS__); \
        nt_log_unlock(); \
    } while (0)

#ifdef NDEBUG
#define NT_LOG_INFO(fmt, ...)  ((void)0)
#define NT_DEBUG_LOG(fmt, ...) ((void)0)
#else
#define NT_LOG_INFO(fmt, ...) \
    do { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        nt_log_lock(); \
        fprintf(stderr, "[%s] [nat_traverse] " fmt "\n", _nt_ts, ##__VA_ARGS__); \
        nt_log_unlock(); \
    } while (0)
#define NT_DEBUG_LOG(fmt, ...) \
    do { if (nt_is_debug_mode()) { char _nt_ts[32]; nt_log_stamp(_nt_ts, sizeof(_nt_ts)); \
        nt_log_lock(); \
        fprintf(stderr, "[%s] [nat_traverse:debug] " fmt "\n", _nt_ts, ##__VA_ARGS__); \
        nt_log_unlock(); } \
    } while(0)
#endif
#endif /* __ANDROID__ */

/* Backward-compat: NT_LOG → NT_LOG_ERROR */
#define NT_LOG(fmt, ...) NT_LOG_ERROR(fmt, ##__VA_ARGS__)

/* ── TURN 凭证解析（内部；仅为可测性暴露，不在公开头里） ──

 * 🔴 **它保证的不变量：调用后，未在 JSON 里出现的字段是空串，而不是上一次的值。**
 * 为什么这条不变量重要：`json_get_string` 缺键时返回 -1 且**不清空缓冲区**，而 `turn_server`
 * 是常驻字段 —— 端侧因此会拿着**上一次会话**的中继地址去申请分配，代价是每个通道
 * 白等满 `nt_wait_gathering_done(10s)`（《级联实施方案》§9.4 / §9.5）。
 * 用例见 `tests/test_turn_parse.c`。 */
void nt_parse_turn_fields(const char *response,
                          char *server, size_t server_len,
                          char *user, size_t user_len,
                          char *pass, size_t pass_len);

/* ── Debug mode query ──
 *
 * 🔴 它是**内部件**，尽管调用方可能想在崩溃报告里读它：真正需要"开没开调试模式"
 * 的是 nt_DEBUG_LOG 与 libjuice 的日志级别（ice_agent.c），不是产品的业务逻辑。
 * 2026-09-30 P1.5 从 nat_traverse.h 移到这里 —— 之前它在公开头里，而
 * av-streaming 与原项目的产品代码都零调用方。 */
int nt_is_debug_mode(void);

/* ── Stream state (internal) ──
 *
 * 2026-09-30 P1.5: moved out of the public `nt_stream.h`.  The three accessors
 * that returned these (nt_stream_get_info / _get_state / _state_str) had zero
 * callers in either repo, so the types only need to be visible to stream.c —
 * keeping them public would freeze two more value structs into the ABI for
 * nothing. */
typedef enum {
    NT_STREAM_IDLE = 0,
    NT_STREAM_RTSP_HANDSHAKE,
    NT_STREAM_READY,        /* RTSP complete, streaming active */
    NT_STREAM_ERROR
} nt_stream_state_t;

typedef struct {
    char      session_id[64];
    uint32_t  conv_id;
} nt_stream_info_t;

/* ── Initialization guard ── */
extern int g_nt_initialized;

#define NT_CHECK_INIT() \
    do { if (!g_nt_initialized) return NT_ERR_NOT_INIT; } while(0)

/* ── Internal config accessor ── */
const nt_config_t *nt_get_config(void);

/* ── SO-01（2026-10-30）：协调器下发的 STUN 地址 ──
 *
 * `nt_get_config()->stun_server` 可能被协调器下发的值替换（仅当本地没有显式
 * 配置时）⇒ 所有读取方**必须经 `nt_config_get_stun_server()` 拷贝**，
 * 不能直接保存/解引用那个指针（写入方在信令线程，读取方在通道线程）。
 * 语义与理由见 `nat_core.c` 的 `g_config_mutex` 段。 */
void nt_config_get_stun_server(char *out, size_t out_size);
int  nt_config_apply_coordinator_stun(const char *stun_addr);

/* ── Channel internal (used by stream.c for state coordination) ──
 *
 * When a stream is created/destroyed on a channel, the channel's state
 * needs to reflect that.  These internal helpers allow stream.c to
 * update channel state without exposing set_state() publicly.
 */
struct nt_channel;
void nt_channel_internal_on_stream_started(struct nt_channel *ch);
void nt_channel_internal_on_stream_stopped(struct nt_channel *ch);

/* ── Channel module process-level init (called by nt_init/nt_cleanup) ──
 *
 * channel.c keeps a process-wide candidate cache guarded by a mutex that
 * cannot be statically initialised.  nt_init() is already the documented
 * once-per-process setup point, so the mutex is created there.
 */
void nt_channel_cache_init(void);
void nt_channel_cache_cleanup(void);

#endif /* NAT_TRAVERSE_INTERNAL_H */
