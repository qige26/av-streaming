/*
 * test_pending_session_msg.c - SB-03：排空不得把"会话建立"消息当垃圾丢掉（2026-10-29）
 *
 * 出处与归属：`docs/串流启动优化方案.md` §5 的 SB-03；机制定性在 `docs/TODO.md`
 * §E 第 1 条（"第二个 catcher 连不上"）。
 *
 * 被测的事实
 * ──────────
 * `poll_events_locked` 是"读到就 free"的排空循环，而它挂在
 * `server_wait_connection` / `client_wait_connection` 的**入口**。于是
 * `session_assigned` / `candidates_exchange` / `session_resume` 只要在那一刻
 * 已经落到 socket 上，就会被当垃圾丢掉 —— 等待方随后等满超时，
 * 而协调器那边会话早就建好了。
 *
 * 用例（三条互为对照）
 * ────────────────────
 *   ① 主判据：服务端先推 `session_assigned`，客户端**先** `poll_events()`
 *      （= 进等待前的排空）⇒ 必须返回 `NT_SIG_EVENT_SESSION_PENDING`，
 *      且随后的 `nt_signaling_wait_candidates()` **立刻**返回 `NT_OK`，
 *      `session_id` / `conv_id` / 候选都解析正确。
 *      🔴 撤销修复（排空里删掉截获那段）⇒ 排空把它 free 掉 ⇒ 等待超时 ⇒ 变红。
 *   ② 只消费一次：①之后再等一次必须**超时** —— 槽不能被重复读出，
 *      否则同一场会话会被当成两次会话建立。
 *   ③ 白名单精度：排空时来的若是 `heartbeat_ack`（非会话消息）⇒
 *      `poll_events` 返回 `NT_SIG_EVENT_HEARTBEAT_ACK`（**不是** SESSION_PENDING），
 *      且随后的等待必须超时。没有这一条，①②可能只是"什么都当会话消息"。
 *
 * ⚠️ 不依赖公网与协调器。夹具是 `mock_ws_server.c`。
 */
#include "nat_traverse.h"
/* `nt_signaling_wait_candidates` / `NT_SIG_EVENT_*` 在内部头里（P1.5 起）。 */
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MSG_HEARTBEAT_ACK "{\"type\":\"heartbeat_ack\",\"timestamp\":1}"

/* 线格式与协调器一致（`coordinator/signaling.go` 的 SessionAssignedMsg）。 */
#define MSG_SESSION_ASSIGNED                                                    \
    "{\"type\":\"session_assigned\","                                           \
     "\"session_id\":\"sess-SB03\","                                            \
     "\"conv_id\":305419896,"                                                   \
     "\"candidates\":{"                                                         \
       "\"has_ipv6\":false,"                                                    \
       "\"ipv6_global\":\"\","                                                  \
       "\"ipv4_local\":\"192.0.2.9:47998\","                                    \
       "\"has_ipv4_nat\":true,"                                                 \
       "\"ipv4_mapped\":\"198.51.100.4:51234\","                                \
       "\"nat_type\":\"cone\","                                                 \
       "\"has_relay\":false,"                                                   \
       "\"relay_addr\":\"\""                                                    \
     "}}"

#define CONV_ID_WANTED   305419896u
#define WAIT_TIMEOUT_MS  400u
#define FAST_MS          200u   /* ① 的"立刻返回"判据 */

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-64s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
    int              srv_started;
} fixture_t;

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

static void fixture_up(fixture_t *f, const char *const *script) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    f->sc.srv = &f->srv;
    f->sc.script = script;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");
    f->srv_started = 1;

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "client", "sb03-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
}

