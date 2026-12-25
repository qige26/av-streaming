/*
 * test_json_payload_bounds.c - SB-07：转义溢出必须"拒绝发送"，不得越界读（2026-10-29）
 *
 * 出处：`docs/串流启动优化方案.md` §5 的 SB-07。
 *
 * 被测的事实
 * ──────────
 * `json_escape_string` 在输出不够时返回 -1，但**原来不写 NUL**；而四个
 * `json_build_*` **都不检查返回值**，接着把这块栈数组当 C 字符串交给
 * `snprintf("%s")` ⇒ **栈上越界读**（还把脏数据塞进 JSON 发出去）。
 * `nt_signaling_send_sdp` 检查了返回值 —— 契约本来就存在，另外四处没守。
 *
 * 用例
 * ────
 *   ① register：`id` 长达 200 字节（> `esc_id[128]`）⇒ `nt_signaling_open`
 *      必须**干净失败**（非 NT_OK），且**不得崩溃**；
 *   ② heartbeat：`display_name` 长达 400 字节 ⇒ `nt_signaling_send_heartbeat`
 *      返回 `NT_ERR_INVALID`，且夹具**没有收到**新帧（宁可本拍不发，也不发非法 JSON）。
 *   ③ 对照：正常长度的名字 ⇒ 返回 `NT_OK` 且夹具**收到**了帧 ——
 *      没有这一条，②可能只是"心跳永远失败"。
 *
 * 🔴 撤销修复（把转义返回值检查去掉、并让 `json_escape_string` 溢出时不写 NUL）
 *    ⇒ ① / ② 至少一条变红（越界读是 UB，但"拒绝发送"这条契约是可判定的）。
 */
#include "nat_traverse.h"
#include "nt_api_internal.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int g_fails;

static void verdict(const char *label, int ok) {
    printf("  %-62s %s\n", label, ok ? "[PASS]" : "[FAIL]");
    if (!ok) g_fails++;
}

/* 造一个 length 字节的名字（全 'a'）：转义后仍是 length + 1，用来踩缓冲区上界。 */
static void make_name(char *out, size_t out_len, size_t length) {
    size_t n = (length < out_len - 1) ? length : out_len - 1;
    memset(out, 'a', n);
    out[n] = '\0';
}

/* ══════════════════════════════════════════════════════════════════════
 * ① register 的 id 超长 ⇒ 干净失败
 * ══════════════════════════════════════════════════════════════════════ */
static int case_register_id_too_long(void) {
    printf("\n① register：id 超长（200 字节 > esc_id[128]）⇒ 干净失败，不崩\n");

    /* 🔴 必须走**脚本化**夹具（accept + 101 + 收 register）：只用 listen 不 accept 的话，
     *    客户端会卡在 HTTP 升级的裸 recv 上（那是 SB-05，另一个缺陷），
     *    本用例根本走不到"构造 register 报文"这一步。 */
    mock_ws_t          srv;
    mock_ws_script_t   sc;
    pal_thread_t       th;
    memset(&srv, 0, sizeof(srv));
    memset(&sc, 0, sizeof(sc));

    if (mock_ws_listen(&srv) != 0) { printf("    [夹具故障] listen 失败\n"); exit(3); }
    static const char *const script[] = { NULL };
    sc.srv = &srv;
    sc.script = script;
    if (mock_ws_run_script(&sc, &th) != 0) { printf("    [夹具故障] run_script 失败\n"); exit(3); }

    char url[64];
    mock_ws_url(&srv, url, sizeof(url));

    char big_id[256];
    make_name(big_id, sizeof(big_id), 200);

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) { printf("    [夹具故障] create 失败\n"); exit(3); }

    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    int ret = nt_signaling_open(sig, url, "client", big_id, &local);
    printf("    nt_signaling_open（id=200 字节）→ %d（期望非 NT_OK：%d）\n", ret, NT_OK);

    int ok = (ret != NT_OK);
    if (!ok) {
        printf("    ── 失败归因 ──\n");
        printf("    超长 id 被放行了。检查 json_build_register 里那组\n"
               "    `json_escape_string(...) < 0` 判断（SB-07）。\n");
    }
    verdict("① 超长 id 被拒绝（而不是发一份非法/脏 JSON）", ok);

    nt_signaling_disconnect(sig);
    uint32_t t0 = pal_get_tick_ms();
    while (!sc.finished && pal_get_tick_ms() - t0 < 10000) pal_sleep_ms(20);
    if (sc.finished) pal_thread_join(&th);
    mock_ws_close(&srv);
    return ok ? 0 : 1;
}

