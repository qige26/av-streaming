/*
 * ice_agent.c - ICE connection establishment via libjuice
 *
 * Provides ICE-lite connection: STUN/TURN/IPv6 candidate gathering,
 * connectivity checks, and reliable data channel.
 */
#include "nat_traverse_internal.h"
#include "pal/pal.h"
#include <juice/juice.h>

#ifdef _WIN32
#include <windows.h>
#include <ws2tcpip.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>    /* inet_ntop() */
#endif

/* ── Helper: resolve hostname to IP string ── */

static int resolve_host_to_ip(const char *host, char *ip_out, size_t ip_len) {
    struct addrinfo hints = {0}, *result = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    int ret = getaddrinfo(host, NULL, &hints, &result);
    if (ret != 0 || !result) return -1;

    if (result->ai_family == AF_INET) {
        struct sockaddr_in *sa = (struct sockaddr_in *)result->ai_addr;
        inet_ntop(AF_INET, &sa->sin_addr, ip_out, (socklen_t)ip_len);
    } else if (result->ai_family == AF_INET6) {
        struct sockaddr_in6 *sa = (struct sockaddr_in6 *)result->ai_addr;
        inet_ntop(AF_INET6, &sa->sin6_addr, ip_out, (socklen_t)ip_len);
    } else {
        freeaddrinfo(result);
        return -1;
    }

    freeaddrinfo(result);
    return 0;
}

/* ── Receive ring buffer ── */
#define RECV_QUEUE_SIZE    2048  /* Max queued packets — 512 was too small for 60fps video (~360 shards/s),
                                     overflowing caused silent packet loss. 2048 = ~5.7s buffer at 60fps. */
/* Local slot width (CP3) — decides only the local buffer, not one byte on the wire.
 *
 * 🔴 它必须 ≥ **报文上限**，而报文上限不是 KCP 的 MTU —— 那正是 T-13 初版把这里
 * 从 2048 改成 1280 的依据，已被 2026-09-25 复核推翻（方案 §10.7 / R-02）。
 * 这三条连接上跑的主体是原生 Moonlight 协议，不是 KCP（KCP 只在 video_conn
 * 的 RTSP 握手段）。逐条算过后的实际上界：
 *
 *   video_conn    跨网路径把 packetSize 压到 1024（catcher session.cpp:2524）
 *                 ⇒ 远小于 2048；握手期 RTSP-over-KCP 段由 DEFAULT_KCP_MTU=1200 界定
 *   audio_conn    RTP_PACKET(12) + AES 缓冲 round_to_pkcs7_padded(1400)=1408
 *                 ⇒ 数据包 ≤ 1420（pitcher stream.cpp:2029-2032）
 *                 FEC 包 = sizeof(audio_fec_packet_t)(24) + 1408 ⇒ **≤ 1432**
 *                 （pitcher stream.cpp:2051-2055）—— 这是三条里的最大值
 *   control_conn  ENet 数据报 ≤ ENET_HOST_DEFAULT_MTU = **900**（不是 1400）
 *
 * ⇒ 上界 = 1432 B，2048 留 616 B 余量。
 * 🔴 不要为了省内存再改小它：省下的是每连接几 MB，换来的是把音频报文的
 * 静默截断风险从 0 变成非 0（1280 那版就是这么来的）。要动先读方案 §10.7。 */
#define RECV_BUF_SIZE      2048

/* 报文上限（上面三条里的最大值：音频 FEC 包）= 1432。
 * ⚠️ 24 与 1408 只能**手抄** —— 本库是纯 C，include 不了 Sunshine 的 stream.cpp
 * 也 include 不了 moonlight-common-c 的头。出处：
 *   pitcher/sunshine/src/stream.cpp:2051  fec_wire[sizeof(audio_fec_packet_t) + MAX_AUDIO_PACKET_SIZE]
 *   pitcher/sunshine/src/stream.cpp:322   MAX_AUDIO_PACKET_SIZE = 1400
 *   catcher/.../RtpAudioQueue.h:18        AUDIO_FEC_HEADER = 12 ⇒ sizeof(audio_fec_packet_t) = 12+12 = 24
 *   round_to_pkcs7_padded(1400) = 1408    （AES 缓冲）
 * ⇒ 改上游任何一个常量的人，要回来同步这个数（编译期断言会提醒你）。 */
#define RECV_MAX_WIRE_BYTES  1432

/* 钉住"槽位 ≥ 报文上限"这条契约（R-02 的建议）。
 * 为什么要在**编译期**钉：T-13 那次改小槽位的依据是错的（"KCP 界定 1200"），
 * 而当时没有任何东西会因为它错而变红 —— 注释写错了没人发现。断言把它变成机器可查的。
 * 📌 断言消息用 ASCII：MSVC 默认代码页下非 ASCII 字符串字面量可能告警/报错
 * （中文说明放在上面的注释里）。 */
_Static_assert(RECV_BUF_SIZE >= RECV_MAX_WIRE_BYTES,
               "RECV_BUF_SIZE must be >= the max wire packet size (1432 = audio FEC packet); "
               "shrinking it silently truncates audio. See R-02 / plan section 10.7.");

typedef struct {
    char   data[RECV_BUF_SIZE];
    int    len;
} recv_slot_t;

/* ── Connection handle ── */
struct nt_connection {
    juice_agent_t  *agent;
    nt_conn_mode_t  mode;
    nt_stats_t      stats;
    int             connected;
    int             completed;  /* COMPLETED = mode is known, ready for data */
    int             failed;
    int             gathering_done;
    char            turn_host[128];  /* TURN server host (no port) for relay detection */

    /* Receive ring buffer (callback writes here) */
    recv_slot_t     recv_queue[RECV_QUEUE_SIZE];
    volatile int    recv_head;      /* Next slot to read from */
    volatile int    recv_tail;      /* Next slot to write to */

