/*
 * test_cancel_start.c — 启动期取消：catcher_cancel_start() 必须叫醒在飞的
 *                       catcher_start()（2026-10-19）
 *
 * 被测的事实（docs/TODO.md §E 第 11 条）：
 *   `catcher_ui_stop` 原先直接 join 跑着 `catcher_start()` 的线程，而那条线程
 *   可能停在 `nt_channel_wait_connection(…, 60000)` 上 —— 等待的主体是一次
 *   socket 读，join 谁也等不到短的。catcher 侧补上的入口是
 *   `catcher_cancel_start()`（底层是 `nt_channel_abort()`：只叫醒、不释放）。
 *
 * 用例
 * ────
 *   ① 契约：NULL 被拒；没有在飞的 start 时返回 NOT_STARTED（且不碰任何状态）；
 *   ② 主判据：一条线程停在 `catcher_start()` 里，另一条线程调
 *      `catcher_cancel_start()` ⇒
 *         · cancel 返回 `CATCHER_OK`；
 *         · start 线程 < 1 s 返回 `CATCHER_ERR_CANCELED`。
 *
 * 🔴 ② 的"1 秒"是**唯一有判别力的量**：撤销修复后它不是"崩一下再起来"，
 *    而是照常等满 60 s 超时（确定性变红 —— 与 nat_traverse 的
 *    `test_channel_cancel` ②④ 同一形状）。
 *
 * 夹具：`nat_traverse/tests/mock_ws_server.c`。脚本为空 ⇒ 客户端收到
 * register_ack 之后服务端什么都不推 ⇒ `catcher_start()` 必然停在
 * `nt_channel_wait_connection` 的那次 socket 读上。
 *
 * 🔴 配置里 `stun_server = ""`：**空串不是 NULL** ⇒ 不会回落到 nat_traverse
 *    默认的 Google STUN；`nt_gather_candidates` 只枚举本地网卡。用例因此
 *    不依赖外网，也不受 STUN 超时影响（否则计时判据会随网络状况漂）。
 */

#include "catcher.h"
#include "mock_ws_server.h"
#include "pal/pal.h"

#include <nat_traverse.h>

#include <stdio.h>
#include <string.h>

#define FAST_MS          1000   /* 「立刻」的判据线 */
#define SETTLE_MS        800    /* 让 start 线程走到等待点的窗口（不构成判据） */
#define JOIN_BUDGET_MS   5000   /* 撤销修复时是 60 s ⇒ 这里 5 s 足够区分 */

static int g_fails;

static void verdict(const char *label, int ok)
{
    printf("  %-52s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) {
        g_fails++;
    }
}

/* ── 夹具 ─────────────────────────────────────────────────────────────────── */

typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    char             url[64];
} fixture_t;

static int fixture_up(fixture_t *f)
{
    static const char *const empty_script[] = { NULL };   /* 只回 register_ack */

    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) {
        return 0;
    }
    f->sc.srv = &f->srv;
    f->sc.script = empty_script;
    f->sc.delay_before_ms = 0;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) {
        return 0;
    }
    mock_ws_url(&f->srv, f->url, sizeof(f->url));
    return 1;
}

/* 服务端线程要等客户端断开才会退出 drain 循环 ⇒ 这里必须给它预算，
 * 否则被测缺陷会把整个用例**无声地挂死**（pal_thread_join 没有超时）。 */
static void fixture_down(fixture_t *f)
{
    uint32_t t0 = pal_get_tick_ms();

    while (!f->sc.finished) {
        if (pal_get_tick_ms() - t0 > 10000) {
            printf("    ⏱[卡住] 夹具服务端线程 10 s 未收工，放弃等待\n");
            return;
        }
        pal_sleep_ms(20);
    }
    pal_thread_join(&f->srv_th);
    mock_ws_close(&f->srv);
}

/* ── start 线程 ───────────────────────────────────────────────────────────── */

typedef struct {
    catcher_client_t *c;
    int               rc;
    volatile int      done;
} start_arg_t;

static void *start_thread(void *p)
{
    start_arg_t *a = (start_arg_t *)p;

    a->rc = catcher_start(a->c);
    a->done = 1;
    return NULL;
}

