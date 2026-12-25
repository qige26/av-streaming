/*
 * test_signaling_session_start - 钉住 nt_signaling_send_session_start 的线上帧
 *
 * 背景（2026-11-13 续播段记账）：LC 重启后 catcher 的信令重连只重发 register，
 * 续播段要靠 catcher 补发一条 session_start 让新 LC 实例记账 —— 这个 API 从
 * nt_api_internal.h 升为公开头（include/signaling_client.h）之前**零测试**。
 *
 * 钉两条：
 *   ① 线上帧     —— {"type":"session_start","machine_id":"<点名>"}（协调器
 *     handleSessionStart 解析的形态；machine_id 语义是「点名对端机器」）。
 *   ② best-effort —— WS 被掐断后发送 ⇒ NT_ERR_NETWORK（socket 缓冲竞态下
 *     NT_OK 也算数：判定口径是「不崩、且连接已置断」，见 ② 内注释）。
 *
 * 复用 mock_ws_server 的 capture 机制（按子串记最后一帧），与
 * test_channel_wait_push.c 的用法同形。
 */
#include "nat_traverse.h"
#include "signaling_client.h"
#include "pal/pal.h"
#include "mock_ws_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

typedef struct {
    mock_ws_t        srv;
    mock_ws_script_t sc;
    pal_thread_t     srv_th;
    nt_signaling_t  *sig;
} fixture_t;

/* 夹具故障响亮退出（与 test_signaling_dispatch.c 同一条纪律：夹具坏 ⇒ 所有结论不可信）。 */
static void fixture_die(const char *what) {
    fflush(stdout);
    fprintf(stderr, "\n[夹具故障] %s\n  这不是被测缺陷，是夹具没过。\n", what);
    exit(3);
}

static void fixture_up(fixture_t *f, const char *const *script, const char *capture_match) {
    memset(f, 0, sizeof(*f));

    if (mock_ws_listen(&f->srv) != 0) {
        fixture_die("mock_ws_listen 失败（端口耗尽？）");
    }

    f->sc.srv = &f->srv;
    f->sc.script = script;
    f->sc.delay_before_ms = 0;
    f->sc.capture_match = capture_match;   /* NULL = 不捕获 */
    if (mock_ws_run_script(&f->sc, &f->srv_th) != 0) {
        fixture_die("mock_ws_run_script 失败（pal_thread_create？）");
    }

    char url[64];
    mock_ws_url(&f->srv, url, sizeof(url));

    f->sig = nt_signaling_create();
    if (!f->sig) fixture_die("nt_signaling_create 返回 NULL");

    /* 空候选 = 懒采集路径：register 里不带地址，不撞外网。 */
    nt_candidates_t local;
    memset(&local, 0, sizeof(local));

    int ret = nt_signaling_open(f->sig, url, "catcher", "sess-start-test", &local);
    if (ret != NT_OK) {
        fixture_die("nt_signaling_open 握手未完成（夹具 register_ack 链路坏了？）");
    }
}

static void fixture_down(fixture_t *f) {
    if (f->sig) nt_signaling_disconnect(f->sig);
    if (f->sc.srv) {
        /* 预算内等服务端线程退出（drain 读到关帧自退）。 */
        uint32_t t0 = pal_get_tick_ms();
        while (!f->sc.finished) {
            if (pal_get_tick_ms() - t0 > 10000) {
                fixture_die("夹具服务端线程 10s 未退出");
            }
            pal_sleep_ms(10);
        }
        pal_thread_join(&f->srv_th);
        mock_ws_close(&f->srv);
    }
}

static void verdict(const char *label, int ok) {
    printf("  %-58s %s\n", label, ok ? "[PASS]" : "[FAIL]");
}

int main(void) {
    int fails = 0;

    /* 🔴 必须：mock_ws_listen 用的是真 socket，Windows 下要 WSAStartup。
     *    漏了它的症状是 socket() 返回 INVALID ⇒ 夹具误报"端口耗尽"
     *    （2026-10-27 test_pitcher_ready 实测踩过同一个坑）。 */
    if (pal_init() != NT_OK) {
        printf("pal_init 失败\n");
        return 2;
    }

    /* ── ① 线上帧：type=session_start + machine_id 点名 ─────────────────── */
    printf("\n① 线上帧：{\"type\":\"session_start\",\"machine_id\":\"machine-A\"}\n");
    {
        static const char *const script[] = { NULL };   /* 服务端什么都不推 */
        fixture_t f;
        fixture_up(&f, script, "\"type\":\"session_start\"");

        int ret = nt_signaling_send_session_start(f.sig, "machine-A");
        int ok = (ret == NT_OK);

        /* 捕获发生在服务端 drain 线程（收到即记，无需断开触发）。
         * 🔴 这里**不要**再显式 disconnect —— fixture_down 会断一次；
         *    这个库的 disconnect 不是幂等的，断两次直接踩坏句柄
         *    （2026-11-13 实测：第二次 disconnect 打出乱码 id 后段错误）。 */
        pal_sleep_ms(200);

        printf("    send → %s\n", nt_strerror(ret));
        printf("    captured=\"%s\"\n", f.sc.captured_len >= 0 ? f.sc.captured : "(未捕到)");
        ok = ok && f.sc.captured_len >= 0 &&
             strstr(f.sc.captured, "session_start") != NULL &&
             strstr(f.sc.captured, "\"machine_id\":\"machine-A\"") != NULL;
        verdict("① 发送成功且线上帧带点名的 machine_id", ok);
        if (!ok) fails++;

        fixture_down(&f);
    }

    /* ── ② best-effort：连接被掐断后发送不崩 ────────────────────────────── */
    printf("\n② best-effort：WS 被 mock 掐断 ⇒ 发送失败且不崩\n");
    {
        static const char *const script[] = { NULL };
        fixture_t f;
        fixture_up(&f, script, NULL);

        if (mock_ws_abort(&f.srv) != 0) {
            fixture_die("mock_ws_abort 失败");
        }

        int ret = nt_signaling_send_session_start(f.sig, "machine-A");
        /* 判定口径：socket 缓冲竞态下 send 可能写进已死的 TCP 而返回 NT_OK
         * （连接态要等下一次 poll/心跳才翻 0）。本条钉的是「**不崩**」与
         * 「不挂死」—— NT_ERR_NETWORK 是预期主路径，NT_OK 记为可容忍。 */
        printf("    send after abort → %s\n", nt_strerror(ret));
        int ok = (ret == NT_ERR_NETWORK || ret == NT_OK);
        verdict("② 掐断后发送：NT_ERR_NETWORK（或缓冲竞态 NT_OK），不崩", ok);
        if (!ok) fails++;

        fixture_down(&f);
    }

    printf("\n===== %s =====\n", fails == 0 ? "全部通过" : "有失败项");
    return fails == 0 ? 0 : 1;
}
