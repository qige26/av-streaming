/*
 * test_signaling_cancel - T-02：等待可取消 + 销毁收口
 *
 * 背景（《nat_traverse 稳定性提升实施方案》§4，审查报告 A2 的**生命周期那一半**）：
 *   nt_signaling_disconnect() 原来直接 ws_close（内部 free(ws)）再 free(sig)，
 *   而本库有 12 个阻塞接收 API、超时最长 350 s ⇒ 正停在 ws_recv_text 里的线程
 *   无从得知，且会碰到已释放的内存。
 *
 * 本文件把 T-02 的两条**可单元级判定**的性质钉住：
 *   ① 一个线程停在 30 s 的等待里时调 disconnect ⇒ 等待者**立刻**返回
 *      NT_ERR_ABORTED、disconnect 也在预算内返回、进程不崩。
 *      🔴 它同时是「ws_shutdown 真的能打断阻塞中的读」这条**平台假设**的判据 ——
 *         它是整套修法唯一依赖的平台行为，Windows 上阻塞的是 select 而不是 recv。
 *   ② 多个等待者时，计数器仍然收得干净（N>1 时不能只减到一个就放行）。
 *   ③ 重连带换 socket 的那条路（J2）不再在读者身下 ws_close。
 *
 * ── 撤销修复 ⇒ 变红 ──
 *   把 ws_shutdown() 改成空实现 ⇒ ① 的 disconnect 会**卡满 30 s**（没人打断那个
 *   阻塞的 select/recv），超预算即失败。证据见 docs/evidence/T-02-20260925/。
 *
 * 📌 诚实边界（写在文件里，免得被后来的人当成"已覆盖"）：
 *   - 「销毁**不释放**在飞等待」这一半（waiter_count）在 Windows 上**没有**判别力：
 *     没有 ASan 时，撤销它以后 residue 只是"对已释放 ws/sig 的读写"，用例**照样绿**。
 *     它的必要性只能由代码与顺序论证，本用例**不声称**验证了它。
 *   - ③ 走的是"连接已死 ⇒ 重连时把旧 socket 交出去"这条**确定性**的路；
 *     "读者**正停着**时被换下"那个更窄的窗口在本机造不出来（停在 socket 上的读者
 *     本身就是那条 socket 死亡的第一观察者，它总比重连先醒）。
 *
 * 约定：退出码 = 失败条数（0 = 全绿），与 test_signaling_dispatch 一致。
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：本用例用到的部分符号（裸 ICE 原语 / 信令内部件）已从公开头
 * 移入 nt_api_internal.h。**必须显式包含** —— 漏了它 MSVC 会按"隐式 int 声明"
 * 放行（C4013），指针返回值被截成 int，症状是段错误而不是编译错误。 */
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* 「立刻返回」的预算。被测 API 自己的超时是 30 s ⇒ 这个数把"被打断"与"等满"分开。 */
#define WBUDGET_MS      2000
#define API_TIMEOUT_MS  30000
#define SRV_JOIN_BUDGET_MS 30000

static int g_failures;

static void check(const char *what, int ok, long observed) {
    printf("  %s %s (实测 %ld)\n", ok ? "[PASS]" : "[FAIL]", what, observed);
    /* 🔴 必须立刻落盘：本用例**会在被测缺陷上直接崩**（撤销修复时实测 3/3 段错误），
     * 而重定向到文件时 stdout 是块缓冲的 —— 不刷的话"崩在哪一条判据上"就没了。 */
    fflush(stdout);
    if (!ok) g_failures++;
}

/* ── 夹具 ── */

typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
} fixture_t;

/* 夹具起不来就**立刻结束进程**，不返回：此刻服务端线程多半阻塞在 accept 上，
 * 而"关监听套接字来唤醒 accept"并不跨平台可靠。夹具故障要让所有结论一起作废，
 * 不该混进用例的 FAIL 里。（与 test_signaling_dispatch.c 同一条理由。） */