/* ══════════════════════════════════════════════════════════════════════
 * ② heartbeat 的 display_name 超长 ⇒ 本拍不发（且 ③ 正常长度照发）
 * ══════════════════════════════════════════════════════════════════════ */
static int case_heartbeat_name_too_long(void) {
    printf("\n② heartbeat：display_name 超长 ⇒ 拒绝发送；③ 正常长度照发\n");

    mock_ws_t          srv;
    mock_ws_script_t   sc;
    pal_thread_t       th;
    memset(&srv, 0, sizeof(srv));
    memset(&sc, 0, sizeof(sc));

    if (mock_ws_listen(&srv) != 0) { printf("    [夹具故障] listen 失败\n"); exit(3); }
    static const char *const script[] = { NULL };
    sc.srv = &srv;
    sc.script = script;
    if (mock_ws_run_script(&sc, &th) != 0) { printf("    [夹具故障] run_script 失败\n"); exit(3); }

    char url[64];
    mock_ws_url(&srv, url, sizeof(url));

    nt_signaling_t *sig = nt_signaling_create();
    if (!sig) { printf("    [夹具故障] create 失败\n"); exit(3); }
    nt_candidates_t local;
    memset(&local, 0, sizeof(local));
    snprintf(local.ipv4_local, sizeof(local.ipv4_local), "127.0.0.1:47998");

    if (nt_signaling_open(sig, url, "server", "hb-bounds", &local) != NT_OK) {
        printf("    [夹具故障] open 失败（握手？）\n");
        exit(3);
    }

    /* 等 register 那一帧被服务端读到（它计入 frames_recv）。 */
    uint32_t t0 = pal_get_tick_ms();
    while (srv.frames_recv < 1 && pal_get_tick_ms() - t0 < 3000) pal_sleep_ms(10);
    int base = srv.frames_recv;

    char big_name[512];
    make_name(big_name, sizeof(big_name), 400);

    nt_heartbeat_t hb;
    memset(&hb, 0, sizeof(hb));
    hb.machine_id   = "hb-bounds";
    hb.display_name = big_name;         /* 400 字节 ⇒ 转义后必然溢出 esc_name[256] */
    hb.status       = "idle";

    int ret_big = nt_signaling_send_heartbeat(sig, &hb);
    pal_sleep_ms(150);
    int after_big = srv.frames_recv;
    printf("    send_heartbeat（display_name=400 字节）→ %d，服务端收帧 %d → %d\n",
           ret_big, base, after_big);

    int ok_big = (ret_big == NT_ERR_INVALID) && (after_big == base);

    /* ③ 对照：正常长度必须照发 */
    nt_heartbeat_t hb2;
    memset(&hb2, 0, sizeof(hb2));
    hb2.machine_id   = "hb-bounds";
    hb2.display_name = "normal-name";
    hb2.status       = "idle";
    int ret_ok = nt_signaling_send_heartbeat(sig, &hb2);

    t0 = pal_get_tick_ms();
    while (srv.frames_recv <= after_big && pal_get_tick_ms() - t0 < 2000) pal_sleep_ms(10);
    int after_ok = srv.frames_recv;
    printf("    send_heartbeat（正常长度）→ %d，服务端收帧 %d → %d\n",
           ret_ok, after_big, after_ok);

    int ok_normal = (ret_ok == NT_OK) && (after_ok > after_big);

    verdict("② 超长 target 被拒绝，且一个字节都没发出去", ok_big);
    verdict("③ 对照：正常长度的心跳照发（②不是因为'心跳永远失败'）", ok_normal);

    nt_signaling_disconnect(sig);
    t0 = pal_get_tick_ms();
    while (!sc.finished && pal_get_tick_ms() - t0 < 10000) pal_sleep_ms(20);
    if (sc.finished) pal_thread_join(&th);
    mock_ws_close(&srv);

    return (ok_big && ok_normal) ? 0 : 1;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);

    printf("=== JSON 报文边界：转义溢出必须拒绝发送（SB-07）===\n");

    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    case_register_id_too_long();
    case_heartbeat_name_too_long();

    pal_cleanup();

    printf("\n结果：%s（失败 %d 条）\n", g_fails ? "FAIL" : "PASS", g_fails);
    return g_fails ? 1 : 0;
}