    /* 「暂时没有消费者」—— 由 `nt_channel_internal_on_stream_stopped` 置位、
     * 由 `nt_recv` 复位（谁开始收就自动恢复）。见 `nt_connection_set_recv_discard`。
     * 置位期间到达的报文**直接丢掉**，不进队列。 */
    volatile int    recv_discard;
    pal_mutex_t     recv_mutex;
    pal_cond_t      recv_cond;

    /* Connection state sync */
    pal_mutex_t     state_mutex;
    pal_cond_t      state_cond;

    /* ── T-03（3a）：销毁时叫醒并**等走**在飞的等待者 ──
     *
     * `nt_wait_connected` / `nt_wait_gathering_done` 都是 100 ms 步进的循环，
     * 而 `nt_disconnect()` 原来直接 destroy 两把锁 + free —— 正停在循环里、
     * 或刚被唤醒要去取 state_mutex 的线程，会去 lock 一把已销毁的锁。
     * 这是**真 UAF**（《nat_traverse 稳定性提升实施方案》§10.15 第 3 条），
     * 不是理论风险：`nt_channel_destroy` 会在另一个线程还在等的时候断开连接。
     *
     * 形状与 signaling 侧 T-02 一致：
     *   aborted      由 nt_disconnect 置位；等待者见它立刻返回 NT_ERR_ABORTED
     *   waiter_count 正在跑等待函数体的线程数；销毁方等它归零才拆对象
     *
     * 登记的是**整个函数体**，不是只包住 pal_cond_timedwait：醒来之后还要读
     * conn->failed / conn->completed 才能决定返回码，只包住等待仍留着窗口。 */
    volatile int    aborted;
    pal_mutex_t     wait_mutex;      /* 保护 waiter_count */
    pal_cond_t      wait_cond;       /* 「在飞等待数」变化时广播 */
    int             waiter_count;
};

/* ── libjuice log forwarding ── */

void juice_log_handler(juice_log_level_t level, const char *message) {
    /* Forward libjuice WARN/ERROR/FATAL logs to stderr unconditionally.
     * INFO/DEBUG/VERBOSE are gated behind nt_is_debug_mode() — libjuice at
     * INFO level emits every candidate, connectivity check, and state transition,
     * which floods stderr in production. */
    if (level <= JUICE_LOG_LEVEL_INFO && !nt_is_debug_mode()) {
        return;
    }
    const char *prefix = "?";
    switch (level) {
    case JUICE_LOG_LEVEL_VERBOSE: prefix = "VERBOSE"; break;
    case JUICE_LOG_LEVEL_DEBUG:   prefix = "DEBUG"; break;
    case JUICE_LOG_LEVEL_INFO:    prefix = "INFO"; break;
    case JUICE_LOG_LEVEL_WARN:    prefix = "WARN"; break;
    case JUICE_LOG_LEVEL_ERROR:   prefix = "ERROR"; break;
    case JUICE_LOG_LEVEL_FATAL:   prefix = "FATAL"; break;
    default: break;
    }
    if (level == JUICE_LOG_LEVEL_ERROR || level == JUICE_LOG_LEVEL_FATAL) {
        NT_LOG_ERROR("[juice:%s] %s", prefix, message);
    } else {
        NT_LOG_INFO("[juice:%s] %s", prefix, message);
    }
}

/* ── libjuice callbacks ── */

static void on_state_changed(juice_agent_t *agent, juice_state_t state, void *user_ptr) {
    nt_connection_t *conn = (nt_connection_t *)user_ptr;
    (void)agent;

    NT_DEBUG_LOG("ICE State: %s", juice_state_to_string(state));

    switch (state) {
    case JUICE_STATE_CONNECTED:
        pal_mutex_lock(&conn->state_mutex);
        conn->connected = 1;
        pal_cond_signal(&conn->state_cond);
        pal_mutex_unlock(&conn->state_mutex);
        break;

    case JUICE_STATE_COMPLETED: {
        /* Determine connection mode BEFORE signaling completion,
         * so the waiting thread sees a valid mode when it wakes up. */
        nt_conn_mode_t detected_mode = NT_MODE_IPV4_P2P; /* default */
        char local_addr[256] = {0};
        char remote_addr[256] = {0};
        char local_cand[256] = {0};
        char remote_cand[256] = {0};

        /* Get selected CANDIDATES (SDP strings, include typ host/srflx/relay/prflx) */
        int got_cand = juice_get_selected_candidates(agent, local_cand, sizeof(local_cand),
                                                      remote_cand, sizeof(remote_cand));
        if (got_cand == 0) {
            NT_DEBUG_LOG("ICE Selected candidates: local=[%s] remote=[%s]",
                    local_cand, remote_cand);
        }

        if (juice_get_selected_addresses(agent, local_addr, sizeof(local_addr),
                                          remote_addr, sizeof(remote_addr)) == 0) {
            NT_DEBUG_LOG("ICE Selected addresses: local=%s remote=%s",
                    local_addr, remote_addr);

            /* Determine mode by checking selected candidate types.
             *
             * Priority order (most specific first):
             * 1. RELAY (TURN) - data goes through TURN server
             * 2. IPv6 direct - both addresses are pure IPv6
             * 3. IPv4 NAT punching (srflx/prflx) - one or both sides behind NAT
             * 4. IPv4 LAN direct (host) - same network segment
             *
             * This order matters because:
             * - TURN relay could use IPv6 addresses internally
             * - IPv6 could be behind NAT66 (rare but possible)
             * - srflx/prflx means NAT traversal was needed
             * - host means direct LAN connection */

            /* 1. Check for RELAY (TURN) - highest priority */
            if (got_cand == 0 &&
                (strstr(local_cand, "typ relay") || strstr(remote_cand, "typ relay"))) {
                /* If EITHER side uses a relay candidate, the data path goes
                 * through the TURN server → report TURN.
                 * This catches all cases:
                 *   (relay, srflx/prflx/host) — I relay, peer direct
                 *   (srflx/prflx/host, relay) — I direct, peer relays
                 *   (relay, relay)            — both relay */
                detected_mode = NT_MODE_TURN;
                NT_DEBUG_LOG("ICE Mode: TURN (relay in selected pair)");
            }
            /* 2. Check for pure IPv6 (no dots, only colons) */
            else if (strstr(local_addr, ":") && !strstr(local_addr, ".") &&
                     strstr(remote_addr, ":") && !strstr(remote_addr, ".")) {
                detected_mode = NT_MODE_IPV6_DIRECT;
                NT_DEBUG_LOG("ICE Mode: IPv6 direct");
            }
            /* 3. Check for IPv4 NAT punching (srflx or prflx candidates) */
            else if (got_cand == 0 &&
                     (strstr(local_cand, "typ srflx") || strstr(local_cand, "typ prflx") ||
                      strstr(remote_cand, "typ srflx") || strstr(remote_cand, "typ prflx"))) {
                /* srflx = server reflexive (STUN discovered mapping)
                 * prflx = peer reflexive (discovered during connectivity checks)
                 * Both indicate NAT traversal was needed */
                detected_mode = NT_MODE_IPV4_P2P;
                NT_DEBUG_LOG("ICE Mode: IPv4 P2P (NAT punching)");
            }
            /* 4. Default: IPv4 LAN direct (host candidates only) */
            else {
                detected_mode = NT_MODE_IPV4_DIRECT;
                NT_DEBUG_LOG("ICE Mode: IPv4 LAN direct (host candidates)");
            }
        } else {
            NT_LOG_ERROR("[ICE] juice_get_selected_addresses failed, using default mode");
        }

        pal_mutex_lock(&conn->state_mutex);
        conn->mode = detected_mode;
        conn->connected = 1;
        conn->completed = 1;
        pal_cond_signal(&conn->state_cond);
        pal_mutex_unlock(&conn->state_mutex);
        break;
    }

    case JUICE_STATE_FAILED:
        pal_mutex_lock(&conn->state_mutex);
        conn->failed = 1;
        conn->connected = 0;    /* nt_send will now return NT_ERR_CLOSED */
        conn->completed = 0;    /* connection no longer usable */
        pal_cond_signal(&conn->state_cond);
        pal_mutex_unlock(&conn->state_mutex);
        break;

    default:
        break;
    }
}

