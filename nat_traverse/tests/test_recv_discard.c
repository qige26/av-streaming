/*
 * test_recv_discard.c —— 会话停掉之后，收包必须"排空 + 丢弃"
 *
 * 被测的事实（`ice_agent.c` 的三处）：
 *   · `nt_connection_set_recv_discard(conn, 1)` —— 置位时**排空队列**；
 *   · `on_recv()`                              —— 置位期间到达的报文**直接丢**；
 *   · `nt_recv()`                              —— 谁开始收，谁就把它**复位**。
 *
 * 🔴 **为什么要有它**（不是"少做一次 memcpy"那种小事）：
 * ICE 隧道是**刻意保活**的（`channel: ← READY (stream stopped, ICE tunnels kept
 * alive)`，给 `session_resume` 用），所以一段会话结束后对端仍会持续发过来。
 * 改之前**全仓没有任何一处清空过这个队列**（判据：`grep 'recv_head\s*=' src/*.c`
 * 只有初始化、入队、出队三处），于是：
 *   ① 队列被灌满 2048 条，之后每丢一条最旧的打一行 `ICE recv queue FULL`；
 *   ② **留在队列里的那 2048 条是上一段会话的残留** —— 下一段复用同一条隧道时，
 *      `nt_recv` 会把它们当成本段的报文交出去。**②才是要修的那个。**
 *
 * 四个用例，②③④ 是成对的，缺一个就没有区分力：
 *   ① 夹具自检：回环 ICE 对建得起来。
 *   ② 对照：置位**之前**，发 3 条收得到 —— 证明这条收发路径本来是通的。
 *   ③ 主判据：先攒 3 条（**故意留在队列里**）→ 置位 → 再发 3 条 → `nt_recv`
 *      必须**一条都拿不到**。这一步同时钉住两半：残留被排空（那 3 条）+ 新到的被丢（这 3 条）。
 *      少了"先攒 3 条"就只测到后半；少了"再发 3 条"就只测到前半。
 *   ④ 恢复：`nt_recv` 复位之后，新报文必须收得到 —— 否则"丢弃"就变成了"永久瘫掉"，
 *      而那会让 `session_resume` 的下一次 RTSP 握手全废。
 *
 * ⚠️ 本用例**不**依赖任何私有钩子：回环上用 `nt_send` / `nt_recv` 就能走到
 *    `on_recv()`，与 test_recv_truncation.c 同一套路。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：裸 ICE 原语已移入内部头。**必须显式包含** —— 漏了它 MSVC 按
 * "隐式 int 声明"（C4013）放行，指针返回值被截成 int，症状是段错误而不是编译错误。 */
#include "nt_api_internal.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define PAUSE_MS(ms) Sleep(ms)
#else
#include <unistd.h>
#define PAUSE_MS(ms) usleep((ms) * 1000)
#endif

#define CONNECT_TIMEOUT_MS 5000
#define SETTLE_MS           400   /* 回环 UDP 落地 + 回调跑完的宽限 */

static int g_fails;

/* ── 夹具：一对真的回环 ICE 连接（只用公开 API） ──
 * 与 test_recv_truncation.c / tools/nat_test 的 run_loopback() 同形。 */
static int make_pair(nt_connection_t **out_a, nt_connection_t **out_b) {
    nt_connection_t *a = NULL, *b = NULL;
    char sdp[4096];
    int why = 0;

    do {
        a = nt_create_connection();
        if (!a) { why = __LINE__; break; }
        if (nt_gather_connection_candidates(a) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_gathering_done(a, 5000) != NT_OK) { why = __LINE__; break; }
        if (nt_get_local_description(a, sdp, sizeof(sdp)) != NT_OK) { why = __LINE__; break; }

        b = nt_connect_no_gather();
        if (!b) { why = __LINE__; break; }
        if (nt_set_remote_description(b, sdp) != NT_OK) { why = __LINE__; break; }
        if (nt_gather_connection_candidates(b) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_gathering_done(b, 5000) != NT_OK) { why = __LINE__; break; }
        if (nt_get_local_description(b, sdp, sizeof(sdp)) != NT_OK) { why = __LINE__; break; }
        if (nt_set_remote_description(a, sdp) != NT_OK) { why = __LINE__; break; }

        nt_set_remote_gathering_done(a);
        nt_set_remote_gathering_done(b);

        if (nt_wait_connected(a, CONNECT_TIMEOUT_MS) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_connected(b, CONNECT_TIMEOUT_MS) != NT_OK) { why = __LINE__; break; }
    } while (0);

    if (why) {
        printf("    ✗ 回环对没搭起来（卡在第 %d 行对应的那一步）\n", why);
        if (a) nt_disconnect(a);
        if (b) nt_disconnect(b);
        return -1;
    }
    *out_a = a;
    *out_b = b;
    return 0;
}

/* 发 n 条同内容的报文 */
static void send_n(nt_connection_t *a, char byte, int n) {
    char payload[32];
    memset(payload, byte, sizeof(payload));
    for (int i = 0; i < n; i++) {
        nt_send(a, payload, sizeof(payload), NULL);
    }
}

