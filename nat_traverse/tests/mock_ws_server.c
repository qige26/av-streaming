/*
 * mock_ws_server.c - 最小 WebSocket 服务端夹具的实现。设计说明见 mock_ws_server.h。
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_INVALID  INVALID_SOCKET
#define sock_close(fd) closesocket(fd)
#define sock_send(fd, b, n) send((fd), (const char *)(b), (int)(n), 0)
#define sock_recv(fd, b, n) recv((fd), (char *)(b), (int)(n), 0)
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>
typedef int sock_t;
#define SOCK_INVALID  (-1)
#define sock_close(fd) close(fd)
#define sock_send(fd, b, n) send((fd), (b), (n), 0)
#define sock_recv(fd, b, n) recv((fd), (b), (n), 0)
#endif

#include "mock_ws_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* pal_sleep_ms / pal_thread_* 都来自 pal.h（已由 mock_ws_server.h 引入）。 */

#define MOCK_FRAME_MAX 8192

/* ── 收发原语 ── */

static int send_all(sock_t fd, const void *data, size_t len) {
    const char *p = (const char *)data;
    while (len > 0) {
        int n = sock_send(fd, p, len);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* 读满 len 字节。返回 0 成功，-1 错误/对端关闭。 */
static int recv_all(sock_t fd, void *buf, size_t len) {
    char *p = (char *)buf;
    while (len > 0) {
        int n = sock_recv(fd, p, len);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* ── 监听 / 握手 ── */

int mock_ws_listen(mock_ws_t *m) {
    if (!m) return -1;
    m->listen_fd = (uintptr_t)SOCK_INVALID;
    m->fd = (uintptr_t)SOCK_INVALID;
    m->port = 0;
    m->text_sent = 0;
    m->frames_recv = 0;

    sock_t fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == SOCK_INVALID) return -1;

    /* 便于同一端口被紧接着的下一轮立刻复用（用例会跑很多轮）。 */
    {
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
    }

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;   /* 临时端口 */

    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) { sock_close(fd); return -1; }
    if (listen(fd, 1) != 0)                              { sock_close(fd); return -1; }

    socklen_t alen = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &alen) != 0) { sock_close(fd); return -1; }

    m->listen_fd = (uintptr_t)fd;
    m->port = ntohs(a.sin_port);
    return 0;
}

void mock_ws_url(const mock_ws_t *m, char *out, size_t out_len) {
    if (!out || out_len == 0) return;
    if (!m || m->port == 0) { out[0] = '\0'; return; }
    snprintf(out, out_len, "ws://127.0.0.1:%u", (unsigned)m->port);
}

int mock_ws_accept(mock_ws_t *m) {
    if (!m || m->listen_fd == (uintptr_t)SOCK_INVALID) return -1;

    sock_t c = accept((sock_t)m->listen_fd, NULL, NULL);
    if (c == SOCK_INVALID) return -1;
    m->fd = (uintptr_t)c;

    /* 读 HTTP Upgrade 请求，直到空行。
     * ⚠️ 不解析 Sec-WebSocket-Key —— 客户端只在**该响应头存在时**才比对
     *    (ws_client.c:537-554 的 `if (accept_hdr)`)。见 mock_ws_server.h 的说明。 */
    char req[2048];
    size_t used = 0;
    while (used < sizeof(req) - 1) {
        if (recv_all(c, req + used, 1) != 0) { mock_ws_close(m); return -1; }
        used++;
        req[used] = '\0';
        if (used >= 4 && memcmp(req + used - 4, "\r\n\r\n", 4) == 0) break;
    }
    if (used >= sizeof(req) - 1) { mock_ws_close(m); return -1; }

    const char *resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "\r\n";
    if (send_all(c, resp, strlen(resp)) != 0) { mock_ws_close(m); return -1; }
    return 0;
}

/* ── 帧 ── */

