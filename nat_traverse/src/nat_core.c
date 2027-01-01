/*
 * nat_core.c - Library lifecycle management
 *
 * Holds global state: initialization flag and configuration.
 */
#include "nat_traverse_internal.h"
#include "pal/pal.h"
#include <juice/juice.h>

/* ── Forward decl: libjuice log callback (defined in ice_agent.c) ── */
void juice_log_handler(juice_log_level_t level, const char *message);

/* ── Global state ── */

int g_nt_initialized = 0;

static nt_config_t g_config;
static int g_nt_debug_mode = 0;
static nt_config_t g_config_defaults = {
    .stun_server = "stun.l.google.com:19302",
    .stun_server2 = NULL,  /* No second server by default — NAT type is then left
                            * undetermined (NT_NAT_NONE), not "degraded detected". T-16 */
    .turn_server = NULL,
    .turn_username = NULL,
    .turn_password = NULL,
    .turn_ttl = 3600,
    .timeout_ms = 10000,
    .debug_mode = 0,
};

/* Deep-copy storage for config strings.
 * nt_config_t uses const char* pointers, but callers may pass stack/block-scope
 * strings (e.g. std::string::c_str() from a block-scope C++ variable).
 * We strncpy into these buffers and point g_config at them so the pointers
 * remain valid for the library's entire lifetime. */
static struct {
    char stun_server[256];
    char stun_server2[256];
    char turn_server[256];
    char turn_username[128];
    char turn_password[128];
} g_config_bufs;

/* ── SO-01（2026-10-30）：协调器下发的 STUN 地址 ──
 *
 * 协调器在 `register_ack` / `session_assigned` / `start_phase2` 三处都下发
 * `stun_addr`（`coordinator/protocol.go`），而 C 侧从来没有读过它 ⇒ 两端各自退回
 * `stun.l.google.com:19302`。在"协调器就在局域网、公网 STUN 被封"的部署下，
 * **每个 ICE 连接**都要白等满 `nt_wait_gathering_done(10000)`（实测见
 * `docs/串流启动优化方案.md` §11.1 的负向验证：三个连接 = 30 s）。
 *
 * 语义（用户 2026-10-30 拍板，与 §6 SO-01 一致）：
 *   · **本地显式配置优先**（`nt_config_t.stun_server` 非空 ⇒ 永不覆盖）；
 *   · 未显式配置 ⇒ 用协调器下发的那一个；
 *   · 只改"用哪个 STUN"，不改 gather 时机、不改任何协议消息。
 *
 * 为什么加锁：写入发生在信令线程（register_ack / 会话消息），读取发生在
 * 通道线程创建 ICE agent 时。心跳重连会在另一个线程再写一次 ⇒ 指针赋值与
 * 字符串拷贝必须串行，否则读到半截地址。读取方**一律经
 * `nt_config_get_stun_server()` 拷贝**，不再直接摸 `g_config.stun_server`。
 */
static pal_mutex_t g_config_mutex;
static int g_config_mutex_ready = 0;
static int g_stun_explicit = 0;

static void copy_config_string(char *dest, size_t dest_size, const char *src) {
    if (src && src[0]) {
        snprintf(dest, dest_size, "%s", src);
    } else {
        dest[0] = '\0';
    }
}

/* ── Public API ── */

