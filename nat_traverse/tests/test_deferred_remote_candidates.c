/*
 * test_deferred_remote_candidates.c —— SO-02：把"应用对端 SDP"拆成两步
 *
 * 被测的事实（`ice_agent.c`）：
 *   · `nt_sdp_metadata_only()` 只丢掉 `a=candidate:` 与 `a=end-of-candidates`
 *     行，其它行**逐字保留**；
 *   · `nt_set_remote_description_metadata()` + `nt_gather_connection_candidates()`
 *     + `nt_add_remote_candidates()` 的组合，与一次性的 `nt_set_remote_description()`
 *     建出**同样能连通**的 ICE 对。
 *
 * 🔴 **为什么要有它**（不是"重构一下更优雅"）：
 * libjuice 在 `juice_set_remote_description` 里就为每个对端候选建 pair 并 unfreeze
 * （开始连通性检查），而这些检查与 STUN/TURN 的 gather 请求共用同一条 50 ms
 * pacing 队列 —— 于是 answerer 的 srflx/relay 候选被挤到 200–250 ms 后才发出。
 * 实测（本机回环）：先 set_remote 再 gather = 250 ms；先 gather 再 set_remote = 62 ms。
 * 但 answerer 不能先 gather（libjuice 在角色未知时假定 controlling）。
 * ⇒ 先只应用 ufrag/pwd，gather 完再把候选补上。
 *
 * 这个拆分的**两个失效面**，分别由下面的用例钉住：
 *   ① 字符串件把不该删的行删了 / 该删的没删（→ 对端 ufrag 丢了，握手直接失败）；
 *   ② 候选补上之后连不通（→ 功能回归，而且只在真机上才看得见）。
 *
 * ⚠️ 本用例只用内部头里的原语（与 test_recv_discard.c 同一套路），不依赖私有钩子。
 */
#include "nat_traverse.h"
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
#define SETTLE_MS           400

static const char kSdpWithCandidates[] =
    "v=0\r\n"
    "o=- 1 1 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=ice-ufrag:abcd\r\n"
    "a=ice-pwd:secretsecretsecretsecret\r\n"
    "a=candidate:1 1 UDP 2114977791 192.168.0.107 5000 typ host\r\n"
    "a=candidate:2 1 UDP 1678769919 1.2.3.4 6000 typ srflx raddr 0.0.0.0 rport 0\r\n"
    "a=end-of-candidates\r\n";

static const char kSdpWithoutCandidates[] =
    "v=0\r\n"
    "o=- 1 1 IN IP4 127.0.0.1\r\n"
    "s=-\r\n"
    "t=0 0\r\n"
    "a=ice-ufrag:abcd\r\n"
    "a=ice-pwd:secretsecretsecretsecret\r\n";

