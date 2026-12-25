/*
 * test_deferred_gather_client.c - SO-01b（2026-10-30）：client 的候选在 register 之后才采集
 *
 * 被测事实
 * ────────
 * client 角色传**空候选**调 `nt_signaling_open()` 时，实现约定是：
 *   ① 先用空候选发 `register`（client 的注册候选在协调器侧无人读取）；
 *   ② 等 `register_ack`，把它下发的 `stun_addr` 写进配置（SO-01）；
 *   ③ **然后**才采集 —— 于是这次采集用的是**协调器自己的 STUN**，
 *      而不是默认的 `stun.l.google.com`。
 *
 * 为什么值得一条用例：第一次打开串流的前 ~200 ms 就在第 ③ 步之前的那次采集里
 * （本机实测公网 STUN 187 ms；封 STUN 的环境 5 s）。这条判据把它钉在"用了哪个
 * STUN"上，而不是计时 —— 计时在 CI 上不可复现，而 STUN 端点可断言。
 *
 * 判据（离线，不需要公网）
 * ────────────────────────
 * 夹具：mock STUN（回编造的 `203.0.113.7`）+ mock WS（`register_ack` 里带
 * `stun_addr` = 那个 mock STUN 的地址）。
 *   · open 返回 NT_OK（空候选不会被拒）；
 *   · open 之后通道缓存被灌入**非空**候选（host 一定存在）；
 *   · `has_ipv4_nat=1` 且 `ipv4_mapped` 以 `203.0.113.7` 开头 ⇒ 采集问的是
 *     **ack 里那个 STUN**，不是默认公网 STUN；
 *   · mock STUN 的请求计数 ≥ 1。
 *
 * 撤销 `nt_signaling_open()` 里的懒采集分支（恢复"直接 seed 传入的候选"）⇒
 * 缓存是空的、mock STUN 计数为 0，第 ②③④ 条一起变红。
 */
#include "nat_traverse.h"
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "channel.h"
#include "pal/pal.h"
#include "mock_ws_server.h"
#include "mock_stun_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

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

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== SO-01b: client 的候选在 register_ack 之后才采集 ===\n");

    /* 空配置 ⇒ stun_server 走默认（公网），`g_stun_explicit` 为假 ⇒
     * ack 里的 `stun_addr` 会覆盖它。 */
    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (nt_init(&cfg) != NT_OK) {
        printf("nt_init 失败\n");
        return 2;
    }

    /* ── 夹具：mock STUN + mock WS（ack 带 stun_addr） ── */
    char stun_addr[64] = {0};
    mock_stun_server_t *stun = mock_stun_start(0, stun_addr, sizeof(stun_addr));
    if (!stun) fixture_die("mock_stun_start 失败");

    mock_ws_t srv;
    if (mock_ws_listen(&srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    char ack[256];
    snprintf(ack, sizeof(ack),
             "{\"type\":\"register_ack\",\"session_ttl\":30,\"stun_addr\":\"%s\"}",
             stun_addr);

    mock_ws_script_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.srv = &srv;
    sc.ack_json = ack;
    pal_thread_t srv_th;
    if (mock_ws_run_script(&sc, &srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&srv, url, sizeof(url));

    /* ── ① client + 空候选 ⇒ open 成功 ── */
    printf("\n① client + 空候选：open 成功（不要求预先采集）\n");

    nt_candidates_t empty;
    memset(&empty, 0, sizeof(empty));

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) fixture_die("nt_signaling_create 返回 NULL");

    int open_ret = nt_signaling_open(sig, url, "client", "deferred-gather-test", &empty);
    printf("    nt_signaling_open → %d\n", open_ret);
    verdict("① open 返回 NT_OK", open_ret == NT_OK);

    /* ── ② 缓存被灌入非空候选 ── */
    printf("\n② open 之后：通道缓存里是**采集出来**的候选（不是空）\n");

    nt_candidates_t cached;
    memset(&cached, 0, sizeof(cached));
    int valid = nt_channel_cache_peek(&cached);
    printf("    缓存：valid=%d ipv4_local=\"%s\" ipv4_mapped=\"%s\" has_ipv4_nat=%d\n",
           valid, cached.ipv4_local, cached.ipv4_mapped, cached.has_ipv4_nat);
    verdict("② 缓存 valid 且 ipv4_local 非空", valid == 1 && cached.ipv4_local[0] != '\0');

    /* ── ③ srflx 来自 ack 里那个 STUN（mock 的编造地址） ── */
    printf("\n③ 采集问的是 register_ack.stun_addr（mock STUN），不是默认公网 STUN\n");

    int srflx_ok = cached.has_ipv4_nat == 1 &&
                   strncmp(cached.ipv4_mapped, MOCK_STUN_MAPPED_IP,
                           strlen(MOCK_STUN_MAPPED_IP)) == 0;
    verdict("③ ipv4_mapped 以 mock STUN 的编造地址开头", srflx_ok);

    /* ── ④ mock STUN 真的被问过（旧行为下是 0） ── */
    int probes = mock_stun_request_count(stun);
    printf("    mock STUN 请求数 = %d\n", probes);
    verdict("④ mock STUN 至少被探测一次", probes >= 1);

    /* ── 收尾：先断开客户端，脚本线程才读得到 EOF 并退出 ── */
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

    /* 🔴 mock STUN 必须在 nt_cleanup() 之前停（它用裸套接字）。 */
    mock_stun_stop(stun);
    nt_cleanup();

    printf("\n%s（%d 项失败）\n", g_fails == 0 ? "全部通过" : "有失败", g_fails);
    return g_fails == 0 ? 0 : 1;
}
