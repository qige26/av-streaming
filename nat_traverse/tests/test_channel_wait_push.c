/*
 * test_channel_wait_push.c - 客户端等连接时不再吞掉推送事件（2026-09-25，J1）
 *
 * 被测的事实（`nat_traverse/src/channel.c` 的 `client_wait_connection`）：
 *
 *     进入等连接之前那次"清陈旧消息"，**原本是 `nt_signaling_drain()`** ——
 *     而 drain 是**无条件读到就 free**（`signaling_client.c` 的 `drain_locked`）。
 *     排在那里的 `peer_disconnected` 会被它当垃圾清掉，紧接着的
 *     `nt_signaling_wait_candidates` 又要等满整个超时（catcher 上是 **350 s**）。
 *
 *     服务端那条路（`server_wait_connection`）**本来就写的 poll_events** ——
 *     客户端这条是全仓唯一的例外。现在对齐。
 *
 * 为什么必须在 **channel 层**测，而不是在 signaling 层
 * ─────────────────────────────────────────────────
 * signaling 层已经有用例（`test_signaling_dispatch.c` 的 ③a）证明
 * "poll_events 认得推送事件"。本条要证的是**另一个**问题：
 * **调用方（channel）有没有把它调对**。库里的 `drain` 至今保留着
 * （`tools/nat_test` 在用），所以"signaling 层没问题"完全不能推出
 * "这条路没吞消息" —— 要证的就是这一层。
 *
 * 用例（①②成对）
 * ─────────────
 *   ① 夹具自检：不起推送事件时，等连接**必须**照常走到超时（证明这条路没被改坏，
 *      也证明 ② 里"立刻返回"不是因为别的错误码）
 *   ② 主判据  ：协调器推 `peer_disconnected` ⇒ 等连接**立刻**返回
 *      `NT_ERR_PEER_DISCONNECTED`，而不是等满超时
 *
 * 🔴 撤销 `channel.c` 那处（改回 `nt_signaling_drain`）⇒ ② 变红：它会退化成
 *    `NT_ERR_TIMEOUT` 并烧掉整个超时预算。核对记录见
 *    docs/evidence/探针与push补齐-20260925/。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：本用例用到的部分符号（裸 ICE 原语 / 信令内部件）已从公开头
 * 移入 nt_api_internal.h。**必须显式包含** —— 漏了它 MSVC 会按"隐式 int 声明"
 * 放行（C4013），指针返回值被截成 int，症状是段错误而不是编译错误。 */
#include "nt_api_internal.h"
/* SB-18（2026-10-30）：NT_ERR_PEER_GONE 定义在内部头里（不进公开错误码表）。 */
#include "nat_traverse_internal.h"
#include "signaling_client.h"
#include "channel.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MSG_PEER_DISCONNECTED \
    "{\"type\":\"peer_disconnected\",\"reason\":\"channel-wait-test\"}"

/* 等待预算：判据是"**远早于**超时返回"，所以给一个足够大的超时值把差别拉开。
 * 带 drain（坏）时它必然烧掉整个 2000 ms；带 poll_events（好）时是毫秒级。 */
#define WAIT_TIMEOUT_MS 2000

/* 推完脚本需要一个落地的窗口 —— 脚本是 register_ack 之后紧接着推的，
 * 而本用例在 open() 返回后就调 channel API。这个 sleep 只用来消除
 * "推送还在路上"的竞态，**不构成判据**（判据是返回码 + 耗时量级）。 */
#define SCRIPT_SETTLE_MS 300

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-56s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

static const char *ret_name(int r) {
    switch (r) {
    case NT_OK:                    return "NT_OK";
    case NT_ERR_INVALID:           return "NT_ERR_INVALID";
    case NT_ERR_NETWORK:           return "NT_ERR_NETWORK";
    case NT_ERR_TIMEOUT:           return "NT_ERR_TIMEOUT";
    case NT_ERR_PEER_DISCONNECTED: return "NT_ERR_PEER_DISCONNECTED";
    case NT_ERR_NOT_INIT:          return "NT_ERR_NOT_INIT";
    case NT_ERR_ABORTED:           return "NT_ERR_ABORTED";
    default:                       return "?(其它)";
    }
}

/* ── 夹具 ── */

typedef struct {
    mock_ws_t     srv;
    mock_ws_script_t sc;
    pal_thread_t  srv_th;
    nt_signaling_t *sig;
    nt_channel_t  *ch;
} fixture_t;

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