/* 一直收到收不到为止（用来把在飞的报文清干净） */
static void drain(nt_connection_t *b) {
    char rx[256];
    for (int i = 0; i < 64; i++) {
        if (nt_recv(b, rx, sizeof(rx), 0) <= 0) {
            break;
        }
    }
}

/* ── 用例 ①：夹具自检 ── */
static int case_pair_selfcheck(void) {
    printf("  ① 夹具自检：回环 ICE 对建得起来\n");
    nt_connection_t *a = NULL, *b = NULL;
    int fails = 0;

    if (make_pair(&a, &b) != 0) {
        fails++;
    } else {
        printf("    ✓ 双方 nt_wait_connected 都成功\n");
    }

    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ②：对照 —— 置位之前收得到 ── */
static int case_baseline_delivers(void) {
    printf("  ② 对照：置位**之前**，3 条都收得到\n");
    nt_connection_t *a = NULL, *b = NULL;
    char rx[256];
    int got = 0, fails = 0;

    if (make_pair(&a, &b) != 0) { fails++; goto done; }
    send_n(a, 'A', 3);
    PAUSE_MS(SETTLE_MS);
    for (int i = 0; i < 3; i++) {
        if (nt_recv(b, rx, sizeof(rx), 1000) > 0) got++;
    }
    printf("    %s 期望 3 条，实到 %d 条\n", got == 3 ? "✓" : "✗", got);
    if (got != 3) fails++;

done:
    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ③：主判据 —— 置位之后，残留与新到的都拿不到 ── */
static int case_discard_flushes_and_drops(void) {
    printf("  ③ 主判据：置位后，队列里的残留 + 之后新到的，一条都拿不到\n");
    nt_connection_t *a = NULL, *b = NULL;
    char rx[256];
    int fails = 0, rc;

    if (make_pair(&a, &b) != 0) { fails++; goto done; }

    /* 先把 3 条**故意留在队列里**（不取）—— 这是"残留"那一半 */
    send_n(a, 'B', 3);
    PAUSE_MS(SETTLE_MS);

    /* 置位：应当把上面那 3 条排空 */
    nt_connection_set_recv_discard(b, 1);

    /* 再发 3 条 —— 这是"置位期间新到的"那一半，应当被直接丢掉 */
    send_n(a, 'B', 3);
    PAUSE_MS(SETTLE_MS);

    rc = nt_recv(b, rx, sizeof(rx), 0);
    printf("    %s nt_recv 返回 %d（期望 0 = 一条都没有）\n", rc == 0 ? "✓" : "✗", rc);
    if (rc != 0) fails++;

done:
    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ④：恢复 —— 有人来收之后，新报文必须收得到 ── */
static int case_recv_resumes(void) {
    printf("  ④ 恢复：nt_recv 之后（标志被清），新报文收得到\n");
    nt_connection_t *a = NULL, *b = NULL;
    char rx[256];
    int fails = 0, rc;

    if (make_pair(&a, &b) != 0) { fails++; goto done; }

    nt_connection_set_recv_discard(b, 1);
    /* 这一下既断言"丢弃态下什么都不给"，也是**复位动作本身**（实现约定：
     * 谁开始收，谁就复位）。 */
    rc = nt_recv(b, rx, sizeof(rx), 0);
    if (rc != 0) {
        printf("    ✗ 丢弃态下竟然收到了 %d 字节\n", rc);
        fails++;
    }
    PAUSE_MS(SETTLE_MS);
    drain(b);   /* 清掉在飞的旧报文，免得把它当成下面那批 */

    send_n(a, 'C', 3);
    PAUSE_MS(SETTLE_MS);
    rc = nt_recv(b, rx, sizeof(rx), 1000);
    printf("    %s 复位后收到 %d 字节，首字节 0x%02X（期望 >0 且 = 0x43 'C'）\n",
           (rc > 0 && (unsigned char)rx[0] == 'C') ? "✓" : "✗", rc,
           rc > 0 ? (unsigned char)rx[0] : 0);
    if (!(rc > 0 && (unsigned char)rx[0] == 'C')) fails++;

done:
    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

int main(void) {
    printf("test_recv_discard —— 会话停掉后必须\"排空 + 丢弃\"\n");

    /* nt_init 是进程级的，裸 ICE 原语 (nt_create_connection 一族) 也要求先初始化。
     * 漏了它的症状是回环对**建不起来**（wait_connected 失败），而不是编译错。 */
    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (nt_init(&cfg) != NT_OK) {
        fprintf(stderr, "nt_init failed\n");
        return 1;
    }

    g_fails += case_pair_selfcheck();
    g_fails += case_baseline_delivers();
    g_fails += case_discard_flushes_and_drops();
    g_fails += case_recv_resumes();
    printf(g_fails ? "\n共 %d 项失败\n" : "\n全部通过\n", g_fails);
    return g_fails ? 1 : 0;
}
