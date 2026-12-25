/*
 * test_machine_list.c — 机器列表 / 归还 / 平台错误码（2026-10-19）
 *
 * 被测的事实：libcatcher 此前**只能连一台事先知道 id 的机器** —— 从不发
 * `list_machines`，而协调器的"自动分配空闲机器"正发生在这一步
 * （`coordinator/signaling.go` 的 `handleListMachines`）；平台模式下更是**连不上**
 * （`request_session` 会因为"没有在飞的 acquire"直接回 404）。
 *
 * 用例
 * ────
 *   ① 列表：两条条目，字段逐个对（含平台模式才有的 booting/eta/request_id）
 *   ② 空列表（`"machines":null`）⇒ **成功**且 0 台 —— "确实没有"不是"查不到"
 *   ③ 查询超时 ⇒ 返回 < 0，且 **out_count 保持调用前的哨兵值**（失败不写输出）
 *   ④ 会话启动在飞时查询 ⇒ `CATCHER_ERR_BUSY`（信令只有**一个读线程**，
 *      两个读者会互相吃报文 —— 上游 moonlight-qt 因此刻意在会话期跳过这个查询）
 *   ⑤ 归还：没建过连接 ⇒ NOT_STARTED；建过 ⇒ 服务端**真的收到** pairing_release
 *   ⑥ 协调器回 `error code=504` ⇒ `catcher_start` 返回 `CATCHER_ERR_MACHINE_NOT_READY`
 *      （🔴 依赖 nat_traverse 的 `nt_signaling_last_error`：在此之前 404/504/
 *        resume 失效三者都是同一个 -1，读码侧分不开）
 *
 * 🔴 **⑥ 是**实测**红的，不是推演**：这条用例第一次跑出来的是 `-7（超时）` ——
 *    原因不是被测代码，而是 `nt_signaling_poll_events` 把那条 `error` 当垃圾**排空了**
 *    （`client_wait_connection` 开头就调它，而 504 恰好落在"发完 request_session"与
 *    "进等待"之间）⇒ 等待方只看到超时，**协调器那句话被丢掉**。
 *    修法：`poll_events` 里也记进 `last_error`（nat_traverse），SDK 侧先读 error 再判超时。
 *    ⇒ 撤销那个修法，⑥ 立刻退回 `-7`（本用例第二次跑到的就是这个形态）。
 *
 * 夹具：`nat_traverse/tests/mock_ws_server.c`（脚本化的假协调器）。
 * `stun_server = ""`：**空串不是 NULL** ⇒ 不回落到 Google STUN，用例不依赖外网。
 */

#include "catcher.h"
#include "mock_ws_server.h"
#include "pal/pal.h"

#include <nat_traverse.h>

#include <stdio.h>
#include <string.h>

#define LIST_TIMEOUT_MS 2000
#define SETTLE_MS       300     /* 让推送/捕获落地；不构成判据 */
#define SENTINEL        0x5A5Au

static int g_fails;

static void verdict(const char *label, int ok)
{
    printf("  %-56s %s\n", label, ok ? "[PASS]" : "[FAIL]");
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

static int fixture_up(fixture_t *f, const char *const *script)
{
    memset(f, 0, sizeof(*f));
    if (mock_ws_listen(&f->srv) != 0) {
        return 0;
    }
    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.delay_before_ms = 0;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) {
        return 0;
    }
    mock_ws_url(&f->srv, f->url, sizeof(f->url));
    return 1;
}

/* 服务端线程要等客户端断开才退出 ⇒ 给它预算，否则被测缺陷会让用例无声挂死。 */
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

static catcher_client_t *make_client(const char *url, const char *host_id)
{
    catcher_config_t cfg;
    catcher_client_t *c = NULL;

    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.coordinator_url = url;
    cfg.host_id = host_id;
    cfg.client_id = "machine-list-test";
    cfg.stun_server = "";
    cfg.log_level = 4;              /* 只留 error：用例输出干净 */
    cfg.connection_timeout_ms = 3000;   /* 用例里绝不真的等 350 s */

    if (catcher_create(&cfg, &c) != CATCHER_OK) {
        printf("  [夹具故障] catcher_create 失败\n");
        return NULL;
    }
    return c;
}

/* ── ① 列表 ───────────────────────────────────────────────────────────────── */

/* ⚠️ `occupied` / `booting` 在线上是**布尔**，不是 0/1 ——
 *    Go 侧 `MachineEntry.Occupied bool`（`coordinator/protocol.go`）⇒ `true`/`false`。
 *    这里写 1/0 的话 `json_get_bool` 会静默读成 false（它只认字面量 `true`），
 *    而**症状是"占用列永远是空的"**，看起来像协调器没分配。 */
