/*
 * channel.c - ICE Channel implementation (long-lived transport layer)
 *
 * Holds ICE connections (video/audio/control) + signaling.
 * ICE-related helpers and Phase 1/2 flows live here (moved out of the retired
 * session_manager.c, deleted in the 2026-09-29 P1 API freeze).
 * Stream (KCP/RTSP) logic is in stream.c.
 */
#include "channel.h"
#include "nt_stream.h"
#include "signaling_client.h"
#include "nat_traverse_internal.h"
#include "pal/pal.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ── Internal state ── */

struct nt_channel {
    nt_channel_config_t  config;   /* 4 个字符串字段指向下面的 *_copy —— 见 dup_config_strings() */
    nt_session_role_t    role;

    /* Sub-modules */
    nt_signaling_t      *signaling;
    nt_connection_t     *video_conn;
    nt_connection_t     *audio_conn;
    nt_connection_t     *control_conn;

    /* State */
    nt_channel_state_t   state;
    nt_channel_info_t    info;
    pal_mutex_t          mutex;

    /* ── 2026-10-30：audio/control 的 conn 是否属于**当前**会话 ──
     *
     * `Phase 2 SKIP`（audio+control 已连接就跳过重建）原来只看"连着没有"。
     * 通道跨会话存活 ⇒ **新会话**（新对端 client、全量 ICE）到来时，上一场的
     * audio/control conn 仍然连着 ⇒ 误跳过 ⇒ 服务端不发 SDP，新客户端在
     * `recv_sdp(audio)` 上干等 30 s 后启动失败（`stability-soak --mode destroy`
     * 第 2 轮稳定复现）。
     *
     * 判据用**会话来源**（`session_resume` 的候选为空），**不能**用 conv_id ——
     * 协调器每次 resume 都会发一个新的 conv_id（2026-10-30 实测
     * `channel REUSE … conv_id=0x9C6EACAF`），拿它比较会让秒开路径全部退化成
     * 全量 ICE（实测 415 → 661–813 ms）。 */
    int                  ac_valid;

    /* Owned resources */
    int                  owns_signaling;      /* 1 = destroy disconnects signaling */
    nt_candidates_t      local_candidates;

    /* ── config 里那 3 个字符串的**所有者**（BUG-001）──
     *
     * config.machine_id / client_id / coordinator_url 是 const char*，
     * 但指向的缓冲由**本通道**持有：nt_channel_create 会把调用方给的串拷一份放到
     * 这里，再让 config 指过来；销毁时 free 这几个。见文件下方 dup_config_strings()。
     * （第 4 个字符串 stun_server 已于 2026-09-29 P1 删除 —— 该字段从不被读取。） */
    char                *url_copy;
    char                *machine_id_copy;
    char                *client_id_copy;

    /* Keepalive: periodic NAT binding refresh during idle periods */
    pal_thread_t         keepalive_thread;
    volatile int         keepalive_running;   /* 0=stopped, 1=active */

    /* Error */
    char                 error_msg[256];

    /* ── T-03：销毁收口 ──
     *
     * 要解决的问题（审查报告 A5）：`nt_channel_destroy` 原来在**调用方还在里面**
     * 时就把 `ch` free 掉 —— pitcher 的 `shutdown()` 是先 destroy、后 join worker
     * （`nat_server.cpp`），而 worker 可能正停在 `nt_channel_wait_connection(ch, 30000)`
     * 里，最长窗口 30/60 s。那句"Cannot destroy while an in-flight call…"原来只是
     * `channel.h` 里的一条调用方义务，没有任何运行期检查。
     *
     * aborted      由 nt_channel_destroy 置位；登记的调用见它就返回 NT_ERR_ABORTED
     * waiter_count 正在跑**长调用**（见 channel_call_enter 的名单）的线程数
     * 销毁方等它归零才拆对象。形状与 signaling 侧 T-02 一致。 */
    volatile int         aborted;
    pal_mutex_t          wait_mutex;          /* 保护 waiter_count */
    pal_cond_t           wait_cond;           /* 「在飞调用数」变化时广播 */
    int                  waiter_count;
};

/* ── Forward declarations ── */
static void keepalive_start(nt_channel_t *ch);

/* T-03：名单里 5 个长调用的本体 —— 公开函数只是"登记 → 调用 → 注销"的壳 */
static int connect_inner(nt_channel_t *ch);
static int request_inner(nt_channel_t *ch, const char *target_id);
static int wait_connection_inner(nt_channel_t *ch, uint32_t timeout_ms);
static int wait_phase2_inner(nt_channel_t *ch, uint32_t timeout_ms);
static int report_rtsp_done_inner(nt_channel_t *ch, int audio_port, int control_port);

/* ── T-03：登记「在飞的调用」，让销毁能等到它们走光 ──
 *
 * 名单（**长调用**，即可能长时间持着 ch 的那些）：
 *     nt_channel_connect / nt_channel_request / nt_channel_wait_connection /
 *     nt_channel_wait_phase2 / nt_channel_report_rtsp_done
 * 其中三个 wait_* 就是 channel.h 里写着"不要并发调用"的那三个。
 *
 * 🔴 登记的是**整个函数体**，不是只包住阻塞调用：成功路径在等待返回之后还要写
 *    ch->info / ch->state / ch->video_conn，只包住阻塞调用仍留着 UAF 窗口。
 *
 * ⚠️ **短调用不在名单里**（poll / get_* / send_*）：它们不阻塞、微秒级，仍受
 *    channel.h 那条调用方契约约束（"destroy 与在途调用由调用方保证不发生"）。
 *    把它们也登记会改变返回值语义（get_state 得返回 ERROR、get_video_conn 得
 *    返回 NULL），而三个调用方都没为此写过分支 —— 那是比要修的问题更大的改动。
 *
 * ⚠️ **不得在回调里销毁通道，如果这个回调是上面 5 个长调用触发的**：
 *    那时销毁方自己也在计数里 ⇒ 它会等自己走光，自等。keepalive 线程触发的
 *    回调不受影响（keepalive 不在这份名单里），"允许在回调里 destroy"那条
 *    保证对它是原样成立的。详见 channel.h 的线程契约。 */
static int channel_call_enter(nt_channel_t *ch) {
    int rc = NT_OK;
    pal_mutex_lock(&ch->wait_mutex);
    /* 判定与自增必须同一把锁：否则「判完还没登记」那一瞬间，销毁方会看到计数为 0
     * 而放行，随后 free(ch) 打在这个刚进来的线程身上。 */
    if (ch->aborted) rc = NT_ERR_ABORTED;
    else ch->waiter_count++;
    pal_mutex_unlock(&ch->wait_mutex);
    return rc;
}

/* 🔴 递减之后**不得再碰 ch**：销毁方就是在这一下之后被放行的（它要靠
 *    wait_mutex 才能从 timedwait 里出来，所以一定在我们的 unlock 之后才动）。 */
static int channel_call_leave(nt_channel_t *ch, int rc) {
    pal_mutex_lock(&ch->wait_mutex);
    if (ch->aborted) rc = NT_ERR_ABORTED;
    if (--ch->waiter_count == 0) pal_cond_broadcast(&ch->wait_cond);
    pal_mutex_unlock(&ch->wait_mutex);
    return rc;
}

/* ── 关闸与信令等待之间的那道缝 ──
 *
 * 叫醒一条停在 `nt_signaling_wait_candidates()` 里的调用，靠的是
 * `nt_channel_abort()` → `nt_signaling_cancel_waits()`（关掉 socket 读方向）。
 * 但那条路有一个**够不着的瞬间**：调用方刚过 `channel_call_enter`、还没进信令等待时，
 * 信令侧的计数是 0 ⇒ cancel 空转，随后那次等待照样阻塞整个超时（30 s / 60 s）。
 *
 * 下面这两个壳把那个窗口收到**最小**：判定与调用之间**只有一次函数调用**。
 * 🔴 **不要往中间插任何东西** —— 那个窗口的长度就是这两行之间的耗时，而它决定了
 *    "abort 打不中"的概率（见 `nt_channel_abort()` 注释里对代价的说明）。
 *
 * ⚠️ 为什么不做成"分片轮询"（100 ms 一片、每片判一次 aborted）：那会让等待期间
 *    每 100 ms 走一次 `ws_recv_exact` 的超时分支 —— 即使那条日志 2026-10-30 已降成
 *    INFO（SO-00 之后它不再是"别的等待唯一的超时信号"），100 ms 一醒的轮询也白白
 *    占 CPU 与 socket 系统调用，而收益只是把 abort 的命中窗口从"亚微秒"降到"已命中"。
 *    ⇒ 权衡下来：保留"一次长等待"，用这两行把窗口压到亚微秒。
 */
static int wait_candidates_guarded(nt_channel_t *ch, nt_candidates_t *out_remote,
                                   const char **out_session, uint32_t timeout_ms) {
    if (ch->aborted) return NT_ERR_ABORTED;
    /* 2026-10-30：server（pitcher）等的是"任何一台机器来找我"，上一场配对释放
     * 推来的 peer_disconnected / session_stop_notify 与下一次会话无关，必须
     * 消费掉继续等；client（catcher）等的是"某台机器答应我"，对端走了就是失败。
     * 角色不对称由这一行决定（见 signaling_client.c 的 check_push_event）。 */
    return nt_signaling_wait_candidates(ch->signaling, out_remote, out_session, timeout_ms,
                                        ch->role == NT_ROLE_SERVER);
}

/* 同上，等 start_phase2（Phase 2 的入口）。 */
static int wait_start_phase2_guarded(nt_channel_t *ch, int *out_audio,
                                     int *out_control, uint32_t timeout_ms) {
    if (ch->aborted) return NT_ERR_ABORTED;
    return nt_signaling_wait_start_phase2(ch->signaling, out_audio, out_control, timeout_ms);
}

/* ── State management ── */

static void set_state(nt_channel_t *ch, nt_channel_state_t new_state) {
    pal_mutex_lock(&ch->mutex);
    const int changed = (ch->state != new_state);
    ch->state = new_state;
    pal_mutex_unlock(&ch->mutex);

    /* Start keepalive when channel becomes ready (ICE tunnels established,
     * but no stream yet — need to keep NAT bindings alive). */
    if (new_state == NT_CHANNEL_READY) {
        keepalive_start(ch);
    }

    /* ── 2026-10-30：状态**没变**就不回调 ──
     *
     * 回调叫 `on_state_change`，宿主据此打 `Channel state changed to X`。
     * 而 `server_wait_connection()` 每进一次空闲等待都会 `set_state(CONNECTING)`
     * （见那里的注释：CONNECTING 就是"注册好了、正在等人"，本来就该是这个值）——
     * 状态没变却照样回调 ⇒ 一台空闲 pitcher 每 30 s 打一条**假的**"状态变了"。
     * 状态机里没有"重放当前状态"这种需求（keepalive 的启动不依赖回调，见上），
     * 所以这里只通知真变化。 */
    if (changed && ch->config.on_state_change) {
        ch->config.on_state_change(new_state, ch->config.callback_user_data);
    }
}

static void set_error(nt_channel_t *ch, const char *msg) {
    snprintf(ch->error_msg, sizeof(ch->error_msg), "%s", msg);
    set_state(ch, NT_CHANNEL_ERROR);
    if (ch->config.on_error) {
        ch->config.on_error(msg, ch->config.callback_user_data);
    }
}

/* ── Keepalive thread ──
 *
 * During READY state (idle between streams), sends a tiny datagram on each
 * active ICE connection to prevent NAT bindings from timing out.  During
 * STREAMING the application data flow itself maintains the bindings, so
 * keepalive skips those cycles.
 *
 * The thread lifetime is tied to the channel: started on first READY,
 * stopped in nt_channel_destroy.
 */