/* ── 用例 ①：只删候选行，其它逐字保留 ── */
static int case_strip_only_candidates(void) {
    printf("  ① 字符串件：候选行被删掉，其余行逐字保留\n");
    char out[1024];
    int fails = 0;

    int rc = nt_sdp_metadata_only(kSdpWithCandidates, out, sizeof(out));
    printf("    %s 返回值 %d（期望 %d）\n", rc == NT_OK ? "✓" : "✗", rc, NT_OK);
    if (rc != NT_OK) fails++;

    int same = (strcmp(out, kSdpWithoutCandidates) == 0);
    printf("    %s 输出与期望逐字一致（ufrag/pwd 都在；candidate 与 end-of-candidates 一条不剩）\n",
           same ? "✓" : "✗");
    if (!same) {
        printf("      实际：\n%s\n", out);
        fails++;
    }

    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ②：缓冲区不够必须报错（不能截断成半份 SDP） ── */
static int case_overflow_is_error(void) {
    printf("  ② 缓冲区差一个字节 ⇒ NT_ERR_INVALID（不允许截断）\n");
    char out[1024];
    int fails = 0;

    size_t need = strlen(kSdpWithoutCandidates) + 1;
    int rc = nt_sdp_metadata_only(kSdpWithCandidates, out, need - 1);
    printf("    %s 返回值 %d（期望 %d）\n", rc == NT_ERR_INVALID ? "✓" : "✗", rc, NT_ERR_INVALID);
    if (rc != NT_ERR_INVALID) fails++;

    /* 正对照：刚好够就必须成功 —— 否则上面那条可能只是"永远失败"。 */
    rc = nt_sdp_metadata_only(kSdpWithCandidates, out, need);
    printf("    %s 刚好够的缓冲区返回 %d（期望 %d）\n",
           rc == NT_OK ? "✓" : "✗", rc, NT_OK);
    if (rc != NT_OK) fails++;

    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ③：没有候选行的 SDP 原样复制 ── */
static int case_no_candidates_passthrough(void) {
    printf("  ③ 没有候选行 ⇒ 原样复制（字节级）\n");
    char out[1024];
    int fails = 0;

    int rc = nt_sdp_metadata_only(kSdpWithoutCandidates, out, sizeof(out));
    int same = (rc == NT_OK && strcmp(out, kSdpWithoutCandidates) == 0);
    printf("    %s rc=%d，内容一致=%d\n", same ? "✓" : "✗", rc, same);
    if (!same) fails++;

    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ── 用例 ④：拆分路径必须建出可用的 ICE 对（双向收发） ── */
static int case_deferred_pair_connects(void) {
    printf("  ④ 端到端：answerer 走「元数据 → gather → 补候选」，双向收发通\n");
    nt_connection_t *a = NULL, *b = NULL;
    char sdp[4096];
    char rx[64];
    int fails = 0, why = 0;

    do {
        /* offerer：与生产路径完全一致 */
        a = nt_create_connection();
        if (!a) { why = __LINE__; break; }
        if (nt_gather_connection_candidates(a) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_gathering_done(a, 5000) != NT_OK) { why = __LINE__; break; }
        if (nt_get_local_description(a, sdp, sizeof(sdp)) != NT_OK) { why = __LINE__; break; }

        /* answerer：SO-02 的四步 */
        b = nt_connect_no_gather();
        if (!b) { why = __LINE__; break; }
        if (nt_set_remote_description_metadata(b, sdp) != NT_OK) { why = __LINE__; break; }
        if (nt_gather_connection_candidates(b) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_gathering_done(b, 5000) != NT_OK) { why = __LINE__; break; }
        if (nt_add_remote_candidates(b, sdp) != NT_OK) { why = __LINE__; break; }
        if (nt_get_local_description(b, sdp, sizeof(sdp)) != NT_OK) { why = __LINE__; break; }

        if (nt_set_remote_description(a, sdp) != NT_OK) { why = __LINE__; break; }
        nt_set_remote_gathering_done(a);
        nt_set_remote_gathering_done(b);

        if (nt_wait_connected(a, CONNECT_TIMEOUT_MS) != NT_OK) { why = __LINE__; break; }
        if (nt_wait_connected(b, CONNECT_TIMEOUT_MS) != NT_OK) { why = __LINE__; break; }

        /* 双向各发一条 —— 只"连上"不够，数据面必须真的通 */
        if (nt_send(a, "ping", 4, NULL) != NT_OK) { why = __LINE__; break; }
        if (nt_send(b, "pong", 4, NULL) != NT_OK) { why = __LINE__; break; }
        PAUSE_MS(SETTLE_MS);
        int got_a = nt_recv(a, rx, sizeof(rx), 1000);
        int got_b = nt_recv(b, rx, sizeof(rx), 1000);
        printf("    %s a→b=%d 字节，b→a=%d 字节\n",
               (got_b == 4 && got_a == 4) ? "✓" : "✗", got_b, got_a);
        if (got_a != 4 || got_b != 4) { why = __LINE__; break; }
    } while (0);

    if (why) {
        printf("    ✗ 卡在第 %d 行对应的那一步\n", why);
        fails++;
    }

    if (a) nt_disconnect(a);
    if (b) nt_disconnect(b);
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

int main(void) {
    int fails = 0;
    printf("test_deferred_remote_candidates\n");

    /* 裸 ICE 原语要求先 nt_init（与 test_recv_discard.c 同一条说明：
     * 漏了它的症状是回环对建不起来，而不是编译错）。 */
    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    if (nt_init(&cfg) != NT_OK) {
        fprintf(stderr, "nt_init failed\n");
        return 1;
    }

    fails += case_strip_only_candidates();
    fails += case_overflow_is_error();
    fails += case_no_candidates_passthrough();
    fails += case_deferred_pair_connects();

    if (fails) {
        printf("结果：%d 条失败\n", fails);
    } else {
        printf("结果：全部通过\n");
    }
    return fails;
}
