/*
 * test_channel_config_lifetime.c - config 字符串的生命周期（BUG-001，2026-09-28）
 *
 * 被测的事实（docs/BUG跟踪.md BUG-001）：
 *
 *   `nt_channel_create` 曾经只做 `ch->config = *config` —— 4 个 `const char *`
 *   字段**照抄指针**，不拷内容，而 channel.h 里也没写"调用方要让它活多久"。
 *   catcher 于是用**局部** `std::string` 的 `.c_str()` 建了一条**全局**通道
 *   （`g_PersistentChannel`）；函数一返回缓冲就没了，通道里留下悬垂指针。
 *   停止串流时按这份悬垂指针去拼 JSON ⇒ 100% 崩在 `json_escape_string` 里。
 *
 *   修法：`nt_channel_create` 自己拷一份（`dup_config_strings`），
 *         `nt_channel_destroy` 放掉（`free_config_strings`）。
 *
 * 用例
 * ────
 *   ① 阴性对照：把**已经被踩烂的**指针直接喂给 `nt_signaling_send_session_stop`
 *      ⇒ 服务端收到的那一帧**不含**金丝雀。
 *      这条证明的是"帧里有没有金丝雀"**确实能分辨好坏** —— 没有它，② 的 PASS
 *      可能只是"断言恒真"。
 *   ② 主判据  ：把 client_id 放在一块我们持有的缓冲上建通道 → **原地把那块缓冲
 *      改成 0xAA**（真实世界里就是"局部 std::string 析构、堆块被复用"） → 走收尾
 *      路径 `nt_channel_send_session_stop` ⇒ 服务端收到的 `machine_id`
 *      **必须仍是金丝雀原值**。
 *
 * 🔴 ② 的判别力为什么是确定的：**不依赖分配器复用**。
 *    早先的写法是 free 掉金丝雀缓冲、再 malloc 同尺寸指望拿回同一块 ——
 *    实测**不成立**（拿回的是另一个地址，因为根本没踩到，"② 绿"是假信号）。
 *    现在改成"自己还持有那块内存、自己把它改掉"，踩没踩过由用例说了算。
 *    撤销修复 ⇒ 通道读到的就是那 18 个 0xAA ⇒ 与金丝雀比对**确定性不等**。
 *
 * ⚠️ 全程不需要真的建连（不调 nt_channel_connect）：收尾路径要的只是
 *    `ch->config.client_id` 和 `ch->signaling`，而 external_signaling 在 create
 *    里就接上了。用 mock WebSocket 服务端只是为了**看得见客户端发出去了什么**。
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

/* 金丝雀。取短，只为可读。 */
#define CANARY "BUG001-CANARY-9F3A"
#define CANARY_N (sizeof(CANARY) - 1)   /* 不含 NUL 的长度 */

#define CAPTURE_WAIT_MS 3000   /* 等夹具把那一帧读走的预算（不是判据） */

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-56s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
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

/* ── 夹具：mock WebSocket 服务端 + 一条外部信令（catcher/pitcher 的真实形态） ── */
typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
} fixture_t;

static void fixture_up(fixture_t *f, const char *capture_match) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    static const char *const empty_script[] = { NULL };   /* 什么都不推 */
    f->sc.srv = &f->srv;
    f->sc.script = empty_script;
    f->sc.capture_match = capture_match;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "catcher", "cfg-lifetime-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
}

