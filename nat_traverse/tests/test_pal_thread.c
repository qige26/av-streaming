/*
 * test_pal_thread.c - PAL 线程句柄的契约（T-09 与 T-10）
 *
 * 这两条是**同一个形状**的缺陷：线程句柄的生命周期没人负责，而且两个平台的行为不一致。
 *
 * T-09（create 失败后 join）：
 *   `channel.c:448` 的写法是
 *       pal_thread_t t1, t2;                 ← 栈上未初始化
 *       pal_thread_create(&t1, ...);
 *       pal_thread_create(&t2, ...);
 *       pal_thread_join(&t1);  pal_thread_join(&t2);   ← 无条件 join
 *   ⇒ create 一旦失败且**不写** *t，join 就会去 join 一个栈上垃圾值。
 *   POSIX 侧原来正是这样；Windows 只在 CreateThread 失败那条路上顺带写 NULL，
 *   参数检查那条早退路**没写** —— 两个平台不对称，而调用方是按"写了"写的。
 *
 * T-10（线程自己退出后句柄没人回收）：
 *   有一条线程是**自己决定退出**的（keepalive 连续 3 次失败 → 置 ERROR → return），
 *   它没有 join 者，而 Windows 的 pal_thread_t 是个 HANDLE（不 CloseHandle 就泄漏）。
 *   ⇒ 新增 pal_thread_detach()：交还句柄但**不等**。本用例钉住它的契约。
 *
 * ⚠️ 本用例**不能**覆盖的：真正让 `pthread_create` 失败（那需要把进程顶到
 *    RLIMIT_NPROC 之类的资源上限）。这里走的是参数检查那条失败路径 ——
 *    它同样是"失败路径没写 *t"，且是唯一可移植地能触发的一条。
 */
#include "pal/pal.h"
#include "nat_traverse.h"

#include <stdio.h>
#include <string.h>

static int g_fails;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            g_fails++; \
        } \
    } while (0)

/* "这不是一个线程"的值：填 0xAB，保证任何平台上都非零（不能被当成"没有线程"）。 */
static pal_thread_t no_such_thread(void) {
    pal_thread_t t;
    memset(&t, 0xAB, sizeof(t));
    return t;
}

static int is_no_thread(pal_thread_t t) {
    pal_thread_t zero;
    memset(&zero, 0, sizeof(zero));
    return memcmp(&t, &zero, sizeof(t)) == 0;
}

/* ── 线程函数 ── */

typedef struct {
    volatile int  ran;          /* 线程体跑到过 */
    volatile int  finished;     /* 线程体已收工 */
    uint32_t      sleep_ms;
} thread_ctx_t;

static void *worker(void *arg) {
    thread_ctx_t *ctx = (thread_ctx_t *)arg;
    ctx->ran = 1;
    if (ctx->sleep_ms) pal_sleep_ms(ctx->sleep_ms);
    ctx->finished = 1;
    return NULL;
}

/* 带预算的等待：pal_thread_join 没有超时参数，直接 join 会让用例**无声挂死**。 */
static int wait_flag(volatile int *flag, uint32_t budget_ms) {
    uint32_t t0 = pal_get_tick_ms();
    while (!*flag) {
        if (pal_get_tick_ms() - t0 > budget_ms) return 0;
        pal_sleep_ms(10);
    }
    return 1;
}

/* ── ① create 失败必须留下"没有线程"，join 才安全（T-09） ── */

static void case_create_failure_leaves_no_thread(void) {
    printf("\n① create 失败 ⇒ 句柄必须是「没有线程」，join 必须是空操作\n");

    pal_thread_t t = no_such_thread();

    /* 参数检查这条失败路径：func 为空 */
    int ret = pal_thread_create(&t, NULL, NULL);
    CHECK(ret == NT_ERR_INVALID, "create(NULL func) should return NT_ERR_INVALID");
    CHECK(is_no_thread(t),
          "create failed but left *t undefined — the next unconditional join joins garbage");

    /* 失败之后 join 必须立刻返回（不是挂死，也不是 join 垃圾） */
    uint32_t t0 = pal_get_tick_ms();
    pal_thread_join(&t);
    uint32_t dt = pal_get_tick_ms() - t0;
    printf("     create(ret=%d) → join 用时 %u ms\n", ret, dt);
    CHECK(dt < 100, "join after a failed create must be a no-op, not a wait");

    /* join 只读*不读*句柄就返回；重复 join 也应当安全 */
    pal_thread_join(&t);
}

/* ── ② 调用方的真实写法：无条件 join 两个未初始化的句柄 ── */

