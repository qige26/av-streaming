/*
 * test_wait_deadline.c - SB-01 / SB-02：等待的**绝对截止**与"超时 ≠ 连接坏了"（2026-10-29）
 *
 * 出处与归属：`docs/串流启动优化方案.md` §5 的 SB-01 / SB-02。
 *
 * 被测的两条事实
 * ──────────────
 * ① **SB-01**：`wait_candidates_locked`（以及同形状的 `wait_start_phase2_locked`、
 *    `recv_message_of_type`）原来写成 `while (1) { ws_recv_text(…, timeout_ms); … }`
 *    —— **每读到一条消息就重新给满超时**。而 catcher 的心跳每 10 s 让协调器回一条
 *    `heartbeat_ack`，命中后走 `continue` ⇒ 默认 350 s 的兜底**永远到不了**。
 *    ST-22 当年只给三处 SDP 等待加了绝对截止，主等待漏了。
 *
 * ② **SB-02**：`ws_recv_text` 以前用**同一个 -1** 表示"这一拍没人说话"和"socket
 *    出错/复位"。于是 `WSAECONNRESET`（10054）被上层报成 `wait_candidates timeout`：
 *    不重连、没有任何一行日志能看出连接已经死了。
 *    （现场证据：pitcher 日志里 `recv_exact: recv returned -1 (err=10054)` 之后紧跟
 *     `NAT: Channel error: wait_candidates timeout`。）
 *
 * 用例（①②互为对照，缺一条就没有判别力）
 * ────────────────────────────────────────────────────────────────
 *   ① heartbeat_ack 按 150 ms 间隔连推 8 条、总时长跨过 600 ms 的等待 ⇒
 *      `nt_signaling_wait_candidates(…, 600)` 必须**在 ~600 ms 处**返回
 *      `NT_ERR_TIMEOUT`，且 `is_connected()` 仍为 1（只是没人说话，连接没断）。
 *      🔴 撤销修复（把 `wait_remaining` 换回每轮 `timeout_ms`）⇒ 本次等待会被
 *        续到 ~1300 ms 之后 ⇒ 第一条断言变红。
 *   ② 服务端把连接**复位**（SO_LINGER{1,0} + close）⇒ 同一调用必须返回
 *      `NT_ERR_NETWORK`、`is_connected()` 变 0，且远早于 5 s 预算返回。
 *      🔴 撤销修复（`rlen < 0` 一律当超时）⇒ 返回的是 `NT_ERR_TIMEOUT` ⇒ 变红。
 *
 * ⚠️ 本用例**不**依赖公网、不依赖协调器。夹具是 `mock_ws_server.c`。
 */
#include "nat_traverse.h"
/* P1.5 起部分信令件（含 `nt_signaling_wait_candidates`）移入内部头；
 * 漏 include 时 MSVC 会按"隐式 int 声明"放行，指针被截成 int ⇒ 段错误。 */
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* MSVC 的 C 前端不接受非字面量做静态数组初值（C2099）⇒ 用宏。 */
#define MSG_HEARTBEAT_ACK "{\"type\":\"heartbeat_ack\",\"timestamp\":1}"

/* 等待上限：600 ms。心跳间隔 150 ms ⇒ 老实现会读到 ~900 ms 处最后一条 ack，
 * 再给满 600 ms ⇒ ~1500 ms 才超时（足以和"600 ms 左右"区分开）。 */
#define WAIT_MS        600u
#define HB_GAP_MS      150u
/* 判据阈值：新实现应当 ≤ 900 ms；老实现 ≥ 1400 ms。留 300 ms 余量。 */
#define DEADLINE_MAX   900u

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-62s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

/* ── 夹具：mock WS 服务端 + 一个已注册的信令句柄 ── */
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

static void fixture_up(fixture_t *f, const char *const *script, uint32_t gap_ms) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.gap_ms = gap_ms;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");
    f->srv_started = 1;

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "client", "wait-deadline-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
}

/* join 有预算：`pal_thread_join` 在 Windows 上是 INFINITE，
 * 万一被测缺陷把读路径卡住，整个用例会**无声挂死**而不是报红。 */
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
 * ① SB-01：心跳 ack 不得给等待续期
 * ══════════════════════════════════════════════════════════════════════ */
