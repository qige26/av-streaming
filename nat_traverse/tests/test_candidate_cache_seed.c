/*
 * test_candidate_cache_seed.c - ST-23（2026-10-27）：注册用过的候选集不再采集第二遍
 *
 * 被测事实
 * ────────
 * `nt_signaling_open()` 收到的那一份 `nt_candidates_t` 就是 `register` 消息里
 * 发出去的那一份。ST-23 起它同时被写进 `channel.c` 的进程级候选缓存，于是紧接着的
 * `nt_channel_connect()` 走缓存命中，**不再采集第二次**。
 *
 * 为什么这值得一条用例（而不是"少花点时间"）：
 *   · 第二次采集落在 `register` 之后、第一次 `wait_candidates` 之前 —— 冷启时
 *     这一段正好是"这台机器什么时候才算能连"的关键路径；
 *   · 单次采集的耗时**不只有** `stun_probe_once()` 那 5s 上限：它末尾的
 *     `juice_destroy()` 会 join libjuice 的解析线程，而那个 `getaddrinfo()`
 *     没有超时（见 `candidate.c` 该函数头上那条说明）。现场那次
 *     "注册 → 通道就绪 76s" 最可能的去处就在这里。
 *
 * 判据（离线、无 STUN、无网络依赖）
 * ────────────────────────────────
 * 用一组**真实采集永远产不出来**的哨兵值调 `nt_signaling_open()`：
 * `ipv4_local=203.0.113.7`（TEST-NET-3）、`ipv4_mapped=198.51.100.9:5000`、
 * `has_ipv4_nat=1`。随后 `nt_channel_connect()` 成功后缓存里仍是这组哨兵
 * ⇒ 通道**没有**重新采集（真采集会把它们覆盖成网卡地址 / 空映射）。
 *
 * 撤销 `nt_signaling_open()` 里那行 `nt_channel_cache_seed()` ⇒ ② 或 ③ 变红。
 */
#include "nat_traverse.h"
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "channel.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define SENTINEL_V4_LOCAL  "203.0.113.7"
#define SENTINEL_V4_MAPPED "198.51.100.9:5000"

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-64s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

/** 把缓存内容打成一行，失败时给人看。 */
static void dump_cache(const char *tag) {
    nt_candidates_t c;
    memset(&c, 0, sizeof(c));
    int valid = nt_channel_cache_peek(&c);
    printf("    %s 缓存：valid=%d ipv4_local=\"%s\" ipv4_mapped=\"%s\" has_ipv4_nat=%d\n",
           tag, valid, c.ipv4_local, c.ipv4_mapped, c.has_ipv4_nat);
}

/** 缓存内容 == 调 open 时传进去的哨兵值？ */
static int cache_is_sentinel(nt_candidates_t *out) {
    nt_candidates_t c;
    memset(&c, 0, sizeof(c));
    if (!nt_channel_cache_peek(&c)) return 0;
    if (out) *out = c;
    return c.has_ipv4_nat == 1 &&
           strcmp(c.ipv4_local, SENTINEL_V4_LOCAL) == 0 &&
           strcmp(c.ipv4_mapped, SENTINEL_V4_MAPPED) == 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== ST-23: 注册用的候选集被通道复用（不再采集第二遍） ===\n");

    /* nt_init() 自己会 pal_init()（含 Windows 的 WSAStartup），并创建缓存锁。
     * 🔴 必须调：nt_channel_cache_seed() 在未 init 时是空操作。 */
    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (nt_init(&cfg) != NT_OK) {
        printf("nt_init 失败\n");
        return 2;
    }

    mock_ws_t srv;
    if (mock_ws_listen(&srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    /* 只回 register_ack，不推任何脚本；之后一直读，直到客户端断开。 */
    mock_ws_script_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.srv = &srv;
    pal_thread_t srv_th;
    if (mock_ws_run_script(&sc, &srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&srv, url, sizeof(url));

    /* ── ① nt_init 之后、open 之前：缓存必须是空的 ── */
    printf("\n① nt_init 后、注册前：缓存为空\n");
    int valid_before = nt_channel_cache_peek(NULL);
    dump_cache("①");
    verdict("① 未注册时缓存为空（否则下面的命中判据不成立）", valid_before == 0);

    /* ── ② open 成功后：缓存 == 注册用的那一份 ── */
    printf("\n② nt_signaling_open() 成功后：缓存被灌入注册用的候选\n");

    nt_candidates_t sentinel;
    memset(&sentinel, 0, sizeof(sentinel));
    snprintf(sentinel.ipv4_local, sizeof(sentinel.ipv4_local), "%s", SENTINEL_V4_LOCAL);
    snprintf(sentinel.ipv4_mapped, sizeof(sentinel.ipv4_mapped), "%s", SENTINEL_V4_MAPPED);
    sentinel.has_ipv4_nat = 1;
    sentinel.nat_type = NT_NAT_CONE;

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) fixture_die("nt_signaling_create 返回 NULL");
    if (nt_signaling_open(sig, url, "server", "cache-seed-test", &sentinel) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h）");
    }

    dump_cache("②");
    verdict("② open 之后缓存 == 注册用的哨兵候选", cache_is_sentinel(NULL));

    /* ── ③ 通道 connect 之后：缓存**没被重新采集覆盖** ── */
    printf("\n③ nt_channel_connect() 之后：缓存仍是哨兵（通道侧采集被跳过）\n");

    nt_channel_config_t ch_cfg;
    memset(&ch_cfg, 0, sizeof(ch_cfg));
    ch_cfg.role = NT_ROLE_SERVER;
    ch_cfg.machine_id = "cache-seed-test";
    ch_cfg.borrowed_signaling = sig;

    nt_channel_t *ch = nt_channel_create(&ch_cfg);
    if (!ch) fixture_die("nt_channel_create 返回 NULL");

    int conn_ret = nt_channel_connect(ch);
    printf("    nt_channel_connect → %d\n", conn_ret);
    dump_cache("③");

    nt_candidates_t after;
    memset(&after, 0, sizeof(after));
    int still_sentinel = (conn_ret == NT_OK) && cache_is_sentinel(&after);

    if (!still_sentinel && conn_ret == NT_OK) {
        printf("    通道侧重新采集了候选：哨兵被覆盖成 ipv4_local=\"%s\" "
               "ipv4_mapped=\"%s\" has_ipv4_nat=%d。\n"
               "    ⇒ 冷启关键路径上多付一次 STUN 采集（ST-23 要修的正是这一条）。\n",
               after.ipv4_local, after.ipv4_mapped, after.has_ipv4_nat);
    }
    verdict("③ connect 未重新采集（哨兵原样保留）", still_sentinel);

    /* ── 收尾：先断开客户端，脚本线程才读得到 EOF 并退出 ── */
    nt_channel_destroy(ch);           /* borrowed signaling ⇒ 不碰 sig */
    nt_signaling_disconnect(sig);

    uint32_t t0 = pal_get_tick_ms();
    while (!sc.finished) {
        if (pal_get_tick_ms() - t0 > 10000) {
            printf("    ⏱[卡住] 夹具服务端线程 10 s 未收工，放弃等待\n");
            break;
        }
        pal_sleep_ms(20);
    }
    if (sc.finished) pal_thread_join(&srv_th);
    mock_ws_close(&srv);

    nt_cleanup();

    printf("\n%s（%d 项失败）\n", g_fails == 0 ? "全部通过" : "有失败", g_fails);
    return g_fails == 0 ? 0 : 1;
}
