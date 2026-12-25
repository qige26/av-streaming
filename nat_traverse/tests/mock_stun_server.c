/*
 * mock_stun_server.c - 最小 STUN Binding 应答器的实现。设计说明见 mock_stun_server.h。
 *
 * 套接字这一层用**裸 BSD/Winsock**，与 mock_ws_server.c 同一套 #ifdef 写法：
 * PAL 的 pal_socket_* 没有"查出实际绑定的端口"的能力，而临时端口正是这里需要的。
 * 线程用 PAL（pal_thread_*），两个平台一套代码。
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET sock_t;
#define SOCK_INVALID  INVALID_SOCKET
#define sock_close(fd) closesocket(fd)
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>
typedef int sock_t;
#define SOCK_INVALID  (-1)
#define sock_close(fd) close(fd)
#endif

#include "mock_stun_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ── 报文常量 ── */

#define STUN_HDR_LEN          20
#define STUN_TID_OFF          8
#define STUN_TID_LEN          12
#define STUN_MSG_BINDING_REQ  0x0001
#define STUN_MSG_BINDING_OK   0x0101
#define STUN_ATTR_XOR_MAPPED  0x0020
#define STUN_XOR_PORT_MASK    0x2112u

/* 去重表容量：一个用例最多几百次探测，64 绰绰有余。
 * 满了就退化为"不去重"（计数偏高）—— 那时用例本身就是错的，不需要夹具兜底。 */
#define MOCK_MAX_TIDS  64

struct mock_stun_server {
    sock_t        fd;
    pal_thread_t  thread;
    uint32_t      delay_ms;

    pal_mutex_t   mutex;
    int           running;                 /* 受 mutex 保护 */
    int           count;                   /* 受 mutex 保护；去重后的请求数 */
    uint8_t       tids[MOCK_MAX_TIDS][STUN_TID_LEN];
    int           tid_used;
};

/* ── 小工具 ── */

static uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }

static int is_new_tid(mock_stun_server_t *s, const uint8_t *tid) {
    /* 调用方已持锁 */
    for (int i = 0; i < s->tid_used; i++) {
        if (memcmp(s->tids[i], tid, STUN_TID_LEN) == 0) return 0;
    }
    if (s->tid_used < MOCK_MAX_TIDS) {
        memcpy(s->tids[s->tid_used], tid, STUN_TID_LEN);
        s->tid_used++;
    }
    s->count++;
    return 1;
}

static int is_running(mock_stun_server_t *s) {
    pal_mutex_lock(&s->mutex);
    int r = s->running;
    pal_mutex_unlock(&s->mutex);
    return r;
}

/* ── 应答 ── */

static void send_response(mock_stun_server_t *s, const uint8_t *req,
                          const struct sockaddr_in *to) {
    uint8_t resp[STUN_HDR_LEN + 12];
    memset(resp, 0, sizeof(resp));

    /* 头部：Binding Success Response */
    resp[0] = (uint8_t)(STUN_MSG_BINDING_OK >> 8);
    resp[1] = (uint8_t)(STUN_MSG_BINDING_OK & 0xFF);
    resp[2] = 0x00;
    resp[3] = 12;                              /* body = 一个 12 字节属性 */
    resp[4] = 0x21; resp[5] = 0x12;            /* magic cookie */
    resp[6] = 0xA4; resp[7] = 0x42;
    memcpy(resp + STUN_TID_OFF, req + STUN_TID_OFF, STUN_TID_LEN);

    /* XOR-MAPPED-ADDRESS */
    uint8_t *a = resp + STUN_HDR_LEN;
    a[0] = (uint8_t)(STUN_ATTR_XOR_MAPPED >> 8);
    a[1] = (uint8_t)(STUN_ATTR_XOR_MAPPED & 0xFF);
    a[2] = 0x00;
    a[3] = 0x08;                               /* 长度：reserved+family+xport+xaddr */
    a[4] = 0x00;
    a[5] = 0x01;                               /* family = IPv4 */
    uint16_t xport = (uint16_t)(ntohs(to->sin_port) ^ STUN_XOR_PORT_MASK);
    a[6] = (uint8_t)(xport >> 8);
    a[7] = (uint8_t)(xport & 0xFF);

    /* 地址按 cookie 逐字节异或。用算的，不写死常量 —— 写死容易抄错。 */
    static const uint8_t mapped[4] = {203, 0, 113, 7};   /* TEST-NET-3 */
    a[8]  = (uint8_t)(mapped[0] ^ 0x21);
    a[9]  = (uint8_t)(mapped[1] ^ 0x12);
    a[10] = (uint8_t)(mapped[2] ^ 0xA4);
    a[11] = (uint8_t)(mapped[3] ^ 0x42);

    (void)sendto(s->fd, (const char *)resp, (int)sizeof(resp), 0,
                 (const struct sockaddr *)to, (int)sizeof(*to));
}

