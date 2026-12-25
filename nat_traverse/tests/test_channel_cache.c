/*
 * test_channel_cache.c - 进程级候选缓存：并发建连只该采一轮（T-12）
 *
 * 被测缺陷：`channel.c` 的候选缓存 `g_cached_candidates` / `g_cached_valid` 是
 * **进程级静态**，两个通道可以同时走到 `nt_channel_connect`（同一文件 TC12 就是
 * 一个通道在子线程、一个在主线程）。没有锁 ⇒ 两个线程同时看到 invalid、
 * 同时去采一轮 STUN（10 秒量级的阻塞探测），然后**后写的覆盖先写的**。
 * 这不是"多花点时间"：`ch->local_candidates` 是拷给信令用的，覆盖窗口里
 * 两个通道可能拿到半新半旧的候选集。
 *
 * 判据（**离线**，靠本地 mock STUN 端点数请求）：
 *   4 个线程、4 条通道、几乎同时 nt_channel_connect ⇒
 *   夹具应当**只看到 1 次** STUN 探测（缓存命中），且 4 个线程全部返回（无死锁）。
 *   夹具每次应答故意延迟 300 ms：没有这个延迟，第一个采集可能在别人还没进临界区时
 *   就做完了，用例会时红时绿 —— 延迟把竞争窗口撑开，使"没有锁 ⇒ 4 次"成为必然。
 *
 * ⚠️ 协调器指向 `ws://127.0.0.1:1`（保证连接被拒）。本用例**不**关心建连成败，
 *    只关心"采集发生了几次"与"有没有卡住" —— 信令那段是 gather 之后的事。
 */
#include "nat_traverse.h"
#include "channel.h"          /* nt_channel_* —— 不在 nat_traverse.h 里 */
#include "mock_stun_server.h"
#include "pal/pal.h"

#include <stdio.h>
#include <string.h>

#define N_THREADS      4
#define CONNECT_BUDGET_MS 30000   /* 正常是毫秒级；给足余量只为区分"慢"与"卡死" */
#define MOCK_DELAY_MS  300

static int g_fails;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            g_fails++; \
        } \
    } while (0)

typedef struct {
    nt_channel_t *ch;
    volatile int  done;
    int           ret;
} worker_t;

static void *connect_worker(void *arg) {
    worker_t *w = (worker_t *)arg;
    w->ret = nt_channel_connect(w->ch);
    w->done = 1;
    return NULL;
}

/* pal_thread_join **没有超时参数**（Windows 侧是 WaitForSingleObject(INFINITE)）。
 * 没有预算的话，被测的那把锁一旦出问题，整个用例会**无声挂死** ——
 * 而那恰恰是最该被看见的结果。超预算 = 判定失败并终止。 */
static void join_bounded(const char *who, worker_t *w, pal_thread_t *t, uint32_t budget_ms) {
    uint32_t t0 = pal_get_tick_ms();
    while (!w->done) {
        if (pal_get_tick_ms() - t0 > budget_ms) {
            printf("\n  ⏱[卡住] %s 超过 %u ms 未返回 —— 判定失败并终止。\n"
                   "     候选缓存那把锁在 gather 期间是**持有着**的，所以一个线程卡在\n"
                   "     STUN 里，其余三个就会一直等在锁上。这是**被测缺陷**，不是夹具问题。\n",
                   who, budget_ms);
            fflush(stdout);
            exit(4);
        }
        pal_sleep_ms(20);
    }
    pal_thread_join(t);
}

int main(void) {
    printf("=== test_channel_cache ===\n");

    char srv[64];
    mock_stun_server_t *stun = mock_stun_start(MOCK_DELAY_MS, srv, sizeof(srv));
    if (!stun) {
        fprintf(stderr, "mock_stun_start failed\n");
        return 1;
    }

    nt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.stun_server  = srv;
    cfg.stun_server2 = NULL;

    int failed = 0;

    if (nt_init(&cfg) != NT_OK) {
        fprintf(stderr, "nt_init failed\n");
        mock_stun_stop(stun);
        return 1;
    }
    printf("  mock STUN: %s（每次应答延迟 %d ms）\n", srv, MOCK_DELAY_MS);

    /* 4 条通道，同一条配置；协调器指向一个必然拒绝的端口 —— 建连失败是预期的，
     * 我们要看的是 gather 那一段。 */
    nt_channel_config_t ccfg;
    memset(&ccfg, 0, sizeof(ccfg));
    ccfg.role            = NT_ROLE_CLIENT;
    ccfg.coordinator_url = "ws://127.0.0.1:1/ws";
    ccfg.client_id       = "test-client";
    /* 📌 这里原本还有 `ccfg.stun_server = srv;`。2026-09-29 P1 删掉了该字段 ——
     * 它当时是**写-only**：channel.c 只做 strdup/free 从不读，真正决定 STUN
     * 服务器的是上面那句 `nt_init(&cfg)`（读方 ice_agent.c 走 nt_get_config()）。
     * 删掉它**不改变本用例的任何判据** —— 这正是一条"赋值处存在、读取方不存在"
     * 的证据，改完夹具被问的次数一模一样。 */

    nt_channel_t *chs[N_THREADS];
    for (int i = 0; i < N_THREADS; i++) {
        chs[i] = nt_channel_create(&ccfg);
        CHECK(chs[i] != NULL, "nt_channel_create failed");
    }

    worker_t   w[N_THREADS];
    pal_thread_t th[N_THREADS];
    memset(w, 0, sizeof(w));

    printf("\n  ① %d 个线程几乎同时 nt_channel_connect …\n", N_THREADS);
    for (int i = 0; i < N_THREADS; i++) {
        w[i].ch = chs[i];
        if (pal_thread_create(&th[i], connect_worker, &w[i]) != NT_OK) {
            fprintf(stderr, "FAIL: cannot start worker %d\n", i);
            g_fails++;
            w[i].done = 1;              /* 别让它下面等一个永远不会置位的标志 */
        }
    }

    printf("  ② 等全部返回（预算 %d ms）…\n", CONNECT_BUDGET_MS);
    for (int i = 0; i < N_THREADS; i++) {
        char who[32];
        snprintf(who, sizeof(who), "connect worker #%d", i);
        join_bounded(who, &w[i], &th[i], CONNECT_BUDGET_MS);
    }

    int probes = mock_stun_request_count(stun);
    printf("\n  ③ 结果：mock STUN 收到 %d 次探测（期望 1）；各线程返回码 = {%d, %d, %d, %d}\n",
           probes, w[0].ret, w[1].ret, w[2].ret, w[3].ret);

    /* 核心断言：缓存生效 ⇒ 整轮只采一次 */
    CHECK(probes == 1,
          "concurrent connects must reuse the cached candidates (exactly 1 probe)");
    /* 4 个线程都必须返回 —— join_bounded 已经保证没卡死，这里确认返回值一致
     * （协调器不可达 ⇒ 都应当是同一个错误，而不是有线程拿到了半截状态） */
    for (int i = 0; i < N_THREADS; i++) {
        CHECK(w[i].ret == w[0].ret, "all workers should fail the same way (coordinator is down)");
        CHECK(w[i].ret != NT_OK, "connecting to a dead coordinator must not report success");
    }

    failed = g_fails;

    for (int i = 0; i < N_THREADS; i++) nt_channel_destroy(chs[i]);
    mock_stun_stop(stun);   /* 先停夹具：nt_cleanup() 会 WSACleanup() */
    nt_cleanup();

    printf("\nResults: %s (%d 条断言失败)\n", failed ? "FAILED" : "ALL PASSED", failed);
    return failed;
}
