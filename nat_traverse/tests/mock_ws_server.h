/*
 * mock_ws_server.h - 最小 WebSocket 服务端夹具（仅用于单元测试）
 *
 * 🔴 **它存在的唯一理由**：`nt_signaling_*` 的 12 个阻塞读 API **只能**从一个真实的
 *    `ws_client_t` 上取消息，而 `ws_client.c` 只有一个入口 `ws_connect(url)`
 *    —— 它要 TCP 连通 + 走完 HTTP Upgrade 握手。所以想喂一条 JSON 给等待循环，
 *    就必须真的有个服务端在监听。没有别的缝。
 *
 * 范围（刻意不做的事）：
 *   - 不校验 `Sec-WebSocket-Accept` —— 客户端只在**该响应头存在时**才比对
 *     （`ws_client.c:537-554` 的 `if (accept_hdr)`），故省略即可。
 *     代价是"夹具不是完整 RFC 6455 服务端"；收益是省掉一份 SHA-1+base64。
 *     ⚠️ 若将来客户端改成强制校验，这里会**在夹具自检用例上响**地失败（connect 返回 NULL），
 *        不会伪装成下游用例的失败。
 *   - 不支持分片、扩展、TLS。
 *   - 只发文本帧；**服务端→客户端的帧不掩码**（RFC 6455 §5.1：服务端 MUST NOT 掩码）。
 *
 * 帧的收发路径是**真的**（读客户端掩码帧要逐字节解掩码），所以用例测到的是
 * `ws_recv_text` 的真实行为，不是夹具的替身。
 */
#ifndef MOCK_WS_SERVER_H
#define MOCK_WS_SERVER_H

#include <stddef.h>
#include <stdint.h>
#include "pal/pal.h"   /* pal_thread_t / pal_thread_join —— 测试已按此路径引用 src/ */