static void fixture_die(const char *what, const char *detail) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s%s\n  这不是被测缺陷，是夹具没过。\n", what, detail);
    exit(3);
}

static void fixture_up(fixture_t *f) {
    char url[64];
    nt_candidates_t local;

    memset(f, 0, sizeof(*f));
    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）", "");

    f->sc.srv = &f->srv;
    f->sc.script = NULL;   /* 一帧都不推：连接挂在那里 ⇒ 等待者必然阻塞在 recv */
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败", "");

    mock_ws_url(&f->srv, url, sizeof(url));
    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL", "");

    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "catcher", "T02-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 未完成", "（握手/register_ack 没走通）");
    }
}

/* pal_thread_join 没有超时参数（Windows 侧就是 WaitForSingleObject(INFINITE)），
 * 而被测缺陷真的能把读线程卡住 ⇒ 必须有预算，否则整个用例**无声挂死**。
 * 超预算 = 被测缺陷的证据：报出来并终止（退出码 4）。 */
static void join_bounded(volatile int *done, pal_thread_t *t, uint32_t budget_ms) {
    uint32_t t0 = pal_get_tick_ms();
    while (!*done) {
        if (pal_get_tick_ms() - t0 > budget_ms) {
            printf("  [FAIL] 线程超过 %u ms 未返回 —— **被测缺陷**（卡在库调用里），终止。\n",
                   budget_ms);
            fflush(stdout);
            exit(4);
        }
        pal_sleep_ms(20);
    }
    pal_thread_join(t);
}

static void fixture_down(fixture_t *f) {
    if (f->sig) {
        nt_signaling_disconnect(f->sig);
        f->sig = NULL;
    }
    join_bounded(&f->sc.finished, &f->srv_th, SRV_JOIN_BUDGET_MS);
    mock_ws_close(&f->srv);
}

/* ── 等待者线程 ── */

typedef struct {
    nt_signaling_t *sig;
    int             which;        /* 用哪个阻塞 API */
    volatile int    done;
    volatile int    rc;
    volatile uint32_t elapsed_ms;
} waiter_t;

static void *waiter_fn(void *arg) {
    waiter_t *w = (waiter_t *)arg;
    uint32_t t0 = pal_get_tick_ms();

    switch (w->which) {
    case 0: {
        nt_candidates_t c;
        const char *sess = NULL;
        w->rc = nt_signaling_wait_candidates(w->sig, &c, &sess, API_TIMEOUT_MS, 0);
        /* 取消路径上 *sess 指向 w->sig 内部，返回后不得使用 —— 本用例也不使用。 */
        break;
    }
    case 1:
        w->rc = nt_signaling_wait_ready(w->sig, API_TIMEOUT_MS);
        break;
    case 2: {
        /* 📌 2026-09-30 P1.5：这一档原来调 `nt_signaling_wait_connection_ready`，
         * 该函数随端口预测特性删除。换用 `nt_signaling_wait_start_phase2`
         * （公开头里剩下的、另一条阻塞接收路径）—— 本用例的题目是
         * **"取消能不能叫醒任何一个在飞等待"**，换的只是那个"等待"的取样点。 */
        int audio = 0, control = 0;
        w->rc = nt_signaling_wait_start_phase2(w->sig, &audio, &control, API_TIMEOUT_MS);
        break;
    }
    default: {
        nt_machine_entry_t m;
        memset(&m, 0, sizeof(m));
        w->rc = nt_signaling_list_machines(w->sig, &m, 1, API_TIMEOUT_MS);
        break;
    }
    }

    w->elapsed_ms = pal_get_tick_ms() - t0;
    w->done = 1;
    return NULL;
}

/* ── ① 单个等待者 ── */