#define KEEPALIVE_MAX_FAILURES 3  /* consecutive failures before ERROR */

/* 睡眠分片粒度（ms）。见 keepalive_sleep_interruptible() 里那段说明。 */
#define KEEPALIVE_SLEEP_SLICE_MS 100

/* 可中断的整段睡眠：分片睡、每片前看一次 keepalive_running。
 *
 * 🔴 不能只在大循环里按 1000 ms 一片睡：`keepalive_stop()` 置位后
 *    `pal_thread_join` 仍要等当前那片睡完 ⇒ 收尾被硬拖 0–1 s。默认间隔
 *    15 s，这个尾巴落在每一次会话收尾上（2026-10-19 实测一次 134 ms）。
 *
 * 🔴 按**实际流逝时间**扣减，不按名义片长 —— Windows 的 `Sleep(100)` 实际
 *    睡 ~109 ms，按名义扣会把 15 s 周期拉长 ~9%。写法与 heartbeat.c 的
 *    hb_sleep_interruptible() 同一套路。 */
static void keepalive_sleep_interruptible(nt_channel_t *ch, uint32_t ms) {
    uint32_t remaining = ms;
    while (remaining > 0 && ch->keepalive_running) {
        uint32_t slice = (remaining > KEEPALIVE_SLEEP_SLICE_MS)
                             ? KEEPALIVE_SLEEP_SLICE_MS : remaining;
        uint32_t before = pal_get_tick_ms();
        pal_sleep_ms(slice);
        /* 无符号相减对 32 位回绕是安全的（间隔远小于 49 天）。 */
        uint32_t slept = pal_get_tick_ms() - before;
        if (slept >= remaining) {
            break;
        }
        remaining -= slept;
    }
}

static void *keepalive_thread_func(void *arg) {
    nt_channel_t *ch = (nt_channel_t *)arg;
    int interval = ch->config.keepalive_interval_sec;
    uint8_t ka_byte = 0xFE;  /* harmless magic byte */
    uint8_t drain_buf[64];   /* small buffer for draining peer keepalive bytes */
    int failures = 0;

    NT_LOG_ERROR("channel: keepalive started (interval=%ds)", interval);

    while (ch->keepalive_running) {
        /* Sleep in short, interruptible slices so keepalive_stop can join within
         * ~100 ms instead of blocking up to the full keepalive interval (15 s). */
        keepalive_sleep_interruptible(ch, (uint32_t) interval * 1000u);

        if (!ch->keepalive_running) break;

        pal_mutex_lock(&ch->mutex);

        /* 🔴 SB-04（2026-10-29）：**除了串流中，一律保活**。
         *
         * 原来只在 `state == READY` 时发，而 `server_wait_connection()` 一进等待就
         * 把状态置成 `CONNECTING`。⇒ 空闲等待期间保活**从来没发过**。
         * 以前空闲最多 30 s（随即连同通道一起被销毁），所以看不出来；一旦让通道
         * "空闲常驻"，保活就变成**唯一**维持 NAT 映射 / ICE 活性的东西 ——
         * 不发就等于几十分钟后必然"resume 被接受、流却起不来"。
         * 串流中不需要（数据流本身就在维持），其余状态（CONNECTING/READY）都要发。 */
        if (ch->state != NT_CHANNEL_STREAMING) {
            int send_ok = 1;

            /* Send keepalive and check result.  After the ICE FAILED fix in
             * ice_agent.c, nt_send returns NT_ERR_CLOSED when the connection
             * has failed (consent expired, peer unreachable). */
            /* NT_ERR_BUSY is local backpressure, not a dead peer: keepalive
             * must not trip the peer-unreachable counter on a full send queue. */
            if (ch->video_conn) {
                int send_ret = nt_send(ch->video_conn, &ka_byte, 1, NULL);
                if (send_ret != NT_OK && send_ret != NT_ERR_BUSY)
                    send_ok = 0;
                /* Drain peer keepalive bytes to keep recv ring-buffer clean */
                nt_recv(ch->video_conn, drain_buf, sizeof(drain_buf), 0);
            }
            if (ch->audio_conn) {
                int send_ret = nt_send(ch->audio_conn, &ka_byte, 1, NULL);
                if (send_ret != NT_OK && send_ret != NT_ERR_BUSY)
                    send_ok = 0;
                nt_recv(ch->audio_conn, drain_buf, sizeof(drain_buf), 0);
            }
            if (ch->control_conn) {
                int send_ret = nt_send(ch->control_conn, &ka_byte, 1, NULL);
                if (send_ret != NT_OK && send_ret != NT_ERR_BUSY)
                    send_ok = 0;
                nt_recv(ch->control_conn, drain_buf, sizeof(drain_buf), 0);
            }

            if (!send_ok) {
                failures++;
                NT_LOG_ERROR("channel: keepalive send failure (%d/%d)",
                             failures, KEEPALIVE_MAX_FAILURES);
            } else {
                failures = 0;  /* reset on any successful cycle */
            }

            /* Transition to ERROR after consecutive failures.
             *
             * THREAD SAFETY: We set state and error_msg directly under mutex
             * rather than calling set_error()/set_state().  Those functions
             * fire callbacks which may call nt_channel_destroy → keepalive_stop
             * → pal_thread_join — self-join deadlock on Windows.
             *
             * Instead: set keepalive_running=0 FIRST, then fire callbacks
             * AFTER unlocking and before returning.  If the callback calls
             * nt_channel_destroy, keepalive_stop sees keepalive_running==0
             * and returns without joining. */
            if (failures >= KEEPALIVE_MAX_FAILURES) {
                ch->state = NT_CHANNEL_ERROR;
                snprintf(ch->error_msg, sizeof(ch->error_msg),
                         "keepalive: peer unreachable (%d consecutive failures)",
                         failures);
                ch->keepalive_running = 0;

                /* T-10: this thread is exiting on its own, so nobody will ever
                 * join it — keepalive_stop() sees keepalive_running==0 and
                 * returns early.  Take the handle out of the channel now and
                 * release it before returning, otherwise one OS thread handle
                 * leaks per channel that reached NT_CHANNEL_ERROR.
                 *
                 * It must be taken BEFORE the callbacks fire: a callback may
                 * destroy the channel, after which `ch` is dangling.  `self`
                 * is a local copy, so this thread can still release it. */
                pal_thread_t self = ch->keepalive_thread;
                ch->keepalive_thread = 0;

                /* Save callbacks + stack-copy error msg before releasing mutex.
                 * Callback may destroy the channel, so stack-copy is needed. */
                char err_copy[256];
                snprintf(err_copy, sizeof(err_copy), "%s", ch->error_msg);
                void (*on_state_cb)(nt_channel_state_t, void*) = ch->config.on_state_change;
                void (*on_error_cb)(const char*, void*) = ch->config.on_error;
                void *user_data = ch->config.callback_user_data;

                pal_mutex_unlock(&ch->mutex);

                /* Fire callbacks — last action before thread exits.
                 * If the user destroys the channel here, keepalive_stop
                 * sees keepalive_running==0 and returns, so the channel
                 * struct is freed AFTER this call returns (safe). */
                if (on_state_cb) on_state_cb(NT_CHANNEL_ERROR, user_data);
                if (on_error_cb) on_error_cb(err_copy, user_data);

                pal_thread_detach(&self);

                NT_LOG_ERROR("channel: keepalive detected peer disconnect, thread exiting");
                return NULL;
            }
        } else {
            /* Not in READY — reset failure counter so a brief state change
             * doesn't leave stale failures counting toward ERROR. */
            failures = 0;
        }

        pal_mutex_unlock(&ch->mutex);
    }

    NT_LOG_ERROR("channel: keepalive stopped");
    return NULL;
}

static void keepalive_start(nt_channel_t *ch) {
    if (ch->config.keepalive_interval_sec <= 0) return;
    if (ch->keepalive_running) return;  /* already running */

    ch->keepalive_running = 1;
    if (pal_thread_create(&ch->keepalive_thread, keepalive_thread_func, ch) != NT_OK) {
        ch->keepalive_running = 0;
        NT_LOG_ERROR("channel: keepalive thread create failed");
    }
}

static void keepalive_stop(nt_channel_t *ch) {
    /* This early return is load-bearing in two ways, so do NOT "fix" it by
     * joining unconditionally:
     *   1) it is what makes the callback in the failure path (above) safe to
     *      call nt_channel_destroy from — joining here would be a self-join;
     *   2) the thread that exits on its own clears keepalive_thread before
     *      returning (T-10), so there is nothing left to join in that case. */
    if (!ch->keepalive_running) return;

    ch->keepalive_running = 0;
    pal_thread_join(&ch->keepalive_thread);
}

/* ── Internal helpers for stream.c (state coordination) ── */

void nt_channel_internal_on_stream_started(nt_channel_t *ch) {
    if (!ch) return;
    /* Stream created — channel is now actively streaming.
     * Only transition from READY/REGISTERED → STREAMING.
     * (If already STREAMING, it means a second stream was created — fine.) */
    pal_mutex_lock(&ch->mutex);
    if (ch->state == NT_CHANNEL_READY || ch->state == NT_CHANNEL_REGISTERED) {
        ch->state = NT_CHANNEL_STREAMING;
    }
    pal_mutex_unlock(&ch->mutex);
}

void nt_channel_internal_on_stream_stopped(nt_channel_t *ch) {
    if (!ch) return;
    /* Stream stopped — ICE connections survive, channel back to READY.
     * This is the key value of the split: the next stream reuses the tunnels. */
    pal_mutex_lock(&ch->mutex);
    if (ch->state == NT_CHANNEL_STREAMING) {
        ch->state = NT_CHANNEL_READY;
        NT_LOG_ERROR("channel: ← READY (stream stopped, ICE tunnels kept alive)");
    }
    pal_mutex_unlock(&ch->mutex);

    /* 🔴 **隧道活着的代价要有配套：没人收的时候必须丢。**
     *
     * 这一段会话已经结束，而 ICE 隧道是刻意保活的、对端也还没察觉 ——
     * 于是报文会继续来。不处理的话两件事同时发生：
     *   ① 队列被灌满 2048 条，之后每丢一条最旧的打一行 `ICE recv queue FULL`
     *      （日志策略是前 10 条 + 每 1000 条一条，所以实测只刷 13 行，不是"刷屏"）；
     *   ② **留在队列里的那 2048 条是本段的残留** —— `nt_recv` 从不排空，
     *      下一段会话复用这条隧道时会把它们当成本段的报文收下去。
     * ② 才是要修的那个。置位的动作里顺带把队列排空。
     *
     * 复位不在这里：由 `nt_recv` 在"有人来收"时自己复位 —— 那是唯一可靠信号，
     * 而且不需要一个"新会话开始"的时序钩子（现在也没有这样的钩子）。 */
    nt_connection_set_recv_discard(ch->video_conn, 1);
    nt_connection_set_recv_discard(ch->audio_conn, 1);
    nt_connection_set_recv_discard(ch->control_conn, 1);
}

/* ── ICE helper: create offerer connection (server side) ── */