static void on_candidate(juice_agent_t *agent, const char *sdp, void *user_ptr) {
    (void)agent;
    (void)user_ptr;
    /* SO-00：每个本地候选**到达的时刻**。gather 慢在哪一段（host 立刻、srflx/relay
     * 要等 STUN/TURN 往返）只有按行看时间戳才能分清；每连接只有 1–4 行。 */
    NT_LOG_TIMING("Local candidate: %s", sdp);
}

static void on_gathering_done(juice_agent_t *agent, void *user_ptr) {
    nt_connection_t *conn = (nt_connection_t *)user_ptr;
    (void)agent;

    /* SO-00：gathering 完成的那一刻（与 `nt_wait_gathering_done` 的读数对得上）。 */
    NT_LOG_TIMING("Gathering done");
    pal_mutex_lock(&conn->state_mutex);
    conn->gathering_done = 1;
    pal_cond_signal(&conn->state_cond);
    pal_mutex_unlock(&conn->state_mutex);
}

static void on_recv(juice_agent_t *agent, const char *data, size_t size, void *user_ptr) {
    nt_connection_t *conn = (nt_connection_t *)user_ptr;
    (void)agent;

    /* Only log summary for burst detection; per-packet logging would
     * kill performance at 360+ packets/s (60fps video). */
    static int recv_counter = 0;
    recv_counter++;
    if (recv_counter % 1000 == 0) {
        uint32_t peek = 0;
        if (size >= 4) memcpy(&peek, data, 4);
        NT_LOG_INFO("on_recv: recv_counter=%d (last: %zu bytes, peek=0x%08x, connected=%d, completed=%d)",
               recv_counter, size, peek, conn->connected, conn->completed);
    }

    pal_mutex_lock(&conn->recv_mutex);

    /* 没有消费者（会话已停、下一段还没开始）⇒ **直接丢**，不进队列。
     *
     * 🔴 为什么必须有这一条：ICE 隧道是**刻意保活**的（`stream stopped,
     *    ICE tunnels kept alive`，给 session_resume 用），所以一段会话结束后对端
     *    仍会持续发过来。原先这些报文全部堆进环形缓冲 —— 队列满 2048 条之后
     *    就开始丢最旧的（每 1000 次打一行 "queue FULL"），而且**最后留在队列里的
     *    那 2048 条是上一段会话的残留**：下一段会话复用同一条隧道时，
     *    `nt_recv` 会把它们当成本段的报文交出去。
     *    （判据：改之前 `grep 'recv_head\s*=' nat_traverse/src/*.c` 只有初始化、
     *      入队、出队三处，**没有任何一处清空过队列**。） */
    if (conn->recv_discard) {
        pal_mutex_unlock(&conn->recv_mutex);
        return;
    }

    /* Store in ring buffer */
    int next_tail = (conn->recv_tail + 1) % RECV_QUEUE_SIZE;
    if (next_tail == conn->recv_head) {
        /* Queue full, drop oldest packet.
         * Always visible (fprintf, not NT_LOG) — silent packet loss here causes
         * unrecoverable video frames, so we must know when it happens. */
        static int overflow_count = 0;
        overflow_count++;
        if (overflow_count <= 10 || overflow_count % 1000 == 0) {
            NT_LOG_ERROR("ICE recv queue FULL (size=%d) — dropping oldest packet (overflow #%d)",
                    RECV_QUEUE_SIZE, overflow_count);
        }
        conn->recv_head = (conn->recv_head + 1) % RECV_QUEUE_SIZE;
    }

    recv_slot_t *slot = &conn->recv_queue[conn->recv_tail];
    size_t copy_size = (size > RECV_BUF_SIZE - 1) ? RECV_BUF_SIZE - 1 : size;
    if (copy_size != size) {
        /* T-13 收尾：这条分支与上面的队列溢出不同 —— 溢出丢的是一条**旧的**完整报文，
         * 这里砍的是**刚到的那条**，而且 nt_recv 会把砍短后的长度当作正常长度返回
         * （NT_OK，无任何标志）⇒ **接收方分辨不出来**。它原来一个字都不打。
         *
         * 可达性：libjuice 交上来的 size 上限是它自己的 4096 B socket 缓冲
         * （third_party/libjuice/src/conn_thread.c BUFFER_SIZE），任何对端只要发一条
         * 宽于槽位的报文就会落到这里。正常负载到不了 —— 上面 RECV_BUF_SIZE 的注释
         * 逐条算过三条连接的上界（最大 1432 B），keepalive 只有 1 字节；触发它就意味着
         * "有调用方在发比约定更大的东西"，那正是必须被看见的事。
         * 🔴 2026-09-24 曾把槽位改成 1280、依据是错的"由 KCP 界定"，现已回退 2048
         * （方案 §10.7 / R-02）：按真上界算，1280 会把音频 FEC 包整条截掉。 */
        static int trunc_count = 0;
        trunc_count++;
        if (trunc_count <= 10 || trunc_count % 1000 == 0) {
            NT_LOG_ERROR("ICE recv slot too small: datagram %zu B truncated to %d B "
                    "(RECV_BUF_SIZE=%d) — receiver gets a short packet, not an error (trunc #%d)",
                    size, RECV_BUF_SIZE - 1, RECV_BUF_SIZE, trunc_count);
        }
    }
    memcpy(slot->data, data, copy_size);
    slot->len = (int)copy_size;
    conn->recv_tail = next_tail;

    pal_cond_signal(&conn->recv_cond);
    pal_mutex_unlock(&conn->recv_mutex);

    /* Update stats */
    conn->stats.rx_bytes += size;
}