static void fixture_down(fixture_t *f) {
    if (f->sig) nt_signaling_disconnect(f->sig);
    if (f->srv_started) {
        uint32_t t0 = pal_get_tick_ms();
        while (!f->sc.finished) {
            if (pal_get_tick_ms() - t0 > 10000) {
                printf("    ⏱[卡住] 夹具服务端线程 10 s 未收工，放弃等待\n");
                break;
            }
            pal_sleep_ms(20);
        }
        if (f->sc.finished) pal_thread_join(&f->srv_th);
    }
    mock_ws_close(&f->srv);
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 主判据：排空截获 + 下一次等待立刻取到
 * ══════════════════════════════════════════════════════════════════════ */
static int case_intercepted_then_consumed(void) {
    printf("\n① 排空时撞上 session_assigned ⇒ 存下来，下一次 wait_candidates 立刻取到\n");

    static const char *const script[] = { MSG_SESSION_ASSIGNED, NULL };
    fixture_t f;
    fixture_up(&f, script);

    /* 让那条报文真的落到 socket 上（不进等待、纯粹给它时间）。 */
    pal_sleep_ms(300);

    int ev = nt_signaling_poll_events(f.sig);
    printf("    poll_events → %d（期望 %d = NT_SIG_EVENT_SESSION_PENDING）\n",
           ev, NT_SIG_EVENT_SESSION_PENDING);
    int ok_ev = (ev == NT_SIG_EVENT_SESSION_PENDING);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    const char *session = NULL;

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &session, WAIT_TIMEOUT_MS, 0);
    uint32_t elapsed = pal_get_tick_ms() - t0;

    printf("    wait_candidates → %d，耗时 %u ms，session=%s，conv_id=0x%08X，ipv4_local=%s\n",
           ret, elapsed, session ? session : "(null)",
           (unsigned)nt_signaling_get_conv_id(f.sig), remote.ipv4_local);

    int ok_ret  = (ret == NT_OK);
    int ok_fast = (elapsed <= FAST_MS);
    int ok_text = (session != NULL) && (strcmp(session, "sess-SB03") == 0);
    int ok_conv = (nt_signaling_get_conv_id(f.sig) == CONV_ID_WANTED);
    int ok_cand = (strcmp(remote.ipv4_local, "192.0.2.9:47998") == 0);

    if (!ok_ret) {
        printf("    ── 失败归因 ──\n");
        printf("    会话消息在排空阶段被丢掉了（wait 等满 %u ms 超时）。\n"
               "    检查 poll_events_locked 里对 session_assigned / candidates_exchange /\n"
               "    session_resume 的截获分支（SB-03）。\n", WAIT_TIMEOUT_MS);
    }

    verdict("①a poll_events 报 SESSION_PENDING（不是静默丢弃）", ok_ev);
    verdict("①b 随后的 wait_candidates 返回 NT_OK", ok_ret);
    verdict("①c 立刻返回（没有等满超时）", ok_fast);
    verdict("①d session_id 解析正确", ok_text);
    verdict("①e conv_id 解析正确", ok_conv);
    verdict("①f 候选解析正确（不是空壳）", ok_cand);

    /* ② 槽只能消费一次 */
    printf("\n② 同一槽不得被重复读出（否则一场会话会被当成两次）\n");
    nt_candidates_t remote2;
    memset(&remote2, 0, sizeof(remote2));
    const char *session2 = NULL;
    uint32_t t1 = pal_get_tick_ms();
    int ret2 = nt_signaling_wait_candidates(f.sig, &remote2, &session2, 250, 0);
    uint32_t el2 = pal_get_tick_ms() - t1;
    printf("    第二次 wait → %d，耗时 %u ms（期望 NT_ERR_TIMEOUT）\n", ret2, el2);
    int ok_once = (ret2 == NT_ERR_TIMEOUT);
    verdict("② 第二次 wait 超时（槽已空）", ok_once);

    fixture_down(&f);
    return (ok_ev && ok_ret && ok_fast && ok_text && ok_conv && ok_cand && ok_once) ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ 白名单精度：非会话消息不得被当成会话消息
 * ══════════════════════════════════════════════════════════════════════ */
static int case_heartbeat_not_session(void) {
    printf("\n③ 排空时来的是 heartbeat_ack ⇒ 报 HEARTBEAT_ACK，且等待仍超时\n");

    static const char *const script[] = { MSG_HEARTBEAT_ACK, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);

    int ev = nt_signaling_poll_events(f.sig);
    printf("    poll_events → %d（期望 %d = NT_SIG_EVENT_HEARTBEAT_ACK）\n",
           ev, NT_SIG_EVENT_HEARTBEAT_ACK);
    int ok_ev = (ev == NT_SIG_EVENT_HEARTBEAT_ACK);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    const char *session = NULL;
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &session, 250, 0);
    printf("    wait_candidates → %d（期望 NT_ERR_TIMEOUT，且 session 仍为空）\n", ret);
    int ok_ret = (ret == NT_ERR_TIMEOUT) && (session == NULL);

    verdict("③a 非会话消息不被当成 SESSION_PENDING", ok_ev);
    verdict("③b 等待仍按超时收场", ok_ret);

    fixture_down(&f);
    return (ok_ev && ok_ret) ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 排空不得丢会话建立消息（SB-03）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_intercepted_then_consumed();
    case_heartbeat_not_session();

    pal_cleanup();

    printf("\n结果：%s（失败 %d 条）\n", g_fails ? "FAIL" : "PASS", g_fails);
    return g_fails ? 1 : 0;
}