static nt_connection_t *create_ice_offerer(nt_channel_t *ch) {
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_gather = 0, t_wait = 0;
    nt_connection_t *conn = nt_create_connection();
    if (!conn) return NULL;

    /* Configure TURN if available */
    char turn_s[128], turn_u[64], turn_p[64];
    if (nt_signaling_get_turn(ch->signaling, turn_s, sizeof(turn_s),
                              turn_u, sizeof(turn_u),
                              turn_p, sizeof(turn_p)) == NT_OK) {
        if (nt_configure_turn(conn, turn_s, turn_u, turn_p) != NT_OK) {
            /* 🔴 2026-10-29（SB-10）：原来返回值被丢弃 —— 配错的 TURN 会静默退化成
             * "只走直连"，而症状是"打洞失败"，看起来像网络问题。 */
            NT_LOG_ERROR("channel: configure TURN failed (%s) — this pairing has NO relay fallback",
                         turn_s);
        }
    }

    /* 🔴 2026-10-29（SB-10）：这两个返回值原来都被丢弃。
     *    后果：gather 等满 10 s 之后仍然把**缺 srflx/relay 的 SDP** 发出去，
     *    失败时日志只说 "video SDP exchange failed" —— 根因（STUN/TURN 不可达）
     *    一个字都没有。现在两者都**如实喊出来**，但行为不变（LAN 只有 host 候选也够了）。 */
    const uint32_t tg = pal_get_tick_ms();
    if (nt_gather_connection_candidates(conn) != NT_OK) {
        NT_LOG_ERROR("channel: gather candidates failed — SDP will carry host candidates only");
    }
    t_gather = pal_get_tick_ms() - tg;
    const uint32_t tw = pal_get_tick_ms();
    if (nt_wait_gathering_done(conn, 10000) != NT_OK) {
        NT_LOG_ERROR("channel: gathering did NOT complete within 10000 ms — the SDP below has "
                     "NO srflx/relay candidates (STUN/TURN unreachable?)");
    }
    t_wait = pal_get_tick_ms() - tw;

    /* SO-00：offerer 侧 ICE 初始化的两段耗时。 */
    NT_LOG_TIMING("channel: create_ice_offerer done in %u ms (start_gather=%u ms, wait_gather=%u ms)",
                  pal_get_tick_ms() - t0, t_gather, t_wait);
    return conn;
}

/* ── ICE helper: exchange SDP (server = offerer) ── */

static int exchange_sdp_server(nt_channel_t *ch, nt_connection_t *conn) {
    char local_sdp[4096], peer_sdp[4096];
    int ret;
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_local = 0, t_send = 0, t_recv = 0, t_set = 0, t_ready = 0;
    uint32_t ts;

    ts = pal_get_tick_ms();
    ret = nt_get_local_description(conn, local_sdp, sizeof(local_sdp));
    t_local = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_send_sdp(ch->signaling, local_sdp);
    t_send = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_recv_sdp(ch->signaling, peer_sdp, sizeof(peer_sdp), 30000);
    t_recv = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_set_remote_description(conn, peer_sdp);
    t_set = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_wait_ready(ch->signaling, 30000);
    t_ready = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    nt_set_remote_gathering_done(conn);

    /* SO-00：video SDP 交换的分段耗时（§2 的 "ICE → PLAY" 那 50 ms 与 SDP 等待）。 */
    NT_LOG_TIMING("channel: video SDP (server) done in %u ms "
                  "(local=%u, send=%u, recv_peer=%u, set_remote=%u, wait_ready=%u)",
                  pal_get_tick_ms() - t0, t_local, t_send, t_recv, t_set, t_ready);
    return NT_OK;
}

/* ── ICE helper: exchange SDP (client = answerer) ── */

static int exchange_sdp_client(nt_channel_t *ch, nt_connection_t *conn) {
    char peer_sdp[4096], local_sdp[4096];
    int ret;
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_recv = 0, t_set = 0, t_gather = 0, t_wait = 0, t_local = 0, t_send = 0, t_ready = 0;
    uint32_t ts;

    /* Client receives first, then sends */
    ts = pal_get_tick_ms();
    ret = nt_signaling_recv_sdp(ch->signaling, peer_sdp, sizeof(peer_sdp), 30000);
    t_recv = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_set_remote_description_metadata(conn, peer_sdp);
    t_set = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_gather_connection_candidates(conn);
    t_gather = pal_get_tick_ms() - ts;
    if (ret != NT_OK) NT_LOG("channel: gather failed (non-fatal)");

    /* SB-10：超时不得静默 —— 超时意味着**下面这份 SDP 里没有 srflx/relay**。 */
    ts = pal_get_tick_ms();
    if (nt_wait_gathering_done(conn, 10000) != NT_OK) {
        NT_LOG_ERROR("channel: gathering did NOT complete within 10000 ms — local SDP will have "
                     "NO srflx/relay candidates (STUN/TURN unreachable?)");
    }
    t_wait = pal_get_tick_ms() - ts;

    /* SO-02：候选在 gather **之后**才应用 —— 顺序见 nt_set_remote_description_metadata
     * 的头注释。错误在这里必须当作失败：少了候选就是"打不通"，不是"慢一点"。 */
    ret = nt_add_remote_candidates(conn, peer_sdp);
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_get_local_description(conn, local_sdp, sizeof(local_sdp));
    t_local = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_send_sdp(ch->signaling, local_sdp);
    t_send = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_wait_ready(ch->signaling, 30000);
    t_ready = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    nt_set_remote_gathering_done(conn);

    /* SO-00：answerer 侧的 SDP 交换分段（gather 与 wait_gather 是 SO-02 的判据）。 */
    NT_LOG_TIMING("channel: video SDP (client) done in %u ms "
                  "(recv_peer=%u, set_remote=%u, gather=%u, wait_gather=%u, local=%u, send=%u, wait_ready=%u)",
                  pal_get_tick_ms() - t0, t_recv, t_set, t_gather, t_wait, t_local, t_send, t_ready);
    return NT_OK;
}

/* ── ICE helper: SDP exchange for audio/control channel ── */

static int exchange_sdp_ch_server(nt_channel_t *ch, nt_connection_t *conn,
                                   const char *channel_name) {
    char local_sdp[4096], peer_sdp[4096];
    int ret;
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_local = 0, t_send = 0, t_recv = 0, t_set = 0;
    uint32_t ts;

    ts = pal_get_tick_ms();
    ret = nt_get_local_description(conn, local_sdp, sizeof(local_sdp));
    t_local = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_send_sdp_ch(ch->signaling, local_sdp, channel_name);
    t_send = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_recv_sdp_ch(ch->signaling, peer_sdp, sizeof(peer_sdp),
                                    channel_name, 30000);
    t_recv = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_set_remote_description(conn, peer_sdp);
    t_set = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    nt_set_remote_gathering_done(conn);

    /* SO-00：audio/control SDP 交换分段（§2 的 "PLAY → Phase 2" 那 900 ms）。 */
    NT_LOG_TIMING("channel: %s SDP (server) done in %u ms "
                  "(local=%u, send=%u, recv_peer=%u, set_remote=%u)",
                  channel_name, pal_get_tick_ms() - t0, t_local, t_send, t_recv, t_set);
    return NT_OK;
}

static int exchange_sdp_ch_client(nt_channel_t *ch, nt_connection_t *conn,
                                   const char *channel_name) {
    char peer_sdp[4096], local_sdp[4096];
    int ret;
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_recv = 0, t_set = 0, t_gather = 0, t_wait = 0, t_local = 0, t_send = 0;
    uint32_t ts;

    ts = pal_get_tick_ms();
    ret = nt_signaling_recv_sdp_ch(ch->signaling, peer_sdp, sizeof(peer_sdp),
                                    channel_name, 30000);
    t_recv = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_set_remote_description_metadata(conn, peer_sdp);
    t_set = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_gather_connection_candidates(conn);
    t_gather = pal_get_tick_ms() - ts;
    if (ret != NT_OK) NT_LOG("channel: %s gather failed", channel_name);

    /* SB-10：见 `exchange_sdp_client` 同一处。 */
    ts = pal_get_tick_ms();
    if (nt_wait_gathering_done(conn, 10000) != NT_OK) {
        NT_LOG_ERROR("channel: %s gathering did NOT complete within 10000 ms — local SDP will have "
                     "NO srflx/relay candidates", channel_name);
    }
    t_wait = pal_get_tick_ms() - ts;

    /* SO-02：见 `exchange_sdp_client` 同一处。 */
    ret = nt_add_remote_candidates(conn, peer_sdp);
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_get_local_description(conn, local_sdp, sizeof(local_sdp));
    t_local = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    ts = pal_get_tick_ms();
    ret = nt_signaling_send_sdp_ch(ch->signaling, local_sdp, channel_name);
    t_send = pal_get_tick_ms() - ts;
    if (ret != NT_OK) return ret;

    nt_set_remote_gathering_done(conn);

    /* SO-00：见 `exchange_sdp_ch_server` 同一处。 */
    NT_LOG_TIMING("channel: %s SDP (client) done in %u ms "
                  "(recv_peer=%u, set_remote=%u, gather=%u, wait_gather=%u, local=%u, send=%u)",
                  channel_name, pal_get_tick_ms() - t0, t_recv, t_set, t_gather, t_wait,
                  t_local, t_send);
    return NT_OK;
}

/* ── Helper: fill channel info from remote candidates ── */

static void fill_channel_info(nt_channel_t *ch, const nt_candidates_t *remote,
                               const char *session_id) {
    ch->info.conv_id = nt_signaling_get_conv_id(ch->signaling);
    snprintf(ch->info.session_id, sizeof(ch->info.session_id), "%s",
             session_id ? session_id : "");

    /* On session_resume, candidates are empty — preserve existing network info
     * (remote IPs, NAT type, relay) from the first ICE exchange.  Only session_id
     * and conv_id change across sessions on the same channel. */
    if (remote->ipv4_local[0] != '\0' || remote->has_ipv6 || remote->has_ipv4_nat || remote->has_relay) {
        snprintf(ch->info.remote_ipv6, sizeof(ch->info.remote_ipv6), "%s", remote->ipv6_global);
        snprintf(ch->info.remote_ipv4_local, sizeof(ch->info.remote_ipv4_local), "%s", remote->ipv4_local);
        snprintf(ch->info.remote_ipv4_mapped, sizeof(ch->info.remote_ipv4_mapped), "%s", remote->ipv4_mapped);
        snprintf(ch->info.remote_nat_type, sizeof(ch->info.remote_nat_type), "%s",
                 remote->nat_type == NT_NAT_CONE ? "cone" :
                 remote->nat_type == NT_NAT_SYMMETRIC ? "symmetric" : "none");
        snprintf(ch->info.remote_relay_addr, sizeof(ch->info.remote_relay_addr), "%s", remote->relay_addr);
    }
    nt_signaling_get_turn(ch->signaling,
                          ch->info.turn_server, sizeof(ch->info.turn_server),
                          ch->info.turn_username, sizeof(ch->info.turn_username),
                          ch->info.turn_password, sizeof(ch->info.turn_password));
}

/* ── Thread helpers for parallel Phase 2 ICE ──
 *
 * Three-phase approach to avoid WebSocket thread-safety issues:
 *   Phase 1 (Parallel): Create ICE agents + gather candidates (no signaling needed)
 *   Phase 2 (Serial):   Exchange SDPs via shared signaling WebSocket
 *   Phase 3 (Parallel): Wait for ICE connections to establish
 */

typedef struct {
    nt_channel_t     *ch;
    nt_connection_t **conn_out;
    int               ret;
} create_ice_arg_t;

static void *create_ice_thread(void *arg) {
    create_ice_arg_t *a = (create_ice_arg_t *)arg;
    /* T-08 / R-06: same shape as video_conn — the channel outlives the pairing,
     * so audio_conn / control_conn may still hold a live agent from the previous
     * one.  Overwriting without disconnecting leaks a libjuice agent, its worker
     * thread and its UDP socket every time.
     *
     * The "already connected, skip" check lives at the *call sites*
     * (nt_channel_report_rtsp_done / the phase-2 path) and only skips when BOTH
     * are non-NULL AND both still report connected — one NULL, or one agent that
     * libjuice has already marked failed, falls through to here. */
    if (*a->conn_out) {
        nt_disconnect(*a->conn_out);
        *a->conn_out = NULL;
    }
    *a->conn_out = create_ice_offerer(a->ch);
    a->ret = (*a->conn_out) ? NT_OK : NT_ERR_ICE;
    return NULL;
}