/* ── Helper: create and configure agent ── */

static nt_connection_t *create_connection(void) {
    nt_connection_t *conn = (nt_connection_t *)calloc(1, sizeof(nt_connection_t));
    if (!conn) return NULL;

    pal_mutex_init(&conn->recv_mutex);
    pal_cond_init(&conn->recv_cond);
    pal_mutex_init(&conn->state_mutex);
    pal_cond_init(&conn->state_cond);
    pal_mutex_init(&conn->wait_mutex);
    pal_cond_init(&conn->wait_cond);

    const nt_config_t *cfg = nt_get_config();

    juice_config_t jcfg = {0};
    jcfg.concurrency_mode = JUICE_CONCURRENCY_MODE_THREAD;
    jcfg.cb_state_changed = on_state_changed;
    jcfg.cb_candidate = on_candidate;
    jcfg.cb_gathering_done = on_gathering_done;
    jcfg.cb_recv = on_recv;
    jcfg.user_ptr = conn;

    /* Set STUN server if configured.
     * SO-01：经 `nt_config_get_stun_server()` 拷贝 —— 协调器下发的地址会替换
     * `g_config.stun_server`，直接读那个指针有撕裂风险（见 nat_core.c）。 */
    char stun_server[256];
    nt_config_get_stun_server(stun_server, sizeof(stun_server));
    if (stun_server[0]) {
        /* Parse "host:port" — use per-call buffer, not static.
         * libjuice copies the string during juice_create(), so a stack
         * buffer is safe. static would race under concurrent connections. */
        char stun_host[256];
        snprintf(stun_host, sizeof(stun_host), "%s", stun_server);
        char *colon = strrchr(stun_host, ':');
        if (colon) {
            *colon = '\0';
            jcfg.stun_server_host = stun_host;
            jcfg.stun_server_port = (uint16_t)atoi(colon + 1);
        }
    }

    conn->agent = juice_create(&jcfg);
    if (!conn->agent) {
        NT_LOG("juice_create failed");
        pal_mutex_destroy(&conn->recv_mutex);
        pal_cond_destroy(&conn->recv_cond);
        pal_mutex_destroy(&conn->state_mutex);
        pal_cond_destroy(&conn->state_cond);
        pal_mutex_destroy(&conn->wait_mutex);
        pal_cond_destroy(&conn->wait_cond);
        free(conn);
        return NULL;
    }

    /* Add TURN server if configured */
    if (cfg->turn_server && cfg->turn_server[0] &&
        cfg->turn_username && cfg->turn_password) {
        /* Parse "host:port" — copy to conn->turn_host (per-connection storage).
         * Use it directly for the libjuice turn config to avoid static races. */
        snprintf(conn->turn_host, sizeof(conn->turn_host), "%s", cfg->turn_server);
        char *colon = strrchr(conn->turn_host, ':');
        if (colon) {
            *colon = '\0';
            juice_turn_server_t turn = {
                .host = conn->turn_host,
                .port = (uint16_t)atoi(colon + 1),
                .username = cfg->turn_username,
                .password = cfg->turn_password,
            };
            juice_add_turn_server(conn->agent, &turn);
            NT_LOG_INFO("Added TURN server: %s:%d", turn.host, turn.port);
        }
    }

    return conn;
}

/* ── Public API ── */

nt_connection_t *nt_create_connection(void) {
    if (!g_nt_initialized) return NULL;
    return create_connection();
}

nt_connection_t *nt_connect_no_gather(void) {
    if (!g_nt_initialized) return NULL;

    nt_connection_t *conn = create_connection();
    if (!conn) return NULL;

    NT_LOG_INFO("Creating connection (deferred gather)...");
    return conn;
}

int nt_configure_turn(nt_connection_t *conn,
                      const char *turn_server,
                      const char *turn_username,
                      const char *turn_password) {
    if (!conn || !conn->agent || !turn_server || !turn_username || !turn_password)
        return NT_ERR_INVALID;
    if (!turn_server[0]) return NT_ERR_INVALID;

    /* Parse "host:port" into conn->turn_host (per-connection storage, not static) */
    snprintf(conn->turn_host, sizeof(conn->turn_host), "%s", turn_server);
    char *colon = strrchr(conn->turn_host, ':');
    if (!colon) {
        NT_LOG("nt_configure_turn: invalid server format '%s' (need host:port)", turn_server);
        return NT_ERR_INVALID;
    }
    *colon = '\0';

    juice_turn_server_t turn = {
        .host = conn->turn_host,
        .port = (uint16_t)atoi(colon + 1),
        .username = turn_username,
        .password = turn_password,
    };
    int ret = juice_add_turn_server(conn->agent, &turn);
    if (ret != JUICE_ERR_SUCCESS) {
        NT_LOG("juice_add_turn_server failed: %d", ret);
        return NT_ERR_ICE;
    }
    NT_LOG_INFO("Configured TURN: %s (user=%s)", turn_server, turn_username);
    return NT_OK;
}

