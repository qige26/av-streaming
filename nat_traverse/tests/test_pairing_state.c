/*
 * test_pairing_state.c - 协调器 `pairing_state` 的消费与三态 push 拦截（S2 / 2026-10-23）
 *
 * 被测事实（`nat_traverse/src/signaling_client.c`）：
 *
 *   `pairing_state` 通常在 pitcher **阻塞在 `nt_channel_wait_connection`**
 *   （= `wait_candidates_locked`）时到达（用户在列表页点机器）。它必须被：
 *
 *     ① **消费掉**（状态写进 sig，pitcher 的本地状态文件才有 reserved）；
 *     ② **不终止等待**（它不是错误，也不是"对端走了"）；
 *     ③ 在 6 个阻塞等待里**同一套语义**（本次只直测 `wait_candidates`，
 *        其余 5 处共用一个拦截函数，见 `check_push_event` 的三态返回）。
 *
 * 用例
 * ────
 *   ① 负向对照：从没收到过 ⇒ reserved=0、pairing_id 空、seen_tick_ms=0。
 *   ② 主判据  ：收到 reserved=true ⇒ `wait_candidates` **等满超时**
 *      （NT_ERR_TIMEOUT，不是 NT_ERR_PEER_DISCONNECTED）、getter 变 1。
 *   ③ 清零点  ：peer_disconnected ⇒ 等待以 NT_ERR_PEER_DISCONNECTED 结束，reserved 清零。
 *   ④ 不清零点：session_stop_notify ⇒ 等待结束，但 **reserved 保持 1**（R4：
 *      停流只结束 streaming，配对还在）。
 *   ⑤ 时钟纪律：`ts` 是 1970 年（极端偏差）时 reserved 仍为 1 ——
 *      max-age **不得**用 LC 的 `ts`（跨机时钟可能偏）。
 *   ⑦ poll 路径（ST-21，2026-10-27）：`peer_disconnected` 由**非阻塞轮询**
 *      (`nt_signaling_poll_events`) 消费时，同样必须立刻清 reserved ——
 *      原来只有阻塞等待的 `check_push_event()` 清，pitcher 不在阻塞等待里
 *      收到它就只能等 180s max-age（真机实测约 3m47s）。
 *
 * ⚠️ 180s max-age 本身没有直测：要等满 3 分钟，或给生产代码开测试缝（本项目
 *    明确不这么做）。它的判据是**读码**：`pairing_seen_tick_ms` 是本端接收时刻，
 *    getter 里按 `pal_get_tick_ms()` 差值判断。⑤ 守的是"别用对端 ts"那一半。
 */
#include "nat_traverse.h"
#include "nt_api_internal.h"   /* nt_signaling_wait_candidates 是内部件 */
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define PS_TRUE  "{\"type\":\"pairing_state\",\"machine_id\":\"m1\",\"catcher_id\":\"c1\"," \
                 "\"pairing_id\":\"pair_abc\",\"reserved\":true,\"reason\":\"listed\",\"ts\":1710000000000}"
#define PS_OLD_TS "{\"type\":\"pairing_state\",\"machine_id\":\"m1\",\"catcher_id\":\"c1\"," \
                 "\"pairing_id\":\"pair_abc\",\"reserved\":true,\"reason\":\"listed\",\"ts\":1000}"
#define PS_FALSE "{\"type\":\"pairing_state\",\"machine_id\":\"m1\",\"catcher_id\":\"c1\"," \
                 "\"pairing_id\":\"pair_abc\",\"reserved\":false,\"reason\":\"idle_timeout\",\"ts\":1710000000000}"
#define PEER_GONE "{\"type\":\"peer_disconnected\",\"pairing_id\":\"pair_abc\",\"reason\":\"peer_timeout\"}"
#define STOP_NOTIFY "{\"type\":\"session_stop_notify\",\"pairing_id\":\"pair_abc\",\"reason\":\"user_stop\"}"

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
    f->sc.delay_before_ms = 0;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "server", "pairing-state-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
}

