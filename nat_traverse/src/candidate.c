/*
 * candidate.c - ICE candidate gathering
 *
 * Collects local addresses (IPv4 + IPv6) and performs STUN
 * discovery via libjuice to obtain NAT-mapped addresses.
 */
#include "nat_traverse_internal.h"
#include "pal/pal.h"
#include <juice/juice.h>

/* ── Gather local IPv4/IPv6 addresses ── */

static int gather_local_addrs(nt_candidates_t *out) {
    pal_if_addr_t addrs[32];
    int count = pal_enum_local_addrs(addrs, 32);
    if (count < 0) return count;

    int found_ipv6 = 0;
    int found_ipv4 = 0;

    for (int i = 0; i < count; i++) {
        if (addrs[i].is_loopback) continue;

        if (addrs[i].family == PAL_AF_INET6 && !addrs[i].is_link_local && !found_ipv6) {
            snprintf(out->ipv6_global, sizeof(out->ipv6_global), "%s", addrs[i].addr_str);
            out->has_ipv6 = 1;
            found_ipv6 = 1;
            NT_LOG_INFO("  IPv6 global: %s", addrs[i].addr_str);
        }

        if (addrs[i].family == PAL_AF_INET && !addrs[i].is_link_local && !found_ipv4) {
            snprintf(out->ipv4_local, sizeof(out->ipv4_local), "%s", addrs[i].addr_str);
            found_ipv4 = 1;
            NT_LOG_INFO("  IPv4 local: %s", addrs[i].addr_str);
        }
    }

    return NT_OK;
}

/* ── STUN discovery via libjuice temporary agent ── */

typedef struct {
    pal_mutex_t  mutex;
    pal_cond_t   cond;
    int          done;
    int          has_srflx;
    char         srflx_addr[64];  /* "ip:port" */
} gather_ctx_t;

static void on_gather_candidate(juice_agent_t *agent, const char *sdp, void *user_ptr) {
    gather_ctx_t *ctx = (gather_ctx_t *)user_ptr;
    (void)agent;

    NT_LOG_INFO("  gather candidate: %s", sdp);

    /* Parse srflx candidate from SDP:
     * a=candidate:1 1 UDP <priority> <ip> <port> typ srflx raddr 0.0.0.0 rport 0
     */
    if (strstr(sdp, "typ srflx")) {
        char ip[64] = {0};
        unsigned port = 0;

        /* SDP format: "a=candidate:foundation component protocol priority ip port typ srflx ..." */
        char foundation[32] = {0};
        int component = 0;
        char transport[8] = {0};
        unsigned priority = 0;
        int parsed = sscanf(sdp, "a=candidate:%31s %d %7s %u %63s %u typ srflx",
                            foundation, &component, transport, &priority, ip, &port);
        if (parsed == 6 && ip[0] && port > 0) {
            pal_mutex_lock(&ctx->mutex);
            snprintf(ctx->srflx_addr, sizeof(ctx->srflx_addr), "%s:%u", ip, port);
            ctx->has_srflx = 1;
            pal_mutex_unlock(&ctx->mutex);
            NT_LOG_INFO("  parsed srflx: %s:%u", ip, port);
        }
    }
}

static void on_gather_done(juice_agent_t *agent, void *user_ptr) {
    gather_ctx_t *ctx = (gather_ctx_t *)user_ptr;
    (void)agent;

    pal_mutex_lock(&ctx->mutex);
    ctx->done = 1;
    pal_cond_signal(&ctx->cond);
    pal_mutex_unlock(&ctx->mutex);
}

/* Run a single STUN probe via a temporary libjuice agent.
 * Returns 0 on success, fills out_addr with "ip:port".
 *
 * 🔴 **"最多 5 秒"只约束下面那次等待，不约束整函数。** `juice_destroy()` 会
 *    join libjuice 的解析线程（agent.c 的 `agent_destroy`），而那个线程里的
 *    `getaddrinfo()` **没有超时**（addr.c 的 `addr_resolve`）。主机名解析不出来
 *    时（STUN 被封 / 冷启的 diskless 机器上 DNS 还没起来），这个函数可以在 5s
 *    等待结束之后仍然阻塞在 join 上，阻塞多久由系统解析器说了算。
 *    ⇒ 别把这里的 5s 当成"采集很便宜"的依据。ST-23 据此把产品路径上的**第二次**
 *    采集整个去掉（`nt_channel_cache_seed`），而不是给它再加一个上限。 */
