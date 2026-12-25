/*
 * test_channel_cancel.c - 销毁收口：销毁时在飞的调用必须被叫醒、且销毁方等它走光
 *                         （T-03，2026-09-25）
 *
 * 被测的事实（《nat_traverse 稳定性提升实施方案》§10.15 / A5）：
 *
 *   `nt_channel_destroy` 原来是 keepalive_stop → nt_disconnect×3 → destroy mutex → free，
 *   **一步都不唤醒等待者**；而 pitcher 的 `shutdown()` 是**先 destroy、后 join worker**
 *   （那句注释 "channel destroy unblocks any pending wait" 是假的）—— worker 可能正停在
 *   `nt_channel_wait_connection(ch, 30000)` 里 ⇒ 释放后使用。窗口最长 30 / 60 s。
 *
 *   同型的第二条在 `nt_connection` 上：`nt_disconnect` 直接 destroy 两把锁 + free，
 *   而 `nt_wait_connected` 是 100 ms 步进的循环 ⇒ 正停在循环里的线程会去 lock
 *   一把已销毁的锁。
 *
 * 用例
 * ────
 *   ① 基线    ：**没有**在飞调用时，destroy 本身是毫秒级的（证明计时与夹具没问题，
 *               也证明 ② 里那个"1 秒"不是因为 destroy 本来就慢）
 *   ② 主判据  ：一个线程停在 `nt_channel_wait_connection(ch, 30000)`，
 *               另一线程 `nt_channel_destroy(ch)` ⇒
 *                 等待者 < 1 s 返回 `NT_ERR_ABORTED`，**且** destroy 也 < 1 s 返回
 *   ③ 3a 判据 ：一个线程停在 `nt_wait_connected(conn, 30000)`，
 *               另一线程 `nt_disconnect(conn)` ⇒ 等待者 < 1 s 返回 `NT_ERR_ABORTED`
 *   ④ abort  ：一个线程停在 `nt_channel_wait_connection(ch, 30000)`，
 *               另一线程 `nt_channel_abort(ch)`（**不释放**）⇒
 *                 等待者 < 1 s 返回 `NT_ERR_ABORTED`、之后的新调用**立刻**被拒、
 *                 且对象仍能 destroy 收尾（2026-10-19 加，pitcher 收尾 27.1 s 那条）
 *
 * 🔴 ②③ 的"1 秒"是**唯一有判别力的量**：撤销修复后它们不是"崩一下再起来"，
 *    而是**照常等满 30 s 超时**（确定性变红）。核对记录见
 *    docs/evidence/执行轮-20260925/T-03-单元-20260925/。
 *
 * ⚠️ 用 mock WebSocket 服务端当夹具（脚本为空 = 什么都不推）⇒ 客户端必然停在
 *    `wait_candidates` 的那次 socket 读上。这与 catcher/pitcher 的真实形态一致
 *    （外部信令 + 等 session_assigned）。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：本用例用到的部分符号（裸 ICE 原语 / 信令内部件）已从公开头
 * 移入 nt_api_internal.h。**必须显式包含** —— 漏了它 MSVC 会按"隐式 int 声明"
 * 放行（C4013），指针返回值被截成 int，症状是段错误而不是编译错误。 */
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "channel.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* 等待预算：判据是"**远早于**超时返回"，所以把超时值取得足够大（与 pitcher 的
 * 30 s 同量级），这样"没被叫醒"与"被叫醒"差着三个数量级。
 * 撤销修复的那一轮会真的烧掉这 30 s —— 那是预期内的（确定性变红）。 */
#define WAIT_TIMEOUT_MS 30000

/* 确认等待者**已经进去**的窗口。它只用来消除"线程还没跑到等待点"的竞态，
 * **不构成判据**（判据是返回码 + 耗时量级）。 */
#define INSIDE_SETTLE_MS 300

#define FAST_MS 1000   /* 「立刻」的判据线 */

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
    case NT_ERR_ICE:               return "NT_ERR_ICE";
    default:                       return "?(其它)";
    }
}

/* ── 夹具：与 test_channel_wait_push.c 同一套（外部信令 + 空脚本） ── */

typedef struct {
    mock_ws_t      srv;
    mock_ws_script_t sc;
    pal_thread_t   srv_th;
    nt_signaling_t *sig;
    nt_channel_t   *ch;
} fixture_t;

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

