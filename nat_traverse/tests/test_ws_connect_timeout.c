/*
 * test_ws_connect_timeout.c - SB-05：建连三段必须有界（2026-10-29）
 *
 * 出处：`docs/串流启动优化方案.md` §5 的 SB-05。用户 2026-10-29 定的预算：
 * 解析 / connect / 握手各 **5 s**。
 *
 * 被测的事实
 * ──────────
 * `ws_connect()` 原来是三段**全无超时**：
 *   · `getaddrinfo()`  —— 系统解析器说了算；
 *   · `connect()`      —— Windows 默认 ≈21 s（重试可到 ~75 s）；
 *   · HTTP 升级的 `recv()` —— 对端接受 TCP 却不回 101 时**永久**阻塞。
 * 而 `nt_signaling_open()` 是 `catcher_start()` 的第一步，`nt_heartbeat_stop()`
 * 又可能 join 在一个正卡在重连里的线程上 ⇒ `catcher_start()` /
 * `catcher_destroy()` 都可能永不返回。
 *
 * 用例（互为对照）
 * ────────────────
 *   ① 主判据：服务端**只 listen、不 accept**（TCP 三次握手会成功、进入 backlog，
 *      但永远不会回 101）⇒ `nt_signaling_open()` 必须在 **5 s 量级**内返回失败。
 *      🔴 撤销修复（握手读回裸 `recv`）⇒ 本用例**永久挂住**（这正是缺陷形态）。
 *   ② 对照：夹具完整握手 ⇒ 必须成功且**远快于** 5 s ——
 *      没有这一条，①可能只是"连接永远失败"。
 *
 * ⚠️ 不依赖公网；①也不依赖"黑洞地址"这种环境相关的东西。
 */
#include "nat_traverse.h"
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define OPEN_BUDGET_MS   8000u   /* 上限：5 s 超时 + 启动/调度余量 */
#define OPEN_MIN_MS      4000u   /* 下限：要真的等过，不能是"立即失败" */
#define FAST_MS          2000u   /* ② 对照：正常握手必须显著更快 */

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-60s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 只 listen 不 accept ⇒ 握手超时必须是"有界的失败"
 * ══════════════════════════════════════════════════════════════════════ */
static int case_silent_server(void) {
    printf("\n① 服务端接受 TCP 但永不回 101 ⇒ open 必须在 5 s 量级失败\n");

    mock_ws_t srv;
    memset(&srv, 0, sizeof(srv));
    if (mock_ws_listen(&srv) != 0) {
        printf("    [夹具故障] mock_ws_listen 失败\n");
        exit(3);
    }
    char url[64];
    mock_ws_url(&srv, url, sizeof(url));

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) { printf("    [夹具故障] create 失败\n"); exit(3); }

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_open(sig, url, "client", "ws-timeout-test", &local);
    uint32_t elapsed = pal_get_tick_ms() - t0;

    printf("    nt_signaling_open → %d，耗时 %u ms（预算 %u ms）\n", ret, elapsed, OPEN_BUDGET_MS);

    int ok_fail = (ret != NT_OK);
    int ok_bound = (elapsed >= OPEN_MIN_MS) && (elapsed <= OPEN_BUDGET_MS);

    if (!ok_fail || !ok_bound) {
        printf("    ── 失败归因 ──\n");
        if (ret == NT_OK) {
            printf("    没 accept 的连接竟然「成功」了？夹具或实现有别的分支。\n");
        } else if (elapsed < OPEN_MIN_MS) {
            printf("    失败得太快（%u ms）—— 说明没走到「等 101」那一步，\n"
                   "    本用例没测到握手超时。检查夹具是否真的 listen 了。\n", elapsed);
        } else {
            printf("    超过预算（%u ms）—— 握手读仍是无界阻塞（SB-05）。\n", elapsed);
        }
    }

    verdict("①a 返回失败（没有把未完成握手的连接当成功）", ok_fail);
    verdict("①b 耗时落在 [4 s, 8 s]（有界，且确实等过）", ok_bound);

    nt_signaling_disconnect(sig);
    mock_ws_close(&srv);
    return (ok_fail && ok_bound) ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 对照：完整握手必须成功且很快
 * ══════════════════════════════════════════════════════════════════════ */
static int case_normal_path(void) {
    printf("\n② 对照：夹具完整握手 ⇒ open 成功且远快于 5 s\n");

    mock_ws_t         srv;
    mock_ws_script_t  sc;
    pal_thread_t      th;
    memset(&srv, 0, sizeof(srv));
    memset(&sc, 0, sizeof(sc));

    if (mock_ws_listen(&srv) != 0) { printf("    [夹具故障] listen 失败\n"); exit(3); }
    static const char *const script[] = { NULL };
    sc.srv = &srv;
    sc.script = script;
    if (mock_ws_run_script(&sc, &th) != 0) { printf("    [夹具故障] run_script 失败\n"); exit(3); }

    char url[64];
    mock_ws_url(&srv, url, sizeof(url));

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) { printf("    [夹具故障] create 失败\n"); exit(3); }
    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_open(sig, url, "client", "ws-normal-test", &local);
    uint32_t elapsed = pal_get_tick_ms() - t0;
    printf("    nt_signaling_open → %d，耗时 %u ms\n", ret, elapsed);

    int ok = (ret == NT_OK) && (elapsed < FAST_MS);
    verdict("② 正常握手成功，且耗时 < 2 s（①不是「永远失败」）", ok);

    nt_signaling_disconnect(sig);
    uint32_t t1 = pal_get_tick_ms();
    while (!sc.finished && pal_get_tick_ms() - t1 < 10000) pal_sleep_ms(20);
    if (sc.finished) pal_thread_join(&th);
    mock_ws_close(&srv);
    return ok ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 建连三段有界（SB-05）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_silent_server();
    case_normal_path();

    pal_cleanup();

    printf("\n结果：%s（失败 %d 条）\n", g_fails ? "FAIL" : "PASS", g_fails);
    return g_fails ? 1 : 0;
}
