/*
 * test_candidate_nat_type.c - NAT 类型判定：判不了的时候要**不下结论**
 *
 * 被测缺陷（T-16，两处：candidate.c 的 gather_stun 与 nt_stun_probe）：
 *   没有配第二个 STUN 服务器时，代码退化成「用同一个服务器再探一次」，
 *   然后比较两次的 mapped 地址 —— 而 stun_probe_once() **每次新建 agent**，
 *   也就是每次换一个本地端口 ⇒ 换一个 NAT 映射 ⇒ `mapped1 != mapped2` **恒成立**，
 *   于是只要 UDP 通，nat_type 恒为 SYMMETRIC。这不是"判错"，是**没资格判**：
 *   比较只有在本地端口固定时才有意义（同仓的 nat_detect.c 把这条写下来了）。
 *
 * 判据（每一条都能在**离线**下判定 —— 夹具是本机的一个 UDP 端点）：
 *   ① 没配 server2 ⇒ nat_type = NT_NAT_NONE，但 srflx **照样采到**（不是把采集也一起关了）
 *   ② nt_stun_probe 那处同理
 *   ③ 对照：显式把同一个服务器填进 server2 ⇒ 复现旧行为（SYMMETRIC）
 *      —— 这一条的作用是证明 ① 的断言**能**区分 NONE 与 SYMMETRIC，
 *         同时把"为什么旧写法必然假阳性"钉成可复跑的事实，而不是注释里的一句话
 *   ④ 服务器不可达 ⇒ UDP_BLOCKED（短路仍在，不会因为探不到就默认成别的）
 *
 * ⚠️ 每个用例都走 `done:` 收口。为什么非要这样：夹具是个**裸套接字 + 线程**，
 *    而 `nt_cleanup()` 会 `WSACleanup()`。断言一旦提前 return，夹具就留在了
 *    Winsock 被拆掉之后的世界里 —— 实测后果是**下一个用例直接段错误**，
 *    于是真正失败的用例只剩一行、其余的连跑都跑不到。宁可啰嗦。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：nt_stun_probe / nt_mapped_addr_t 已移入内部头（同 test_stun.c）。 */
#include "nt_api_internal.h"
#include "mock_stun_server.h"

#include <stdio.h>
#include <string.h>

/* 每个用例都有自己的 fails，`done:` 只按它报本条 —— 用一个累计计数会让
 * 「第一个用例失败之后每一条都跟着报 FAIL」，把真正的失败淹掉。 */
#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            fails++; \
            goto done; \
        } \
    } while (0)

static const char *nat_type_name(nt_nat_type_t t) {
    switch (t) {
    case NT_NAT_NONE:        return "NONE";
    case NT_NAT_CONE:        return "CONE";
    case NT_NAT_SYMMETRIC:   return "SYMMETRIC";
    case NT_NAT_UDP_BLOCKED: return "UDP_BLOCKED";
    default:                 return "UNKNOWN";
    }
}

static int mapped_is_mock(const char *addr) {
    char prefix[32];
    snprintf(prefix, sizeof(prefix), MOCK_STUN_MAPPED_IP ":");
    return strncmp(addr, prefix, strlen(prefix)) == 0;
}