static void fixture_down(fixture_t *f) {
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

typedef struct {
    int      reserved;
    char     pairing_id[128];
    uint64_t seen;
    int      registered;
} ps_t;

static void read_ps(nt_signaling_t *sig, ps_t *out) {
    out->reserved = -1;
    out->pairing_id[0] = '\0';
    out->seen = 0;
    out->registered = -1;
    (void)nt_signaling_get_pairing_state(sig, &out->reserved,
                                         out->pairing_id, sizeof(out->pairing_id),
                                         &out->seen, &out->registered);
}

/* ① 从没收到过 */
static void case_absent(void) {
    printf("\n① 负向对照：从没收到 pairing_state ⇒ reserved=0、pairing_id 空、seen=0\n");
    static const char *const script[] = { NULL };
    fixture_t f;
    fixture_up(&f, script);

    ps_t ps;
    read_ps(f.sig, &ps);
    printf("    getter → reserved=%d pairing_id=\"%s\" seen=%llu registered=%d\n",
           ps.reserved, ps.pairing_id, (unsigned long long)ps.seen, ps.registered);
    verdict("① 未收到时 reserved=0 且 pairing_id 为空",
            ps.reserved == 0 && ps.pairing_id[0] == '\0' && ps.seen == 0);

    fixture_down(&f);
}

/* ② 主判据：消费掉、但等待继续 */
static void case_consumed_not_terminating(void) {
    printf("\n② reserved=true ⇒ wait_candidates 等满超时，且 getter 读得到\n");
    static const char *const script[] = { PS_TRUE, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300); /* 让推送落地（不构成判据） */

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    const char *sess = NULL;
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &sess, 300, 0);
    printf("    wait_candidates → %d（期望 NT_ERR_TIMEOUT=%d；PEER_DISCONNECTED=%d）\n",
           ret, NT_ERR_TIMEOUT, NT_ERR_PEER_DISCONNECTED);

    ps_t ps;
    read_ps(f.sig, &ps);
    printf("    getter → reserved=%d pairing_id=\"%s\" registered=%d\n",
           ps.reserved, ps.pairing_id, ps.registered);

    int ok = (ret == NT_ERR_TIMEOUT)
          && ps.reserved == 1
          && strcmp(ps.pairing_id, "pair_abc") == 0;
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (ret == NT_ERR_PEER_DISCONNECTED) {
            printf("    pairing_state 被当成了终止事件 —— check_push_event 必须返回 2 (HANDLED)，\n");
            printf("    调用方 free(response) 后 continue，而不是 return。\n");
        } else if (ret != NT_ERR_TIMEOUT) {
            printf("    等待以意外码结束：%d\n", ret);
        } else {
            printf("    等待正常，但状态没进 sig —— 检查 signaling_apply_pairing_state。\n");
        }
    }
    verdict("② 被消费、不打断等待，reserved/pairing_id 可读", ok);

    fixture_down(&f);
}