static void fixture_up(fixture_t *f) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    static const char *const empty_script[] = { NULL };   /* 什么都不推 */
    f->sc.srv = &f->srv;
    f->sc.script = empty_script;
    f->sc.delay_before_ms = 0;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "catcher", "ch-cancel-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
    /* 与三平台一致：持久信令开自愈重连。取消窗口正是围着"重连"设计的 ——
     * 关掉它，用例就测不到"被叫醒的调用会不会重连上再阻塞一次"。 */
    nt_signaling_set_reconnect_enabled(f->sig, 1);

    nt_channel_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.role = NT_ROLE_CLIENT;
    cfg.client_id = "ch-cancel-test";
    cfg.borrowed_signaling = f->sig;      /* ← catcher/Android 的真实形态 */
    cfg.keepalive_interval_sec = 15;

    f->ch = nt_channel_create(&cfg);
    if (!f->ch) fixture_die("nt_channel_create 返回 NULL");
}

/* ⚠️ 调用方若已经把 ch 销毁掉，必须先把 f->ch 置 NULL（否则这里会二次销毁）。 */
static void fixture_down(fixture_t *f) {
    if (f->ch) nt_channel_destroy(f->ch);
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
 * ① 基线：没有在飞调用时，destroy 是毫秒级的
 * ══════════════════════════════════════════════════════════════════════ */
static void case_baseline(void) {
    printf("\n① 基线：没有在飞调用 ⇒ destroy 本身应是毫秒级\n");

    fixture_t f;
    fixture_up(&f);
    pal_sleep_ms(INSIDE_SETTLE_MS);

    uint32_t t0 = pal_get_tick_ms();
    nt_channel_destroy(f.ch);
    uint32_t ms = pal_get_tick_ms() - t0;
    f.ch = NULL;

    printf("    nt_channel_destroy（无人等在通道 API 里）→ %u ms\n", ms);
    verdict("① 基线：destroy 毫秒级（计时与夹具正常）", ms < FAST_MS);

    fixture_down(&f);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 主判据：等连接期间销毁 —— 等待者与销毁方都必须"立刻"
 * ══════════════════════════════════════════════════════════════════════ */

typedef struct {
    nt_channel_t *ch;
    int           ret;
    uint32_t      ms;
} waiter_arg_t;

static void *wait_connection_thread(void *p) {
    waiter_arg_t *a = (waiter_arg_t *)p;
    uint32_t t0 = pal_get_tick_ms();
    a->ret = nt_channel_wait_connection(a->ch, WAIT_TIMEOUT_MS);
    a->ms = pal_get_tick_ms() - t0;
    return NULL;
}

static void case_channel_cancel(void) {
    printf("\n② 主判据：一个线程停在 nt_channel_wait_connection(ch, %d) 里，"
           "另一线程 nt_channel_destroy(ch)\n", WAIT_TIMEOUT_MS);

    fixture_t f;
    fixture_up(&f);

    waiter_arg_t a = { f.ch, 0, 0 };
    pal_thread_t th;
    if (pal_thread_create(&th, wait_connection_thread, &a) != NT_OK) {
        fixture_die("pal_thread_create 失败");
    }
    pal_sleep_ms(INSIDE_SETTLE_MS);   /* 让它确实进到 socket 读里面 */

    uint32_t t0 = pal_get_tick_ms();
    nt_channel_destroy(f.ch);
    uint32_t destroy_ms = pal_get_tick_ms() - t0;
    f.ch = NULL;                      /* 已释放，夹具不许再碰 */

    pal_thread_join(&th);

    printf("    等待者      → %s（%u ms，超时预算 %d ms）\n",
           ret_name(a.ret), a.ms, WAIT_TIMEOUT_MS);
    printf("    destroy     → %u ms\n", destroy_ms);

    int ok = 1;
    if (a.ms >= FAST_MS) {
        printf("    ── 失败归因 ──\n");
        printf("    等待者没有被叫醒：它等满了超时预算。查 nt_channel_destroy 有没有\n");
        printf("    调 nt_signaling_cancel_waits()（借来的 signaling 那条路），\n");
        printf("    以及 nt_signaling_cancel_waits 里的 ws_shutdown 有没有生效。\n");
        ok = 0;
    }
    if (destroy_ms >= FAST_MS) {
        printf("    ── 失败归因 ──\n");
        printf("    destroy 自己在等在飞调用走光，却等满了 —— 见上一条。\n");
        ok = 0;
    }
    if (a.ret != NT_ERR_ABORTED) {
        printf("    ⚠️ 返回码是 %s（期望 NT_ERR_ABORTED）：销毁已经开始，"
               "channel_call_leave 必须把这个调用归一成 ABORTED。\n", ret_name(a.ret));
        ok = 0;
    }
    verdict("② 等待者 < 1 s 返回 ABORTED 且 destroy < 1 s 返回", ok);

    fixture_down(&f);
}

/* ══════════════════════════════════════════════════════════════════════
 * ③ 3a 判据：nt_wait_connected 期间 nt_disconnect
 * ══════════════════════════════════════════════════════════════════════ */

typedef struct {
    nt_connection_t *conn;
    int              ret;
    uint32_t         ms;
} conn_waiter_arg_t;

static void *wait_connected_thread(void *p) {
    conn_waiter_arg_t *a = (conn_waiter_arg_t *)p;
    uint32_t t0 = pal_get_tick_ms();
    a->ret = nt_wait_connected(a->conn, WAIT_TIMEOUT_MS);
    a->ms = pal_get_tick_ms() - t0;
    return NULL;
}

static void case_conn_cancel(void) {
    printf("\n③ 3a：一个线程停在 nt_wait_connected(conn, %d) 里，"
           "另一线程 nt_disconnect(conn)\n", WAIT_TIMEOUT_MS);

    /* 这里需要 ICE 栈（juice agent），所以本进程要先 nt_init。
     * 放在最后一个用例：nt_cleanup 会 pal_cleanup（Windows 上 WSACleanup）。 */
    if (nt_init(NULL) != NT_OK) {
        printf("    nt_init 失败 —— 跳过（不算红，环境问题）\n");
        return;
    }

    nt_connection_t *conn = nt_connect_no_gather();
    if (!conn) {
        printf("    nt_connect_no_gather 返回 NULL —— 跳过\n");
        nt_cleanup();
        return;
    }

    conn_waiter_arg_t a = { conn, 0, 0 };
    pal_thread_t th;
    if (pal_thread_create(&th, wait_connected_thread, &a) != NT_OK) {
        nt_disconnect(conn);
        nt_cleanup();
        fixture_die("pal_thread_create 失败（③）");
    }
    pal_sleep_ms(INSIDE_SETTLE_MS);   /* 让等待者进到 100 ms 循环里 */

    uint32_t t0 = pal_get_tick_ms();
    nt_disconnect(conn);
    uint32_t disc_ms = pal_get_tick_ms() - t0;

    pal_thread_join(&th);

    printf("    等待者      → %s（%u ms，超时预算 %d ms）\n",
           ret_name(a.ret), a.ms, WAIT_TIMEOUT_MS);
    printf("    nt_disconnect → %u ms\n", disc_ms);

    int ok = 1;
    if (a.ms >= FAST_MS) {
        printf("    ── 失败归因 ──\n");
        printf("    等待者没有被叫醒：查 nt_disconnect 有没有置 aborted 并广播\n");
        printf("    state_cond，以及 wait_connected 循环里有没有判 aborted。\n");
        ok = 0;
    }
    if (disc_ms >= FAST_MS) {
        printf("    ── 失败归因 ──\n");
        printf("    nt_disconnect 自己在等 waiter_count 归零，却等满了 —— 见上一条。\n");
        ok = 0;
    }
    if (a.ret != NT_ERR_ABORTED) {
        printf("    ⚠️ 返回码是 %s（期望 NT_ERR_ABORTED）。\n", ret_name(a.ret));
        ok = 0;
    }
    verdict("③ 等待者 < 1 s 返回 ABORTED 且 nt_disconnect < 1 s 返回", ok);

    nt_cleanup();
}

/* ══════════════════════════════════════════════════════════════════════
 * ④ nt_channel_abort：只关闸、不释放 —— 宿主 join 自己的线程时用
 * ══════════════════════════════════════════════════════════════════════
 *
 * 被测的事实（2026-10-19，pitcher 收尾实测 27.1 s）：
 *
 *   `nt_channel_destroy` 是"叫醒 + 等走光 + 释放"绑在一起的，而宿主（pitcher 的
 *   `shutdown()`）必须先 join worker、再 destroy（T-03 的 A5 顺序）⇒ 中间缺一步
 *   "只叫醒"。`nt_channel_abort()` 就是那一步。
 *
 * 三条判据：
 *   · 在飞的 `nt_channel_wait_connection` 被叫醒，< 1 s 返回 NT_ERR_ABORTED；
 *   · **之后新发的**调用立刻返回 NT_ERR_ABORTED —— 这条保证"abort 之后不会再
 *     新起一条 30 s 的等待"（`channel_call_enter` 关闸）；
 *   · 对象**仍然可用**：随后的 destroy 照常收尾且是毫秒级（没被提前 free）。 */
static void case_channel_abort(void) {
    printf("\n④ nt_channel_abort：叫醒在飞等待、拦住新调用，但**不释放**对象\n");

    fixture_t f;
    fixture_up(&f);

    waiter_arg_t a = { f.ch, 0, 0 };
    pal_thread_t th;
    if (pal_thread_create(&th, wait_connection_thread, &a) != NT_OK) {
        fixture_die("pal_thread_create 失败（④）");
    }
    pal_sleep_ms(INSIDE_SETTLE_MS);   /* 让它确实进到 socket 读里面 */

    uint32_t t0 = pal_get_tick_ms();
    nt_channel_abort(f.ch);
    uint32_t abort_ms = pal_get_tick_ms() - t0;

    pal_thread_join(&th);

    /* abort 之后**新发**的调用：必须立刻被拒（不许再阻塞一个超时窗口）。 */
    uint32_t t1 = pal_get_tick_ms();
    int again = nt_channel_wait_connection(f.ch, WAIT_TIMEOUT_MS);
    uint32_t again_ms = pal_get_tick_ms() - t1;

    /* 对象还在：destroy 必须照常收尾。 */
    uint32_t t2 = pal_get_tick_ms();
    nt_channel_destroy(f.ch);
    uint32_t destroy_ms = pal_get_tick_ms() - t2;
    f.ch = NULL;

    printf("    在飞等待者  → %s（%u ms，超时预算 %d ms）\n",
           ret_name(a.ret), a.ms, WAIT_TIMEOUT_MS);
    printf("    nt_channel_abort → %u ms\n", abort_ms);
    printf("    abort 后新调用   → %s（%u ms）\n", ret_name(again), again_ms);
    printf("    随后的 destroy   → %u ms\n", destroy_ms);

    int ok = 1;
    if (a.ms >= FAST_MS) {
        printf("    ── 失败归因 ──\n");
        printf("    在飞等待者没被叫醒：查 nt_channel_abort 有没有走\n");
        printf("    nt_signaling_cancel_waits()（借来的 signaling 那条路）。\n");
        ok = 0;
    }
    if (a.ret != NT_ERR_ABORTED) {
        printf("    ⚠️ 在飞等待者返回 %s（期望 NT_ERR_ABORTED）。\n", ret_name(a.ret));
        ok = 0;
    }
    if (again != NT_ERR_ABORTED || again_ms >= FAST_MS) {
        printf("    ⚠️ abort 之后的新调用返回 %s / 花了 %u ms（期望立刻 NT_ERR_ABORTED）。\n"
               "       这一条是「不会再有 30 s 阻塞」的保证：channel_call_enter 必须\n"
               "       在 aborted 之后一律拒，否则刚过闸的线程会重新阻塞一个超时窗口。\n",
               ret_name(again), again_ms);
        ok = 0;
    }
    if (destroy_ms >= FAST_MS) {
        printf("    ⚠️ destroy 花了 %u ms —— abort 不该把对象拆掉，destroy 仍要能收尾。\n",
               destroy_ms);
        ok = 0;
    }
    verdict("④ abort 叫醒在飞等待 + 拦新调用 + 对象仍可 destroy", ok);

    fixture_down(&f);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 销毁收口（T-03）：在飞的调用必须被叫醒，销毁方必须等它走光 ===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_baseline();
    case_channel_cancel();
    case_channel_abort();
    case_conn_cancel();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：销毁时在飞的调用被立刻叫醒并返回 ABORTED，销毁方在它们离开后才释放。\n");
        printf("  撤销 nt_signaling_cancel_waits 那一步 ⇒ ② 变红（等待者烧满 30 s）；\n");
        printf("  撤销 nt_disconnect 的 aborted/广播   ⇒ ③ 变红（同样烧满 30 s）；\n");
        printf("  把 nt_channel_abort 改成直接 destroy ⇒ ④ 的 destroy 那条变红（对象已被拆）。\n");
        printf("  原始记录见 docs/evidence/执行轮-20260925/T-03-单元-20260925/。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