int mock_ws_send_text(mock_ws_t *m, const char *json) {
    if (!m || m->fd == (uintptr_t)SOCK_INVALID || !json) return -1;
    sock_t c = (sock_t)m->fd;

    size_t len = strlen(json);
    uint8_t hdr[10];
    size_t hlen = 0;

    hdr[hlen++] = 0x81;                 /* FIN + TEXT */
    if (len < 126) {
        hdr[hlen++] = (uint8_t)len;     /* 服务端帧不置掩码位 */
    } else if (len < 65536) {
        hdr[hlen++] = 126;
        hdr[hlen++] = (uint8_t)(len >> 8);
        hdr[hlen++] = (uint8_t)(len & 0xFF);
    } else {
        hdr[hlen++] = 127;
        for (int i = 0; i < 8; i++) hdr[hlen++] = (uint8_t)(len >> (56 - i * 8));
    }

    if (send_all(c, hdr, hlen) != 0) return -1;
    if (send_all(c, json, len) != 0) return -1;

    m->text_sent++;
    return 0;
}

/* 原样发一段字节（不封帧）。
 *
 * 存在的理由只有一个：`test_ws_single_reader.c` 需要一个**确定性地**把读者
 * 卡在 `recv_exact` 里的手段 —— 只发帧头、不发负载，读者读完头就会一直等下文的
 * 负载字节。靠 sleep 猜"读者进去了没有"会把用例变成竞态型，那样 A/B 两种结果
 * 就不可辨了。 */
int mock_ws_send_raw(mock_ws_t *m, const void *data, size_t len) {
    if (!m || m->fd == (uintptr_t)SOCK_INVALID || (!data && len)) return -1;
    return send_all((sock_t)m->fd, data, len);
}

int mock_ws_recv_text(mock_ws_t *m, char *out, size_t out_len) {
    if (!m || m->fd == (uintptr_t)SOCK_INVALID || !out || out_len == 0) return -1;
    sock_t c = (sock_t)m->fd;

    uint8_t hdr[2];
    if (recv_all(c, hdr, 2) != 0) return -1;

    int masked = (hdr[1] & 0x80) != 0;
    uint64_t plen = hdr[1] & 0x7F;

    if (plen == 126) {
        uint8_t e[2];
        if (recv_all(c, e, 2) != 0) return -1;
        plen = ((uint64_t)e[0] << 8) | e[1];
    } else if (plen == 127) {
        uint8_t e[8];
        if (recv_all(c, e, 8) != 0) return -1;
        plen = 0;
        for (int i = 0; i < 8; i++) plen = (plen << 8) | e[i];
    }

    uint8_t mask[4] = {0, 0, 0, 0};
    if (masked && recv_all(c, mask, 4) != 0) return -1;

    if (plen >= MOCK_FRAME_MAX) return -1;   /* 夹具不打算承载超大帧 */
    uint8_t buf[MOCK_FRAME_MAX];
    if (plen > 0 && recv_all(c, buf, (size_t)plen) != 0) return -1;
    if (masked) {
        for (uint64_t i = 0; i < plen; i++) buf[i] ^= mask[i & 3];
    }

    /* 关帧：客户端已经走了 —— 报 -1，让调用方的 drain 循环立刻结束。 */
    if ((hdr[0] & 0x0F) == 0x08) {
        m->frames_recv++;
        return -1;
    }
    /* 其它非文本帧（ping 等）：读到了但没有文本内容，报 0。 */
    if ((hdr[0] & 0x0F) != 0x01) {
        m->frames_recv++;
        out[0] = '\0';
        return 0;
    }

    size_t copy = (size_t)plen < out_len - 1 ? (size_t)plen : out_len - 1;
    memcpy(out, buf, copy);
    out[copy] = '\0';
    m->frames_recv++;
    return (int)copy;
}

void mock_ws_close(mock_ws_t *m) {
    if (!m) return;
    if (m->fd != (uintptr_t)SOCK_INVALID) {
        sock_close((sock_t)m->fd);
        m->fd = (uintptr_t)SOCK_INVALID;
    }
    if (m->listen_fd != (uintptr_t)SOCK_INVALID) {
        sock_close((sock_t)m->listen_fd);
        m->listen_fd = (uintptr_t)SOCK_INVALID;
    }
}