/* 夹具自检：这个端点真的能被当成 STUN 服务器用 —— 否则下面所有断言都没意义。 */
static int case_control_fixture(void) {
    int fails = 0;
    printf("\n(A) 夹具自检：mock STUN 可达 ⇒ 应当采到 srflx\n");

    char srv[64];
    mock_stun_server_t *stun = mock_stun_start(0, srv, sizeof(srv));
    nt_candidates_t c;
    memset(&c, 0, sizeof(c));

    CHECK(stun != NULL, "mock_stun_start failed");
    printf("    mock STUN: %s\n", srv);

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server = srv;
    CHECK(nt_init(&cfg) == NT_OK, "nt_init failed");
    CHECK(nt_gather_candidates(&c) == NT_OK, "nt_gather_candidates failed");
    printf("    mapped=%s has_ipv4_nat=%d nat_type=%s\n",
           c.ipv4_mapped, c.has_ipv4_nat, nat_type_name(c.nat_type));

    CHECK(c.has_ipv4_nat == 1, "fixture unreachable: no srflx gathered at all");
    CHECK(mapped_is_mock(c.ipv4_mapped), "mapped address should be the mock's answer");
    CHECK(mock_stun_request_count(stun) >= 1, "mock should have seen a Binding request");

done:
    mock_stun_stop(stun);   /* 先停夹具：nt_cleanup() 会 WSACleanup() */
    nt_cleanup();
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ① gather_stun：没配 server2 ⇒ 不下结论，但 srflx 必须还在 */
static int case_gather_no_server2(void) {
    int fails = 0;
    printf("\n① gather_stun：只配一个 STUN ⇒ nat_type 应为 NONE（不是 SYMMETRIC）\n");

    char srv[64];
    mock_stun_server_t *stun = mock_stun_start(0, srv, sizeof(srv));
    nt_candidates_t c;
    memset(&c, 0, sizeof(c));

    CHECK(stun != NULL, "mock_stun_start failed");

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server  = srv;
    cfg.stun_server2 = NULL;            /* ← 本条的全部前提 */
    CHECK(nt_init(&cfg) == NT_OK, "nt_init failed");
    CHECK(nt_gather_candidates(&c) == NT_OK, "nt_gather_candidates failed");
    printf("    server1=%s server2=(null)\n    mapped=%s nat_type=%s\n",
           srv, c.ipv4_mapped, nat_type_name(c.nat_type));

    /* 关键断言：不下结论 */
    CHECK(c.nat_type == NT_NAT_NONE,
          "no second server => must claim nothing (NT_NAT_NONE)");
    /* 但采集本身不能被一起关掉 —— 修 T-16 很容易顺手把 srflx 也腰斩 */
    CHECK(c.has_ipv4_nat == 1, "srflx must still be gathered from server 1");
    CHECK(mapped_is_mock(c.ipv4_mapped), "ipv4_mapped should hold server 1's answer");
    /* 只有一个服务器 ⇒ 只该探一次；旧写法会探两次 */
    CHECK(mock_stun_request_count(stun) == 1,
          "exactly one probe: no second server, so nothing to compare against");

done:
    mock_stun_stop(stun);
    nt_cleanup();
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ② nt_stun_probe：同一个缺陷的第二处 */
static int case_stun_probe_no_server2(void) {
    int fails = 0;
    printf("\n② nt_stun_probe：只配一个 STUN ⇒ nat_type 应为 NONE\n");

    char srv[64];
    mock_stun_server_t *stun = mock_stun_start(0, srv, sizeof(srv));
    nt_mapped_addr_t m;
    memset(&m, 0, sizeof(m));

    CHECK(stun != NULL, "mock_stun_start failed");

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server  = srv;
    cfg.stun_server2 = NULL;
    CHECK(nt_init(&cfg) == NT_OK, "nt_init failed");

    int ret = nt_stun_probe(srv, &m);
    printf("    ret=%d mapped=%s nat_type=%s\n", ret, m.mapped_addr, nat_type_name(m.nat_type));

    CHECK(ret == NT_OK, "nt_stun_probe should succeed against the mock");
    CHECK(mapped_is_mock(m.mapped_addr), "mapped_addr should hold the mock's answer");
    CHECK(m.nat_type == NT_NAT_NONE, "no second server => must claim nothing");
    CHECK(mock_stun_request_count(stun) == 1, "exactly one probe");

done:
    mock_stun_stop(stun);
    nt_cleanup();
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ③ 对照：显式把同一个服务器填两遍 ⇒ 复现旧行为。
 *
 * 这一条断言的是 SYMMETRIC —— 也就是修复前那条退化路径的产物。
 * 它存在的意义是证明 ①② 的断言**有区分力**：否则 ①② 可能只是"永远返回 NONE"。
 * 同时它把根因（每次探测换一个本地端口）变成可复跑的事实。 */
static int case_same_server_twice_is_false_positive(void) {
    int fails = 0;
    printf("\n③ 对照：同一个服务器填进 server1/server2 ⇒ 旧行为复现（SYMMETRIC）\n");

    char srv[64];
    mock_stun_server_t *stun = mock_stun_start(0, srv, sizeof(srv));
    nt_candidates_t c;
    memset(&c, 0, sizeof(c));

    CHECK(stun != NULL, "mock_stun_start failed");

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server  = srv;
    cfg.stun_server2 = srv;            /* ← 同一个地址：这正是旧代码的退化用法 */
    CHECK(nt_init(&cfg) == NT_OK, "nt_init failed");
    CHECK(nt_gather_candidates(&c) == NT_OK, "nt_gather_candidates failed");
    printf("    mapped1=%s mapped2=%s nat_type=%s\n",
           c.ipv4_mapped, c.ipv4_mapped2, nat_type_name(c.nat_type));

    /* 两次探测各自新建 agent ⇒ 源端口不同 ⇒ 夹具返回的映射端口必然不同 */
    CHECK(c.has_ipv4_nat == 1, "server 1 must answer");
    CHECK(c.ipv4_mapped2[0] != '\0', "server 2 (same endpoint) must answer too");
    CHECK(strcmp(c.ipv4_mapped, c.ipv4_mapped2) != 0,
          "two probes from different local ports get different mappings — always");
    CHECK(c.nat_type == NT_NAT_SYMMETRIC,
          "comparing two mappings from different local ports always says SYMMETRIC");
    /* 📌 2026-09-30 P1.5：这一条原本断言 `>= 3`，即「假 SYMMETRIC 会拖来
     * `nt_predict_port` 的三次阻塞探测」—— 那是这条退化路径的**代价**。
     * 端口预测特性已整体删除，代价随之消失 ⇒ **断言方向翻过来**：
     * 假结论还在（上面那条 CHECK），但**不该再有任何额外探测**。
     * 两条一起才说明删掉的是代价、不是判据。
     * 期望值 2 = 本用例显式配的两次 STUN 探测（server1 + server2），仅此而已。 */
    CHECK(mock_stun_request_count(stun) == 2,
          "the bogus SYMMETRIC must NO LONGER drag in port-prediction probes");

done:
    mock_stun_stop(stun);
    nt_cleanup();
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

/* ④ 服务器不可达 ⇒ UDP_BLOCKED（短路仍在） */
static int case_unreachable(void) {
    int fails = 0;
    printf("\n④ 服务器不可达 ⇒ UDP_BLOCKED（不会因为探不到就默认成别的）\n");

    nt_candidates_t c;
    memset(&c, 0, sizeof(c));
    mock_stun_server_t *stun = NULL;

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server  = "127.0.0.1:1";    /* 1 号端口上不会有 STUN 服务器 */
    cfg.stun_server2 = NULL;
    cfg.timeout_ms   = 3000;
    CHECK(nt_init(&cfg) == NT_OK, "nt_init failed");
    CHECK(nt_gather_candidates(&c) == NT_OK, "gather must not fail hard when STUN is down");
    printf("    mapped=%s has_ipv4_nat=%d nat_type=%s\n",
           c.ipv4_mapped[0] ? c.ipv4_mapped : "(none)",
           c.has_ipv4_nat, nat_type_name(c.nat_type));

    CHECK(c.nat_type == NT_NAT_UDP_BLOCKED, "unreachable STUN => UDP_BLOCKED");
    CHECK(c.has_ipv4_nat == 0, "no srflx when nothing answered");

done:
    mock_stun_stop(stun);
    nt_cleanup();
    printf(fails ? "  FAIL\n" : "  PASS\n");
    return fails;
}

int main(void) {
    printf("=== test_candidate_nat_type ===\n");

    int failed = 0;
    failed += case_control_fixture();
    failed += case_gather_no_server2();
    failed += case_stun_probe_no_server2();
    failed += case_same_server_twice_is_false_positive();
    failed += case_unreachable();

    printf("\nResults: %s (%d 个用例失败)\n",
           failed ? "FAILED" : "ALL PASSED", failed);
    return failed;
}