int nt_init(const nt_config_t *config) {
    /* Allow re-initialization: cleanup previous state and start fresh.
     * This is safe for all callers regardless of language (C, C++, JNI, ObjC),
     * so each platform doesn't need its own cleanup-before-init wrapper. */
    if (g_nt_initialized) {
        NT_LOG_INFO("nt_init: already initialized, cleaning up before re-init");
        nt_cleanup();
    }

    /* Apply config (use defaults if NULL) */
    if (config) {
        g_config = *config;   /* shallow copy (scalars OK, pointers will be fixed below) */
        /* Deep-copy string fields into owned storage so they survive caller scope.
         * Callers often pass pointers to stack/block-scope strings (e.g.
         * std::string::c_str() from a block-scope C++ variable). Without this
         * copy, g_config.stun_server etc. become dangling pointers. */
        copy_config_string(g_config_bufs.stun_server, sizeof(g_config_bufs.stun_server),
                          config->stun_server);
        copy_config_string(g_config_bufs.stun_server2, sizeof(g_config_bufs.stun_server2),
                          config->stun_server2);
        copy_config_string(g_config_bufs.turn_server, sizeof(g_config_bufs.turn_server),
                          config->turn_server);
        copy_config_string(g_config_bufs.turn_username, sizeof(g_config_bufs.turn_username),
                          config->turn_username);
        copy_config_string(g_config_bufs.turn_password, sizeof(g_config_bufs.turn_password),
                          config->turn_password);
        /* Point g_config at the owned copies */
        g_config.stun_server   = g_config_bufs.stun_server[0]   ? g_config_bufs.stun_server   : NULL;
        g_config.stun_server2  = g_config_bufs.stun_server2[0]  ? g_config_bufs.stun_server2  : NULL;
        g_config.turn_server   = g_config_bufs.turn_server[0]   ? g_config_bufs.turn_server   : NULL;
        g_config.turn_username = g_config_bufs.turn_username[0] ? g_config_bufs.turn_username : NULL;
        g_config.turn_password = g_config_bufs.turn_password[0] ? g_config_bufs.turn_password : NULL;

        /* Fill NULL fields with defaults */
        if (!g_config.stun_server) g_config.stun_server = g_config_defaults.stun_server;
        /* stun_server2: NULL is valid — NAT type then stays undetermined (T-16) */
        if (!g_config.turn_server) g_config.turn_server = g_config_defaults.turn_server;
        if (g_config.timeout_ms == 0) g_config.timeout_ms = g_config_defaults.timeout_ms;
        if (g_config.turn_ttl == 0) g_config.turn_ttl = g_config_defaults.turn_ttl;
    } else {
        g_config = g_config_defaults;
    }

    /* SO-01：记下"用户是否显式指定了 STUN"。只在这里判定一次 ——
     * 之后协调器下发的地址只允许覆盖"没指定"的那一档。 */
    g_stun_explicit = (config != NULL &&
                       config->stun_server != NULL &&
                       config->stun_server[0] != '\0');

    /* Initialize platform */
    int ret = pal_init();
    if (ret != NT_OK) {
        NT_LOG("Platform init failed: %d", ret);
        return ret;
    }

    /* SO-01：配置读写锁（见 g_config_mutex 上面那段）。 */
    if (!g_config_mutex_ready) {
        pal_mutex_init(&g_config_mutex);
        g_config_mutex_ready = 1;
    }

    /* Store debug mode for runtime checks */
    g_nt_debug_mode = g_config.debug_mode;

    /* Forward libjuice logs to our handler for ICE diagnostics.
     * DEBUG level in debug mode; INFO level in normal mode. */
    juice_set_log_level(g_nt_debug_mode ? JUICE_LOG_LEVEL_DEBUG : JUICE_LOG_LEVEL_INFO);
    juice_set_log_handler(juice_log_handler);

    /* Process-level channel state (candidate cache mutex, T-12). */
    nt_channel_cache_init();

    g_nt_initialized = 1;
    NT_LOG_INFO("nat_traverse initialized (stun=%s, debug=%d)",
           g_config.stun_server ? g_config.stun_server : "none", g_nt_debug_mode);
    return NT_OK;
}

void nt_cleanup(void) {
    if (!g_nt_initialized) return;

    /* Give libjuice internal threads time to fully exit before
     * tearing down Winsock (WSACleanup). Without this pause,
     * juice_destroy (called by nt_disconnect before cleanup)
     * may not have fully released its thread pool, causing a race
     * when the next nt_init/nt_channel_create creates new agents
     * immediately after WSAStartup. 100ms is enough for thread
     * pool cleanup on all platforms. */
    pal_sleep_ms(100);

    nt_channel_cache_cleanup();

    /* SO-01：配置锁必须在 pal_cleanup 之前销毁。 */
    if (g_config_mutex_ready) {
        pal_mutex_destroy(&g_config_mutex);
        g_config_mutex_ready = 0;
    }

    pal_cleanup();
    g_nt_initialized = 0;
    NT_LOG_INFO("nat_traverse cleaned up");
}

/* ── Debug mode query ── */

int nt_is_debug_mode(void) {
    return g_nt_debug_mode;
}

/* ── Internal config accessor (used by other modules) ── */

const nt_config_t *nt_get_config(void) {
    return &g_config;
}

/* ── SO-01：STUN 地址的读写口（见 g_config_mutex 上面那段） ── */

void nt_config_get_stun_server(char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!g_config_mutex_ready) {
        if (g_config.stun_server) snprintf(out, out_size, "%s", g_config.stun_server);
        return;
    }
    pal_mutex_lock(&g_config_mutex);
    if (g_config.stun_server) snprintf(out, out_size, "%s", g_config.stun_server);
    pal_mutex_unlock(&g_config_mutex);
}