static void case_single(void) {
    fixture_t f;
    waiter_t w;
    pal_thread_t t;
    uint32_t t0, dt;

    printf("\n① 一个等待者停在 30s 的 wait_candidates 里，主线程 disconnect\n");
    fixture_up(&f);

    memset(&w, 0, sizeof(w));
    w.sig = f.sig;
    w.which = 0;
    if (pal_thread_create(&t, waiter_fn, &w) != NT_OK) fixture_die("pal_thread_create 失败", "");

    /* 等它真的停进 recv 里再动手。API 调用是紧接着的，300 ms 足够；
     * 这也是「disconnect 那一侧要真的有东西可等」的前提。 */
    pal_sleep_ms(300);

    t0 = pal_get_tick_ms();
    nt_signaling_disconnect(f.sig);
    dt = pal_get_tick_ms() - t0;
    f.sig = NULL;   /* 已被 disconnect 释放 */

    check("disconnect 在预算内返回（没被 30s 拖住）", dt <= WBUDGET_MS, (long)dt);

    join_bounded(&w.done, &t, WBUDGET_MS + 3000);
    check("等待者返回 NT_ERR_ABORTED（不是超时、不是断开）",
          w.rc == NT_ERR_ABORTED, (long)w.rc);
    check("等待者没有等满 30s", w.elapsed_ms < WBUDGET_MS + 1000, (long)w.elapsed_ms);

    fixture_down(&f);
}

/* ── ② 多个等待者 ── */

/* 🔴 本用例**故意**让两个等待者停在同一条 socket 上 —— 那是 A1 的形态，
 *    也是本库头文件里明写的契约违规（"一条信令连接 = 一个读线程"）。
 *    这里既不验证它、也不宽恕它：它唯一的作用是把**计数器**在 N>1 时走到，
 *    因为「只减到一个就放行」这类错在 N==1 的用例里看不出来。
 *    A1 本身归 T-01（已搁置）。 */
static void case_multi(void) {
    fixture_t f;
    waiter_t w[2];
    pal_thread_t t[2];
    uint32_t t0, dt;
    int i;

    printf("\n② 两个等待者（不同 API），主线程 disconnect\n");
    fixture_up(&f);

    for (i = 0; i < 2; i++) {
        memset(&w[i], 0, sizeof(w[i]));
        w[i].sig = f.sig;
        w[i].which = i;   /* 0 = wait_candidates, 1 = wait_ready */
        if (pal_thread_create(&t[i], waiter_fn, &w[i]) != NT_OK)
            fixture_die("pal_thread_create 失败", "");
    }
    pal_sleep_ms(300);

    t0 = pal_get_tick_ms();
    nt_signaling_disconnect(f.sig);
    dt = pal_get_tick_ms() - t0;
    f.sig = NULL;

    check("disconnect 在预算内返回", dt <= WBUDGET_MS, (long)dt);

    for (i = 0; i < 2; i++) {
        join_bounded(&w[i].done, &t[i], WBUDGET_MS + 3000);
    }
    for (i = 0; i < 2; i++) {
        char label[64];
        snprintf(label, sizeof(label), "等待者 #%d 返回 NT_ERR_ABORTED", i);
        check(label, w[i].rc == NT_ERR_ABORTED, (long)w[i].rc);
    }

    fixture_down(&f);
}

/* ── ③ J2：换 socket 的那条路 ── */

/* 🔴 本用例**不声称**验证了 J2 那个窄窗口。
 *
 * 它验证的是：`signaling_try_reconnect` 这条换 socket 的路（J2 改的就是它）
 * 在"连接已死"这个**确定性**条件下跑得通、不崩、之后还能正常销毁。
 * 为什么不测那个窄窗口：停在 socket 上的读者本身就是那条 socket 死亡的第一观察者，
 * 它总比重连先醒 ⇒ 本机造不出"读者正停着时被换下"的确定性时序。
 *
 * 📌 等待者在这里返回 NT_ERR_TIMEOUT(-3) 而不是 NT_ERR_NETWORK(-2)，是**已知的**
 *    `ws_client` 取值域问题，不是 T-02 带来的：Windows 上对端 closesocket 会让
 *    阻塞的 recv 以 WSAECONNRESET(10054) 失败 ⇒ `RECV_ERR` ⇒ `WS_RECV_ERROR(-1)`，
 *    而调用方那句 `if (rlen < 0) return NT_ERR_TIMEOUT;`（T-20 的判序）读不出区别。
 *    §10.13 已记在案，方案 §11.6 明确把它留给单独一轮（要同时改 8 个调用点）。 */
