/*
 * test_ws_single_reader.c - 单读者探针（2026-09-25）
 *
 * 被测的事实（`nat_traverse/src/ws_client.c` 的 `ws_recv_text`）：
 *
 *     两个线程同时在**同一个 `ws_client_t`** 上读 ⇒ 日志里出现
 *     「ws: **两个线程同时在读同一条连接**」，并且**不加锁**（不改变时序）。
 *
 * 为什么要有这条判据
 * ─────────────────
 * `signaling_client.h` 的线程契约是「一条信令连接 = 一个读线程」。方案 D3 把 T-01
 * （reader 线程 + 消息队列，L 级）整体搁置，改成"契约更硬"，靠的就是这条契约。
 * 但在此之前它是**社会契约** —— pitcher / catcher / Android 三方各自守住了，
 * **没有任何东西在运行期检查它**。第四个调用方违规时的失败形态是
 * "挂满超时 + 日志一片空白"，而 A1 在真机上至今零命中（可达窗口只是启动后约 11 秒）。
 *
 * ⇒ 探针把这条契约变成**可观测**的。它买的是 T-01 唯一站得住的收益（"库级不变量，
 *    不会再漏第四个调用方"）的极小一部分成本。
 *
 * ⚠️ 为什么必须抓 stderr 而不是只断言返回值：本轮产物**就是一行日志**。
 *    只断言"两次读都返回了"的话，把探针删掉用例照样绿 —— 对本次改动零区分力。
 *
 * 用例（①② 成对，缺一条就没有判别力）
 * ─────────────────────────────────
 *   ① 夹具自检   ：一条完整帧能被正常读到（证明 ws 是活的、探针在正常情况下闭嘴）
 *   ② 主判据     ：A 卡在 `recv_exact` 里（服务端只发了帧头、没发负载 —— 这是**确定性**的
 *                  卡点，不是 sleep 猜出来的），此时 B 进入 `ws_recv_text` ⇒ **必须**打出探针行
 *   ③ 对照       ：同一条连接、同一个 B 调用，但**不起 A** ⇒ **不得**出现探针行
 *
 * ③ 是 ② 的关键：没有它，"stderr 里找到那串"可能只是抓到了别的东西（同一个文件里
 * 还有别的日志）。一红一绿才说明这条判据有区分力。
 *
 * 🔴 撤销探针（把 `ws_recv_text` 外壳里的 `recv_violations++` 那一段删掉）⇒ ② 必须变红。
 *    核对记录见 docs/evidence/探针与push补齐-20260925/。
 */
#include "nat_traverse.h"
#include "ws_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef _WIN32
#include <io.h>
#define dup    _dup
#define dup2   _dup2
#define close  _close
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* 探针行的判别串。只认这一串 —— 与 ws_client.c 里那句 NT_LOG_ERROR 一致。 */
#define PROBE_MARK "两个线程同时在读同一条连接"

/* 只发帧头、不发负载：FIN+TEXT、payload 长度 5、**不掩码**（服务端帧必须不掩码）。
 * 读者读完这 2 字节就会一直等下文的 5 字节负载 ⇒ **必定**停在 recv_exact 里。
 * （负载那段是 `recv_exact(ws, payload, len, 5000)` —— 硬编码 5000 ms，
 *  所以"卡住"的窗口是 5 秒，下面 B 的进入有充足余量。）
 *
 * 🔴 `0x85` **不行**：0x85 = 掩码位 + 长度 5。客户端会把掩码位当真，转去读 4 字节
 *    掩码键（`ws_client.c` 那条路是 1000 ms 超时）⇒ 读者只停 1 秒就出来了，
 *    用例表面上还能过（下面 sleep 300 ms 够），但卡点与注释说的不是一回事，
 *    窗口也从 5 秒缩到 1 秒 —— 迟早会在慢机器上抖成偶发。实测抓到过这个形态。 */
static const unsigned char PARTIAL_FRAME_HEADER[2] = { 0x81, 0x05 };

/* ── 抓 stderr（与 test_recv_truncation.c 同一套路） ── */

static int g_saved_stderr = -1;

static int capture_begin(const char *path) {
    fflush(stderr);
    g_saved_stderr = dup(fileno(stderr));
    if (g_saved_stderr < 0) return -1;
    if (!freopen(path, "w", stderr)) return -1;
    return 0;
}

/* 1 = 找到，0 = 没找到，-1 = 读取失败。**不许把 -1 当 0 用** —— 抓取本身坏掉时
 * "没找到"会假绿。 */