#define SCRIPT_LIST_OK \
    "{\"type\":\"machine_list\",\"machines\":[" \
    "{\"machine_id\":\"sun-01\",\"display_name\":\"客厅\",\"status\":\"online\"," \
    "\"occupied\":true,\"booting\":false,\"eta_seconds\":0,\"request_id\":\"\"}," \
    "{\"machine_id\":\"sun-02\",\"display_name\":\"书房\",\"status\":\"online\"," \
    "\"occupied\":false,\"booting\":true,\"eta_seconds\":128,\"request_id\":\"req-7\"}]}"

static void case_list_ok(void)
{
    printf("\n① 正常列表：两条条目，字段逐个对\n");

    static const char *const script[] = { SCRIPT_LIST_OK, NULL };
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }

    catcher_client_t *c = make_client(f.url, "sun-01");
    catcher_machine_entry_t e[4];
    uint32_t n = SENTINEL;

    int rc = c ? catcher_list_machines(c, e, 4, &n, LIST_TIMEOUT_MS) : -999;
    printf("    catcher_list_machines → %d，%u 台\n", rc, n);
    if (rc == CATCHER_OK) {
        for (uint32_t i = 0; i < n && i < 4; ++i) {
            printf("      [%u] id=%s name=%s status=%s occ=%d boot=%d eta=%d req=%s\n",
                   i, e[i].machine_id, e[i].display_name, e[i].status,
                   e[i].occupied, e[i].booting, e[i].eta_seconds, e[i].request_id);
        }
    }

    int ok = (rc == CATCHER_OK) && (n == 2)
          && (strcmp(e[0].machine_id, "sun-01") == 0)
          && (strcmp(e[0].display_name, "客厅") == 0)
          && (strcmp(e[0].status, "online") == 0)
          && (e[0].occupied == 1) && (e[0].booting == 0)
          && (strcmp(e[1].machine_id, "sun-02") == 0)
          && (e[1].occupied == 0) && (e[1].booting == 1)
          && (e[1].eta_seconds == 128)
          && (strcmp(e[1].request_id, "req-7") == 0);
    verdict("① 两条条目、字段逐个对（含 booting/eta/request_id）", ok);

    if (c) {
        catcher_destroy(c);
    }
    fixture_down(&f);
}

/* ── ② 空列表 ─────────────────────────────────────────────────────────────── */

static void case_list_empty(void)
{
    printf("\n② 池里没有机器（\"machines\":null）⇒ 成功且 0 台\n");

    static const char *const script[] = {
        "{\"type\":\"machine_list\",\"machines\":null}", NULL
    };
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }

    catcher_client_t *c = make_client(f.url, "sun-01");
    catcher_machine_entry_t e[4];
    uint32_t n = SENTINEL;

    int rc = c ? catcher_list_machines(c, e, 4, &n, LIST_TIMEOUT_MS) : -999;
    printf("    → %d，%u 台\n", rc, n);

    /* 🔴 判据是**两半**：返回成功 + 0 台。把"池空"判成失败会让宿主保留旧列表，
     *    "池里确实没有机器"这件事就永远显示不出来。 */
    verdict("② 返回 OK 且 0 台（'确实没有' ≠ '查不到'）",
            (rc == CATCHER_OK) && (n == 0));

    if (c) {
        catcher_destroy(c);
    }
    fixture_down(&f);
}

/* ── ③ 查询失败不写输出 ───────────────────────────────────────────────────── */

static void case_list_timeout(void)
{
    printf("\n③ 协调器不回 ⇒ 失败，且 out_count 保持哨兵值\n");

    static const char *const script[] = { NULL };   /* 只回 register_ack */
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }

    catcher_client_t *c = make_client(f.url, "sun-01");
    catcher_machine_entry_t e[4];
    uint32_t n = SENTINEL;

    int rc = c ? catcher_list_machines(c, e, 4, &n, 500) : -999;
    printf("    → %d，n=0x%X（哨兵 0x%X）\n", rc, n, SENTINEL);

    /* 🔴 这一条是"查不到 ≠ 确实没有"的机器判据：失败时**一个字节都不写**，
     *    否则宿主会拿一个 0 去清掉用户已保存的机器列表（一次超时就够）。 */
    verdict("③ 失败（<0）且 out_count 未被触碰",
            (rc < 0) && (n == SENTINEL));

    if (c) {
        catcher_destroy(c);
    }
    fixture_down(&f);
}

/* ── ④ 会话在飞 ⇒ BUSY ────────────────────────────────────────────────────── */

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