typedef struct {
    nt_connection_t *conn;
    int              ret;
} wait_conn_arg_t;

static void *wait_conn_thread(void *arg) {
    wait_conn_arg_t *a = (wait_conn_arg_t *)arg;
    a->ret = nt_wait_connected(a->conn, 30000);
    return NULL;
}

/* ── Helper: establish audio + control ICE channels (server = offerer) ── */

static int establish_audio_control_server(nt_channel_t *ch) {
    int ret;
    pal_thread_t t1, t2;
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_create = 0, t_sdp = 0, t_wait = 0;

    /* Phase 1 (Parallel): Create both ICE connections + gather candidates */
    create_ice_arg_t a_audio = {ch, &ch->audio_conn, -1};
    create_ice_arg_t a_ctrl  = {ch, &ch->control_conn, -1};

    const uint32_t t_create_start = pal_get_tick_ms();
    pal_thread_create(&t1, create_ice_thread, &a_audio);
    pal_thread_create(&t2, create_ice_thread, &a_ctrl);
    pal_thread_join(&t1);
    pal_thread_join(&t2);
    t_create = pal_get_tick_ms() - t_create_start;

    if (a_audio.ret != NT_OK || a_ctrl.ret != NT_OK) {
        if (ch->audio_conn) { nt_disconnect(ch->audio_conn); ch->audio_conn = NULL; }
        if (ch->control_conn) { nt_disconnect(ch->control_conn); ch->control_conn = NULL; }
        set_error(ch, "create ICE failed");
        return NT_ERR_ICE;
    }

    /* Phase 2 (Serial): Exchange SDPs via shared signaling */
    const uint32_t t_sdp_start = pal_get_tick_ms();
    ret = exchange_sdp_ch_server(ch, ch->audio_conn, "audio");
    if (ret != NT_OK) {
        nt_disconnect(ch->audio_conn); ch->audio_conn = NULL;
        nt_disconnect(ch->control_conn); ch->control_conn = NULL;
        set_error(ch, "audio SDP exchange failed");
        return ret;
    }
    ret = exchange_sdp_ch_server(ch, ch->control_conn, "control");
    if (ret != NT_OK) {
        nt_disconnect(ch->audio_conn); ch->audio_conn = NULL;
        nt_disconnect(ch->control_conn); ch->control_conn = NULL;
        set_error(ch, "control SDP exchange failed");
        return ret;
    }
    t_sdp = pal_get_tick_ms() - t_sdp_start;

    /* Phase 3 (Parallel): Wait for both ICE connections to establish */
    wait_conn_arg_t w_audio = {ch->audio_conn, -1};
    wait_conn_arg_t w_ctrl  = {ch->control_conn, -1};

    const uint32_t t_wait_start = pal_get_tick_ms();
    pal_thread_create(&t1, wait_conn_thread, &w_audio);
    pal_thread_create(&t2, wait_conn_thread, &w_ctrl);
    pal_thread_join(&t1);
    pal_thread_join(&t2);
    t_wait = pal_get_tick_ms() - t_wait_start;

    if (w_audio.ret != NT_OK || w_ctrl.ret != NT_OK) {
        nt_disconnect(ch->audio_conn); ch->audio_conn = NULL;
        nt_disconnect(ch->control_conn); ch->control_conn = NULL;
        set_error(ch, "ICE connection failed");
        return NT_ERR_ICE;
    }

    ch->ac_valid = 1;   /* 这组 conn 属于本会话（见 struct 注释） */
    set_state(ch, NT_CHANNEL_STREAMING);
    NT_LOG_ERROR("channel: all channels ready (parallel create+wait)");
    /* SO-00：Phase 2 的三段耗时（§2 的 865–900 ms 就落在这里）。 */
    NT_LOG_TIMING("channel: phase2 (server) done in %u ms "
                  "(create+gather=%u, sdp x2=%u, ice wait=%u)",
                  pal_get_tick_ms() - t0, t_create, t_sdp, t_wait);
    return NT_OK;
}

/* ── Helper: establish audio + control ICE channels (client = answerer) ── */

static int establish_audio_control_client(nt_channel_t *ch) {
    int ret;
    pal_thread_t t1, t2;
    const uint32_t t0 = pal_get_tick_ms();
    uint32_t t_sdp = 0, t_wait = 0;

    /* Phase 1 (Serial): Create both ICE answerers (fast, no gathering yet) */
    /* T-08 / R-06: never overwrite a live agent — see create_ice_thread(). */
    if (ch->audio_conn)   { nt_disconnect(ch->audio_conn);   ch->audio_conn = NULL; }
    if (ch->control_conn) { nt_disconnect(ch->control_conn); ch->control_conn = NULL; }
    ch->audio_conn = nt_connect_no_gather();
    ch->control_conn = nt_connect_no_gather();
    if (!ch->audio_conn || !ch->control_conn) {
        if (ch->audio_conn) { nt_disconnect(ch->audio_conn); ch->audio_conn = NULL; }
        if (ch->control_conn) { nt_disconnect(ch->control_conn); ch->control_conn = NULL; }
        set_error(ch, "create ICE failed");
        return NT_ERR_ICE;
    }

    char turn_s[128], turn_u[64], turn_p[64];
    if (nt_signaling_get_turn(ch->signaling, turn_s, sizeof(turn_s),
                              turn_u, sizeof(turn_u),
                              turn_p, sizeof(turn_p)) == NT_OK) {
        nt_configure_turn(ch->audio_conn, turn_s, turn_u, turn_p);
        nt_configure_turn(ch->control_conn, turn_s, turn_u, turn_p);
    }

    /* Phase 2 (Serial): Exchange SDPs via shared signaling */
    const uint32_t t_sdp_start = pal_get_tick_ms();
    ret = exchange_sdp_ch_client(ch, ch->audio_conn, "audio");
    if (ret != NT_OK) {
        nt_disconnect(ch->audio_conn); ch->audio_conn = NULL;
        nt_disconnect(ch->control_conn); ch->control_conn = NULL;
        set_error(ch, "audio SDP exchange failed");
        return ret;
    }
    ret = exchange_sdp_ch_client(ch, ch->control_conn, "control");
    if (ret != NT_OK) {
        nt_disconnect(ch->audio_conn); ch->audio_conn = NULL;
        nt_disconnect(ch->control_conn); ch->control_conn = NULL;
        set_error(ch, "control SDP exchange failed");
        return ret;
    }
    t_sdp = pal_get_tick_ms() - t_sdp_start;

    /* Phase 3 (Parallel): Wait for both ICE connections to establish */
    wait_conn_arg_t w_audio = {ch->audio_conn, -1};
    wait_conn_arg_t w_ctrl  = {ch->control_conn, -1};

    const uint32_t t_wait_start = pal_get_tick_ms();
    pal_thread_create(&t1, wait_conn_thread, &w_audio);
    pal_thread_create(&t2, wait_conn_thread, &w_ctrl);
    pal_thread_join(&t1);
    pal_thread_join(&t2);
    t_wait = pal_get_tick_ms() - t_wait_start;

    if (w_audio.ret != NT_OK || w_ctrl.ret != NT_OK) {
        nt_disconnect(ch->audio_conn); ch->audio_conn = NULL;
        nt_disconnect(ch->control_conn); ch->control_conn = NULL;
        set_error(ch, "ICE connection failed");
        return NT_ERR_ICE;
    }

    ch->ac_valid = 1;   /* 这组 conn 属于本会话（见 struct 注释） */
    set_state(ch, NT_CHANNEL_STREAMING);
    NT_LOG_ERROR("channel: all channels ready (parallel wait)");
    /* SO-00：client 侧的 Phase 2 三段耗时。 */
    NT_LOG_TIMING("channel: phase2 (client) done in %u ms (sdp x2=%u, ice wait=%u)",
                  pal_get_tick_ms() - t0, t_sdp, t_wait);
    return NT_OK;
}

/* 「候选集为空」的判据只有一份：`nat_traverse_internal.h` 的
 * `nt_candidates_is_empty()`（signaling_client.c 的 SO-01b 懒采集也用它）。 */

/* ── Server wait_connection: Phase 1 only (ICE video) ── */

/* ── SB-18（2026-10-30）：丢掉上一场配对的 ICE，**保留通道与信令** ──
 *
 * 触发点：空闲等待里收到 `peer_disconnected`（协调器在 catcher 退出 / 归还机器 /
 * SDP 超时时推来，见 coordinator/signaling.go 的 notifyPeerDisconnected）。
 * 那一刻那三条连接的对端已经不在，保活再发只会：
 *   ① 每 15 s 三条 `nt_send: not connected`；
 *   ② 三拍（~45 s）后判 `peer unreachable` ⇒ 通道 ERROR ⇒ 宿主销毁重建。
 * 而它**救不回任何东西**：秒开（SB-04）走的是**同一场配对**的 `session_resume`，
 * 那条路上协调器不推 `peer_disconnected`（2026-10-30 实测：`--reuse` 的 pitcher
 * 日志 0 次）。⇒ 丢弃是安全的，下一场照样是全量 ICE。
 *
 * 🔴 指针先在锁内摘掉、再在锁外 disconnect：保活线程持 `ch->mutex` 调
 *    `nt_send`，边发边断是 UAF；而 `nt_disconnect` 要 join libjuice 的工作线程，
 *    不该在锁内做（`keepalive_stop` / `nt_channel_destroy` 也都是锁外调的）。 */
static void channel_drop_peers(nt_channel_t *ch) {
    nt_connection_t *v, *a, *c;

    pal_mutex_lock(&ch->mutex);
    v = ch->video_conn;   ch->video_conn = NULL;
    a = ch->audio_conn;   ch->audio_conn = NULL;
    c = ch->control_conn; ch->control_conn = NULL;
    ch->ac_valid = 0;     /* 上一场的 audio/control 不再属于任何会话 */
    pal_mutex_unlock(&ch->mutex);

    if (v) nt_disconnect(v);
    if (a) nt_disconnect(a);
    if (c) nt_disconnect(c);

    NT_LOG_ERROR("channel: dropped stale ICE conns (video=%d audio=%d control=%d) — "
                 "peer is gone, keepalive has nothing to keep",
                 v != NULL, a != NULL, c != NULL);
}