int nt_config_apply_coordinator_stun(const char *stun_addr) {
    if (!stun_addr || stun_addr[0] == '\0') return NT_OK;   /* 老 LC 不发这个字段 */
    if (!g_config_mutex_ready) return NT_OK;               /* 未初始化：无从应用 */
    if (g_stun_explicit) return NT_OK;                     /* 显式配置优先，不可反 */

    /* 形态校验：协调器的 `stun_addr` 是 `fmt.Sprintf("%s:%d", publicIP, stunPort)`，
     * 而 `-public-ip` 未配置时 STUN 根本没起（coordinator/main.go 会跳过启动）——
     * 那种情况下字段可能是 `":13478"` 或空串。**畸形地址必须忽略**，否则
     * libjuice 会拿着空主机名去 gather，代价是每个连接白等 10 s（比不改更坏）。 */
    const char *colon = strrchr(stun_addr, ':');
    if (!colon || colon == stun_addr || colon[1] == '\0') return NT_OK;
    int port = atoi(colon + 1);
    if (port <= 0 || port > 65535) return NT_OK;
    if (strlen(stun_addr) >= sizeof(g_config_bufs.stun_server)) return NT_OK;

    int changed = 0;
    pal_mutex_lock(&g_config_mutex);
    if (!g_config.stun_server || strcmp(g_config.stun_server, stun_addr) != 0) {
        snprintf(g_config_bufs.stun_server, sizeof(g_config_bufs.stun_server), "%s", stun_addr);
        g_config.stun_server = g_config_bufs.stun_server;
        changed = 1;
    }
    pal_mutex_unlock(&g_config_mutex);

    /* 这是**配置决策**，不是耗时；但它必须常开可见 —— 现场"到底用了哪个 STUN"
     * 是封 STUN 环境排查的第一问。每个进程最多一行（值不变就不再打）。 */
    if (changed) {
        NT_LOG_TIMING("config: using coordinator STUN %s (local stun_server not explicitly configured)",
                      stun_addr);
    }
    return NT_OK;
}

/* ── Diagnostics (2026-09-29 P1) ──
 *
 * Both of these exist because the library had NO way to answer "what version is
 * this binary" or "what does this code mean" — callers hardcoded the numbers in
 * their log strings and printed raw `%d` for errors. That is exactly how a
 * header/library mismatch goes unnoticed until behaviour diverges. */

const char *nt_strerror(int code) {
    /* ⚠️ This covers the NT_ERR_* space ONLY. rtsp_over_udp.h defines a second,
     * overlapping error space (RTSP_UDP_ERROR_TIMEOUT = -1 == NT_ERR_INVALID,
     * RTSP_UDP_ERROR_INVALID = -2 == NT_ERR_NETWORK), so passing an
     * rtsp_udp_error_t here silently yields the wrong string. Registered as a
     * P1 follow-up; it is not fixed here because renumbering that enum would
     * break every existing caller for a cosmetic gain. */
    switch (code) {
    case NT_OK:                    return "success";
    case NT_ERR_INVALID:           return "invalid argument";
    case NT_ERR_NETWORK:           return "network error";
    case NT_ERR_TIMEOUT:           return "operation timed out";
    case NT_ERR_NO_MEMORY:         return "out of memory";
    case NT_ERR_NOT_INIT:          return "library not initialized (call nt_init first)";
    case NT_ERR_STUN:              return "STUN request failed";
    case NT_ERR_ICE:               return "ICE connection failed";
    case NT_ERR_ALREADY:           return "already initialized";
    case NT_ERR_CLOSED:            return "connection closed (the peer went away)";
    case NT_ERR_PEER_DISCONNECTED: return "peer disconnected (reported by coordinator)";
    case NT_ERR_ABORTED:           return "aborted (the handle was destroyed while this call was in flight)";
    case NT_ERR_SDP_TIMEOUT:       return "peer SDP timed out (absolute deadline)";
    case NT_ERR_BUSY:              return "transport send buffer full (retry later)";
    default:                       return "unknown error";
    }
}

int nt_version_num(void) {
    return NT_VERSION;
}

const char *nt_version_string(void) {
    return NT_VERSION_STRING;
}

/* ── Log serialization (2026-12-01) ──
 *
 * `NT_LOG_*` writes one formatted line per call, but the embedder may write to
 * the same destination through a different buffered stream (Boost.Log on stdout,
 * nat_traverse on stderr; the Windows service maps both to one file). Each
 * stream has its own lock, so lines can be split around the other writer.
 *
 * The hooks are installed once during logging init, before NAT worker threads
 * start, and removed during logging shutdown after NAT is stopped. Plain loads
 * are sufficient: publication happens-before thread creation / teardown. */
static nt_log_lock_fn g_log_lock;
static nt_log_lock_fn g_log_unlock;

void nt_log_set_lock_hooks(nt_log_lock_fn lock, nt_log_lock_fn unlock) {
    g_log_lock = lock;
    g_log_unlock = unlock;
}

void nt_log_lock(void) {
    if (g_log_lock) {
        g_log_lock();
    }
}

void nt_log_unlock(void) {
    if (g_log_unlock) {
        g_log_unlock();
    }
}
