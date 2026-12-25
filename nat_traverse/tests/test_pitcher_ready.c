/*
 * test_pitcher_ready.c - ST-22（2026-10-27）：pitcher 的就绪宣告与绝对截止
 *
 * 被测事实
 * ────────
 * 1. **能力位握手**（`signaling_client.c` 的 `signaling_do_connect_locked` +
 *    `json_build_register`）：
 *      · register_ack 带 `"ready_signal":true` ⇒ server 角色在
 *        `wait_candidates_locked` 里**先发** `pitcher_ready` 再进入阻塞读；
 *      · register_ack 不带该位（老 LC）⇒ **一个字节都不多发**；
 *      · client 角色（catcher）⇒ 永远不发。
 *
 *    🔴 第二条是"新 golden 不能把老 LC 弄坏"的判据：老 LC 的 dispatch 会把
 *    `pitcher_ready` 当未知类型回 `error(400)`，而那条 error 会被正在等候选的
 *    调用读成失败 ⇒ 通道每轮重建。
 *
 * 2. **绝对截止**（`recv_sdp_locked`）：原来的等待每读到一条消息就重新给满
 *    超时；心跳 ack 每 10s 一条 ⇒ 永不超时。本用例按 100ms 间隔推心跳 ack，
 *    断言 500ms 的 recv_sdp 在 ~500ms 返回 `NT_ERR_SDP_TIMEOUT`，而不是
 *    "最后一条 ack 之后再过 500ms"。
 *
 * 撤销对应实现 ⇒ ①②③ 或 ④ 变红。核对记录见提交说明。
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

#define ACK_WITH_READY \
    "{\"type\":\"register_ack\",\"session_ttl\":30,\"ready_signal\":true}"
#define ACK_OLD_STYLE \
    "{\"type\":\"register_ack\",\"session_ttl\":30}"

#define WAIT_TIMEOUT_MS 400

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-62s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

static const char *ret_name(int r) {
    switch (r) {
    case NT_OK:                    return "NT_OK";
    case NT_ERR_INVALID:           return "NT_ERR_INVALID";
    case NT_ERR_NETWORK:           return "NT_ERR_NETWORK";
    case NT_ERR_TIMEOUT:           return "NT_ERR_TIMEOUT";
    case NT_ERR_SDP_TIMEOUT:       return "NT_ERR_SDP_TIMEOUT";
    case NT_ERR_PEER_DISCONNECTED: return "NT_ERR_PEER_DISCONNECTED";
    default:                       return "?(其它)";
    }
}

/* ── 夹具 ── */

typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
    nt_channel_t    *ch;
} fixture_t;

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

/**
 * 起夹具：监听 → 服务端线程（回 ack + 推 script）→ 客户端 open → 建通道。
 *
 * role: NT_ROLE_SERVER 时用 machine_id="pc-test"；NT_ROLE_CLIENT 时用
 *       client_id="ch-ready-test"。通道**不调 nt_channel_connect** —— 与本仓库
 *       既有的 `test_channel_wait_push.c` 同一做法：两个 wait_connection 分支
 *       都只碰 signaling，connect（含候选采集）不是被测面。
 */
static void fixture_up(fixture_t *f, nt_session_role_t role,
                       const char *ack_json, const char *const *script,
                       uint32_t gap_ms, const char *capture_match) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.ack_json = ack_json;
    f->sc.gap_ms = gap_ms;
    f->sc.capture_match = capture_match;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    const char *role_str = (role == NT_ROLE_SERVER) ? "server" : "client";
    const char *id       = (role == NT_ROLE_SERVER) ? "pc-test" : "ch-ready-test";

    if (nt_signaling_open(f->sig, url, role_str, id, &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h）");
    }

    nt_channel_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.role = role;
    cfg.machine_id = "pc-test";       /* 两个角色都填上：只有 server 会用到 */
    cfg.client_id  = "ch-ready-test";
    cfg.borrowed_signaling = f->sig;

    f->ch = nt_channel_create(&cfg);
    if (!f->ch) fixture_die("nt_channel_create 返回 NULL");
}