static void case_retire_on_reconnect(void) {
    fixture_t f;
    waiter_t w;
    pal_thread_t t;
    int ret;
    int i;

    printf("\n③ 连接已死时的重连：换 socket 那条路（J2）跑得通、不崩\n");
    fixture_up(&f);

    nt_signaling_set_reconnect_enabled(f.sig, 1);

    memset(&w, 0, sizeof(w));
    w.sig = f.sig;
    w.which = 0;
    if (pal_thread_create(&t, waiter_fn, &w) != NT_OK) fixture_die("pal_thread_create 失败", "");
    pal_sleep_ms(300);

    /* 服务端把连接关掉（协调器掉线）⇒ 等待者自行返回。 */
    mock_ws_close(&f.srv);
    join_bounded(&w.done, &t, WBUDGET_MS + 3000);
    check("等待者因连接关闭而返回（TIMEOUT / NETWORK 二者之一）",
          w.rc == NT_ERR_TIMEOUT || w.rc == NT_ERR_NETWORK, (long)w.rc);

    /* 那条错误路径**不会**清 connected（T-20 的判序：超时 ≠ 断开）⇒ 要先把
     * connected 打下去，下一次调用才会真的去重连。第一次 send 可能仍被 TCP 缓冲
     * 接受，所以这里给几拍预算，逐拍核实。 */
    for (i = 0; i < 4 && nt_signaling_is_connected(f.sig); i++) {
        (void)nt_signaling_request_session(f.sig, "no-such-machine");
    }
    check("连接死掉后不再自称已连接", nt_signaling_is_connected(f.sig) == 0,
          (long)nt_signaling_is_connected(f.sig));

    /* 这一次必然走 signaling_try_reconnect：它要把 sig->ws（那条已死的连接）
     * 交给 retired 链（J2），再连到那个已经没人听的端口 ⇒ 失败。
     * 目标：不崩，且旧 socket 被干净地关掉。 */
    ret = nt_signaling_request_session(f.sig, "no-such-machine");
    check("重连失败时返回错误而不是崩", ret != NT_OK, (long)ret);
    check("重连失败后仍然不自称已连接", nt_signaling_is_connected(f.sig) == 0,
          (long)nt_signaling_is_connected(f.sig));

    /* sig 仍然可用：销毁要能正常走完（旧 socket 若还挂在 retired 链上，这里会一并关掉） */
    nt_signaling_disconnect(f.sig);
    f.sig = NULL;
    check("J2 那条路之后仍然能正常销毁", 1, 1);

    fixture_down(&f);
}

int main(void) {
    printf("=== test_signaling_cancel (T-02) ===\n");
    printf("判据预算：等待者与 disconnect 都应在 %u ms 内返回（被测 API 自己的超时是 %u ms）\n",
           WBUDGET_MS, API_TIMEOUT_MS);

    if (pal_init() != 0) {
        fprintf(stderr, "[夹具故障] pal_init 失败\n");
        return 3;
    }

    case_single();
    case_multi();
    case_retire_on_reconnect();

    pal_cleanup();

    printf("\n=== 判读 ===\n");
    if (g_failures == 0) {
        printf("  全绿：等待被打断、销毁收口、J2 那条路不崩。\n");
    } else {
        printf("  失败 %d 条。\n", g_failures);
        printf("  📌 若 ① 的 disconnect 卡满 30 s：先查 ws_shutdown() 是否真的打断了阻塞的读\n"
               "     （Windows 上阻塞的是 recv_exact 里的 select，不是 recv）。\n");
    }
    printf("  退出码 = 失败条数（%d）\n", g_failures);
    return g_failures;
}