static void fixture_down(fixture_t *f) {
    if (f->sig) { nt_signaling_disconnect(f->sig); f->sig = NULL; }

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

/* 等夹具把那一帧读走。超时不在这里判红 —— 由调用方的 verdict 判"没收到"。 */
static void wait_capture(fixture_t *f) {
    uint32_t t0 = pal_get_tick_ms();
    while (f->sc.captured_len < 0 && pal_get_tick_ms() - t0 < CAPTURE_WAIT_MS) {
        pal_sleep_ms(10);
    }
}

/* 把一块缓冲"踩烂"：前 CANARY_N 字节写 0xAA，**保住末尾的 NUL**
 * （json_escape_string 是按 NUL 结尾来读的；不给结尾会让它读越界）。 */
static void stomp(char *buf) {
    memset(buf, 0xAA, CANARY_N);
    buf[CANARY_N] = '\0';
}

/* ══════════════════════════════════════════════════════════════════════
 * ① 阴性对照：踩烂的指针喂进去，帧里就**不该**有金丝雀
 *
 * 这条不测 nt_channel —— 它测的是**断言本身**：证明"帧里有没有金丝雀"
 * 确实能把好输入和坏输入分开。少了它，② 的 PASS 无法排除"断言恒真"。
 * ══════════════════════════════════════════════════════════════════════ */
static void case_negative_control(void) {
    printf("\n① 阴性对照：喂一个**已被踩烂**的 id ⇒ 帧里不该有金丝雀\n");

    fixture_t f;
    fixture_up(&f, "\"reason\":\"negctl\"");

    char *bad = (char *)malloc(sizeof(CANARY));
    if (!bad) fixture_die("malloc 失败");
    memcpy(bad, CANARY, sizeof(CANARY));
    stomp(bad);   /* 现在读出来是 18 个 0xAA */

    int rc = nt_signaling_send_session_stop(f.sig, bad, "negctl");
    wait_capture(&f);

    printf("    nt_signaling_send_session_stop(bad) → %s\n", ret_name(rc));
    printf("    服务端收到的帧：%s\n", f.sc.captured_len > 0 ? f.sc.captured : "(没收到)");

    /* 收到帧 **且** 帧里没有金丝雀 ⇒ 断言有分辨力 */
    verdict("① 收到帧，且其中不含金丝雀（⇒ ② 的断言有分辨力）",
            f.sc.captured_len > 0 && strstr(f.sc.captured, CANARY) == NULL);

    free(bad);
    fixture_down(&f);
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 主判据：通道里的 client_id 必须活过调用方对那块内存的改写
 * ══════════════════════════════════════════════════════════════════════ */
static void case_canary_survives(void) {
    printf("\n② 主判据：建通道后把 client_id 那块缓冲改成 0xAA ⇒ "
           "收尾路径发出去的 machine_id 必须仍是金丝雀\n");

    fixture_t f;
    fixture_up(&f, "\"type\":\"session_stop\"");

    /* 金丝雀坐在一块**我们一直持有**的缓冲上 —— 像 catcher 那个局部 std::string */
    char *cid = (char *)malloc(sizeof(CANARY));
    if (!cid) fixture_die("malloc 失败");
    memcpy(cid, CANARY, sizeof(CANARY));

    nt_channel_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.role = NT_ROLE_CLIENT;
    cfg.client_id = cid;           /* ← 借来的指针（修复前通道一直记着它） */
    cfg.borrowed_signaling = f.sig;
    /* 不起 keepalive 线程：本用例不建连，到不了 READY。 */

    nt_channel_t *ch = nt_channel_create(&cfg);
    if (!ch) fixture_die("nt_channel_create 返回 NULL");

    /* ── 调用方改了那块内存 ──
     * 真实世界是"局部 std::string 析构 + 堆块被下一次分配复用"；
     * 这里由用例直接改写，**不依赖分配器会不会复用**（那是先前那版假绿的原因）。 */
    stomp(cid);

    /* ── 收尾路径：catcher 崩的就是这一条（session.cpp:1335 → sessionFinished） ── */
    int rc = nt_channel_send_session_stop(ch, "cfg-lifetime");
    wait_capture(&f);

    printf("    nt_channel_send_session_stop → %s\n", ret_name(rc));
    printf("    服务端收到的 session_stop：%s\n",
           f.sc.captured_len > 0 ? f.sc.captured : "(没收到)");

    verdict("② 发出去的 machine_id 仍是金丝雀原值",
            f.sc.captured_len > 0 && strstr(f.sc.captured, CANARY) != NULL);

    nt_channel_destroy(ch);
    free(cid);
    fixture_down(&f);
}

/* ══════════════════════════════════════════════════════════════════════ */

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== BUG-001：config 字符串的生命周期（撤销修复 ⇒ ② 确定性红）===\n");

    if (nt_init(NULL) != NT_OK) {   /* 内部会先调 pal_init()，见 nat_core.c:98 */
        printf("  [夹具故障] nt_init 失败\n");
        return 3;
    }

    case_negative_control();
    case_canary_survives();

    nt_cleanup();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：通道持有的是自己的拷贝，调用方怎么处置原串都不影响它。\n");
        printf("  撤销 dup_config_strings（即退回 `ch->config = *config`）\n");
        printf("  ⇒ ② 变红（通道读到 18 个 0xAA），① 仍绿。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    return g_fails ? 1 : 0;
}