static int server_wait_connection(nt_channel_t *ch, uint32_t timeout_ms) {
    int ret;
    nt_candidates_t remote;
    const char *session_id = NULL;
    const uint32_t t0 = pal_get_tick_ms();

    /* Drain queued messages when reusing external (persistent) signaling.
     * Use poll_events instead of drain so that push events (peer_disconnected)
     * are intercepted rather than silently discarded.
     *
     * 2026-10-30（跨机复验）：**服务端在这里不把 peer_disconnected 当故障**。
     * 这条事件是上一场配对释放的通知（catcher 退出 ⇒ 协调器放配对 ⇒ 推它），
     * 而 pitcher 等的是"任何一台机器来找我" —— 吃进 ERROR ⇒ 通道被拆 ⇒
     * 每场都白重连一次。消费掉、继续等（client 那条路保持原语义，见
     * `client_wait_connection` 与 `test_channel_wait_push` ②/③ 的角色不对称）。 */
    if (!ch->owns_signaling) {
        int ev = nt_signaling_poll_events(ch->signaling);
        if (ev == NT_SIG_EVENT_PEER_DISCONNECTED) {
            /* SB-18：排空阶段读到的这条同样是"上一场配对被释放了" ⇒ 死连接丢掉，
             * 继续等（原实现只打一行 INFO，而 INFO 在 Release 里不输出）。 */
            NT_LOG_ERROR("channel: stale peer_disconnected while idle "
                         "(previous pairing released) — dropping dead ICE");
            channel_drop_peers(ch);
        }
    }

    /* Wait for client session request */
    set_state(ch, NT_CHANNEL_CONNECTING);
    /* SB-18：等待期间收到 peer_disconnected ⇒ `wait_candidates` 返回
     * NT_ERR_PEER_GONE（不是失败）。丢掉死连接后**用剩余预算接着等**，
     * 不把这一场当成超时/故障交给宿主（那会走 SB-17 修掉的那条"每场白拆一次"）。 */
    uint32_t remaining = timeout_ms;
    for (;;) {
        ret = wait_candidates_guarded(ch, &remote, &session_id, remaining);
        if (ret != NT_ERR_PEER_GONE) break;
        channel_drop_peers(ch);
        uint32_t spent = pal_get_tick_ms() - t0;
        if (spent >= timeout_ms) { ret = NT_ERR_TIMEOUT; break; }
        remaining = timeout_ms - spent;
    }

    /* ── SB-03 第 2 步（2026-10-30）：离开等待 = 不再就绪 ──
     *
     * 从这里往下，本端要么会话已分配（马上建流/拆流），要么等待失败（即将
     * 退避/重建通道）—— 两种情况下协调器都不该再派单。不撤回的话，用户停流后
     * 立刻再点「开始」会在"RTSP 尚未重新监听"的空窗里丢第一条 ANNOUNCE，
     * KCP/ENet 各等一次 ~500 ms 重传（本机实测秒开 1146 ms，~1.0 s 是这两次）。
     *
     * TIMEOUT 不撤回：worker 会立刻回到本函数，下一次调用开头就重发
     * `pitcher_ready`，撤回只会制造一条无意义的 ready/not_ready 抖动。
     * ABORTED 是收尾路径，同样不发（信令可能正在关）。
     *
     * best-effort：返回值不看 —— 此刻本端正要拆流，不为状态通知去重连。 */
    if (ret != NT_ERR_TIMEOUT && ret != NT_ERR_ABORTED) {
        nt_signaling_send_pitcher_not_ready(ch->signaling);
    }

    if (ret != NT_OK) {
        /* abort 是收尾的正常路径，不是通道出错 —— 别把它写成 ERROR 状态 + 一条
         * 看着像故障的日志（`nt_channel_abort` 的注释里有这条的由来）。 */
        if (ret == NT_ERR_ABORTED) return ret;

        /* 🔴 SB-04（2026-10-29）：**空闲超时不是故障**。
         *
         * 原来三行都走 `set_error()` ⇒ 状态变 ERROR ⇒ 调用方（pitcher 的 worker）
         * 下一次 `ensure_channel_ready()` 会**销毁并重建通道**，连带三条 ICE 全丢。
         * 后果：空闲 30 s 之后 `session_resume`（秒开）必然失效，而且每 33 s 白重建一次。
         * 现在：超时只把状态摆回"可用"，通道与 ICE **原样保留**，等下一场。
         * ⚠️ 保持 ERROR 的那两条是真故障：对端明确走了 / 等待本身失败。 */
        if (ret == NT_ERR_TIMEOUT) {
            /* ⚠️ **不改状态**：`CONNECTING` 在这里就是准确的（"注册好了、正在等人"），
             * 把它翻成 READY/REGISTERED 只会让空闲的 pitcher 每 30 s 打两行
             * `Channel state changed` —— 一天几千行，而信息量为零。
             * 注意：保活**不再**依赖 READY（见 keepalive_thread_func 的 `!= STREAMING`）。 */
            return ret;
        }

        if (ret == NT_ERR_PEER_DISCONNECTED) {
            set_error(ch, "peer_disconnected during wait_candidates");
        } else {
            set_error(ch, "wait_candidates failed");
        }
        return ret;
    }

    fill_channel_info(ch, &remote, session_id);
    /* 本轮会话是不是 resume（候选为空）⇒ 上一场的 audio/control conn 是否仍有效。 */
    ch->ac_valid = nt_candidates_is_empty(&remote) ? 1 : 0;
    NT_LOG_ERROR("channel: assigned (session=%s, conv_id=0x%08X)", ch->info.session_id, ch->info.conv_id);

    /* Channel reuse: if candidates are empty, ICE is already established.
     * Skip video ICE and go directly to READY. */
    if (nt_candidates_is_empty(&remote)) {
        /* Defense: if coordinator sent session_resume but we have no active
         * video connection, the pairing is stale (e.g. process restart).
         * Return error so the caller can fall back to full ICE. */
        if (!ch->video_conn || !nt_connection_is_connected(ch->video_conn)) {
            NT_LOG_ERROR("channel: session_resume but no video connection — stale pairing?");
            set_error(ch, "session_resume without existing video connection");
            return NT_ERR_INVALID;
        }
        NT_LOG_ERROR("channel: session_resume — skipping ICE, reusing existing video channel");
        set_state(ch, NT_CHANNEL_READY);
        /* SO-00：秒开路径的总耗时（§2.2 的 1.1 s 底噪就落在这里）。 */
        NT_LOG_TIMING("channel: wait_connection (%s) done in %u ms — resume, no ICE",
                      ch->role == NT_ROLE_SERVER ? "server" : "client",
                      pal_get_tick_ms() - t0);
        return NT_OK;
    }

    /* Phase 1: Video ICE (server = offerer).
     * T-08: a channel outlives the pairing — the pitcher keeps it across
     * clients — so video_conn may still hold a live agent from the previous
     * one.  Overwriting it without disconnecting leaks the libjuice agent,
     * its worker thread and its UDP socket every time. */
    if (ch->video_conn) {
        nt_disconnect(ch->video_conn);
        ch->video_conn = NULL;
    }
    ch->video_conn = create_ice_offerer(ch);
    if (!ch->video_conn) { set_error(ch, "create video ICE failed"); return NT_ERR_ICE; }

    ret = exchange_sdp_server(ch, ch->video_conn);
    if (ret != NT_OK) {
        if (ret == NT_ERR_PEER_DISCONNECTED) {
            set_error(ch, "peer_disconnected during SDP exchange");
        } else {
            set_error(ch, "video SDP exchange failed");
        }
        return ret;
    }

    ret = nt_wait_connected(ch->video_conn, 30000);
    if (ret != NT_OK) { set_error(ch, "video ICE connection failed"); return ret; }

    nt_conn_mode_t mode = nt_get_conn_mode(ch->video_conn);
    const char *mode_str = mode == NT_MODE_IPV6_DIRECT ? "ipv6" :
                           mode == NT_MODE_IPV4_DIRECT ? "ipv4_lan" :
                           mode == NT_MODE_IPV4_P2P ? "ipv4_p2p" : "turn";
    snprintf(ch->info.connection_mode, sizeof(ch->info.connection_mode), "%s", mode_str);
    nt_signaling_report_result(ch->signaling, ch->info.session_id, 1, mode_str, 0);
    NT_LOG_ERROR("channel: video ICE connected (%s)", mode_str);

    set_state(ch, NT_CHANNEL_READY);
    /* SO-00：全量 ICE 路径的总耗时（§2.1 的 1.8–2.1 s 拆开后的总和）。 */
    NT_LOG_TIMING("channel: wait_connection (%s) done in %u ms — full ICE",
                  ch->role == NT_ROLE_SERVER ? "server" : "client",
                  pal_get_tick_ms() - t0);
    return NT_OK;
}

/* ── Client wait_connection: Phase 1 only (ICE video) ── */

static int client_wait_connection(nt_channel_t *ch, uint32_t timeout_ms) {
    int ret;
    nt_candidates_t remote;
    const char *session_id = NULL;
    const uint32_t t0 = pal_get_tick_ms();

    /* Drain queued messages when reusing external (persistent) signaling.
     * Use poll_events instead of drain so that push events (peer_disconnected)
     * are intercepted rather than silently discarded.
     *
     * 🔴 2026-09-25：这里原来是 `nt_signaling_drain()`，而 drain 是**无条件
     *    读到就 free**（`signaling_client.c` 的 drain_locked）—— 一条
     *    `peer_disconnected` 会被它当垃圾清掉，紧接着的 wait_candidates 又要等满
     *    整个超时（catcher 是 350 s）。服务端那条路（server_wait_connection）本来
     *    就写的 poll_events，客户端这条是唯一的例外，现在对齐。
     *    两者的"清掉陈旧消息"作用是**一样**的（poll_events 也是读到就 free、
     *    循环到没有为止），差别只在它**返回**了其中最高优先级的事件。
     *    ⚠️ 一处可接受的行为差：poll_events 在对端关闭时会置 `connected = 0`
     *    （drain 不会）⇒ 下面的 wait_candidates 会在连不上时先重连再等。
     *    这与 pitcher 侧的分工一致（信令面断只重连、不拆流）。 */
    if (!ch->owns_signaling) {
        int ev = nt_signaling_poll_events(ch->signaling);
        if (ev == NT_SIG_EVENT_PEER_DISCONNECTED) {
            set_error(ch, "peer_disconnected before connection");
            return NT_ERR_PEER_DISCONNECTED;
        }
    }

    /* Wait for session assignment */
    set_state(ch, NT_CHANNEL_CONNECTING);
    ret = wait_candidates_guarded(ch, &remote, &session_id, timeout_ms);
    if (ret != NT_OK) {
        if (ret == NT_ERR_ABORTED) return ret;   /* 收尾路径，不是故障 —— 同上 */
        set_error(ch, ret == NT_ERR_TIMEOUT ? "wait_candidates timeout" : "wait_candidates failed");
        return ret;
    }

    fill_channel_info(ch, &remote, session_id);
    /* 本轮会话是不是 resume（候选为空）⇒ 上一场的 audio/control conn 是否仍有效。 */
    ch->ac_valid = nt_candidates_is_empty(&remote) ? 1 : 0;
    NT_LOG_ERROR("channel: assigned (session=%s, conv_id=0x%08X)", ch->info.session_id, ch->info.conv_id);

    /* Channel reuse: if candidates are empty, ICE is already established.
     * Skip video ICE and go directly to READY. */
    if (nt_candidates_is_empty(&remote)) {
        /* Defense: if coordinator sent session_resume but we have no active
         * video connection, the pairing is stale (e.g. process restart).
         * Return error so the caller can fall back to full ICE. */
        if (!ch->video_conn || !nt_connection_is_connected(ch->video_conn)) {
            NT_LOG_ERROR("channel: session_resume but no video connection — stale pairing?");
            set_error(ch, "session_resume without existing video connection");
            return NT_ERR_INVALID;
        }
        NT_LOG_ERROR("channel: session_resume — skipping ICE, reusing existing video channel");
        set_state(ch, NT_CHANNEL_READY);
        /* SO-00：秒开路径的总耗时（§2.2 的 1.1 s 底噪就落在这里）。 */
        NT_LOG_TIMING("channel: wait_connection (%s) done in %u ms — resume, no ICE",
                      ch->role == NT_ROLE_SERVER ? "server" : "client",
                      pal_get_tick_ms() - t0);
        return NT_OK;
    }

    /* Phase 1: Video ICE (client = answerer).
     * T-08: same as the server side — never overwrite a live video connection. */
    if (ch->video_conn) {
        nt_disconnect(ch->video_conn);
        ch->video_conn = NULL;
    }
    ch->video_conn = nt_connect_no_gather();
    if (!ch->video_conn) { set_error(ch, "create video ICE failed"); return NT_ERR_ICE; }

    char turn_s[128], turn_u[64], turn_p[64];
    if (nt_signaling_get_turn(ch->signaling, turn_s, sizeof(turn_s),
                              turn_u, sizeof(turn_u),
                              turn_p, sizeof(turn_p)) == NT_OK) {
        nt_configure_turn(ch->video_conn, turn_s, turn_u, turn_p);
    }

    ret = exchange_sdp_client(ch, ch->video_conn);
    if (ret != NT_OK) { set_error(ch, "video SDP exchange failed"); return ret; }

    ret = nt_wait_connected(ch->video_conn, 30000);
    if (ret != NT_OK) { set_error(ch, "video ICE connection failed"); return ret; }

    nt_conn_mode_t mode = nt_get_conn_mode(ch->video_conn);
    const char *mode_str = mode == NT_MODE_IPV6_DIRECT ? "ipv6" :
                           mode == NT_MODE_IPV4_DIRECT ? "ipv4_lan" :
                           mode == NT_MODE_IPV4_P2P ? "ipv4_p2p" : "turn";
    snprintf(ch->info.connection_mode, sizeof(ch->info.connection_mode), "%s", mode_str);
    nt_signaling_report_result(ch->signaling, ch->info.session_id, 1, mode_str, 0);
    NT_LOG_ERROR("channel: video ICE connected (%s)", mode_str);

    set_state(ch, NT_CHANNEL_READY);
    /* SO-00：全量 ICE 路径的总耗时（§2.1 的 1.8–2.1 s 拆开后的总和）。 */
    NT_LOG_TIMING("channel: wait_connection (%s) done in %u ms — full ICE",
                  ch->role == NT_ROLE_SERVER ? "server" : "client",
                  pal_get_tick_ms() - t0);
    return NT_OK;
}