#ifdef __cplusplus
extern "C" {
#endif

/* 用 uintptr_t 装 socket，避免把 winsock/BSD 头带进这个头里。
 * Windows 的 SOCKET 与 POSIX 的 int 都能无损放进去。 */
typedef struct {
    uintptr_t listen_fd;      /* 监听套接字；INVALID 表示未监听 */
    uintptr_t fd;             /* 已 accept 的连接；INVALID 表示无连接 */
    uint16_t  port;           /* 实际绑定的端口（listen 之后可读） */
    int       text_sent;      /* 已经推给客户端的文本帧条数 */
    int       frames_recv;    /* 已经从客户端读到的帧条数 */
} mock_ws_t;

/** 绑定 127.0.0.1 的一个临时端口并 listen(1)。返回 0 成功。 */
int mock_ws_listen(mock_ws_t *m);

/** 把本夹具的地址写成 ws:// URL，供 nt_signaling_open() 使用。 */
void mock_ws_url(const mock_ws_t *m, char *out, size_t out_len);

/** 阻塞 accept 一个客户端并完成 HTTP Upgrade（读请求头 → 回 101）。返回 0 成功。 */
int mock_ws_accept(mock_ws_t *m);

/** 阻塞读一个文本帧（解掩码）。返回负载长度（>=0），负数为错误/对端已关闭。 */
int mock_ws_recv_text(mock_ws_t *m, char *out, size_t out_len);

/** 发一个文本帧（不掩码）。返回 0 成功。 */
int mock_ws_send_text(mock_ws_t *m, const char *json);

/** 原样发一段字节，**不封帧**。
 *
 *  用途唯一：让用例能确定性地把读者卡在 `recv_exact` 里 —— 只发帧头、不发负载。
 *  （靠 sleep 猜"读者进去了没有"会把用例变成竞态型，A/B 结果就不可辨了。） */
int mock_ws_send_raw(mock_ws_t *m, const void *data, size_t len);

/** 关闭连接与监听。可重复调用。 */
void mock_ws_close(mock_ws_t *m);

/** **复位**（RST）已 accept 的那条连接，而不是干净关闭。返回 0 成功。
 *
 *  用途唯一：让用例能确定性地把客户端的 `recv` 变成**错误**（WSAECONNRESET /
 *  ECONNRESET），而不是 EOF。两者的区别正是 SB-02 的判据 ——
 *  干净关闭 ⇒ `WS_RECV_CLOSED`（映射成 NT_ERR_NETWORK，本来就对）；
 *  复位      ⇒ 以前被报成 `NT_ERR_TIMEOUT`（错）。
 *
 *  做法：`SO_LINGER{1,0}` + close ⇒ 内核直接发 RST（而不是 FIN）。
 *  ⚠️ 与 `mock_ws_close` 一样可从别的线程调；调用后 `fd` 置为 INVALID，
 *     夹具线程里那个阻塞中的读会以错误返回并收工。 */
int mock_ws_abort(mock_ws_t *m);

/* ── 脚本化服务端：在一个后台线程里跑完「握手 → 收 register → 回 register_ack → 推脚本」 ──
 *
 * 为什么要有它：用例主体是**客户端**（要调会阻塞的 nt_signaling_*），
 * 所以服务端必须待在另一个线程里。推完脚本之后它**不关连接**，而是继续读，
 * 直到客户端主动断开 —— 否则客户端会读到 EOF（NT_ERR_NETWORK）而不是超时（NT_ERR_TIMEOUT），
 * 用例判读就变了味。
 */
typedef struct {
    mock_ws_t          *srv;
    const char *const  *script;          /* 以 NULL 结尾的文本帧序列 */
    uint32_t            delay_before_ms; /* 推脚本之前等多久（0 = 立刻） */

    /* ── ST-22（2026-10-27）新增，两字段都是**纯增量**：默认值下既有用例逐字不变 ──
     *
     * ack_json：`register_ack` 的负载。NULL ⇒ 原来那句
     *   `{"type":"register_ack","session_ttl":30}`（**不带** `ready_signal`）。
     *   要测"协调器支持就绪门控"时，把它设成带 `"ready_signal":true` 的版本。
     *
     * gap_ms：脚本**逐帧**之间的间隔。0 ⇒ 一口气推完（既有用例）。
     *   非 0 用来复现「每读到一条消息就重新给满超时」那类缺陷：心跳 ack 按间隔
     *   不断到达时，旧的 recv_sdp 永远不会超时。 */
    const char         *ack_json;
    uint32_t            gap_ms;

    int                 accept_failed;   /* 出参：握手/accept 失败 */
    int                 register_ok;     /* 出参：收到了客户端的 register 帧 */
    int                 script_sent;     /* 出参：已推的帧数 */
    /* 出参：线程已收工（drain 循环退出、套接字已关）。
     * 🔴 为什么需要它：`pal_thread_join` **没有超时参数**（Windows 侧是
     *    `WaitForSingleObject(INFINITE)`）。没有这个标志，用例就无法给 join 设预算 ——
     *    万一被测缺陷把读路径卡住，整个用例会**无声地挂死**。
     *    用法见 tests/test_signaling_dispatch.c 的 join_bounded()。 */
    volatile int        finished;

    /* ── 出参：drain 期间收到的、含 `capture_match` 子串的**最后一帧文本** ──
     *
     * 用途唯一：让用例断言「客户端到底发出去了什么」（如 session_stop 里的
     * machine_id）。按子串过滤而不是"记最后一帧"，是为了不受信令自身周期性
     * 报文的影响 —— 否则断言就取决于心跳恰好在什么时候发。
     *
     * ⚠️ 纯增量：`capture_match` 为 NULL（既有用例都不设它）⇒ 行为与从前完全一致，
     *    只是多走一次 `strstr` 都不用。 */
    const char         *capture_match;    /* NULL = 不捕获 */
    char                captured[512];    /* 捕到的那一帧的负载 */
    int                 captured_len;     /* < 0 = 还没捕到；由 run_script 初始化 */
    /* 出参：drain 期间**命中 `capture_match` 的帧数**（2026-10-30）。
     * 用途：断言"客户端重发了几次"这类**次数**事实 —— 只记最后一帧会把
     * "发了 1 次"与"发了 2 次"混为一谈（test_channel_wait_push ④ 用它验
     * 服务端在上一场配对释放后**重发** `pitcher_ready`）。 */
    int                 capture_count;
} mock_ws_script_t;

/** 起线程跑脚本。成功返回 0，并写出线程句柄；用 pal_thread_join() 收尾。 */
int mock_ws_run_script(mock_ws_script_t *sc, pal_thread_t *thread_out);

#ifdef __cplusplus
}
#endif

#endif /* MOCK_WS_SERVER_H */