static int case_deadline_not_rearmed(void) {
    printf("\n① SB-01：心跳 ack 连续到达时，等待仍必须按绝对截止超时\n");

    static const char *const script[] = {
        MSG_HEARTBEAT_ACK, MSG_HEARTBEAT_ACK, MSG_HEARTBEAT_ACK, MSG_HEARTBEAT_ACK,
        MSG_HEARTBEAT_ACK, MSG_HEARTBEAT_ACK, MSG_HEARTBEAT_ACK, MSG_HEARTBEAT_ACK,
        NULL
    };
    fixture_t f;
    fixture_up(&f, script, HB_GAP_MS);

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    const char *session = NULL;

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &session, WAIT_MS, 0);
    uint32_t elapsed = pal_get_tick_ms() - t0;
    int conn = nt_signaling_is_connected(f.sig);

    printf("    wait_candidates → %d，耗时 %u ms（预算 %u ms），is_connected=%d\n",
           ret, elapsed, WAIT_MS, conn);

    int ok_ret = (ret == NT_ERR_TIMEOUT);
    int ok_time = (elapsed <= DEADLINE_MAX);
    int ok_conn = (conn == 1);   /* 只是没人说话 ⇒ 连接仍可用 */

    if (!ok_time) {
        printf("    ── 失败归因 ──\n");
        printf("    等待被续期了（%u ms > %u ms）：检查 wait_candidates_locked 是否又在\n"
               "    每轮循环里用**完整的** timeout_ms 去读。正确写法是入口算一次 deadline，\n"
               "    每轮只读 wait_remaining()（SB-01，见 docs/串流启动优化方案.md）。\n",
               elapsed, DEADLINE_MAX);
    }

    verdict("①a 返回 NT_ERR_TIMEOUT", ok_ret);
    verdict("①b 在绝对截止附近返回（未被心跳续期）", ok_time);
    verdict("①c 超时不清 connected（超时 ≠ 连接坏了）", ok_conn);

    fixture_down(&f);
    return (ok_ret && ok_time && ok_conn) ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② SB-02：连接被复位 ⇒ NT_ERR_NETWORK（不是"超时"）
 * ══════════════════════════════════════════════════════════════════════ */
static int case_reset_is_not_timeout(void) {
    printf("\n② SB-02：对端把连接复位 ⇒ 必须报 NT_ERR_NETWORK，不是'超时'\n");

    static const char *const script[] = { NULL };   /* 服务端先什么都不推 */
    fixture_t f;
    fixture_up(&f, script, 0);

    /* 让夹具先进 drain 循环（它此刻阻塞在 recv 上），再从另一侧复位连接。
     * 150 ms 只是让"客户端已进等待"与"服务端已在 drain"这两件事都成立；
     * 它不是判据的一部分。 */
    pal_sleep_ms(150);

    /* 🔴 复位而不是干净关闭：SO_LINGER{1,0} + close 会让内核直接发 RST，
     *    客户端的 recv 拿到 WSAECONNRESET / ECONNRESET ——
     *    这正是现场那条 `recv returned -1 (err=10054)`。 */
    if (mock_ws_abort(&f.srv) != 0) fixture_die("mock_ws_abort 失败");

    nt_candidates_t remote;
    memset(&remote, 0, sizeof(remote));
    const char *session = NULL;

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &session, 5000, 0);
    uint32_t elapsed = pal_get_tick_ms() - t0;
    int conn = nt_signaling_is_connected(f.sig);

    printf("    wait_candidates → %d，耗时 %u ms（预算 5000 ms），is_connected=%d\n",
           ret, elapsed, conn);

    int ok_ret  = (ret == NT_ERR_NETWORK);
    int ok_conn = (conn == 0);
    int ok_fast = (elapsed < 4000);   /* 不能被拖到预算末尾 */

    if (!ok_ret) {
        printf("    ── 失败归因 ──\n");
        if (ret == NT_ERR_TIMEOUT) {
            printf("    连接已经复位，返回的却是 NT_ERR_TIMEOUT ⇒ ws_recv_text 的超时与出错\n"
                   "    又被压成同一个值了（SB-02）。看 ws_fail_to_err()。\n");
        } else {
            printf("    返回码 %d 既不是 NT_ERR_NETWORK 也不是 NT_ERR_TIMEOUT，\n"
                   "    检查 ws_recv_text 的新返回值 WS_RECV_TIMEOUT 是否被正确翻译。\n", ret);
        }
    }

    verdict("②a 返回 NT_ERR_NETWORK", ok_ret);
    verdict("②b connected 被清零（心跳下一拍会重连）", ok_conn);
    verdict("②c 立刻返回，不等满预算", ok_fast);

    fixture_down(&f);   /* 服务端线程已被 abort 打断，这里只做收尾 */
    return (ok_ret && ok_conn && ok_fast) ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 等待的绝对截止（SB-01）与 超时≠连接坏了（SB-02）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_deadline_not_rearmed();
    case_reset_is_not_timeout();

    pal_cleanup();

    printf("\n结果：%s（失败 %d 条）\n", g_fails ? "FAIL" : "PASS", g_fails);
    return g_fails ? 1 : 0;
}