static int stun_probe_once(const char *host, uint16_t port,
                           char *out_addr, size_t out_len) {
    gather_ctx_t ctx = {0};
    pal_mutex_init(&ctx.mutex);
    pal_cond_init(&ctx.cond);

    juice_config_t jcfg = {0};
    jcfg.concurrency_mode = JUICE_CONCURRENCY_MODE_THREAD;
    jcfg.stun_server_host = host;
    jcfg.stun_server_port = port;
    jcfg.cb_candidate = on_gather_candidate;
    jcfg.cb_gathering_done = on_gather_done;
    jcfg.user_ptr = &ctx;

    juice_agent_t *agent = juice_create(&jcfg);
    if (!agent) {
        pal_mutex_destroy(&ctx.mutex);
        pal_cond_destroy(&ctx.cond);
        return -1;
    }

    int ret = juice_gather_candidates(agent);
    if (ret != JUICE_ERR_SUCCESS) {
        juice_destroy(agent);
        pal_mutex_destroy(&ctx.mutex);
        pal_cond_destroy(&ctx.cond);
        return -1;
    }

    /* Wait for completion (max 5 seconds — 只约束这一段，见函数头上那条说明） */
    /* SO-00：按**实际流逝**计时（与 SB-11 同形）—— 累加 100 ms 步长会把一次
     * 真实唤醒也记成 100 ms，而这条读数正是用来判断"STUN 到底等了多久"的。 */
    const uint32_t probe_start = pal_get_tick_ms();
    pal_mutex_lock(&ctx.mutex);
    while (!ctx.done) {
        uint32_t elapsed = pal_get_tick_ms() - probe_start;
        if (elapsed >= 5000) break;
        pal_cond_timedwait(&ctx.cond, &ctx.mutex, 100);
    }
    pal_mutex_unlock(&ctx.mutex);
    const uint32_t probe_ms = pal_get_tick_ms() - probe_start;

    int ok = 0;
    if (ctx.has_srflx) {
        snprintf(out_addr, out_len, "%s", ctx.srflx_addr);
        ok = 1;
    }

    juice_destroy(agent);
    pal_mutex_destroy(&ctx.mutex);
    pal_cond_destroy(&ctx.cond);

    /* SO-00：STUN 探测的耗时是 §2.3 那条"封 STUN 时 5 s"判据的读数。 */
    NT_LOG_TIMING("stun probe %s:%u %s after %u ms (srflx=%s)",
                  host, (unsigned)port, ok ? "succeeded" : "failed/timed out",
                  probe_ms, ok ? out_addr : "none");

    return ok ? 0 : -1;
}

/* Extract "ip" from "ip:port" string */
static void extract_ip(const char *addr_port, char *ip_out, size_t ip_len) {
    const char *colon = strrchr(addr_port, ':');
    if (colon) {
        size_t len = (size_t)(colon - addr_port);
        if (len >= ip_len) len = ip_len - 1;
        memcpy(ip_out, addr_port, len);
        ip_out[len] = '\0';
    } else {
        snprintf(ip_out, ip_len, "%s", addr_port);
    }
}

/* Parse "host:port" string, returns 0 on success */
static int parse_host_port(const char *server, char *host, size_t host_len,
                           uint16_t *port) {
    snprintf(host, host_len, "%s", server);
    char *colon = strrchr(host, ':');
    if (!colon) return -1;
    *colon = '\0';
    *port = (uint16_t)atoi(colon + 1);
    if (*port == 0) *port = 3478;
    return 0;
}