static void case_busy_during_start(void)
{
    printf("\n④ 会话启动在飞时查询 ⇒ CATCHER_ERR_BUSY\n");

    static const char *const script[] = { NULL };   /* 不回 session_assigned ⇒ start 停在等连接 */
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }

    catcher_client_t *c = make_client(f.url, "sun-01");
    if (!c) {
        fixture_down(&f);
        return;
    }

    /* 先查一次：把协调器连接建起来（否则 start 会自己去建，效果一样，
     * 但先建能确保 ④ 测的是"会话在飞"而不是"连接还没建"）。 */
    catcher_machine_entry_t e[4];
    uint32_t n = 0;
    catcher_list_machines(c, e, 4, &n, 500);   /* 超时也无所谓，连接建起来了 */

    start_arg_t a;
    memset(&a, 0, sizeof(a));
    a.c = c;
    pal_thread_t th;
    if (pal_thread_create(&th, start_thread, &a) != 0) {
        printf("  [夹具故障] 起不了 start 线程\n");
        g_fails++;
        catcher_destroy(c);
        fixture_down(&f);
        return;
    }

    pal_sleep_ms(SETTLE_MS);   /* 让 start 走到等待点（不构成判据） */

    uint32_t n2 = SENTINEL;
    int rc = catcher_list_machines(c, e, 4, &n2, 500);
    printf("    在飞期间的 catcher_list_machines → %s（%d）\n", catcher_strerror(rc), rc);

    /* 🔴 判据是 BUSY，**不是超时**：两个读者同时在同一条信令连接上读，
     *    症状是互相吃报文 + 双方各等满超时，而日志里什么都没有。
     *    ⇒ 宁可明确拒绝，也不要让它"看起来在等"。 */
    verdict("④ 返回 BUSY（而不是让它去抢读线程）", rc == CATCHER_ERR_BUSY);

    catcher_cancel_start(c);
    uint32_t t0 = pal_get_tick_ms();
    while (!a.done && pal_get_tick_ms() - t0 < 5000) {
        pal_sleep_ms(20);
    }
    int canceled_ok = a.done && (a.rc == CATCHER_ERR_CANCELED);
    verdict("④b 取消能把它叫醒（返回 CANCELED，< 5 s）", canceled_ok);
    if (a.done) {
        pal_thread_join(&th);
    }

    catcher_destroy(c);
    fixture_down(&f);
}

/* ── ⑤ 归还 ───────────────────────────────────────────────────────────────── */

static void case_release(void)
{
    printf("\n⑤ 归还机器：没建过连接 ⇒ NOT_STARTED；建过 ⇒ 服务端收到 pairing_release\n");

    static const char *const script[] = { SCRIPT_LIST_OK, NULL };
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }

    catcher_client_t *c = make_client(f.url, "sun-01");
    if (!c) {
        fixture_down(&f);
        return;
    }

    /* 还没建过协调器连接 */
    int rc0 = catcher_release_machine(c);
    printf("    未建连时 → %s（%d）\n", catcher_strerror(rc0), rc0);
    verdict("⑤a 从未建过连接 ⇒ NOT_STARTED", rc0 == CATCHER_ERR_NOT_STARTED);

    /* 查一次列表（顺带建连；sun-01 的 occupied=1 ⇒ 我们"配着"它） */
    catcher_machine_entry_t e[4];
    uint32_t n = 0;
    catcher_list_machines(c, e, 4, &n, LIST_TIMEOUT_MS);

    catcher_coordinator_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    catcher_get_coordinator_state(c, &info);
    printf("    列表之后：live=%d connected=%d paired=%d machine=%s pairing=%s\n",
           info.live, info.connected, info.paired, info.machine_id, info.pairing_id);
    verdict("⑤b 列表之后状态查询说'配着 sun-01'",
            info.connected == 1 && info.paired == 1 &&
            strcmp(info.machine_id, "sun-01") == 0);

    /* 捕获服务端收到的帧，判据是"pairing_release 真的发出去了" */
    f.sc.capture_match = "\"type\":\"pairing_release\"";
    f.sc.captured_len = -1;

    int rc1 = catcher_release_machine(c);
    pal_sleep_ms(SETTLE_MS);
    printf("    归还 → %s（%d），服务端捕获到 %d\n",
           catcher_strerror(rc1), rc1, f.sc.captured_len);

    verdict("⑤c 归还成功且服务端真的收到了 pairing_release",
            rc1 == CATCHER_OK && f.sc.captured_len > 0);

    /* 幂等：再还一次不该报错 */
    int rc2 = catcher_release_machine(c);
    verdict("⑤d 幂等：再还一次仍返回 OK", rc2 == CATCHER_OK);

    catcher_destroy(c);
    fixture_down(&f);
}

/* ── ⑥ 平台 504 ⇒ MACHINE_NOT_READY ───────────────────────────────────────── */