static int capture_contains(const char *path, const char *needle) {
    char buf[65536];
    fflush(stderr);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return strstr(buf, needle) != NULL ? 1 : 0;
}

static void capture_end(void) {
    fflush(stderr);
    if (g_saved_stderr >= 0) {
        dup2(g_saved_stderr, fileno(stderr));
        close(g_saved_stderr);
        g_saved_stderr = -1;
    }
}

/* ── 夹具 ── */

/* accept 要阻塞，所以放后台线程；主线程同时去 ws_connect。 */
typedef struct {
    mock_ws_t  *srv;
    volatile int done;
    int          rc;
} accept_ctx_t;

static void *accept_thread(void *arg) {
    accept_ctx_t *a = (accept_ctx_t *)arg;
    a->rc = mock_ws_accept(a->srv);
    a->done = 1;
    return NULL;
}

/* 卡在 recv_exact 里的读者 A。 */
typedef struct {
    ws_client_t *ws;
    volatile int entered;   /* 已进入 ws_recv_text */
    volatile int left;      /* 已离开 */
    int          rc;
} reader_ctx_t;

static void *reader_thread(void *arg) {
    reader_ctx_t *r = (reader_ctx_t *)arg;
    char *txt = NULL;
    r->entered = 1;
    /* FOREVER：帧头那段不设超时；负载那段是库硬编码的 5000 ms。 */
    r->rc = ws_recv_text(r->ws, &txt, NT_TIMEOUT_INFINITE);
    if (txt) free(txt);
    r->left = 1;
    return NULL;
}

#define JOIN_BUDGET_MS 30000

/* pal_thread_join 没有超时参数（Windows 是 WaitForSingleObject(INFINITE)），
 * 没有预算的话一次卡死会让整个用例无声挂到天荒地老。 */
static void join_bounded(const char *who, volatile int *done, pal_thread_t *t, uint32_t budget_ms) {
    uint32_t t0 = pal_get_tick_ms();
    while (!*done) {
        if (pal_get_tick_ms() - t0 > budget_ms) {
            printf("\n  ⏱[卡住] %s 超过 %u ms 未返回 —— 判定失败并终止（退出码 4）。\n", who, budget_ms);
            fflush(stdout);
            exit(4);
        }
        pal_sleep_ms(20);
    }
    pal_thread_join(t);
}

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-56s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