static int gather_stun(nt_candidates_t *out, const char *stun_server,
                       const char *stun_server2) {
    if (!stun_server || stun_server[0] == '\0') {
        NT_LOG_INFO("  No STUN server configured, skipping NAT discovery");
        return NT_OK;
    }

    char host1[256] = {0};
    uint16_t port1 = 0;
    if (parse_host_port(stun_server, host1, sizeof(host1), &port1) != 0) {
        NT_LOG("  STUN server format invalid (need host:port): %s", stun_server);
        return NT_ERR_INVALID;
    }

    /* Probe 1: primary STUN server */
    NT_LOG_INFO("  Probing STUN server 1: %s", stun_server);
    char mapped1[64] = {0};
    if (stun_probe_once(host1, port1, mapped1, sizeof(mapped1)) != 0) {
        NT_LOG("  STUN probe 1 failed (UDP blocked?)");
        out->nat_type = NT_NAT_UDP_BLOCKED;
        return NT_OK; /* Non-fatal */
    }

    NT_LOG_INFO("  IPv4 NAT mapped: %s", mapped1);
    snprintf(out->ipv4_mapped, sizeof(out->ipv4_mapped), "%s", mapped1);
    out->has_ipv4_nat = 1;

    /* Probe 2: second STUN server (RFC 3489 NAT type detection).
     *
     * T-16: with no *second* vantage point there is nothing to compare
     * against, so do not conclude anything.  The old fallback used the same
     * server, which guaranteed a false positive: stun_probe_once() builds a
     * fresh agent every time, so the second probe leaves from a different
     * local port and therefore gets a different NAT mapping — mapped1 !=
     * mapped2 held unconditionally, every machine was reported SYMMETRIC,
     * and each candidate gather paid for a port-prediction run's three
     * blocking probes (up to 3s each).  NT_NAT_NONE is the enum's default and
     * is the only value that claims nothing; nothing in the tree branches on
     * nat_type (it is stringified and forwarded only).
     *
     * For contrast, the deleted tool-only nt_detect_nat_type() (nat_detect.c)
     * did this the right way and documented both requirements: two servers on
     * *different IPs* (RFC 3489), and **one socket reused by every probe**
     * ("Create a single UDP socket for all tests (same local port)").  The
     * comparison is only meaningful when the local port is held fixed.
     * 📌 2026-09-30 P1.5：那个函数**全仓（含原项目）零调用方**，
     * 它所在的整个 nat_detect.c（403 行，含一套重复的 STUN 报文实现）已删除。 */
    if (!stun_server2 || stun_server2[0] == '\0') {
        NT_LOG_INFO("  No second STUN server configured - NAT type left undetermined");
        return NT_OK;
    }

    char host2[256] = {0};
    uint16_t port2 = 0;
    if (parse_host_port(stun_server2, host2, sizeof(host2), &port2) != 0) {
        out->nat_type = NT_NAT_CONE;
        NT_LOG("  NAT type: CONE (server2 parse failed, cannot detect further)");
        return NT_OK;
    }

    NT_LOG_INFO("  Probing STUN server 2: %s", stun_server2);
    char mapped2[64] = {0};
    if (stun_probe_once(host2, port2, mapped2, sizeof(mapped2)) == 0) {
        NT_LOG_INFO("  STUN probe 2: %s", mapped2);
        snprintf(out->ipv4_mapped2, sizeof(out->ipv4_mapped2), "%s", mapped2);
        char ip1[64] = {0}, ip2[64] = {0};
        extract_ip(mapped1, ip1, sizeof(ip1));
        extract_ip(mapped2, ip2, sizeof(ip2));
        if (strcmp(ip1, ip2) != 0 || strcmp(mapped1, mapped2) != 0) {
            /* Different mapping from different server = SYMMETRIC NAT */
            out->nat_type = NT_NAT_SYMMETRIC;
            NT_LOG_INFO("  NAT type: SYMMETRIC (mapping changed: %s -> %s)",
                   mapped1, mapped2);

            /* 📌 2026-09-30 P1.5：这里原本紧跟一次 `nt_predict_port()` 调用，
             * 用来给对称 NAT 预测下一个映射端口。**已删除** —— 预测结果只被写成
             * 日志，**没有任何读取方**（不打洞、不进候选 JSON），所以那次调用
             * 唯一的实际效果是每次候选收集多花三次阻塞 STUN 探测。
             * 对称 NAT 的处理改为如实上报 `NT_NAT_SYMMETRIC` 并依赖 TURN 中继。 */
        } else {
            /* Same mapping from different server = CONE NAT */
            out->nat_type = NT_NAT_CONE;
            NT_LOG_INFO("  NAT type: CONE (mapping unchanged: %s)", mapped1);
        }
    } else {
        out->nat_type = NT_NAT_CONE;
        NT_LOG("  NAT type: CONE (probe 2 failed, cannot distinguish further)");
    }

    return NT_OK;
}

/* ── Public API ── */