static int join_bounded(pal_thread_t *th, start_arg_t *a, uint32_t budget_ms)
{
    uint32_t t0 = pal_get_tick_ms();

    while (!a->done) {
        if (pal_get_tick_ms() - t0 > budget_ms) {
            return 0;
        }
        pal_sleep_ms(20);
    }
    pal_thread_join(th);
    return 1;
}

/* ── 用例 ─────────────────────────────────────────────────────────────────── */

static catcher_client_t *make_client(fixture_t *f)
{
    catcher_config_t cfg;
    catcher_client_t *c = NULL;
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.coordinator_url = f->url;
    cfg.host_id = "cancel-test-host";
    cfg.client_id = "cancel-test";
    /* 空串 ≠ NULL ⇒ 不回落到 Google STUN（见文件头）。 */
    cfg.stun_server = "";
    /* 只留 error：本用例的成功路径没有 error 级日志，输出干净；
     * 失败路径（含撤销修复后的 60 s 等待）仍能看到关键行。 */
    cfg.log_level = 4;

    rc = catcher_create(&cfg, &c);
    if (rc != CATCHER_OK) {
        printf("  [夹具故障] catcher_create 失败：%s（%d）\n", catcher_strerror(rc), rc);
        return NULL;
    }
    return c;
}

int main(void)
{
    fixture_t f;
    catcher_client_t *c;
    start_arg_t a;
    pal_thread_t th;
    int rc;
    uint32_t t0;
    uint32_t elapsed;

    printf("== catcher_cancel_start：启动期取消 ==\n");

    /* 夹具用的是 nat_traverse 的 pal 原语（线程 / 计时 / socket），
     * 而它不在 catcher.dll 的导出表里 —— 本用例直接链了 nat_traverse 静态库，
     * 所以这里要自己初始化那一份。 */
    if (pal_init() != NT_OK) {
        fprintf(stderr, "\n[夹具故障] pal_init 失败\n");
        return 3;
    }

    if (!fixture_up(&f)) {
        fprintf(stderr, "\n[夹具故障] mock WS 服务端没起来 —— 这不是被测缺陷。\n");
        return 3;
    }

    c = make_client(&f);
    if (c == NULL) {
        return 3;
    }

    /* ① 契约 */
    printf("\n① 契约\n");
    verdict("① NULL ⇒ INVALID_ARG",
            catcher_cancel_start(NULL) == CATCHER_ERR_INVALID_ARG);
    verdict("① 没有在飞的 start ⇒ NOT_STARTED",
            catcher_cancel_start(c) == CATCHER_ERR_NOT_STARTED);

    /* ② 主判据 */
    printf("\n② 主判据：start 停在等连接时取消\n");

    memset(&a, 0, sizeof(a));
    a.c = c;
    if (pal_thread_create(&th, start_thread, &a) != NT_OK) {
        printf("  [夹具故障] pal_thread_create 失败\n");
        catcher_destroy(c);
        return 3;
    }

    /* 不构成判据，只用于消除"线程还没走到等待点"的竞态。 */
    pal_sleep_ms(SETTLE_MS);

    t0 = pal_get_tick_ms();
    rc = catcher_cancel_start(c);
    verdict("② 在飞时 cancel 返回 OK", rc == CATCHER_OK);

    if (!join_bounded(&th, &a, JOIN_BUDGET_MS)) {
        /* 撤销修复后的形态：start 线程照旧等满 60 s。此时**不能** destroy
         * 客户端（start 线程还在用它），直接让进程退出。 */
        verdict("② start 在 5 s 内收工", 0);
        printf("\n[结果] 失败（start 线程未在预算内收工）\n");
        return 1;
    }

    elapsed = pal_get_tick_ms() - t0;
    printf("    cancel → start 返回：%u ms（rc=%d %s）\n",
           elapsed, a.rc, catcher_strerror(a.rc));
    verdict("② start 返回 CANCELED", a.rc == CATCHER_ERR_CANCELED);
    verdict("② 取消在 1 s 内生效", elapsed < FAST_MS);

    /* 取消过的 start 没有留下会话 ⇒ destroy 是安全的（不应再有 stop 路径）。 */
    catcher_destroy(c);
    fixture_down(&f);
    pal_cleanup();

    printf("\n[结果] %s（失败 %d 条）\n", g_fails ? "失败" : "通过", g_fails);
    return g_fails ? 1 : 0;
}