int mock_ws_abort(mock_ws_t *m) {
    if (!m || m->fd == (uintptr_t)SOCK_INVALID) return -1;

    /* SO_LINGER{on,0} ⇒ close 时内核**直接发 RST**，不发 FIN。
     * 客户端那条阻塞中的 recv 因此拿到 ECONNRESET（Windows 10054）而不是 0（EOF）。
     * 两者在 SB-02 之前被压成同一个返回值 —— 这正是本夹具存在的理由。 */
#ifdef _WIN32
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    setsockopt((SOCKET)m->fd, SOL_SOCKET, SO_LINGER, (const char *)&lg, sizeof(lg));
#else
    struct linger lg;
    lg.l_onoff = 1;
    lg.l_linger = 0;
    setsockopt((int)m->fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
#endif

    sock_close((sock_t)m->fd);
    m->fd = (uintptr_t)SOCK_INVALID;
    return 0;
}

/* ── 脚本化服务端 ── */

static void *script_thread(void *arg) {
    mock_ws_script_t *sc = (mock_ws_script_t *)arg;
    char buf[MOCK_FRAME_MAX];

    if (mock_ws_accept(sc->srv) != 0) {
        sc->accept_failed = 1;
        sc->finished = 1;
        return NULL;
    }

    /* 第一条必须是客户端的 register —— 回了 register_ack，nt_signaling_open 才会返回。 */
    if (mock_ws_recv_text(sc->srv, buf, sizeof(buf)) >= 0 &&
        strstr(buf, "\"type\":\"register\"")) {
        sc->register_ok = 1;
    }
    static const char *const default_ack =
        "{\"type\":\"register_ack\",\"session_ttl\":30}";
    mock_ws_send_text(sc->srv,
                      sc->ack_json ? sc->ack_json : default_ack);

    if (sc->delay_before_ms) pal_sleep_ms(sc->delay_before_ms);

    for (int i = 0; sc->script && sc->script[i]; i++) {
        if (mock_ws_send_text(sc->srv, sc->script[i]) != 0) break;
        sc->script_sent++;
        /* ST-22：逐帧间隔（0 = 不睡，既有用例的行为）。 */
        if (sc->gap_ms) pal_sleep_ms(sc->gap_ms);
    }

    /* 🔴 推完**不关连接**：继续读，直到客户端主动断开。
     * 若在这里关掉，客户端等待中的 recv 会读到 EOF ⇒ NT_ERR_NETWORK，
     * 而用例要判的是 NT_ERR_TIMEOUT（"消息被吃掉了"）—— 判读就变味了。 */
    while (1) {
        int n = mock_ws_recv_text(sc->srv, buf, sizeof(buf));
        if (n < 0) break;              /* 断开 / 关帧 ⇒ drain 结束 */
        if (n == 0) continue;          /* 非文本帧（ping 等） */
        if (sc->capture_match && strstr(buf, sc->capture_match)) {
            size_t copy = (size_t)n < sizeof(sc->captured) - 1
                        ? (size_t)n : sizeof(sc->captured) - 1;
            memcpy(sc->captured, buf, copy);
            sc->captured[copy] = '\0';
            sc->captured_len = (int)copy;
            sc->capture_count++;
        }
    }

    mock_ws_close(sc->srv);
    sc->finished = 1;
    return NULL;
}

int mock_ws_run_script(mock_ws_script_t *sc, pal_thread_t *thread_out) {
    if (!sc || !sc->srv) return -1;
    /* 用例多半是 memset 出来的 ⇒ captured_len 默认 0，会被读成"捕到了一帧空的"。
     * 在这里统一置 -1，别让"没捕到"与"捕到空帧"混为一谈。 */
    sc->captured_len = -1;
    sc->capture_count = 0;
    return pal_thread_create(thread_out, script_thread, sc);
}