int nt_gather_candidates(nt_candidates_t *out) {
    NT_CHECK_INIT();
    if (!out) return NT_ERR_INVALID;

    memset(out, 0, sizeof(*out));

    NT_LOG_INFO("Gathering ICE candidates...");
    /* SO-00：进程级候选采集的耗时（含 STUN 探测）。它发生在 register 之前，
     * 是"每次进程启动"的一次性成本，也是 SO-09 的判据。 */
    const uint32_t gather_start = pal_get_tick_ms();

    /* 1. Local addresses */
    int ret = gather_local_addrs(out);
    if (ret != NT_OK) return ret;

    /* 2. STUN discovery (use configured servers)
     * SO-01：主 STUN 经访问器拷贝（协调器下发的地址可能已替换它）。 */
    const nt_config_t *cfg = nt_get_config();
    char stun1[256];
    nt_config_get_stun_server(stun1, sizeof(stun1));
    gather_stun(out, stun1, cfg->stun_server2); /* Non-fatal if fails */

    /* 3. IPv6 check */
    if (!out->has_ipv6) {
        NT_LOG_INFO("  No global IPv6 address found");
    }

    /* 4. Relay placeholder (filled by TURN in stage 1b) */
    if (nt_get_config()->turn_server && nt_get_config()->turn_server[0]) {
        snprintf(out->relay_addr, sizeof(out->relay_addr), "%s",
                 nt_get_config()->turn_server);
        out->has_relay = 1;
        NT_LOG_INFO("  Relay: %s", out->relay_addr);
    }

    NT_LOG_TIMING("gather_candidates: %u ms (stun=%s, ipv4=%s, ipv4_nat=%s, ipv6=%d, relay=%d, nat_type=%d)",
                  pal_get_tick_ms() - gather_start,
                  stun1[0] ? stun1 : "(none)",
                  out->ipv4_local[0] ? out->ipv4_local : "none",
                  out->ipv4_mapped[0] ? out->ipv4_mapped : "none",
                  out->has_ipv6, out->has_relay, (int)out->nat_type);

    return NT_OK;
}

int nt_stun_probe(const char *stun_server, nt_mapped_addr_t *out) {
    NT_CHECK_INIT();
    if (!out) return NT_ERR_INVALID;

    memset(out, 0, sizeof(*out));

    /* Use configured server if none provided.
     * SO-01：经访问器拷贝到本地缓冲，`stun_server` 在整个函数内指向它。 */
    char stun_buf[256];
    if (!stun_server || stun_server[0] == '\0') {
        nt_config_get_stun_server(stun_buf, sizeof(stun_buf));
        stun_server = stun_buf;
    }
    if (!stun_server || stun_server[0] == '\0') return NT_ERR_INVALID;

    char host1[256] = {0};
    uint16_t port1 = 0;
    if (parse_host_port(stun_server, host1, sizeof(host1), &port1) != 0)
        return NT_ERR_INVALID;

    NT_LOG_INFO("nt_stun_probe: %s", stun_server);

    /* First probe */
    char mapped1[64] = {0};
    if (stun_probe_once(host1, port1, mapped1, sizeof(mapped1)) != 0) {
        NT_LOG_INFO("nt_stun_probe: no srflx");
        return NT_ERR_STUN;
    }

    snprintf(out->mapped_addr, sizeof(out->mapped_addr), "%s", mapped1);

    /* Second probe: the configured second server is the only honest way to
     * tell cone from symmetric — probing the same server twice just measures
     * a new local port.  Without it, leave nat_type unmeasured (T-16; note
     * this is the *second* instance of that fallback, see gather_stun). */
    const char *server2 = nt_get_config()->stun_server2;
    if (!server2 || server2[0] == '\0') {
        return NT_OK;
    }

    char host2[256] = {0};
    uint16_t port2 = 0;
    if (parse_host_port(server2, host2, sizeof(host2), &port2) != 0) {
        out->nat_type = NT_NAT_CONE;
        return NT_OK;
    }

    char mapped2[64] = {0};
    if (stun_probe_once(host2, port2, mapped2, sizeof(mapped2)) == 0) {
        out->nat_type = (strcmp(mapped1, mapped2) != 0) ? NT_NAT_SYMMETRIC : NT_NAT_CONE;
    } else {
        out->nat_type = NT_NAT_CONE;
    }

    return NT_OK;
}