int nt_gather_connection_candidates(nt_connection_t *conn) {
    if (!conn) return NT_ERR_INVALID;

    /* SO-00：gather 的起点（与 `on_candidate` / `Gathering done` 的时间戳相减）。 */
    NT_LOG_TIMING("nt_gather_connection_candidates: start");
    int ret = juice_gather_candidates(conn->agent);
    if (ret != JUICE_ERR_SUCCESS) {
        NT_LOG("juice_gather_candidates failed: %d", ret);
        return NT_ERR_ICE;
    }
    return NT_OK;
}

int nt_set_remote_description(nt_connection_t *conn, const char *sdp) {
    if (!conn || !sdp) return NT_ERR_INVALID;

    int ret = juice_set_remote_description(conn->agent, sdp);
    if (ret != JUICE_ERR_SUCCESS) {
        NT_LOG("juice_set_remote_description failed: %d", ret);
        return NT_ERR_ICE;
    }
    return NT_OK;
}

/* ── SO-02（2026-10-30）：把"应用对端 SDP"拆成两步，中间留给本地 gather ──
 *
 * 为什么必须拆：`juice_set_remote_description` 里会为每个对端候选**立刻**建
 * candidate pair 并 unfreeze（开始连通性检查），而检查报文与 STUN/TURN 的
 * gather 请求共用同一条 50 ms pacing 队列（libjuice `agent_arm_transmission` 的
 * "找时间槽"逻辑）。于是 gather 的 srflx/relay 被挤到后面才发出去。
 *
 * 实测（本机回环，2026-10-30，见 `docs/串流启动优化方案.md` §11）：
 *   · 先 set_remote 再 gather：host +1 ms，srflx +202 ms，relay +250 ms
 *   · 先 gather 再 set_remote：host +1 ms，srflx +2 ms，relay +2 ms（完成 +62 ms）
 *   · 同一次启动里 video/audio/control 各付一次 ⇒ 约 560 ms 白等
 *
 * 为什么不能直接把 gather 提到 set_remote 前面：libjuice 的
 * `agent_gather_candidates` 在角色未知时**假定 controlling**，而 answerer 的角色
 * 是 `agent_set_remote_description` 才定成 controlled 的 ⇒ 双方都 controlling，
 * 要走 RFC 8445 §7.3.1.1 的角色冲突修复（多一个往返，WAN 上更贵）。
 * ⇒ 这里先只应用 ufrag/pwd 等元数据（角色定成 controlled，此时没有任何
 *    candidate pair），gather 完成后再用 `juice_add_remote_candidate` 逐条补上。
 *    这与"真 trickle"无关：SDP 仍然一次性交换，只是本地应用顺序不同。
 */
int nt_sdp_metadata_only(const char *sdp, char *out, size_t out_size) {
    if (!sdp || !out || out_size == 0) return NT_ERR_INVALID;
    size_t oi = 0;
    const char *p = sdp;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) + 1 : strlen(p);
        /* 候选行**和** `a=end-of-candidates` 都要拿掉：后者会被 libjuice 解析成
         * `remote.finished = true`，之后 `juice_add_remote_candidate` 一律拒绝
         * （"Remote candidate added after remote gathering done"）。完成标记由
         * `nt_set_remote_gathering_done` 在候选补齐之后显式给出。 */
        int is_candidate = (len >= 12 && strncmp(p, "a=candidate:", 12) == 0);
        int is_end_of_candidates = (len >= 19 && strncmp(p, "a=end-of-candidates", 19) == 0);
        if (!is_candidate && !is_end_of_candidates) {
            if (oi + len >= out_size) return NT_ERR_INVALID;
            memcpy(out + oi, p, len);
            oi += len;
        }
        p += len;
    }
    out[oi] = '\0';
    return NT_OK;
}

int nt_set_remote_description_metadata(nt_connection_t *conn, const char *sdp) {
    if (!conn || !sdp) return NT_ERR_INVALID;

    size_t size = strlen(sdp) + 1;
    char *filtered = (char *)malloc(size);
    if (!filtered) return NT_ERR_INVALID;
    if (nt_sdp_metadata_only(sdp, filtered, size) != NT_OK) {
        free(filtered);
        NT_LOG_ERROR("nt_set_remote_description_metadata: SDP 过长（%zu 字节）", size - 1);
        return NT_ERR_INVALID;
    }

    int ret = juice_set_remote_description(conn->agent, filtered);
    free(filtered);
    if (ret != JUICE_ERR_SUCCESS) {
        NT_LOG("juice_set_remote_description (metadata only) failed: %d", ret);
        return NT_ERR_ICE;
    }
    return NT_OK;
}

int nt_add_remote_candidates(nt_connection_t *conn, const char *sdp) {
    if (!conn || !sdp) return NT_ERR_INVALID;

    const char *p = sdp;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t line_len = nl ? (size_t)(nl - p) : strlen(p);
        if (line_len >= 12 && strncmp(p, "a=candidate:", 12) == 0) {
            char line[JUICE_MAX_CANDIDATE_SDP_STRING_LEN];
            size_t len = line_len;
            while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ')) --len;
            if (len >= sizeof(line)) {
                NT_LOG_ERROR("nt_add_remote_candidates: candidate line too long (%zu bytes)", len);
                return NT_ERR_INVALID;
            }
            memcpy(line, p, len);
            line[len] = '\0';
            int ret = juice_add_remote_candidate(conn->agent, line);
            /* IGNORED = 不支持的类型（如 TCP），与内联候选的语义一致：跳过。 */
            if (ret != JUICE_ERR_SUCCESS && ret != JUICE_ERR_IGNORED) {
                NT_LOG_ERROR("nt_add_remote_candidates: rejected candidate (%d): %s", ret, line);
                return NT_ERR_ICE;
            }
        }
        p += nl ? line_len + 1 : line_len;
    }
    return NT_OK;
}