/* ── 后台线程 ── */

static void *mock_thread(void *arg) {
    mock_stun_server_t *s = (mock_stun_server_t *)arg;
    uint8_t buf[1500];

    while (is_running(s)) {
        struct sockaddr_in from;
        int from_len = (int)sizeof(from);

        /* 读超时 100 ms：没有它，线程在 stop 时醒不过来
         * （Windows 忽略 select 的第一个参数，POSIX 要 fd+1）。 */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s->fd, &rfds);
        struct timeval tv = {0, 100 * 1000};
#ifdef _WIN32
        if (select(0, &rfds, NULL, NULL, &tv) <= 0) continue;
#else
        if (select((int)s->fd + 1, &rfds, NULL, NULL, &tv) <= 0) continue;
#endif

        int n = recvfrom(s->fd, (char *)buf, (int)sizeof(buf), 0,
                         (struct sockaddr *)&from, &from_len);
        if (n < STUN_HDR_LEN) continue;
        if (be16(buf) != STUN_MSG_BINDING_REQ) continue;

        pal_mutex_lock(&s->mutex);
        int fresh = is_new_tid(s, buf + STUN_TID_OFF);
        pal_mutex_unlock(&s->mutex);

        /* 重传也照答（不然一次丢包就让被测算作"UDP 被墙"），
         * 但只有新事务才等那一段人为延迟 —— 延迟是为了撑开竞争窗口，不是模拟网络。 */
        if (fresh && s->delay_ms) pal_sleep_ms(s->delay_ms);
        send_response(s, buf, &from);
    }
    return NULL;
}

/* ── 生命周期 ── */

mock_stun_server_t *mock_stun_start(uint32_t response_delay_ms,
                                    char *out_addr, size_t out_addr_len) {
    if (!out_addr || out_addr_len < 24) return NULL;

    /* 本夹具用的是裸套接字，所以必须先 WSAStartup —— 而用例往往在 nt_init()
     * 之前就要知道夹具的地址（那个地址正是 stun_server 配置项）。pal_init() 幂等，
     * 这里替调用方把顺序问题消掉；代价是 pal_cleanup() 会连带拆掉 Winsock，
     * ⇒ **用完先 mock_stun_stop()，再 nt_cleanup()**。 */
    if (pal_init() != 0) return NULL;

    mock_stun_server_t *s = (mock_stun_server_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->fd = SOCK_INVALID;
    s->delay_ms = response_delay_ms;

    s->fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s->fd == SOCK_INVALID) {
        free(s);
        return NULL;
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;                            /* 临时端口 */
    if (bind(s->fd, (struct sockaddr *)&sa, (int)sizeof(sa)) != 0) {
        sock_close(s->fd);
        free(s);
        return NULL;
    }

    /* 把实际绑到的端口查出来 —— 这就是不用 PAL 套接字封装的原因。 */
    struct sockaddr_in bound;
    int bound_len = (int)sizeof(bound);
    if (getsockname(s->fd, (struct sockaddr *)&bound, &bound_len) != 0) {
        sock_close(s->fd);
        free(s);
        return NULL;
    }
    snprintf(out_addr, out_addr_len, "127.0.0.1:%u", (unsigned)ntohs(bound.sin_port));

    pal_mutex_init(&s->mutex);
    s->running = 1;
    if (pal_thread_create(&s->thread, mock_thread, s) != 0) {
        pal_mutex_destroy(&s->mutex);
        sock_close(s->fd);
        free(s);
        return NULL;
    }
    return s;
}

int mock_stun_request_count(mock_stun_server_t *s) {
    if (!s) return -1;
    pal_mutex_lock(&s->mutex);
    int c = s->count;
    pal_mutex_unlock(&s->mutex);
    return c;
}

void mock_stun_stop(mock_stun_server_t *s) {
    if (!s) return;

    pal_mutex_lock(&s->mutex);
    s->running = 0;
    pal_mutex_unlock(&s->mutex);

    pal_thread_join(&s->thread);   /* 线程最多 100 ms 后退出 */
    if (s->fd != SOCK_INVALID) sock_close(s->fd);
    pal_mutex_destroy(&s->mutex);
    free(s);
}