/* ── config 字符串的所有权（BUG-001）──
 *
 * `nt_channel_config_t` 里的 4 个字符串原本是**借来的**：`nt_channel_create` 只做
 * `ch->config = *config`，指针照抄，没有任何地方说明这一点。于是调用方传临时对象
 * 时就留下悬垂指针 —— catcher 用局部 `std::string` 的 `.c_str()` 建了
 * `g_PersistentChannel`（全局），函数一返回缓冲就没了，停止串流时读它即崩。
 * 见 docs/BUG跟踪.md BUG-001。
 *
 * 现在改成通道**自己拷一份**：调用方怎么写都安全，`const char *` 也不必再背
 * "谁必须活多久"的隐形契约。代价是每次建通道多 4 次 malloc。
 *
 * 📌 这不是新发明的做法，是把**同一个库里的既有做法**补齐：
 *    · `nat_core.c` 的 `nt_init` 早就对 `nt_config_t` 这么做了，原话是
 *      "Deep-copy string fields into owned storage so they survive caller scope
 *       … Callers often pass pointers to stack/block-scope strings（如
 *       `std::string::c_str()`）… without this copy they become dangling pointers"；
 *    · `heartbeat.c` 对 `machine_id` 也单独存了一份 `machine_id_copy`。
 *    ⇒ 三处的形态**完全一样**，漏掉的只有 `nt_channel_create` 这一处。
 *
 * 失败路径要留意：`str_dup_or_null` 分配不出来时返回 NULL，与原串非空冲突
 * ⇒ 由调用方判定为建通道失败，不留半个初始化好的对象。 */
static char *str_dup_or_null(const char *s) {
    size_t len;
    char  *p;

    if (!s) return NULL;
    len = strlen(s) + 1;
    p = (char *)malloc(len);
    if (p) memcpy(p, s, len);
    return p;
}

/* 释放 3 个拷贝，并把 config 里的指针一并置 NULL —— 让"config 里有个非 NULL
 * 的 machine_id、但通道已经不再拥有它"这件事不可能成立。幂等（free(NULL) 安全）。 */
static void free_config_strings(nt_channel_t *ch) {
    free(ch->url_copy);        ch->url_copy = NULL;
    free(ch->machine_id_copy); ch->machine_id_copy = NULL;
    free(ch->client_id_copy);  ch->client_id_copy = NULL;
    ch->config.coordinator_url = NULL;
    ch->config.machine_id      = NULL;
    ch->config.client_id       = NULL;
}

/* 把 3 个串各拷一份，并把 config 里的指针改指到拷贝上。
 * 返回 0 成功；-1 表示分配失败（此时已拷好的那几个会被放掉）。 */