int nt_set_remote_gathering_done(nt_connection_t *conn) {
    if (!conn) return NT_ERR_INVALID;

    int ret = juice_set_remote_gathering_done(conn->agent);
    if (ret != JUICE_ERR_SUCCESS) {
        NT_LOG("juice_set_remote_gathering_done failed: %d", ret);
        return NT_ERR_ICE;
    }
    return NT_OK;
}

/* ── T-03（3a）：登记「在飞的等待」 ──
 *
 * 与 signaling 侧的 signaling_wait_enter/leave（T-02）同形。两条要点：
 *   - 判定与自增必须同一把锁，否则「判完还没登记」那一瞬间，销毁方会看到计数为 0
 *     而放行，随后 free(conn) 打在这个刚进来的线程身上；
 *   - leave 里递减到 0 时广播，让调用 nt_disconnect 的线程知道可以拆了。 */
static int conn_wait_enter(nt_connection_t *conn) {
    int rc = NT_OK;
    pal_mutex_lock(&conn->wait_mutex);
    if (conn->aborted) rc = NT_ERR_ABORTED;
    else conn->waiter_count++;
    pal_mutex_unlock(&conn->wait_mutex);
    return rc;
}

/* 🔴 递减之后**不得再碰 conn**：销毁方就是在这一下之后被放行的（它要靠
 *    wait_mutex 才能从 timedwait 里出来，所以一定在我们的 unlock 之后才动）。 */
static int conn_wait_leave(nt_connection_t *conn, int rc) {
    pal_mutex_lock(&conn->wait_mutex);
    if (conn->aborted) rc = NT_ERR_ABORTED;
    if (--conn->waiter_count == 0) pal_cond_broadcast(&conn->wait_cond);
    pal_mutex_unlock(&conn->wait_mutex);
    return rc;
}

/* 等待步长（毫秒）。**它只是唤醒粒度，不是计时单位**（见下面 SB-11 那段）。 */
#define ICE_WAIT_STEP_MS   100
/* 时间源（无符号差值，回绕安全）。
 * ⚠️ 用 `pal_get_tick_ms()` 而**不是**累加步长 —— 见 `wait_gathering_done_inner`。 */
static uint32_t ice_now_ms(void) { return pal_get_tick_ms(); }

/* "无限等待"哨兵：与 `ws_client.h` 的 `NT_TIMEOUT_INFINITE` **同值**，但这里不
 * include 那个头 —— 层次上 ice_agent 比 ws 更底层，反向依赖会让头文件关系倒挂。 */
#define ICE_TIMEOUT_INFINITE   0xFFFFFFFFu

static int wait_gathering_done_inner(nt_connection_t *conn, uint32_t timeout_ms) {
    int rc = NT_OK;

    pal_mutex_lock(&conn->state_mutex);

    /* 🔴 SB-11（2026-10-29）：时间必须**按实际流逝**算，不能按循环次数累加 `step`。
     *
     * 原来写的是 `pal_cond_timedwait(…, step); elapsed += step;` —— 每次唤醒都
     * 记 100 ms，**但唤醒不一定来自超时**：`on_state_changed` / `on_gathering_done`
     * 都会 broadcast 同一把条件变量。于是一次真实信号也会白吃 100 ms 的"时间"，
     * 几次下来 `nt_wait_connected(conn, 30000)` 可能提前返回 NT_ERR_TIMEOUT
     * —— 症状是"ICE 明明通了却报超时"，而且只在有杂信号的那条路径上出现。
     * ⇒ 现在记起点、每轮算 `now - start`；`pal_cond_timedwait` 的返回值不看，
     *    因为它（以及 POSIX 的 spurious wakeup）都不改变"是否到点"这个判断。 */
    const uint32_t start = ice_now_ms();
    uint32_t elapsed = 0;

    while (!conn->gathering_done) {
        if (conn->aborted) { rc = NT_ERR_ABORTED; break; }
        elapsed = ice_now_ms() - start;              /* 无符号差值：回绕安全 */
        if (elapsed >= timeout_ms) {
            rc = NT_ERR_TIMEOUT;
            break;
        }
        uint32_t step = (timeout_ms - elapsed);
        if (step > ICE_WAIT_STEP_MS) step = ICE_WAIT_STEP_MS;
        pal_cond_timedwait(&conn->state_cond, &conn->state_mutex, step);
    }

    pal_mutex_unlock(&conn->state_mutex);

    /* 🔴 解锁之后不再读 conn —— 见 conn_wait_leave 上面那行。 */
    /* SO-00：这条是 §2 表里"gathering 花了多久"的直接读数；它在 release 产物里
     * 必须存在，所以走 NT_LOG_TIMING（NT_LOG_INFO 在 NDEBUG 下是空的）。 */
    elapsed = ice_now_ms() - start;
    NT_LOG_TIMING("nt_wait_gathering_done: %s after %u ms",
                  rc == NT_OK ? "completed" : (rc == NT_ERR_TIMEOUT ? "TIMEOUT" : "aborted"),
                  elapsed);
    return rc;
}

int nt_wait_gathering_done(nt_connection_t *conn, uint32_t timeout_ms) {
    if (!conn) return NT_ERR_INVALID;
    if (conn_wait_enter(conn) != NT_OK) return NT_ERR_ABORTED;
    return conn_wait_leave(conn, wait_gathering_done_inner(conn, timeout_ms));
}