/* 起一套夹具：监听 → 后台 accept → ws_connect。成功返回 ws，失败返回 NULL。 */
static ws_client_t *fixture_up(mock_ws_t *m, accept_ctx_t *ac, pal_thread_t *ac_th) {
    if (mock_ws_listen(m) != 0) { printf("    mock_ws_listen 失败\n"); return NULL; }

    char url[64];
    mock_ws_url(m, url, sizeof(url));

    memset(ac, 0, sizeof(*ac));
    ac->srv = m;
    if (pal_thread_create(ac_th, accept_thread, ac) != NT_OK) {
        printf("    pal_thread_create 失败\n");
        return NULL;
    }

    ws_client_t *ws = ws_connect(url);
    if (!ws) {
        printf("    ws_connect(%s) 失败（握手没完成？—— 夹具刻意不发 Sec-WebSocket-Accept）\n", url);
        return NULL;
    }
    join_bounded("夹具 accept 线程", &ac->done, ac_th, 10000);
    if (ac->rc != 0) { printf("    mock_ws_accept 失败\n"); ws_close(ws); return NULL; }
    return ws;
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 夹具自检：一条完整帧正常读到 ⇒ 探针在正常情况下**不**该出声
 * ══════════════════════════════════════════════════════════════════════ */
static int case_control(void) {
    printf("\n① 夹具自检：一条完整帧、单线程读 ⇒ 取到，且**不得**出现探针行\n");

    mock_ws_t m;
    accept_ctx_t ac;
    pal_thread_t ac_th;
    memset(&m, 0, sizeof(m));

    ws_client_t *ws = fixture_up(&m, &ac, &ac_th);
    if (!ws) { mock_ws_close(&m); return 1; }

    int cap = capture_begin("test_ws_single_reader-case1.log");
    if (cap != 0) { printf("    抓 stderr 失败\n"); ws_close(ws); mock_ws_close(&m); return 1; }

    mock_ws_send_text(&m, "{\"type\":\"hello\"}");
    char *txt = NULL;
    int rc = ws_recv_text(ws, &txt, 3000);
    int got = (rc > 0) && txt && strstr(txt, "hello") != NULL;
    if (txt) free(txt);

    capture_end();

    int found = capture_contains("test_ws_single_reader-case1.log", PROBE_MARK);
    printf("    rc=%d（期望 >0）  探针行=%s（期望 没找到）\n",
           rc, found == 1 ? "**找到了**" : (found == 0 ? "没找到" : "抓取失败"));

    verdict("① 完整帧正常读到 且 探针不误报", got && found == 0);

    ws_close(ws);
    mock_ws_close(&m);
    return 0;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 主判据（require_overlap=1） / ③ 对照（require_overlap=0）
 *
 * 两者除"起不起 A"之外**逐字相同** —— 那是这条对照的价值所在：
 * 唯一的差别就是"有没有第二个读线程"。
 * ══════════════════════════════════════════════════════════════════════ */
static int case_two_readers(int require_overlap, const char *log_path) {
    mock_ws_t m;
    accept_ctx_t ac;
    pal_thread_t ac_th;
    memset(&m, 0, sizeof(m));

    ws_client_t *ws = fixture_up(&m, &ac, &ac_th);
    if (!ws) { mock_ws_close(&m); return 1; }

    /* 只发帧头：A 读完头就会停在等下文的负载上 ⇒ 卡点是确定的，不是 sleep 猜的。 */
    if (mock_ws_send_raw(&m, PARTIAL_FRAME_HEADER, sizeof(PARTIAL_FRAME_HEADER)) != 0) {
        printf("    mock_ws_send_raw 失败\n");
        ws_close(ws); mock_ws_close(&m); return 1;
    }

    reader_ctx_t ra;
    pal_thread_t ra_th;
    memset(&ra, 0, sizeof(ra));
    ra.ws = ws;

    int cap = capture_begin(log_path);
    if (cap != 0) { printf("    抓 stderr 失败\n"); ws_close(ws); mock_ws_close(&m); return 1; }

    int a_created = 0;
    if (require_overlap) {
        if (pal_thread_create(&ra_th, reader_thread, &ra) != NT_OK) {
            printf("    pal_thread_create(A) 失败\n");
            capture_end();
            ws_close(ws); mock_ws_close(&m);
            return 1;
        }
        a_created = 1;
        /* 等到 A **真的**进了 ws_recv_text（entered 是它进函数后置的），
         * 再给它一点时间读完帧头、停到负载上。entered 目前只能证明"进了函数"，
         * 所以补一个短 sleep —— 但它不是判据的一部分，只是让窗口更宽。 */
        uint32_t t0 = pal_get_tick_ms();
        while (!ra.entered && pal_get_tick_ms() - t0 < 5000) pal_sleep_ms(5);
        pal_sleep_ms(300);
    }

    /* B：主线程读同一条连接。 */
    char *txt = NULL;
    int rc_b = ws_recv_text(ws, &txt, 0);
    if (txt) free(txt);

    if (a_created) join_bounded("读者 A", &ra.left, &ra_th, JOIN_BUDGET_MS);

    capture_end();

    int found = capture_contains(log_path, PROBE_MARK);
    printf("    A 起了=%d  B 的返回 rc=%d（0=非阻塞没数据）  探针行=%s\n",
           a_created, rc_b, found == 1 ? "**找到了**" : (found == 0 ? "没找到" : "抓取失败"));

    if (require_overlap) {
        verdict("② 两线程同读一条连接 ⇒ **必须**出现探针行", found == 1);
    } else {
        verdict("③ 对照：只起一个读者 ⇒ **不得**出现探针行", found == 0);
    }

    ws_close(ws);
    mock_ws_close(&m);
    return 0;
}

/* ══════════════════════════════════════════════════════════════════════ */

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 单读者探针（ws_recv_text 的 recv_in_progress）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    int self_check = case_control();
    if (self_check) {
        printf("\n🔴 夹具自检失败 —— 下面两条结论都不可信，先修夹具。\n");
        pal_cleanup();
        return g_fails ? g_fails : 1;
    }

    case_two_readers(0, "test_ws_single_reader-case3-ctrl.log");  /* ③ 对照：先跑，窗口更干净 */
    case_two_readers(1, "test_ws_single_reader-case2-hit.log");   /* ② 主判据 */

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：探针在「两个读线程」时出现、在「一个读线程」时闭嘴。\n");
        printf("  撤销 ws_client.c 的探针 ⇒ ② 变红（核对记录见证据目录）。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