/* ③ peer_disconnected ⇒ 终止并清 reserved */
static void case_peer_disconnected_clears(void) {
    printf("\n③ peer_disconnected ⇒ 等待终止，且 reserved 清零\n");
    static const char *const script[] = { PS_TRUE, PEER_GONE, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    int ret = nt_signaling_wait_candidates(f.sig, &remote, NULL, 2000, 0);
    ps_t ps;
    read_ps(f.sig, &ps);
    printf("    wait_candidates → %d；getter → reserved=%d\n", ret, ps.reserved);

    verdict("③ peer_disconnected 终止等待并清 reserved",
            ret == NT_ERR_PEER_DISCONNECTED && ps.reserved == 0);

    fixture_down(&f);
}

/* ④ session_stop_notify ⇒ 终止但不清楚 reserved（R4） */
static void case_session_stop_keeps(void) {
    printf("\n④ session_stop_notify ⇒ 等待终止，但 reserved 保持 1（R4）\n");
    static const char *const script[] = { PS_TRUE, STOP_NOTIFY, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    int ret = nt_signaling_wait_candidates(f.sig, &remote, NULL, 2000, 0);
    ps_t ps;
    read_ps(f.sig, &ps);
    printf("    wait_candidates → %d；getter → reserved=%d\n", ret, ps.reserved);

    verdict("④ session_stop_notify 不误解 reserved",
            ret == NT_ERR_PEER_DISCONNECTED && ps.reserved == 1);

    fixture_down(&f);
}

/* ⑤ 显式 false（idle_timeout）⇒ 清 */
static void case_explicit_false(void) {
    printf("\n⑤ 显式 reserved=false ⇒ 清 reserved\n");
    static const char *const script[] = { PS_TRUE, PS_FALSE, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    int ret = nt_signaling_wait_candidates(f.sig, &remote, NULL, 300, 0);
    printf("    wait_candidates → %d（两条消息都在同一拍里被消费）\n", ret);
    ps_t ps;
    read_ps(f.sig, &ps);
    verdict("⑤ 显式 false 清 reserved",
            ret == NT_ERR_TIMEOUT && ps.reserved == 0);

    fixture_down(&f);
}

/* ⑥ 时钟纪律：ts=1000（1970）仍算 reserved=1 */
static void case_old_ts_still_reserved(void) {
    printf("\n⑥ ts 极端偏旧 ⇒ reserved 仍为 1（max-age 不用对端 ts）\n");
    static const char *const script[] = { PS_OLD_TS, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    (void)nt_signaling_wait_candidates(f.sig, &remote, NULL, 300, 0);
    ps_t ps;
    read_ps(f.sig, &ps);
    printf("    getter → reserved=%d seen=%llu\n", ps.reserved, (unsigned long long)ps.seen);
    verdict("⑥ 对端 ts 不参与 max-age（本端接收时刻才算数）",
            ps.reserved == 1 && ps.seen != 0);

    fixture_down(&f);
}

/* ⑦ poll 路径（ST-21）：非阻塞轮询收到 peer_disconnected 也要清 reserved */
static void case_poll_events_clears(void) {
    printf("\n⑦ peer_disconnected 走 poll_events（非阻塞轮询）⇒ 同样清 reserved（ST-21）\n");
    static const char *const script[] = { PS_TRUE, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);

    /* 前置：先让 reserved 真的变成 1（否则下面的清零断言可以靠"本来就没置上"
     * 蒙混过去 —— 那正是这条用例要防的假绿）。 */
    int ev1 = nt_signaling_poll_events(f.sig);
    ps_t before;
    read_ps(f.sig, &before);
    printf("    第一次 poll → ev=%d（期望 %d NOTHING）；getter → reserved=%d\n",
           ev1, NT_SIG_EVENT_NOTHING, before.reserved);

    /* 服务端事后补推 peer_disconnected（模拟"配对释放"到达时 pitcher 不在
     * 阻塞等待里，而是在 nt_channel_poll 的轮询路径上）。 */
    if (mock_ws_send_text(&f.srv, PEER_GONE) != 0) fixture_die("mock_ws_send_text 失败");
    pal_sleep_ms(300);

    int ev2 = nt_signaling_poll_events(f.sig);
    ps_t after;
    read_ps(f.sig, &after);
    printf("    第二次 poll → ev=%d（期望 %d PEER_DISCONNECTED）；getter → reserved=%d\n",
           ev2, NT_SIG_EVENT_PEER_DISCONNECTED, after.reserved);

    int ok = (ev1 == NT_SIG_EVENT_NOTHING) && (before.reserved == 1)
          && (ev2 == NT_SIG_EVENT_PEER_DISCONNECTED) && (after.reserved == 0);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (ev1 != NT_SIG_EVENT_NOTHING || before.reserved != 1) {
            printf("    前置不成立：pairing_state 没被轮询路径消费 ⇒ 后面两条断言无意义。\n");
            printf("    检查 poll_events_locked 的 pairing_state 分支。\n");
        } else if (ev2 == NT_SIG_EVENT_PEER_DISCONNECTED && after.reserved == 1) {
            printf("    poll_events_locked 的 peer_disconnected 分支**没有**清 reserved ——\n");
            printf("    它只 return 事件，配对状态只能等 180s max-age（ST-21 原缺陷）。\n");
        }
    }
    verdict("⑦ 轮询路径收到 peer_disconnected 立即清 reserved", ok);

    fixture_down(&f);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 协调器 pairing_state 的消费 / 三态 push 拦截（S2）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_absent();
    case_consumed_not_terminating();
    case_peer_disconnected_clears();
    case_session_stop_keeps();
    case_explicit_false();
    case_old_ts_still_reserved();
    case_poll_events_clears();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：pairing_state 被消费且不打断等待；清零点只在 peer_disconnected/\n");
        printf("  显式 false，session_stop_notify 不动它；max-age 用本端接收时刻；\n");
        printf("  peer_disconnected 在**阻塞等待与轮询两条路径**上都清（ST-21）。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