static void case_unconditional_join(void) {
    printf("\n② 照 channel.c:448 的写法：t1/t2 都无条件 join（其中一个 create 会失败）\n");

    thread_ctx_t ctx = {0};
    ctx.sleep_ms = 50;

    pal_thread_t t1 = no_such_thread();
    pal_thread_t t2 = no_such_thread();     /* ← 栈上未初始化，故意填垃圾 */

    /* t1 正常起；t2 失败（func 为空）—— 这正是 T-09 的场景。
     * 原来 POSIX 侧的 t2 会保持垃圾值，下面的 join 就是 UB。
     *
     * ⚠️ 但在 **Windows** 上这一条**不会变红**：join 一个伪造的 HANDLE 只是让
     *    WaitForSingleObject/CloseHandle 悄悄失败，不会崩、也不会挂。真正的
     *    证据是 ① 那条断言（它读的是句柄值本身）。保留 ② 是为了在 POSIX 上
     *    跑 CI 时能抓住回归 —— 那里的后果不是"悄悄失败"，是 UB。 */
    CHECK(pal_thread_create(&t1, worker, &ctx) == NT_OK, "t1 should start");
    CHECK(pal_thread_create(&t2, NULL, &ctx) == NT_ERR_INVALID, "t2 must fail");

    pal_thread_join(&t1);
    pal_thread_join(&t2);                   /* 必须安全 */

    printf("     t1 跑完=%d（期望 1）\n", ctx.finished);
    CHECK(ctx.finished == 1, "t1 should have run to completion");
}

/* ── ③ 正常 create/join 往返，且 join 之后句柄被清零 ── */

static void case_join_round_trip(void) {
    printf("\n③ create/join 往返：join 之后句柄应清零（两个平台一致）\n");

    thread_ctx_t ctx = {0};
    ctx.sleep_ms = 30;

    pal_thread_t t = no_such_thread();
    CHECK(pal_thread_create(&t, worker, &ctx) == NT_OK, "create should succeed");
    CHECK(!is_no_thread(t), "a live thread handle must not read as 'no thread'");

    CHECK(wait_flag(&ctx.finished, 5000), "thread should finish on its own");
    pal_thread_join(&t);
    CHECK(ctx.ran == 1, "thread body should have run");

    CHECK(is_no_thread(t), "join must clear the handle");
    /* 再 join 一次、以及 join 之后再 detach，都必须是安全空操作 */
    pal_thread_join(&t);
    pal_thread_detach(&t);
    printf("     join 之后句柄已清零，重复 join/detach 均安全\n");
}

/* ── ④ detach：不等，也不取消（T-10 的核心契约） ── */

static void case_detach_running_thread(void) {
    printf("\n④ detach 一个**仍在运行**的线程：立刻返回、不取消、句柄交还\n");

    thread_ctx_t ctx = {0};
    ctx.sleep_ms = 1200;                    /* 远大于下面的预算 ⇒ 能区分"等"和"不等" */

    pal_thread_t t = no_such_thread();
    CHECK(pal_thread_create(&t, worker, &ctx) == NT_OK, "create should succeed");
    CHECK(wait_flag(&ctx.ran, 2000), "thread should have entered its body");

    uint32_t t0 = pal_get_tick_ms();
    pal_thread_detach(&t);
    uint32_t dt = pal_get_tick_ms() - t0;
    printf("     detach 用时 %u ms（线程设计上还要睡 %u ms）\n", dt, ctx.sleep_ms);
    CHECK(dt < 300, "detach must NOT wait for the thread (that is what join is for)");
    CHECK(is_no_thread(t), "detach must hand the handle back (clear it)");

    /* 交还之后这个线程就没有 join 者了，句柄也已清零 ⇒ join 必须是空操作 */
    pal_thread_join(&t);

    /* 关键：detach 不是取消。线程必须仍然跑完并置位。
     * 先确认 detach 的那一刻线程**还在睡** —— 否则"立刻返回"这件事没有意义。 */
    CHECK(ctx.finished == 0, "detach must not cancel: the thread is still asleep");
    CHECK(wait_flag(&ctx.finished, 5000), "detached thread must still run to completion");
    printf("     detach 之后线程照常跑完（finished=1）\n");
}

/* ── ⑤ detach 空句柄：空操作 ── */

static void case_detach_noop(void) {
    printf("\n⑤ detach 空句柄：空操作，不崩\n");

    pal_thread_t t = no_such_thread();
    pal_thread_detach(&t);                  /* 未 create 过 */
    CHECK(is_no_thread(t), "detach on a 'no thread' handle should leave it alone");
    pal_thread_detach(NULL);                /* 连指针都是空 */
    printf("     空句柄与 NULL 都安全\n");
}

int main(void) {
    printf("=== test_pal_thread ===\n");

    if (pal_init() != NT_OK) {
        fprintf(stderr, "pal_init failed — 后面的判读都不成立\n");
        return 1;
    }

    case_create_failure_leaves_no_thread();
    case_unconditional_join();
    case_join_round_trip();
    case_detach_running_thread();
    case_detach_noop();

    pal_cleanup();

    printf("\nResults: %s (%d 条断言失败)\n", g_fails ? "FAILED" : "ALL PASSED", g_fails);
    return g_fails ? 1 : 0;
}