/* 起夹具：监听 → 服务端线程（回 register_ack + 推 script）→ 客户端 open →
 * 用**外部信令**建一个通道。role 决定走哪条 `*_wait_connection`。 */
static void fixture_up_role(fixture_t *f, const char *const *script,
                            nt_session_role_t role, const char *sig_role,
                            uint32_t script_delay_ms, const char *ack_json) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.delay_before_ms = script_delay_ms;
    f->sc.ack_json = ack_json;   /* NULL = 老 LC（不带 ready_signal） */
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, sig_role, "ch-push-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }

    nt_channel_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.role = role;
    cfg.client_id = "ch-push-test";
    cfg.borrowed_signaling = f->sig;      /* ← catcher/Android 的真实形态 */

    f->ch = nt_channel_create(&cfg);
    if (!f->ch) fixture_die("nt_channel_create 返回 NULL");
}

/* 既有两条用例都是 client（catcher）形态。 */
static void fixture_up(fixture_t *f, const char *const *script) {
    fixture_up_role(f, script, NT_ROLE_CLIENT, "catcher", 0, NULL);
}

static void fixture_down(fixture_t *f) {
    if (f->ch) nt_channel_destroy(f->ch);   /* owns_signaling=0 ⇒ 不碰 signaling */
    if (f->sig) nt_signaling_disconnect(f->sig);
    /* 服务端线程要等客户端断开才会退出 drain 循环 ⇒ 顺序不能反。 */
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
 * ① 夹具自检：**不**推推送事件 ⇒ 等连接必须照常走到超时
 * ══════════════════════════════════════════════════════════════════════ */
static int case_control(void) {
    printf("\n① 夹具自检：协调器什么都不推 ⇒ 等连接应走到 NT_ERR_TIMEOUT\n");

    static const char *const script[] = { NULL };   /* 什么都不推 */
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(SCRIPT_SETTLE_MS);

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    uint32_t ms = pal_get_tick_ms() - t0;

    printf("    nt_channel_wait_connection → %s（%u ms，超时预算 %d ms）\n",
           ret_name(ret), ms, WAIT_TIMEOUT_MS);

    int ok = (ret == NT_ERR_TIMEOUT) && (ms >= WAIT_TIMEOUT_MS - 200);
    verdict("① 没推送事件时照常等满超时（夹具与路径都正常）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 主判据：协调器推 peer_disconnected ⇒ 等连接必须**立刻**返回
 * ══════════════════════════════════════════════════════════════════════ */
static int case_push_interrupts(void) {
    printf("\n② 协调器推 peer_disconnected ⇒ 等连接必须立刻返回（而不是等满超时）\n");

    static const char *const script[] = { MSG_PEER_DISCONNECTED, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(SCRIPT_SETTLE_MS);

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    uint32_t ms = pal_get_tick_ms() - t0;

    printf("    nt_channel_wait_connection → %s（%u ms，超时预算 %d ms）\n",
           ret_name(ret), ms, WAIT_TIMEOUT_MS);

    /* 判据有两条，缺一不可：
     *   - 返回码必须是 PEER_DISCONNECTED（不是 TIMEOUT、不是 NETWORK）
     *   - 耗时必须是毫秒级（"立刻"），这条把"碰巧在超时前一刻返回"排除掉 */
    int ok = (ret == NT_ERR_PEER_DISCONNECTED) && (ms < WAIT_TIMEOUT_MS / 2);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (ret == NT_ERR_TIMEOUT) {
            printf("    协调器推的那条 peer_disconnected **被吞了** —— 等待者根本没认出它，\n");
            printf("    于是照常等满超时。检查 client_wait_connection 开头用的是\n");
            printf("    nt_signaling_drain()（无条件 free）还是 nt_signaling_poll_events()。\n");
            printf("    （服务端那条路一直是 poll_events；客户端这条是全仓唯一例外。）\n");
        } else {
            printf("    实得与预期不符（期望 %s）。\n", ret_name(NT_ERR_PEER_DISCONNECTED));
        }
    }
    verdict("② 推送事件让等连接立刻返回（不再被 drain 吞掉）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ 服务端空闲等待：上一场配对释放的 peer_disconnected 必须被忽略
 *
 * 与 ② 相反，这是**角色不对称**：catcher（client）等的是"某台机器答应我"，
 * 对端走了 ⇒ 这次请求不可能成功，必须立刻返回；pitcher（server）等的是
 * "任何一台机器来找我"，上一场配对释放时协调器推的那条 peer_disconnected
 * 与**下一次**会话无关。吃进 ERROR ⇒ 通道状态变 ERROR ⇒ pitcher 的 worker
 * 每次都会销毁并重建通道（现场：catcher 一退出就 `Wait connection failed: -10`
 * + `full teardown`，然后重连）。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_server_ignores_stale(void) {
    printf("\n③ 服务端空闲等待：上一场配对释放的 peer_disconnected 必须被忽略\n");

    static const char *const script[] = { MSG_PEER_DISCONNECTED, NULL };
    fixture_t f;
    fixture_up_role(&f, script, NT_ROLE_SERVER, "server", 0, NULL);
    pal_sleep_ms(SCRIPT_SETTLE_MS);

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    uint32_t ms = pal_get_tick_ms() - t0;

    printf("    nt_channel_wait_connection → %s（%u ms，超时预算 %d ms）\n",
           ret_name(ret), ms, WAIT_TIMEOUT_MS);

    /* 判据：不返回 PEER_DISCONNECTED，且照常等满超时（证明它是"忽略并继续等"，
     * 不是"提前返回了别的错误码"）。 */
    int ok = (ret == NT_ERR_TIMEOUT) && (ms >= WAIT_TIMEOUT_MS - 200);
    if (!ok && ret == NT_ERR_PEER_DISCONNECTED) {
        printf("    服务端把上一场配对的 peer_disconnected 当成了故障 —— 检查\n");
        printf("    server_wait_connection 的排空分支与 wait_candidates 的 session_wait 参数。\n");
    }
    verdict("③ 服务端忽略上一场配对的推送事件，照常等满超时", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ 服务端**等待期间**到达的 peer_disconnected：同样必须被忽略
 *
 * ③ 覆盖的是"排空阶段"（事件已在 socket 缓冲里，`server_wait_connection`
 * 入口那次 `poll_events` 读到它）；本条覆盖**另一条消费路径** —— 事件在
 * `wait_candidates` 的阻塞读里到达（`check_push_event` 的 session_wait 分支）。
 * 两条路径必须同批改，只改一条的典型症状是"本机过、现场不过"。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_server_ignores_stale_during_wait(void) {
    printf("\n④ 服务端等待期间到达的 peer_disconnected 也必须被忽略\n");

    static const char *const script[] = { MSG_PEER_DISCONNECTED, NULL };
    fixture_t f;
    /* 300 ms 后才进 wait_connection，而脚本 900 ms 才推 ⇒ 事件一定在阻塞读里到达。
     * ⚠️ ack 必须带 `ready_signal:true`：不带（老 LC）时客户端**根本不发**
     * `pitcher_ready`（ST-22 的兼容语义），重发也就无从谈起。 */
    fixture_up_role(&f, script, NT_ROLE_SERVER, "server", 900,
                    "{\"type\":\"register_ack\",\"session_ttl\":30,\"ready_signal\":true}");
    /* 2026-10-30（现场回归）：协调器推 peer_disconnected 的同时会把本连接置成
     * "未就绪"，等本端重新宣告 `pitcher_ready`。SB-17 之后服务端空闲等待不重建
     * 通道、继续等 ⇒ 必须**在等待循环里重发**，否则第二场要等满 30 s 空闲超时。
     * 计数：进入等待时发 1 次 + 收到 peer_disconnected 后重发 1 次 = 2。
     * 没有修复时是 1。 */
    f.sc.capture_match = "pitcher_ready";
    pal_sleep_ms(SCRIPT_SETTLE_MS);

    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    uint32_t ms = pal_get_tick_ms() - t0;

    printf("    nt_channel_wait_connection → %s（%u ms，超时预算 %d ms）\n",
           ret_name(ret), ms, WAIT_TIMEOUT_MS);

    int ok = (ret == NT_ERR_TIMEOUT) && (ms >= WAIT_TIMEOUT_MS - 200);
    verdict("④ 等待期间到达的推送事件被消费，等待继续到超时", ok);

    /* 同一轮的第二个判据：重发 ready（协调器把它置成未就绪，不重发就永久未就绪）。 */
    printf("    pitcher_ready 发出次数 = %d（期望 ≥2：进等待 1 次 + 配对释放后重发 1 次）\n",
           f.sc.capture_count);
    verdict("④b 收到上一场配对释放后重发 pitcher_ready", f.sc.capture_count >= 2);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ⑤ SB-18（2026-10-30）：服务端等待期间的 peer_disconnected 必须**报给通道层**
 *
 * ④ 证的是"等待继续、并重发 pitcher_ready"，但那还不足以修掉 SB-18：
 * 现场（catcher 退出后）那条 `peer_disconnected` 被 ④ 的路径消费掉之后，
 * 通道**照样握着三条已经死掉的 ICE** 去保活 ⇒ 每 15 s 三条
 * `nt_send: not connected`，三拍（~45 s）后判 peer unreachable ⇒ 通道 ERROR
 * ⇒ 宿主销毁重建。而这条事件的含义就是"对端没了"，那三条连接救不回来
 * （秒开走的是同一场配对的 session_resume，那条路不推这条事件）。
 *
 * 契约：等待**返回 NT_ERR_PEER_GONE**（内部码，见 nat_traverse_internal.h），
 * 由 `server_wait_connection` 丢掉死连接后用剩余预算接着等。
 * 🔴 负向：把 session_wait 分支改回 `return NT_PUSH_EVENT_HANDLED`
 *    ⇒ 本条变红（返回 NT_ERR_TIMEOUT），SB-18 原样复发。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_server_reports_peer_gone(void) {
    printf("\n⑤ 服务端等待期间的 peer_disconnected ⇒ 返回 NT_ERR_PEER_GONE（交给通道层丢连接）\n");

    static const char *const script[] = { MSG_PEER_DISCONNECTED, NULL };
    fixture_t f;
    fixture_up_role(&f, script, NT_ROLE_SERVER, "server", 300,
                    "{\"type\":\"register_ack\",\"session_ttl\":30,\"ready_signal\":true}");
    f.sc.capture_match = "pitcher_ready";

    /* 直接调信令层：本条判的是"这个事件有没有被报出去"，
     * 通道层拿到它之后怎么处置由 server_wait_connection 决定（e2e 复验见
     * docs/串流启动优化方案.md 的 SB-18）。ignore_session_push=1 是服务端那条路。 */
    nt_candidates_t remote;
    const char *session = NULL;
    memset(&remote, 0, sizeof(remote));
    uint32_t t0 = pal_get_tick_ms();
    int ret = nt_signaling_wait_candidates(f.sig, &remote, &session, WAIT_TIMEOUT_MS, 1);
    uint32_t ms = pal_get_tick_ms() - t0;

    printf("    nt_signaling_wait_candidates → %d（%u ms，超时预算 %d ms）\n",
           ret, ms, WAIT_TIMEOUT_MS);

    int ok = (ret == NT_ERR_PEER_GONE) && (ms < WAIT_TIMEOUT_MS / 2);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (ret == NT_ERR_TIMEOUT) {
            printf("    事件被当成 HANDLED 吞掉了（通道层因此不知道对端已经走了）。\n");
            printf("    检查 signaling_client.c 的 check_push_event：session_wait 分支\n");
            printf("    必须 `return NT_PUSH_EVENT_PEER_GONE`，而不是 HANDLED。\n");
        } else {
            printf("    实得与预期不符（期望 %d）。\n", NT_ERR_PEER_GONE);
        }
    }
    verdict("⑤ 服务端把\"配对已释放\"报给通道层（NT_ERR_PEER_GONE）", ok);

    printf("    pitcher_ready 发出次数 = %d（期望 ≥2：进等待 1 次 + 配对释放后重发 1 次）\n",
           f.sc.capture_count);
    verdict("⑤b 同一条路径仍然重发 pitcher_ready", f.sc.capture_count >= 2);

    fixture_down(&f);
    return ok ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 客户端等连接 × 推送事件（J1：drain 吞掉 peer_disconnected）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    int self_check = case_control();
    if (self_check) {
        printf("\n🔴 夹具自检失败 —— ② 的结论不可信，先修夹具。\n");
        pal_cleanup();
        return g_fails ? g_fails : 1;
    }

    case_push_interrupts();
    case_server_ignores_stale();
    case_server_ignores_stale_during_wait();
    case_server_reports_peer_gone();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：没推送时照常超时，有推送时立刻返回；服务端的\"配对已释放\"报给通道层丢死连接。\n");
        printf("  撤销 channel.c 的 poll_events（改回 drain）⇒ ② 变红（见证据目录）。\n");
        printf("  把 check_push_event 的 session_wait 分支改回 HANDLED ⇒ ⑤ 变红（SB-18 复发）。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