int nt_get_local_description(nt_connection_t *conn, char *buffer, size_t size) {
    if (!conn || !buffer || size == 0) return NT_ERR_INVALID;

    int ret = juice_get_local_description(conn->agent, buffer, size);
    if (ret != JUICE_ERR_SUCCESS) {
        NT_LOG("juice_get_local_description failed: %d", ret);
        return NT_ERR_ICE;
    }

    /* SO-00：这份 SDP 里到底有没有 srflx/relay —— SO-01/SO-09 的判据，
     * 也是"gather 慢是因为在等一个用不上的 STUN"这件事的证据。 */
    NT_LOG_TIMING("local SDP candidates: host=%d srflx=%d relay=%d",
                  strstr(buffer, "typ host") != NULL,
                  strstr(buffer, "typ srflx") != NULL,
                  strstr(buffer, "typ relay") != NULL);

    return NT_OK;
}

static int wait_connected_inner(nt_connection_t *conn, uint32_t timeout_ms) {
    int rc = NT_OK;

    pal_mutex_lock(&conn->state_mutex);

    /* SB-11（2026-10-29）：与 `wait_gathering_done_inner` 同一处修正 ——
     * 按**实际流逝**计时，不按循环次数（一次真实信号也会被记成 100 ms，
     * 于是 `nt_wait_connected(conn, 30000)` 可能提前报超时）。 */
    const uint32_t start = ice_now_ms();
    uint32_t elapsed = 0;

    /* Wait for COMPLETED (mode is known, data path ready) rather than
     * just CONNECTED (connectivity checks passed, but nomination may
     * still be in progress and mode is not yet determined). */
    while (!conn->completed && !conn->failed) {
        if (conn->aborted) { rc = NT_ERR_ABORTED; break; }
        elapsed = ice_now_ms() - start;
        if (elapsed >= timeout_ms) {
            rc = NT_ERR_TIMEOUT;
            break;
        }
        uint32_t step = (timeout_ms - elapsed);
        if (step > ICE_WAIT_STEP_MS) step = ICE_WAIT_STEP_MS;
        pal_cond_timedwait(&conn->state_cond, &conn->state_mutex, step);
    }

    /* failed / completed 都要在**持锁**时读：解锁之后 conn 可能已被拆掉
     * （见 conn_wait_leave 上面那行）。 */
    if (rc == NT_OK && conn->failed) rc = NT_ERR_ICE;

    pal_mutex_unlock(&conn->state_mutex);

    /* SO-00：ICE 连接建立的耗时（§2 的 643 ms 那一段）。 */
    NT_LOG_TIMING("nt_wait_connected: %s after %u ms",
                  rc == NT_OK ? "connected" :
                  (rc == NT_ERR_TIMEOUT ? "TIMEOUT" :
                   (rc == NT_ERR_ICE ? "failed" : "aborted")),
                  ice_now_ms() - start);
    return rc;
}

int nt_wait_connected(nt_connection_t *conn, uint32_t timeout_ms) {
    if (!conn) return NT_ERR_INVALID;
    if (conn_wait_enter(conn) != NT_OK) return NT_ERR_ABORTED;
    return conn_wait_leave(conn, wait_connected_inner(conn, timeout_ms));
}

int nt_send(nt_connection_t *conn, const void *data, size_t len, uint32_t *out_len) {
    if (!conn || !data) return NT_ERR_INVALID;
    if (!conn->connected) {
        NT_LOG("nt_send: not connected");
        return NT_ERR_CLOSED;
    }

    int ret = juice_send(conn->agent, (const char *)data, len);
    /* Only log periodically; per-packet logging kills performance at video rates. */
    static int send_counter = 0;
    send_counter++;
    if (ret == JUICE_ERR_AGAIN) {
        /* Local non-blocking UDP send buffer is full (WSAEWOULDBLOCK/EAGAIN).
         * Do not modify libjuice; expose the condition so callers can pace or
         * retry instead of logging every shard as a fatal network error. */
        static int busy_counter = 0;
        busy_counter++;
        if (busy_counter == 1 || busy_counter % 1000 == 0) {
            NT_LOG_INFO("nt_send: transport busy (len=%zu, busy_counter=%d, connected=%d, completed=%d)",
                   len, busy_counter, conn->connected, conn->completed);
        }
        return NT_ERR_BUSY;
    }
    if (ret < 0 || send_counter % 1000 == 0) {
        NT_LOG_INFO("nt_send: juice_send returned %d (len=%zu, send_counter=%d, connected=%d, completed=%d)",
               ret, len, send_counter, conn->connected, conn->completed);
    }
    if (ret < 0) {
        NT_LOG("juice_send failed: %d (completed=%d)", ret, conn->completed);
        return NT_ERR_NETWORK;
    }

    conn->stats.tx_bytes += len;
    /* juice_send returns 0 on success (it does not report a partial write: this
     * is a datagram API). Report the length that actually entered the transport. */
    if (out_len) *out_len = (uint32_t)len;
    return NT_OK;
}