static int dup_config_strings(nt_channel_t *ch) {
    /* 先把原串取出来 —— 下面那 3 行会就地覆盖 config 里的字段 */
    const char *src_url = ch->config.coordinator_url;
    const char *src_mid = ch->config.machine_id;
    const char *src_cid = ch->config.client_id;

    ch->config.coordinator_url = ch->url_copy        = str_dup_or_null(src_url);
    ch->config.machine_id      = ch->machine_id_copy = str_dup_or_null(src_mid);
    ch->config.client_id       = ch->client_id_copy  = str_dup_or_null(src_cid);

    /* 原串非空、拷贝却是 NULL ⇒ 是分配失败，不是"本来就没有" */
    if ((src_url && !ch->url_copy) ||
        (src_mid && !ch->machine_id_copy) ||
        (src_cid && !ch->client_id_copy)) {
        free_config_strings(ch);
        return -1;
    }
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════
 *  Public API
 * ═══════════════════════════════════════════════════════════════════ */

nt_channel_t *nt_channel_create(const nt_channel_config_t *config) {
    if (!config) return NULL;
    /* coordinator_url is only required when creating signaling internally */
    if (!config->borrowed_signaling && !config->coordinator_url) return NULL;

    nt_channel_t *ch = (nt_channel_t *)calloc(1, sizeof(nt_channel_t));
    if (!ch) return NULL;

    ch->role = config->role;
    ch->config = *config;
    ch->state = NT_CHANNEL_IDLE;
    ch->keepalive_running = 0;

    /* 内部那份 info 也要自洽 —— 否则任何 `*out = ch->info` 的写法都会把一个
     * size=0 的结构体交出去（calloc 把它清零了），而 size=0 正是"忘了置"的形状。 */
    ch->info.size = sizeof(nt_channel_info_t);

    /* BUG-001：把借来的 3 个字符串换成自己的拷贝 —— 之后调用方怎么处置原串
     * 都与本通道无关。（此刻还没建锁，失败路径直接 free(ch) 即可。） */
    if (dup_config_strings(ch) != 0) {
        NT_LOG_ERROR("channel: out of memory duplicating config strings");
        free(ch);
        return NULL;
    }

    /* 借来的 signaling：通道**不拥有**它，owns_signaling 留 0。
     * 这个字段名（borrowed_）与 owns_signaling 是同一件事的对外/对内两面。 */
    if (config->borrowed_signaling) {
        ch->signaling = config->borrowed_signaling;
        ch->owns_signaling = 0;
    } else {
        ch->owns_signaling = 1;
    }

    if (pal_mutex_init(&ch->mutex) != NT_OK) {
        free(ch);
        return NULL;
    }
    /* T-03：销毁收口用的两把原语（与 signaling 侧 T-02 同形） */
    pal_mutex_init(&ch->wait_mutex);
    pal_cond_init(&ch->wait_cond);

    NT_LOG_ERROR("channel: created (role=%s)",
                 (ch->role == NT_ROLE_SERVER) ? "server" : "client");
    return ch;
}

/* ── Process-wide candidate cache (T-12) ──
 *
 * Gathering candidates costs STUN probes (our own wait is capped at 5s, but see
 * stun_probe_once() — juice_destroy() joins libjuice's resolver thread, whose
 * getaddrinfo has no timeout), so the result is kept for the life of the
 * process.  Two channels really can connect at the same time —
 * tools/nat_test/channel_test.c TC12 creates one per thread — so the pair
 * below is guarded.
 *
 * 🔴 **Two producers, one purpose.**  Besides connect_inner()'s lazy gather,
 * `nt_signaling_open()` seeds this cache with the candidate set the caller
 * already gathered for `register` (ST-23).  Without that seed the products pay
 * for the same gather **twice** on the cold-start path: once before register,
 * once when the worker connects the channel — and the second one sits between
 * `register` and the first `wait_candidates`, i.e. exactly on the "can this
 * machine be connected yet?" critical path.
 *
 * The mutex cannot be statically initialised (CRITICAL_SECTION has no static
 * initialiser) and the library has no "once" primitive, so nt_init() creates
 * it through nt_channel_cache_init().  nt_init() is already a documented
 * precondition for touching any of this — nt_channel_connect() now checks it
 * explicitly (NT_CHECK_INIT) instead of relying on nt_gather_candidates().
 */
static nt_candidates_t g_cached_candidates;
static bool            g_cached_valid = false;
static pal_mutex_t     g_cached_mutex;

void nt_channel_cache_init(void) {
    pal_mutex_init(&g_cached_mutex);
    g_cached_valid = false;
}

void nt_channel_cache_cleanup(void) {
    pal_mutex_destroy(&g_cached_mutex);
    /* Drop the cache too: after a cleanup/re-init cycle the network may well
     * have changed, and a stale candidate set is worse than a re-gather. */
    g_cached_valid = false;
}

/* ST-23：把调用方**已经采集好**的候选（就是 `register` 里发出去的那一份）
 * 直接放进缓存。见上面那段注释：它省掉的不是可有可无的工作，而是冷启关键路径
 * 上的第二次采集。
 *
 * `!g_nt_initialized` 时直接返回 —— 缓存锁是 nt_init() 建的，公开的
 * `nt_signaling_open()` 并不强制先 init（测试/工具里有先例）。 */
void nt_channel_cache_seed(const nt_candidates_t *candidates) {
    if (!candidates || !g_nt_initialized) return;
    pal_mutex_lock(&g_cached_mutex);
    g_cached_candidates = *candidates;
    g_cached_valid = true;
    pal_mutex_unlock(&g_cached_mutex);
}

/* 只给测试/诊断用：缓存里有没有东西、是什么。**不改变**任何状态。 */
int nt_channel_cache_peek(nt_candidates_t *out) {
    int valid = 0;
    if (!g_nt_initialized) return 0;
    pal_mutex_lock(&g_cached_mutex);
    valid = g_cached_valid;
    if (valid && out) *out = g_cached_candidates;
    pal_mutex_unlock(&g_cached_mutex);
    return valid;
}

int nt_channel_connect(nt_channel_t *ch) {
    if (!ch) return NT_ERR_INVALID;
    if (channel_call_enter(ch) != NT_OK) return NT_ERR_ABORTED;
    return channel_call_leave(ch, connect_inner(ch));
}

static int connect_inner(nt_channel_t *ch) {
    NT_CHECK_INIT();   /* the cache mutex is created by nt_init() */

    set_state(ch, NT_CHANNEL_CONNECTING);

    /* Gather local candidates once and cache across channels.
     * Candidates (local IPs, STUN mappings) are process-stable unless
     * the network interface changes — an accepted limitation.
     *
     * The lock is deliberately held across the gather: a second channel
     * connecting at the same moment should wait and reuse the result rather
     * than pay for a second round of STUN probes.
     *
     * 🔴 命中缓存是**常态**（ST-23）：产品的信令由 nt_signaling_open() 建立，
     * 它注册时用的候选集已经灌进来了。走采集分支说明调用方没走过那条路，
     * 或者注册失败 —— 两种情况下这条日志都值得看一眼。 */
    pal_mutex_lock(&g_cached_mutex);
    if (!g_cached_valid) {
        uint32_t gather_t0 = pal_get_tick_ms();
        int ret = nt_gather_candidates(&g_cached_candidates);
        if (ret != NT_OK) {
            pal_mutex_unlock(&g_cached_mutex);
            set_error(ch, "gather candidates failed");
            return ret;
        }
        g_cached_valid = true;
        NT_LOG_ERROR("channel: gathered local candidates in %u ms",
                     (unsigned)(pal_get_tick_ms() - gather_t0));
    } else {
        NT_LOG_ERROR("channel: reusing candidates gathered for register "
                     "(channel-side gather skipped)");
    }
    ch->local_candidates = g_cached_candidates;
    pal_mutex_unlock(&g_cached_mutex);

    if (ch->owns_signaling) {
        /* Create signaling internally (backward-compatible path) */
        const char *role_str = (ch->role == NT_ROLE_SERVER) ? "server" : "client";
        const char *id = (ch->role == NT_ROLE_SERVER) ? ch->config.machine_id : ch->config.client_id;

        ch->signaling = nt_signaling_connect(ch->config.coordinator_url, role_str, id, &ch->local_candidates);
        if (!ch->signaling) {
            set_error(ch, "connect to coordinator failed");
            return NT_ERR_NETWORK;
        }
    } else {
        /* External signaling already connected — just verify it's alive */
        if (!nt_signaling_is_connected(ch->signaling)) {
            set_error(ch, "external signaling is not connected");
            return NT_ERR_NETWORK;
        }
        NT_LOG_ERROR("channel: using external signaling (role=%s)",
                    (ch->role == NT_ROLE_SERVER) ? "server" : "client");
    }

    set_state(ch, NT_CHANNEL_REGISTERED);
    NT_LOG_ERROR("channel: connect OK (role=%s, state=%s)",
                 (ch->role == NT_ROLE_SERVER) ? "server" : "client",
                 nt_channel_state_str(ch->state));
    return NT_OK;
}

int nt_channel_request(nt_channel_t *ch, const char *target_id) {
    if (!ch) return NT_ERR_INVALID;
    if (channel_call_enter(ch) != NT_OK) return NT_ERR_ABORTED;
    return channel_call_leave(ch, request_inner(ch, target_id));
}

static int request_inner(nt_channel_t *ch, const char *target_id) {
    if (ch->role != NT_ROLE_CLIENT) return NT_ERR_INVALID;
    if (!ch->signaling) return NT_ERR_NOT_INIT;

    int ret = nt_signaling_request_session(ch->signaling, target_id);
    if (ret != NT_OK) {
        set_error(ch, "request_session failed");
    }
    return ret;
}

int nt_channel_wait_connection(nt_channel_t *ch, uint32_t timeout_ms) {
    if (!ch) return NT_ERR_INVALID;
    if (channel_call_enter(ch) != NT_OK) return NT_ERR_ABORTED;
    return channel_call_leave(ch, wait_connection_inner(ch, timeout_ms));
}

static int wait_connection_inner(nt_channel_t *ch, uint32_t timeout_ms) {
    if (!ch->signaling) return NT_ERR_NOT_INIT;

    if (ch->role == NT_ROLE_SERVER) {
        return server_wait_connection(ch, timeout_ms);
    } else {
        return client_wait_connection(ch, timeout_ms);
    }
}

int nt_channel_wait_phase2(nt_channel_t *ch, uint32_t timeout_ms) {
    if (!ch) return NT_ERR_INVALID;
    if (channel_call_enter(ch) != NT_OK) return NT_ERR_ABORTED;
    return channel_call_leave(ch, wait_phase2_inner(ch, timeout_ms));
}

static int wait_phase2_inner(nt_channel_t *ch, uint32_t timeout_ms) {
    if (ch->role != NT_ROLE_SERVER) return NT_ERR_INVALID;
    if (!ch->signaling) return NT_ERR_NOT_INIT;

    /* Wait for start_phase2 from coordinator */
    int audio_port = 0, control_port = 0;
    const uint32_t t_wait0 = pal_get_tick_ms();
    int ret = wait_start_phase2_guarded(ch, &audio_port, &control_port, timeout_ms);
    if (ret != NT_OK) {
        if (ret == NT_ERR_ABORTED) return ret;   /* 收尾路径，不是故障 —— 同上 */
        if (ret == NT_ERR_PEER_DISCONNECTED) {
            set_error(ch, "peer_disconnected during phase2 wait");
        } else {
            set_error(ch, "wait_start_phase2 timeout");
        }
        return ret;
    }
    NT_LOG_TIMING("channel: wait_start_phase2 (server) returned in %u ms (audio=%d, control=%d)",
                  pal_get_tick_ms() - t_wait0, audio_port, control_port);

    /* Channel reuse: if audio+control ICE already established, skip creation.
     * ⚠️ 还必须属于**当前会话**（`ac_valid`，由 `wait_connection` 的会话来源与
     * 本函数共同维护）：通道跨会话存活，新会话到来时上一场的 conn 仍连着 ——
     * 只看"连着没有"会误跳过，服务端不发 SDP，新客户端干等 30 s
     * （2026-10-30 稳定性测试复现）。 */
    if (ch->audio_conn && ch->control_conn &&
        nt_connection_is_connected(ch->audio_conn) &&
        nt_connection_is_connected(ch->control_conn) &&
        ch->ac_valid) {
        NT_LOG_ERROR("channel: Phase 2 SKIP — audio+control ICE already connected (reuse)");
        set_state(ch, NT_CHANNEL_STREAMING);
        return NT_OK;
    }

    return establish_audio_control_server(ch);
}

int nt_channel_report_rtsp_done(nt_channel_t *ch, int audio_port, int control_port) {
    if (!ch) return NT_ERR_INVALID;
    if (channel_call_enter(ch) != NT_OK) return NT_ERR_ABORTED;
    return channel_call_leave(ch, report_rtsp_done_inner(ch, audio_port, control_port));
}

static int report_rtsp_done_inner(nt_channel_t *ch, int audio_port, int control_port) {
    if (ch->role != NT_ROLE_CLIENT) return NT_ERR_INVALID;
    if (!ch->signaling) return NT_ERR_NOT_INIT;

    int ret = nt_signaling_report_rtsp_done(ch->signaling, ch->info.session_id,
                                             audio_port, control_port);
    if (ret != NT_OK) { set_error(ch, "report_rtsp_done failed"); return ret; }

    /* Wait for start_phase2, then establish audio + control ICE */
    int audio = 0, control = 0;
    const uint32_t t_wait0 = pal_get_tick_ms();
    ret = nt_signaling_wait_start_phase2(ch->signaling, &audio, &control, 30000);
    if (ret != NT_OK) { set_error(ch, "wait_start_phase2 timeout"); return ret; }
    NT_LOG_TIMING("channel: wait_start_phase2 (client) returned in %u ms (audio=%d, control=%d)",
                  pal_get_tick_ms() - t_wait0, audio, control);

    /* Channel reuse: if audio+control ICE already established, skip creation.
     * This happens when the coordinator sent session_resume — the ICE tunnels
     * from the previous session are still alive.  ⚠️ 同服务端：还必须属于
     * **当前会话**（`ac_valid`），否则新会话（如 resume 被拒、协调器重新分配）
     * 会拿上一场的 conn 去跳过，SDP 交换错位。 */
    if (ch->audio_conn && ch->control_conn &&
        nt_connection_is_connected(ch->audio_conn) &&
        nt_connection_is_connected(ch->control_conn) &&
        ch->ac_valid) {
        NT_LOG_ERROR("channel: Phase 2 SKIP — audio+control ICE already connected (reuse)");
        set_state(ch, NT_CHANNEL_STREAMING);
        return NT_OK;
    }

    return establish_audio_control_client(ch);
}

nt_connection_t *nt_channel_get_video_conn(nt_channel_t *ch) {
    return ch ? ch->video_conn : NULL;
}

/* ── 2026-10-30：getter 只返回**本会话**建的 audio/control ──
 *
 * 通道跨会话存活，上一场的 conn 在宿主侧（pitcher 的 "resume path"、stream 的
 * cross-network 面）还留着指针。新会话到来时如果 getter 仍把旧对象交出去：
 *   · 宿主把它当成新会话的通道用（pitcher 在 RTSP 前提前 set_cross_network_phase2_complete）；
 *   · 新会话的 Phase 2 又重建了这组 conn ⇒ 宿主手里的是悬垂指针（UAF，实测崩溃）。
 * 判据是 `ac_valid`（见 struct 注释）：0 = 上一场的，已失效，返回 NULL。 */
nt_connection_t *nt_channel_get_audio_conn(nt_channel_t *ch) {
    if (!ch || !ch->audio_conn) return NULL;
    if (!ch->ac_valid) return NULL;
    return ch->audio_conn;
}

nt_connection_t *nt_channel_get_control_conn(nt_channel_t *ch) {
    if (!ch || !ch->control_conn) return NULL;
    if (!ch->ac_valid) return NULL;
    return ch->control_conn;
}

int nt_channel_get_info(nt_channel_t *ch, nt_channel_info_t *info) {
    if (!ch || !info) return NT_ERR_INVALID;

    /* size 契约（2026-09-29 P1）：调用方必须声明自己的结构体有多大。
     *   · 太小（忘了置、或拿旧头文件编的）⇒ 拒绝，且**一个字段都不写** ——
     *     让错误变成一个响的 NT_ERR_INVALID，而不是一个静默的半填结构体；
     *   · 更大（新头文件 + 旧库）⇒ 只写本库知道的这一段，**尾部原样不动**，
     *     并把调用方自己的 size 还回去（那是调用方的账，不是库的）。 */
    if (info->size < sizeof(nt_channel_info_t)) {
        NT_LOG_ERROR("channel: get_info rejected — info->size=%u < sizeof(nt_channel_info_t)=%u",
                     (unsigned)info->size, (unsigned)sizeof(nt_channel_info_t));
        return NT_ERR_INVALID;
    }

    pal_mutex_lock(&ch->mutex);
    uint32_t caller_size = info->size;
    *info = ch->info;          /* 写 sizeof(nt_channel_info_t) 字节；上面已保证够大 */
    info->size = caller_size;
    pal_mutex_unlock(&ch->mutex);
    return NT_OK;
}

nt_channel_state_t nt_channel_get_state(nt_channel_t *ch) {
    if (!ch) return NT_CHANNEL_ERROR;
    pal_mutex_lock(&ch->mutex);
    nt_channel_state_t state = ch->state;
    pal_mutex_unlock(&ch->mutex);
    return state;
}

const char *nt_channel_state_str(nt_channel_state_t state) {
    switch (state) {
    case NT_CHANNEL_IDLE:        return "IDLE";
    case NT_CHANNEL_CONNECTING:  return "CONNECTING";
    case NT_CHANNEL_REGISTERED:  return "REGISTERED";
    case NT_CHANNEL_READY:       return "READY";
    case NT_CHANNEL_STREAMING:   return "STREAMING";
    case NT_CHANNEL_ERROR:       return "ERROR";
    default:                     return "UNKNOWN";
    }
}

nt_signaling_t *nt_channel_get_signaling(nt_channel_t *ch) {
    return ch ? ch->signaling : NULL;
}

int nt_channel_send_session_start(nt_channel_t *ch) {
    if (!ch || !ch->signaling) return NT_ERR_INVALID;
    const char *id = (ch->role == NT_ROLE_SERVER) ? ch->config.machine_id : ch->config.client_id;
    return nt_signaling_send_session_start(ch->signaling, id);
}

int nt_channel_send_session_stop(nt_channel_t *ch, const char *reason) {
    if (!ch || !ch->signaling || !reason) return NT_ERR_INVALID;
    const char *id = (ch->role == NT_ROLE_SERVER) ? ch->config.machine_id : ch->config.client_id;
    return nt_signaling_send_session_stop(ch->signaling, id, reason);
}

int nt_channel_send_pairing_release(nt_channel_t *ch) {
    if (!ch || !ch->signaling) return NT_ERR_INVALID;
    return nt_signaling_send_pairing_release(ch->signaling, ch->info.session_id);
}

/* ── 数据面存活判据（见 channel.h 里 nt_channel_poll 的契约说明）──
 *
 * 语义**通用**：判断「本端与对端的数据通道是否还活着」，不特指哪一端 ——
 * 将来 catcher 要做「断线不踢人」，同一套判据可直接复用。
 *
 * 判据来源是 libjuice 的 consent freshness（RFC 7675，30s 到期 ⇒ 连接被标记
 * failed）。**读的是我们自己的封装 `nt_connection_is_connected()`**
 * （`ice_agent.c` = `connected && !failed`），不去动三方库本身。
 */
static int transport_plane_dead(nt_channel_t *ch) {
    nt_channel_state_t st;
    nt_connection_t *v, *a, *c;

    pal_mutex_lock(&ch->mutex);
    st = ch->state;
    v = ch->video_conn;
    a = ch->audio_conn;
    c = ch->control_conn;
    pal_mutex_unlock(&ch->mutex);

    /* 只在 STREAMING 判：READY（串流之间）的存活由 keepalive 线程负责，
     * 重复判等于把同一件事交给两个机制。 */
    if (st != NT_CHANNEL_STREAMING) return 0;

    /* 通道还没建全（Phase 2 完成前的短暂窗口，此时 state 已是 STREAMING）
     * ⇒ 不能判死：没有 conn 不等于 conn 死了。 */
    if (!v || !a || !c) return 0;

    /* 🔴 在 ch->mutex **之外**读连接状态：`nt_connection_is_connected` 内部取
     * conn 自己的锁，而 keepalive 线程是**持 ch->mutex** 调 nt_send 的
     * ⇒ 保持既有的「ch->mutex → conn 锁」次序，不制造反向嵌套。 */
    return !nt_connection_is_connected(v)
        && !nt_connection_is_connected(a)
        && !nt_connection_is_connected(c);
}

int nt_channel_poll(nt_channel_t *ch) {
    if (!ch || !ch->signaling) return NT_POLL_ERROR;

    /* 🔴 数据面**先**判，次序是契约的一部分：
     *   数据面死 + 信令面也断 ⇒ 该拆流（而不是被当成「只是信令断了」去重连）；
     *   信令面断但数据面还活 ⇒ 落到下面返回 NT_POLL_CLOSED，调用方只应重连。 */
    if (transport_plane_dead(ch)) return NT_POLL_TRANSPORT_DEAD;

    int ev = nt_signaling_poll_events(ch->signaling);
    switch (ev) {
    case NT_SIG_EVENT_PEER_DISCONNECTED:
        return NT_POLL_REMOTE_DISCONNECT;
    case NT_SIG_EVENT_SESSION_STOP_NOTIFY:
        return NT_POLL_REMOTE_STOP;
    case NT_SIG_EVENT_CLOSED:
        return NT_POLL_CLOSED;
    case NT_SIG_EVENT_ERROR:
        return NT_POLL_ERROR;
    case NT_SIG_EVENT_HEARTBEAT_ACK:
    case NT_SIG_EVENT_NOTHING:
    default:
        return NT_POLL_NOTHING;
    }
}

/* 关闸 + 叫醒在飞的长调用，**但不释放对象** —— 即下面 destroy 的第 1~2 步。
 *
 * 为什么它要单独存在（2026-10-19）：宿主收尾时**只想要"叫醒"、还不到"释放"**。
 * pitcher 的 `shutdown()` 必须先 join worker、再 destroy（T-03 的顺序，反过来是
 * A5 那个 UAF），于是 worker 正停在 `nt_channel_wait_connection(ch, 30000)` 时
 * 谁也叫不醒它 ⇒ 空闲状态下关掉 pitcher 要等满整个 30 s 窗口
 * （2026-10-19 本机实测 27.1 s；catcher 侧 `catcher_ui_stop` join `start_thread`
 * 是同一条，最长 60 s）。
 *
 * 🔴 **不碰 ICE 连接**（destroy 的第 4 步），这不是漏了：本函数会在 worker **还活着**
 *    的时候被调用，而串流期间 video/audio/control 三条连接**正被 stream 层按裸指针
 *    使用**（`nat_server.cpp` 的 T-07 那段注释），从另一个线程 `nt_disconnect()` 它们
 *    就是 UAF。信令侧没有这个问题 —— `nt_signaling_cancel_waits()` 本来就是为
 *    "在飞调用还活着时打断它"设计的（T-03 Z）。⇒ 停在 ICE 等待（`nt_wait_connected`）
 *    上的调用不在本函数的覆盖里，它们由随后 destroy 的第 4 步处理。
 *
 * ⚠️ **残留一个亚微秒窗口**（2026-10-19 明确记下，不假装没有）：在飞的那个调用若
 *    恰好卡在「刚过 `channel_call_enter`、还没进信令等待」这一瞬间，第 2 步的 cancel
 *    会空转，随后那次等待照旧阻塞整个超时。窗口由 `wait_candidates_guarded()` /
 *    `wait_start_phase2_guarded()` 收到"判定与调用之间只有一次函数调用"的量级
 *    （~100 ns ÷ 30 s ≈ 1e-8 次收尾），**不是 0**。
 *    ⇒ 想彻底关掉它只能让等待方自己分片轮询，而那条路的代价见那两个壳的注释
 *      （空闲主机每秒 20 行 stderr）。这里**有意**选"留一个 1e-8 的窗口"。
 *
 * ⚠️ 调过之后这条通道**就废了**（`channel_call_enter` 一律拒），必须再调
 *    `nt_channel_destroy()` 才会释放 —— 本函数不是 destroy 的替代品。 */
void nt_channel_abort(nt_channel_t *ch) {
    int in_flight;

    if (!ch) return;

    /* 1. 关闸 */
    pal_mutex_lock(&ch->wait_mutex);
    ch->aborted = 1;
    in_flight = ch->waiter_count;
    pal_mutex_unlock(&ch->wait_mutex);

    /* 2. 让停在**信令 socket** 上的在飞调用立刻返回。
     *
     *    · `owns_signaling=1` ⇒ 不用调：destroy 第 6 步的 nt_signaling_disconnect
     *      自己就会打断在飞等待（T-02），而且那条 sig 本来就要被销毁；
     *    · 借来的 signaling（三平台常态）⇒ 只能取消，不能销毁。
     *
     *    只在**确有在飞调用**时才调：无条件调会把共享的那条信令连接一并重置
     *    （catcher 上会顺带打断主线程的列表查询与心跳），而这是白付的代价
     *    —— 通道被销毁 ≠ 信令连接该断。 */
    if (in_flight > 0 && ch->signaling && !ch->owns_signaling) {
        nt_signaling_cancel_waits(ch->signaling);
    }
}

/* T-03：停止顺序（对应《方案》§5.1 重写后的版本 —— 原文"加个标志判断是两行的事"
 * 不成立，见 §10.15 / §11.9）。
 *
 *   1. aborted = 1                —— 关闸：新调用不再进入（与 channel_call_enter
 *                                    的「判定+自增」同一把锁），并让在飞调用归一
 *   2. 取消**借来的** signaling 上的在飞等待（Z）
 *                                  —— 借来的那条不能销毁；只打断，窗口内禁重连
 *      （1~2 就是 `nt_channel_abort()`，宿主也可以**单独**调它来提前叫醒调用）
 *   3. keepalive_stop()           —— 它会持 ch->mutex 调 nt_send/nt_recv
 *   4. nt_disconnect × 3          —— 置位 + 广播 ⇒ 100 ms 循环（3a）立刻返回
 *   5. 等 waiter_count == 0        —— **不能省**：被叫醒的调用还要再取一次 ch->mutex
 *                                    才能返回；那时若已 free，就还是 A5 那个 UAF
 *   6. 才是 destroy mutex / free
 *
 * ⚠️ 第 5 步的等待有上界**前提**：在飞调用必须真的能被叫醒。信令侧由第 2 步保证，
 *    ICE 侧由第 4 步保证。唯一的例外见 signaling_client.h「已知边界（R-18）」——
 *    调用正卡在 `ws_connect()` 的 TCP 连接/握手里时谁也打不断，那时本函数会一直等。
 *
 * 🔴 第 2 步"叫醒信令等待"有一个够不着的窗口（刚进 channel_call_enter、还没进信令
 *    等待）—— 由 `wait_candidates_guarded()` / `wait_start_phase2_guarded()` 收到
 *    亚微秒，**没有关死**（见 `nt_channel_abort()` 里那段代价说明）。 */
void nt_channel_destroy(nt_channel_t *ch) {
    if (!ch) return;

    NT_LOG_ERROR("channel: destroying (state=%s, owns_signaling=%d)",
                nt_channel_state_str(ch->state), ch->owns_signaling);

    /* 1~2. 关闸 + 取消借来的 signaling 上的在飞等待 */
    nt_channel_abort(ch);

    /* 3. Stop keepalive before tearing down connections */
    keepalive_stop(ch);

    /* 4. */
    if (ch->video_conn) {
        nt_disconnect(ch->video_conn);
    }
    if (ch->audio_conn) {
        nt_disconnect(ch->audio_conn);
    }
    if (ch->control_conn) {
        nt_disconnect(ch->control_conn);
    }

    /* 5. 等在飞的调用走光（SB-06：有总预算，见 nat_traverse_internal.h） */
    pal_mutex_lock(&ch->wait_mutex);
    if (ch->waiter_count > 0) {
        NT_LOG_ERROR("channel: destroy waiting for %d in-flight call(s)", ch->waiter_count);
        uint32_t budget_start = pal_get_tick_ms();
        int leaked = 0;
        while (ch->waiter_count > 0) {
            if (pal_get_tick_ms() - budget_start >= NT_TEARDOWN_BUDGET_MS) { leaked = 1; break; }
            pal_cond_timedwait(&ch->wait_cond, &ch->wait_mutex, 50);
        }
        if (leaked) {
            /* 超预算 ⇒ **不释放**通道（释放 = 对还在里面的调用 UAF）。 */
            NT_LOG_ERROR("channel: 放弃等待 %d 个在飞调用（已超 %u ms）—— 本次**不释放**该通道"
                         "（按设计泄漏，避免 UAF；见 SB-06）",
                         ch->waiter_count, NT_TEARDOWN_BUDGET_MS);
            pal_mutex_unlock(&ch->wait_mutex);
            return;
        }
    }
    pal_mutex_unlock(&ch->wait_mutex);

    /* 6. */
    if (ch->signaling && ch->owns_signaling) {
        nt_signaling_disconnect(ch->signaling);
    }
    /* else: external signaling — 不是我们的，不销毁（上面第 2 步只取消在飞等待） */

    /* 7. BUG-001：放掉 config 字符串的拷贝。放在**最后**：上面第 1~6 步都可能
     *    阻塞或在飞，而 nt_channel_send_* 那几个短调用要读 config.machine_id/client_id
     *    （按 channel.h 的契约，短调用不与 destroy 并发，所以这里放最后是安全的）。 */
    free_config_strings(ch);

    pal_mutex_destroy(&ch->mutex);
    pal_cond_destroy(&ch->wait_cond);
    pal_mutex_destroy(&ch->wait_mutex);
    free(ch);
}