static void case_platform_504(void)
{
    printf("\n⑥ 协调器回 error 504（acquire 失败/超预算）⇒ MACHINE_NOT_READY\n");

    static const char *const script[] = {
        "{\"type\":\"error\",\"code\":504,\"message\":\"acquire failed: cold boot timeout\"}",
        NULL
    };
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }

    catcher_client_t *c = make_client(f.url, "sun-01");
    int rc = c ? catcher_start(c) : -999;
    printf("    catcher_start → %s（%d）\n", catcher_strerror(rc), rc);

    /* 🔴 判据是**具体码**，不是"失败了"：504 与 404 的处置正好相反 ——
     *    404 该重试（先 list 触发 acquire），504 **不该**重试
     *    （重试 = 再冷启一台机器）。分不开这两个码，宿主只能靠猜。 */
    verdict("⑥ 返回 MACHINE_NOT_READY（而不是笼统的 HOST_NOT_FOUND/TIMEOUT）",
            rc == CATCHER_ERR_MACHINE_NOT_READY);

    if (c) {
        catcher_destroy(c);
    }
    fixture_down(&f);
}

/* ── ⑦ 点名主机不在列表 ⇒ 放弃并归还 list 副作用占下的机器（2026-11-11）── */

/* 协调器先回一条 404（request_session 落空），catcher 随即 list 补救；
 * 列表里只有一台**别的**在线机器且已被自动分配占下（occupied=true），
 * 点名的主机不在其中 ⇒ 放弃，且必须把白占的那台还回去。
 * ⚠️ 机器 id 与点名 id 必须不同 —— 这正是「list 副作用占下别台」的形状。 */
#define SCRIPT_404_THEN_LIST_OTHER \
    "{\"type\":\"error\",\"code\":404,\"message\":\"no available server\"}", \
    "{\"type\":\"machine_list\",\"machines\":[" \
    "{\"machine_id\":\"sun-01\",\"display_name\":\"客厅\",\"status\":\"online\"," \
    "\"occupied\":true,\"booting\":false,\"eta_seconds\":0,\"request_id\":\"\"}]}"

static void case_named_host_404_gives_back(void)
{
    printf("\n⑦ 点名主机不在列表 ⇒ NO_MACHINE，且归还 list 副作用占下的机器\n");

    static const char *const script[] = { SCRIPT_404_THEN_LIST_OTHER, NULL };
    fixture_t f;
    if (!fixture_up(&f, script)) {
        printf("  [夹具故障] mock_ws 起不来\n");
        g_fails++;
        return;
    }
    /* 两帧之间拉开间隔：404 要先被通道的等待检出（实测 ~3.2 s），
     * catcher 才会发出 list_machines 请求 —— machine_list 必须落在那之后、
     * list 的 10 s 预算之内，否则会被当成无请求消息排空丢掉。 */
    f.sc.gap_ms = 5000;
    f.sc.capture_match = "\"type\":\"pairing_release\"";
    f.sc.captured_len = -1;

    catcher_client_t *c = make_client(f.url, "sun-99");
    int rc = c ? catcher_start(c) : -999;
    /* 归还帧发出后，mock 线程要先睡完帧间 gap（最后一帧之后也睡）才进 drain
     * 读客户端的帧 —— 对捕获做**有界**等待（上限盖过 gap），不猜固定时长。 */
    {
        uint32_t t0 = pal_get_tick_ms();
        while (f.sc.captured_len < 0 && pal_get_tick_ms() - t0 < 6500) {
            pal_sleep_ms(50);
        }
    }
    catcher_coordinator_info_t info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    catcher_get_coordinator_state(c, &info);
    printf("    会话后状态：paired=%d machine=%s，服务端捕获到 %d（收帧 %d）\n",
           info.paired, info.machine_id, f.sc.captured_len, f.srv.frames_recv);
    printf("    catcher_start → %s（%d）\n", catcher_strerror(rc), rc);

    verdict("⑦a 放弃且返回 NO_MACHINE（点名不在列表）",
            rc == CATCHER_ERR_NO_MACHINE);
    verdict("⑦b 归还真的发出去（pairing_release）",
            f.sc.captured_len > 0 && f.sc.capture_count >= 1);
    verdict("⑦c 归还后本地配对状态已清（paired=0）",
            info.paired == 0 && info.machine_id[0] == '\0');

    if (c) {
        catcher_destroy(c);
    }
    fixture_down(&f);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== libcatcher：机器列表 / 归还 / 平台错误码 ===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_list_ok();
    case_list_empty();
    case_list_timeout();
    case_busy_during_start();
    case_release();
    case_platform_504();
    case_named_host_404_gives_back();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：列表/空池/失败不写/会话期 BUSY/归还/504 映射/点名 404 归还。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