int nt_recv(nt_connection_t *conn, void *buf, size_t buf_len, uint32_t timeout_ms) {
    if (!conn || !buf) return NT_ERR_INVALID;

    pal_mutex_lock(&conn->recv_mutex);

    /* 有人来收了 ⇒ 退出"丢弃"态。**由 `nt_recv` 复位是刻意的**：
     * 这是"消费者在不在"的唯一可靠信号 —— 会话停了没人调 `nt_recv`，
     * 下一段一开就立刻恢复排队。放在别处（比如"新会话开始"）需要一个
     * 时序正确的钩子，而那个钩子现在不存在。 */
    conn->recv_discard = 0;

    /* 🔴 SB-11（2026-10-29）：一次唤醒**不等于**超时。
     * 原来这里是"等一次 → 还没数据 ⇒ 返回 NT_ERR_TIMEOUT"，而 `recv_cond` 会被
     * `on_recv` 之外的路径 broadcast（POSIX 还允许 spurious wakeup）⇒ 一次假唤醒
     * 就被上层当成"这一拍没数据"甚至"连接出了问题"。
     * 现在按**实际流逝**循环等待：没到点就继续等，到点才返回超时。 */
    const uint32_t start = ice_now_ms();
    while (conn->recv_head == conn->recv_tail) {
        if (timeout_ms == 0) {
            pal_mutex_unlock(&conn->recv_mutex);
            return 0; /* No data available */
        }
        uint32_t step = timeout_ms;
        if (timeout_ms != ICE_TIMEOUT_INFINITE) {
            uint32_t elapsed = ice_now_ms() - start;
            if (elapsed >= timeout_ms) {
                pal_mutex_unlock(&conn->recv_mutex);
                NT_DEBUG_LOG("nt_recv: timeout after %u ms (connected=%d completed=%d)",
                             elapsed, conn->connected, conn->completed);
                return NT_ERR_TIMEOUT;
            }
            step = timeout_ms - elapsed;
        }
        pal_cond_timedwait(&conn->recv_cond, &conn->recv_mutex, step);
    }

    /* Copy data from ring buffer */
    recv_slot_t *slot = &conn->recv_queue[conn->recv_head];
    int copy_len = (slot->len > (int)buf_len) ? (int)buf_len : slot->len;
    memcpy(buf, slot->data, copy_len);
    conn->recv_head = (conn->recv_head + 1) % RECV_QUEUE_SIZE;

    pal_mutex_unlock(&conn->recv_mutex);
    return copy_len;
}

void nt_connection_set_recv_discard(nt_connection_t *conn, int on) {
    if (!conn) return;

    pal_mutex_lock(&conn->recv_mutex);
    conn->recv_discard = on ? 1 : 0;
    if (on) {
        /* 置位的同时**把队列排空**：里面装的是刚结束那一段会话的残留报文。
         * 留着它们，下一段会话复用这条隧道时就会把旧报文当新的收下去
         * ——这是本条存在的**主要原因**，"顺便少做一次 memcpy"才是次要的。 */
        conn->recv_head = conn->recv_tail;
    }
    pal_mutex_unlock(&conn->recv_mutex);
}

nt_conn_mode_t nt_get_conn_mode(nt_connection_t *conn) {
    if (!conn) return NT_MODE_NONE;
    return conn->mode;
}

int nt_get_stats(nt_connection_t *conn, nt_stats_t *out) {
    if (!conn || !out) return NT_ERR_INVALID;
    *out = conn->stats;
    return NT_OK;
}

int nt_connection_is_connected(nt_connection_t *conn) {
    if (!conn) return 0;
    pal_mutex_lock(&conn->state_mutex);
    int healthy = (conn->connected && !conn->failed) ? 1 : 0;
    pal_mutex_unlock(&conn->state_mutex);
    return healthy;
}

/* T-03（3a）：停止顺序 —— 先叫醒并**等走**在飞的等待者，再拆对象。
 *
 *   1. aborted = 1            —— 新调用不再进入（与 conn_wait_enter 的「判定+自增」
 *                                同一把锁；顺带让在飞的等待把返回值归一）
 *   2. broadcast(state_cond)  —— 把停在 100 ms 步进循环里的线程叫醒
 *   3. 等 waiter_count == 0    —— **不能省**：被叫醒的线程还要再取一次
 *                                state_mutex/wait_mutex 才能返回，那时对象若已 free
 *                                就还是 UAF。没有这一步，本函数就是 §10.15 第 3 条
 *                                说的那个"destroy mutex + free 而不唤醒"的写法。
 *
 * 🔴 本函数不处理 nt_recv() 的等待者（recv_cond）：那条线程属于 stream 层，
 *    按 channel.h 的销毁契约，stream 必须先于 channel 销毁（其等待也随之 join）。
 *    这里只收 ICE 状态等待（nt_wait_connected / nt_wait_gathering_done）。 */
void nt_disconnect(nt_connection_t *conn) {
    if (!conn) return;

    /* 1. 关闸（持锁写，才能与 conn_wait_enter 的「判定 + 自增」互斥） */
    pal_mutex_lock(&conn->wait_mutex);
    conn->aborted = 1;
    pal_mutex_unlock(&conn->wait_mutex);

    /* 2. 叫醒停在 100 ms 循环里的等待者 */
    pal_mutex_lock(&conn->state_mutex);
    pal_cond_broadcast(&conn->state_cond);
    pal_mutex_unlock(&conn->state_mutex);

    /* 3. 等在飞的等待走光（SB-06：有总预算，见 nat_traverse_internal.h） */
    pal_mutex_lock(&conn->wait_mutex);
    if (conn->waiter_count > 0) {
        NT_LOG_ERROR("nt_disconnect: waiting for %d in-flight wait(s) before teardown",
                     conn->waiter_count);
        uint32_t budget_start = pal_get_tick_ms();
        int leaked = 0;
        while (conn->waiter_count > 0) {
            if (pal_get_tick_ms() - budget_start >= NT_TEARDOWN_BUDGET_MS) { leaked = 1; break; }
            pal_cond_timedwait(&conn->wait_cond, &conn->wait_mutex, 50);
        }
        if (leaked) {
            /* 超预算 ⇒ **不销毁**连接（juice_destroy 会 free 掉那个 agent，
             * 而等待方可能正拿着它）。泄漏这一次的 conn + agent。 */
            NT_LOG_ERROR("nt_disconnect: 放弃等待 %d 个在飞调用（已超 %u ms）—— 本次**不销毁**该连接"
                         "（按设计泄漏，避免 UAF；见 SB-06）",
                         conn->waiter_count, NT_TEARDOWN_BUDGET_MS);
            pal_mutex_unlock(&conn->wait_mutex);
            return;
        }
    }
    pal_mutex_unlock(&conn->wait_mutex);

    if (conn->agent) {
        juice_destroy(conn->agent);
    }

    pal_mutex_destroy(&conn->recv_mutex);
    pal_cond_destroy(&conn->recv_cond);
    pal_mutex_destroy(&conn->state_mutex);
    pal_cond_destroy(&conn->state_cond);
    pal_mutex_destroy(&conn->wait_mutex);
    pal_cond_destroy(&conn->wait_cond);

    free(conn);
}