/* 关夹具并**等 mock 线程收工**（捕获结果是它写的，不等它就是竞态判读）。 */
static void fixture_down(fixture_t *f) {
    if (f->ch)  nt_channel_destroy(f->ch);   /* borrowed signaling ⇒ 不碰 sig */
    if (f->sig) nt_signaling_disconnect(f->sig);

    uint32_t t0 = pal_get_tick_ms();
    while (!f->sc.finished) {
        if (pal_get_tick_ms() - t0 > 10000) {
            printf("    ⏱[卡住] 夹具服务端线程 10 s 未收工，放弃等待\n");
            break;
        }
        pal_sleep_ms(20);
    }
    if (f->sc.finished) pal_thread_join(&f->srv_th);
    mock_ws_close(&f->srv);
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 主判据：协调器声明支持 ⇒ server 必须发出 pitcher_ready
 * ══════════════════════════════════════════════════════════════════════ */
static int case_server_sends_ready(void) {
    printf("\n① ack 带 ready_signal:true ⇒ server 在等待前发 pitcher_ready\n");

    static const char *const script[] = { NULL };   /* 只等，不推会话 */
    fixture_t f;
    fixture_up(&f, NT_ROLE_SERVER, ACK_WITH_READY, script, 0, "pitcher_ready");

    int ret = nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    printf("    wait_connection → %s（%d ms 预算；本用例不看返回码）\n",
           ret_name(ret), WAIT_TIMEOUT_MS);

    fixture_down(&f);   /* 到这里 mock 线程已读完客户端发出的帧 */

    int ok = (f.sc.captured_len > 0)
          && strstr(f.sc.captured, "\"type\":\"pitcher_ready\"") != NULL
          && strstr(f.sc.captured, "\"machine_id\":\"pc-test\"") != NULL;
    if (!ok) {
        printf("    捕获到：%s\n",
               f.sc.captured_len > 0 ? f.sc.captured : "(无)");
        printf("    期望含 type=pitcher_ready 与 machine_id=pc-test。\n");
    }
    verdict("① server 声明就绪（含 machine_id）", ok);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 兼容：老协调器（ack 无该位）⇒ 一个 ready 都不发
 * ══════════════════════════════════════════════════════════════════════ */
static int case_old_coordinator_silent(void) {
    printf("\n② ack 不带 ready_signal（老 LC）⇒ server 不得发 pitcher_ready\n");

    static const char *const script[] = { NULL };
    fixture_t f;
    fixture_up(&f, NT_ROLE_SERVER, ACK_OLD_STYLE, script, 0, "pitcher_ready");

    (void)nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    fixture_down(&f);

    int ok = (f.sc.captured_len < 0);
    if (!ok) {
        printf("    捕获到：%s\n", f.sc.captured);
        printf("    老 LC 会把它当未知类型回 error(400) ⇒ 正在等候选的调用被打回。\n");
    }
    verdict("② 老 LC 下不新增任何报文", ok);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ client 角色（catcher）永远不发
 * ══════════════════════════════════════════════════════════════════════ */
static int case_client_never_sends(void) {
    printf("\n③ client 角色（即使 ack 支持）⇒ 不发 pitcher_ready\n");

    static const char *const script[] = { NULL };
    fixture_t f;
    fixture_up(&f, NT_ROLE_CLIENT, ACK_WITH_READY, script, 0, "pitcher_ready");

    (void)nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    fixture_down(&f);

    int ok = (f.sc.captured_len < 0);
    if (!ok) printf("    捕获到：%s（client 不该宣告就绪）\n", f.sc.captured);
    verdict("③ catcher 不参与该门控", ok);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ 绝对截止：心跳 ack 连续到达时，recv_sdp 也必须在预算内超时
 * ══════════════════════════════════════════════════════════════════════ */
#define ACK_GAP_MS       100
#define DEADLINE_BUDGET  500
#define DEADLINE_CEILING 1000   /* 旧行为 ≈ 10×100 + 500 = 1500ms */

static int case_absolute_deadline(void) {
    printf("\n④ 每 %d ms 一条 heartbeat_ack ⇒ recv_sdp(%d ms) 必须在预算内超时\n",
           ACK_GAP_MS, DEADLINE_BUDGET);

    /* 10 条 ack，间隔 100ms ⇒ 旧实现最后一次重置在 ~900ms，返回 ~1400ms。 */
    static const char *const script[] = {
        "{\"type\":\"heartbeat_ack\",\"timestamp\":1}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":2}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":3}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":4}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":5}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":6}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":7}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":8}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":9}",
        "{\"type\":\"heartbeat_ack\",\"timestamp\":10}",
        NULL
    };

    fixture_t f;
    fixture_up(&f, NT_ROLE_CLIENT, ACK_OLD_STYLE, script, ACK_GAP_MS, NULL);

    char sdp[2048];
    memset(sdp, 0, sizeof(sdp));
    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_recv_sdp(f.sig, sdp, sizeof(sdp), DEADLINE_BUDGET);
    uint32_t ms = pal_get_tick_ms() - t0;

    printf("    recv_sdp → %s（%u ms；预算 %d ms，上限 %d ms）\n",
           ret_name(ret), ms, DEADLINE_BUDGET, DEADLINE_CEILING);

    int ok = (ret == NT_ERR_SDP_TIMEOUT) && (ms >= DEADLINE_BUDGET - 150)
          && (ms < DEADLINE_CEILING);
    if (!ok && ret == NT_ERR_SDP_TIMEOUT) {
        printf("    返回码对，但耗时 %u ms：每读一条消息重新给满超时不会超过这个上限\n"
               "    （旧实现 ≈ %d ms）—— 绝对截止没生效。\n",
               ms, (10 * ACK_GAP_MS) + DEADLINE_BUDGET);
    }
    verdict("④ 消息流不断也不能把等待无限延长", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== ST-22: pitcher_ready 门控与绝对截止 ===\n");

    /* 🔴 必须：mock_ws_listen 用的是真 socket，Windows 下要 WSAStartup。
     *    漏了它的症状是 bind 失败 ⇒ 夹具直接报"端口耗尽"（2026-10-27 实测踩到）。 */
    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_server_sends_ready();
    case_old_coordinator_silent();
    case_client_never_sends();
    case_absolute_deadline();

    pal_cleanup();

    printf("\n%s（%d 项失败）\n", g_fails == 0 ? "全部通过" : "有失败", g_fails);
    return g_fails == 0 ? 0 : 1;
}
