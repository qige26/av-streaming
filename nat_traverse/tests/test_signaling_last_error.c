/*
 * test_signaling_last_error.c - 协调器 error 的 code 不再被丢掉（2026-10-19）
 *
 * 被测的事实（`nat_traverse/src/signaling_client.c` 的 6 处 error 分支）：
 *
 *     它们原来只读 `message`、一律 `return NT_ERR_INVALID`(-1)，把协调器
 *     `{type, code, message}` 里的 **`code` 丢了**（`coordinator/protocol.go`
 *     的 ErrorMsg）。而三种语义相反的失败因此长得一模一样：
 *
 *       · code 404「尚未申请到机器」    ⇒ 先 list_machines 触发 acquire 再重试；
 *       · code 504（acquire 失败/超预算）⇒ **不得重试**（重试 = 再冷启一台机器）；
 *       · `channel.c` 的 "session_resume without existing video connection"
 *         同样是 -1，处置却是"拆通道、退回全量 ICE"。
 *
 *     读码侧（libcatcher）无法分辨 ⇒ 只能靠猜。本用例钉住新加的读取口。
 *
 * 用例（①②成对，缺一条就没有判别力）
 * ─────────────────────────────────
 *   ① 负向对照：协调器**没**发 error ⇒ `nt_signaling_last_error()` 必须返回 0，
 *      且**一个字节都不写**出参（哨兵值不变）。没有这一条，② 可能只是"永远返回 1"。
 *   ② 主判据  ：协调器推一条 `error code=504` ⇒
 *      · `nt_signaling_list_machines()` 仍返回 `NT_ERR_INVALID`（**既有行为不变**），
 *      · `nt_signaling_last_error()` 返回 1、code == 504、message 逐字相同。
 *   ③ 粘性    ：同一条 error **读第二次仍是 504** —— 清空式会让第二个等待点
 *      读到"没有错误"，症状是偶发地把 404 判成 resume 失效去做无意义的重试。
 *
 * 🔴 撤销修复（把 6 处 `signaling_record_error()` 调用删掉）⇒ ② 变红。
 *    **2026-10-19 实测过**：停掉 `recv_message_of_type` 里那一处调用 ⇒ ②③ 两条 FAIL、
 *    `./build.sh nat_traverse` 退出码 1（`16/20 Test #17 ... ***Failed`）。恢复后全绿。
 */
#include "nat_traverse.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define MSG_ERROR_504 \
    "{\"type\":\"error\",\"code\":504,\"message\":\"acquire failed: cold boot timeout\"}"

/* 哨兵：用来证明"没有错误时出参未被触碰"。
 * 用 0x7ACE 而不是 0 —— 0 也是"没写"的合理值，分不开。 */
#define SENTINEL_CODE 0x7ACE
#define SENTINEL_MSG  "SENTINEL"

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-56s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

/* ── 夹具：mock WS 服务端 + 一个已注册的信令句柄 ── */
typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
} fixture_t;

static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

static void fixture_up(fixture_t *f, const char *const *script) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) fixture_die("mock_ws_listen 失败（端口耗尽？）");

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.delay_before_ms = 0;
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) fixture_die("mock_ws_run_script 失败");

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(f->sig, url, "catcher", "last-error-test", &local) != NT_OK) {
        fixture_die("nt_signaling_open 没完成（握手？见 mock_ws_server.h 的说明）");
    }
}

static void fixture_down(fixture_t *f) {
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
 * ① 负向对照：没有 error ⇒ 返回 0，且出参一个字节都不写
 * ══════════════════════════════════════════════════════════════════════ */
static int case_no_error(void) {
    printf("\n① 负向对照：协调器没发 error ⇒ 返回 0 且出参未被触碰\n");

    static const char *const script[] = { NULL };
    fixture_t f;
    fixture_up(&f, script);

    int  code = SENTINEL_CODE;
    char msg[256];
    snprintf(msg, sizeof(msg), "%s", SENTINEL_MSG);

    int got = nt_signaling_last_error(f.sig, &code, msg, sizeof(msg));

    printf("    nt_signaling_last_error → %d（code=0x%X, msg=\"%s\"）\n", got, code, msg);

    int ok = (got == 0) && (code == SENTINEL_CODE) && (strcmp(msg, SENTINEL_MSG) == 0);
    verdict("① 没有 error 时返回 0，且不写出参（不是'永远返回 1'）", ok);

    fixture_down(&f);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② 主判据：error code=504 ⇒ 既有返回值不变，且 code/message 可读
 * ══════════════════════════════════════════════════════════════════════ */
static int case_error_code_readable(void) {
    printf("\n② 协调器推 error code=504 ⇒ list_machines 仍返回 NT_ERR_INVALID，code 可读\n");

    static const char *const script[] = { MSG_ERROR_504, NULL };
    fixture_t f;
    fixture_up(&f, script);
    pal_sleep_ms(300);   /* 让推送落地；不构成判据 */

    nt_machine_entry_t out[4];
    memset(out, 0, sizeof(out));
    int ret = nt_signaling_list_machines(f.sig, out, 4, 2000);
    printf("    nt_signaling_list_machines → %d（既有行为：error 一律 -1 = NT_ERR_INVALID）\n", ret);

    int  code = SENTINEL_CODE;
    char msg[256] = {0};
    int  got = nt_signaling_last_error(f.sig, &code, msg, sizeof(msg));
    printf("    nt_signaling_last_error → %d（code=%d, msg=\"%s\"）\n", got, code, msg);

    int ok = (ret == NT_ERR_INVALID)          /* 🔴 既有返回值一个字没变 */
          && (got == 1)
          && (code == 504)
          && (strcmp(msg, "acquire failed: cold boot timeout") == 0);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        if (ret != NT_ERR_INVALID) {
            printf("    返回值变了（期望 -1）：本改动**不得**改变既有返回码，\n");
            printf("    否则 pitcher / Android 两条既有调用方的行为会跟着变。\n");
        } else if (got == 0) {
            printf("    code 没被记下来 —— 检查那 6 处 error 分支里有没有调\n");
            printf("    signaling_record_error()（必须在 free(response) **之前**）。\n");
        } else {
            printf("    code 记下了但值不对（期望 504）。检查 json_get_int(response, \"code\")。\n");
        }
    }
    verdict("② 504 可读、且既有返回码不变", ok);

    /* ③ 粘性：再读一次仍是 504（读不清空） */
    int  code2 = SENTINEL_CODE;
    char msg2[256] = {0};
    int  got2 = nt_signaling_last_error(f.sig, &code2, msg2, sizeof(msg2));
    int  ok2 = (got2 == 1) && (code2 == 504);
    printf("    第二次读 → %d（code=%d）\n", got2, code2);
    verdict("③ 粘性：读一次不清空（第二个等待点仍看得到）", ok2);

    fixture_down(&f);
    return (ok && ok2) ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== 协调器 error 的 code 不再被丢掉（signaling_record_error）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    int self_check = case_no_error();
    if (self_check) {
        printf("\n🔴 负向对照失败 —— ② 的结论不可信，先修夹具/实现。\n");
        pal_cleanup();
        return g_fails ? g_fails : 1;
    }

    case_error_code_readable();

    printf("\n=== 判读 ===\n");
    if (g_fails == 0) {
        printf("  全绿：没有 error 时不写、有 error 时 code/message 可读且粘性。\n");
        printf("  撤销 6 处 signaling_record_error() ⇒ ② 变红。\n");
    } else {
        printf("  **红 %d 条** —— 见上面逐条输出。\n", g_fails);
    }

    pal_cleanup();
    return g_fails;
}
