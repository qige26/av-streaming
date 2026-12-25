/*
 * ws_client.c - Minimal WebSocket client (RFC 6455, ws:// only)
 *
 * Implements just enough for signaling: connect, send text, receive text.
 * No TLS, no extensions, no fragmentation handling.
 */
#include "ws_client.h"
#include "nat_traverse_internal.h"
#include "pal/pal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#ifndef _WIN32
#include <fcntl.h>   /* fcntl / O_NONBLOCK（SB-05 的非阻塞 connect） */
#endif

/* ── recv_exact return values (internal to ws_client.c) ──
 *
 * `RECV_TIMEOUT` 与 `RECV_ERR` 分开的理由见 `ws_client.h` 里 `WS_RECV_TIMEOUT` 的注释：
 * 一个是"这一拍没人说话"，一个是"连接不可信"。合并成一个值就是在丢弃判据。 */
#define RECV_OK       0    /* All requested bytes read successfully     */
#define RECV_ERR     -1    /* Socket error (reset / select error / …)   */
#define RECV_CLOSED  -2    /* Clean TCP close (recv returned 0)         */
#define RECV_TIMEOUT -3    /* Read timed out; connection still alive    */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#endif

/* ── URL parsing ── */

typedef struct {
    char host[256];
    uint16_t port;
    char path[256];
} ws_url_t;

static int parse_url(const char *url, ws_url_t *out) {
    memset(out, 0, sizeof(*out));

    /* Skip ws:// */
    const char *p = url;
    if (strncmp(p, "ws://", 5) == 0) {
        p += 5;
    } else if (strncmp(p, "wss://", 6) == 0) {
        NT_LOG("ws: ERROR - wss:// (TLS) is not supported, use ws:// instead");
        return -1;
    } else {
        NT_LOG("ws: ERROR - URL must start with ws:// (got: %.30s)", url);
        return -1;
    }

    /* Parse host:port/path */
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');

    if (colon && (!slash || colon < slash)) {
        /* host:port */
        size_t hlen = colon - p;
        if (hlen >= sizeof(out->host)) return -1;
        memcpy(out->host, p, hlen);
        out->port = (uint16_t)atoi(colon + 1);
    } else if (slash) {
        /* host/path (default port) */
        size_t hlen = slash - p;
        if (hlen >= sizeof(out->host)) return -1;
        memcpy(out->host, p, hlen);
        out->port = 80;
    } else {
        /* host only */
        snprintf(out->host, sizeof(out->host), "%s", p);
        out->port = 80;
    }

    /* Path */
    if (slash) {
        snprintf(out->path, sizeof(out->path), "%s", slash);
    } else {
        snprintf(out->path, sizeof(out->path), "/");
    }

    return 0;
}

/* ── WebSocket structure ── */

#define WS_BUF_SIZE 4096

struct ws_client {
#ifdef _WIN32
    SOCKET fd;
#else
    int fd;
#endif
    int connected;
    /* Buffer for leftover bytes read during handshake (TCP coalescing) */
    uint8_t buf[WS_BUF_SIZE];
    size_t buf_len;
    size_t buf_pos;
    pal_mutex_t send_mutex;  /* protects ws_send_text from concurrent calls */

    /* ── 单读者探针（见 ws_recv_text）──
     *
     * 🔴 **这是检测器，不是锁。** 这里**故意不加锁**：持锁会把「最长 5 秒的
     *    payload 读超时」（`recv_exact` 里那个硬编码值）从"只挡住自己"升级成
     *    "挡住所有 recv"，而方案 §3.3 否掉"给 ws_recv_text 加 recv 锁"的理由
     *    正是这一条。探针只读一个标志位，不改变任何时序。
     *
     * 为什么要有它：`signaling_client.h` 的线程契约是「一条信令连接 = 一个读线程」，
     * 而那是**社会契约** —— 三方（pitcher / catcher / Android）今天各自守住了，
     * 但**没有任何东西在运行期检查它**。第四个调用方违规时的失败形态是
     * "挂满超时 + 日志一片空白"（A1 在真机上至今零命中，可达窗口只有启动后约 11 秒）。
     * 探针把这条契约变成**可观测**的。 */
    volatile int recv_in_progress;   /* 1 = 有线程正在这个 ws 上读一帧 */
    volatile int recv_violations;    /* 检出次数（限流用，形状同 ice_agent.c 的截断日志） */
};

/* ── SHA-1 using Windows BCrypt (or OpenSSL on other platforms) ── */

#ifdef _WIN32
static int sha1_hash(const uint8_t *data, size_t len, uint8_t digest[20]) {
    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    int ret = -1;

    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA1_ALGORITHM, NULL, 0) != 0)
        return -1;
    if (BCryptCreateHash(hAlg, &hHash, NULL, 0, NULL, 0, 0) != 0)
        goto cleanup;
    if (BCryptHashData(hHash, (PUCHAR)data, (ULONG)len, 0) != 0)
        goto cleanup;
    if (BCryptFinishHash(hHash, digest, 20, 0) != 0)
        goto cleanup;
    ret = 0;
cleanup:
    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    return ret;
}
#else
/*
 * POSIX: use OpenSSL if available, otherwise minimal SHA-1 (FIPS 180-4).
 * The minimal implementation is used on platforms without OpenSSL (e.g. Android NDK).
 */
#if __has_include(<openssl/sha.h>)
#include <openssl/sha.h>
static int sha1_hash(const uint8_t *data, size_t len, uint8_t digest[20]) {
    SHA1(data, len, digest);
    return 0;
}
#else
/* Minimal SHA-1 implementation (FIPS 180-4) — only used for WebSocket handshake */
#include <stdint.h>
static uint32_t sha1_rotl32(uint32_t x, unsigned int n) {
    return (x << n) | (x >> (32 - n));
}
static int sha1_hash(const uint8_t *data, size_t len, uint8_t digest[20]) {
    uint32_t h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    uint8_t buf[64];
    uint64_t bits = (uint64_t)len * 8;
    size_t pos = 0;

    /* Process full 512-bit blocks */
    while (len >= 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)data[pos + i*4] << 24) | ((uint32_t)data[pos + i*4 + 1] << 16) |
                   ((uint32_t)data[pos + i*4 + 2] << 8) | (uint32_t)data[pos + i*4 + 3];
        for (int i = 16; i < 80; i++)
            w[i] = sha1_rotl32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);

        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;             k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;             k = 0xCA62C1D6; }
            uint32_t temp = sha1_rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rotl32(b, 30); b = a; a = temp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
        pos += 64; len -= 64;
    }

    /* Padding */
    memcpy(buf, data + pos, len);
    buf[len] = 0x80;
    if (len >= 56) {
        memset(buf + len + 1, 0, 63 - len);
        /* Process penultimate block */
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[i*4] << 24) | ((uint32_t)buf[i*4 + 1] << 16) |
                   ((uint32_t)buf[i*4 + 2] << 8) | (uint32_t)buf[i*4 + 3];
        for (int i = 16; i < 80; i++)
            w[i] = sha1_rotl32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;             k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;             k = 0xCA62C1D6; }
            uint32_t temp = sha1_rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rotl32(b, 30); b = a; a = temp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
        memset(buf, 0, 64);
    } else {
        memset(buf + len + 1, 0, 55 - len);
    }
    /* Append length in bits (big-endian) */
    buf[56] = (uint8_t)(bits >> 56); buf[57] = (uint8_t)(bits >> 48);
    buf[58] = (uint8_t)(bits >> 40); buf[59] = (uint8_t)(bits >> 32);
    buf[60] = (uint8_t)(bits >> 24); buf[61] = (uint8_t)(bits >> 16);
    buf[62] = (uint8_t)(bits >> 8);  buf[63] = (uint8_t)(bits);
    {
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)buf[i*4] << 24) | ((uint32_t)buf[i*4 + 1] << 16) |
                   ((uint32_t)buf[i*4 + 2] << 8) | (uint32_t)buf[i*4 + 3];
        for (int i = 16; i < 80; i++)
            w[i] = sha1_rotl32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)      { f = (b & c) | ((~b) & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d;             k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else             { f = b ^ c ^ d;             k = 0xCA62C1D6; }
            uint32_t temp = sha1_rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = sha1_rotl32(b, 30); b = a; a = temp;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    /* Output digest in big-endian */
    for (int i = 0; i < 5; i++) {
        digest[i*4]     = (uint8_t)(h[i] >> 24);
        digest[i*4 + 1] = (uint8_t)(h[i] >> 16);
        digest[i*4 + 2] = (uint8_t)(h[i] >> 8);
        digest[i*4 + 3] = (uint8_t)(h[i]);
    }
    return 0;
}
#endif
#endif

/* ── Base64 encode ── */

static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_len) {
    size_t needed = ((in_len + 2) / 3) * 4 + 1;
    if (out_len < needed) return -1;

    size_t j = 0;
    for (size_t i = 0; i < in_len; i += 3) {
        uint32_t n = (uint32_t)in[i] << 16;
        if (i + 1 < in_len) n |= (uint32_t)in[i+1] << 8;
        if (i + 2 < in_len) n |= (uint32_t)in[i+2];

        out[j++] = b64_table[(n >> 18) & 0x3F];
        out[j++] = b64_table[(n >> 12) & 0x3F];
        out[j++] = (i + 1 < in_len) ? b64_table[(n >> 6) & 0x3F] : '=';
        out[j++] = (i + 2 < in_len) ? b64_table[n & 0x3F] : '=';
    }
    out[j] = '\0';
    return (int)j;
}

/* ── Generate cryptographically strong random bytes (RFC 6455 §10.3) ── */

static void random_bytes(uint8_t *buf, size_t len) {
#ifdef _WIN32
    /* BCryptGenRandom: cryptographically secure, thread-safe, already linked. */
    NTSTATUS status = BCryptGenRandom(NULL, buf, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    if (status < 0) {
        /* Fallback only if CSPRNG is completely unavailable (should never happen). */
        NT_LOG("BCryptGenRandom failed: 0x%08lx", (unsigned long)status);
        for (size_t i = 0; i < len; i++) {
            buf[i] = (uint8_t)(rand() & 0xFF);
        }
    }
#else
    /* POSIX: read from /dev/urandom (kernel CSPRNG) */
    FILE *fp = fopen("/dev/urandom", "rb");
    if (fp) {
        size_t n = fread(buf, 1, len, fp);
        fclose(fp);
        if (n == len) return;
    }
    /* Fallback: should never happen on modern systems */
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)(rand() & 0xFF);
    }
#endif
}

/* ── SB-05（2026-10-29）：连接三段的超时 ──
 *
 * 🔴 原来这三段**全都没有超时**：
 *      · `getaddrinfo()` —— 系统解析器说了算；
 *      · `connect()`      —— Windows 默认 ≈21 s（重试可到 ~75 s）；
 *      · HTTP 升级的 `recv()` —— 对端接受 TCP 却不回响应时**永久**阻塞。
 *    ⇒ `nt_signaling_open()` 整条无界，而它是 `catcher_start()` 的第一步；
 *      更糟的是 `nt_heartbeat_stop()` 要 join 一个可能正卡在重连里的线程，
 *      于是 `catcher_destroy()` 也可能永不返回。
 *    ⇒ 三段各自 5 s（用户 2026-10-29 拍板的预算）。
 *
 * ⚠️ **DNS 那一段只能"绕过"不能"打断"**：`getaddrinfo()` 没有可移植的取消手段
 *    （`getaddrinfo_a` 只有 glibc）。这里把它放到**堆上的一次性线程**里跑，
 *    主线程只等 5 s；超时就直接放弃（线程会自己走完并释放自己的上下文）。
 *    代价是"每次超时残留一个线程直到解析返回" —— 与 SB-06 的取舍同一条：
 *    **宁可泄漏，也不挂死宿主**。 */
#define WS_CONNECT_TIMEOUT_MS    5000u
#define WS_DNS_TIMEOUT_MS        5000u
#define WS_HANDSHAKE_TIMEOUT_MS  5000u

/* 等 fd 可写/可读；返回 1 = 就绪，0 = 超时，-1 = 出错。跨平台都用 select。 */
static int ws_wait_fd(intptr_t fd, int for_write, uint32_t timeout_ms) {
#ifdef _WIN32
    fd_set set;
    FD_ZERO(&set);
    FD_SET((SOCKET)fd, &set);
    struct timeval tv;
    tv.tv_sec = (long)(timeout_ms / 1000u);
    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
    int rc = for_write
                 ? select(0, NULL, &set, NULL, &tv)
                 : select(0, &set, NULL, NULL, &tv);
    if (rc == 0) return 0;
    if (rc == SOCKET_ERROR) return -1;
    return 1;
#else
    fd_set set;
    FD_ZERO(&set);
    FD_SET((int)fd, &set);
    struct timeval tv;
    tv.tv_sec = (long)(timeout_ms / 1000u);
    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
    int rc = for_write ? select((int)fd + 1, NULL, &set, NULL, &tv)
                       : select((int)fd + 1, &set, NULL, NULL, &tv);
    if (rc == 0) return 0;
    if (rc < 0) return -1;
    return 1;
#endif
}

/* 非阻塞开关。connect 用非阻塞才是唯一能"带超时"的可移植写法。 */
static int ws_set_nonblocking(intptr_t fd, int on) {
#ifdef _WIN32
    u_long mode = on ? 1 : 0;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0 ? 0 : -1;
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0) return -1;
    if (on) flags |= O_NONBLOCK;
    else    flags &= ~O_NONBLOCK;
    return fcntl((int)fd, F_SETFL, flags) == 0 ? 0 : -1;
#endif
}

/* ── 有界 DNS（见上面 SB-05 那段"只能绕过不能打断"）──
 *
 * 🔴 **所有权协议（第一版写错过，这里是订正后的）：**
 *      · 线程**只在持锁期间**碰 ctx：写 result / done，signal，解锁，然后**立刻返回**。
 *        它在解锁之后**不再碰 ctx 的任何一个字节**。
 *      · 主线程在"观察到 done != 0"之后才 free（此时线程已不碰 ctx）。
 *      · 主线程**超时**（done 仍为 0）⇒ **不 free**：线程还在 getaddrinfo 里，
 *        醒来后仍会写 ctx。这一次超时因此**泄漏一个 ctx + 一个线程**（几十字节，
 *        每次建连失败一次）；与 SB-06 的取舍一致：**宁可泄漏，也不挂死宿主**。
 *      ⚠️ 第一版让线程在"主线程没接管"时自己 free —— 那是一个真实的 UAF 竞态：
 *        线程在 signal 之后、主线程醒来之前就把 ctx 释放了，主线程随即在
 *        已释放的内存上加锁（本机实测**段错误**）。"谁分配谁释放 + 超时即弃"
 *        比"谁最后用完谁释放"稳，因为后者需要一次跨线程的握手。 */
typedef struct {
    char             host[256];
    char             port[8];
    struct addrinfo *result;      /* 出参：线程持锁时写 */
    volatile int     done;        /* 0 = 进行中，1 = 成功，-1 = 出错 */
    pal_mutex_t      mutex;
    pal_cond_t       cond;
} ws_dns_ctx_t;

static void *ws_dns_thread(void *arg) {
    ws_dns_ctx_t *c = (ws_dns_ctx_t *)arg;
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
#ifdef _WIN32
    hints.ai_protocol = IPPROTO_TCP;
#endif
    int ok = (getaddrinfo(c->host, c->port, &hints, &res) == 0 && res != NULL);

    pal_mutex_lock(&c->mutex);
    c->result = res;
    c->done = ok ? 1 : -1;
    pal_cond_signal(&c->cond);
    pal_mutex_unlock(&c->mutex);
    /* 🔴 解锁之后**不得再碰 c** —— 主线程可能已经把它 free 掉了。 */
    return NULL;
}

/* 解析 host:port，最多等 timeout_ms。成功返回 0 并写出 *out（由调用方 freeaddrinfo）。 */
static int resolve_bounded(const char *host, uint16_t port,
                           struct addrinfo **out, uint32_t timeout_ms) {
    ws_dns_ctx_t *ctx = (ws_dns_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return -1;
    snprintf(ctx->host, sizeof(ctx->host), "%s", host);
    snprintf(ctx->port, sizeof(ctx->port), "%u", port);
    pal_mutex_init(&ctx->mutex);
    pal_cond_init(&ctx->cond);

    pal_thread_t th;
    if (pal_thread_create(&th, ws_dns_thread, ctx) != 0) {
        pal_cond_destroy(&ctx->cond);
        pal_mutex_destroy(&ctx->mutex);
        free(ctx);
        return -1;
    }
    pal_thread_detach(&th);   /* 自退出的线程：没有人会 join 它 */

    uint32_t start = pal_get_tick_ms();
    pal_mutex_lock(&ctx->mutex);
    while (ctx->done == 0) {
        uint32_t elapsed = pal_get_tick_ms() - start;
        if (elapsed >= timeout_ms) break;
        pal_cond_timedwait(&ctx->cond, &ctx->mutex, timeout_ms - elapsed);
    }
    int done     = ctx->done;
    struct addrinfo *res = ctx->result;
    pal_mutex_unlock(&ctx->mutex);

    if (done == 1) {
        pal_cond_destroy(&ctx->cond);
        pal_mutex_destroy(&ctx->mutex);
        free(ctx);
        *out = res;
        return 0;
    }

    if (done == -1) {          /* 线程已结束（解析失败）⇒ 安全释放 */
        pal_cond_destroy(&ctx->cond);
        pal_mutex_destroy(&ctx->mutex);
        free(ctx);
        return -1;
    }

    /* done == 0：仍在解析 ⇒ **故意不释放**（见函数头那段所有权协议）。 */
    NT_LOG_ERROR("ws: DNS 解析超过 %u ms —— 放弃本次连接（解析线程会自行结束；本上下文按设计泄漏）",
                 timeout_ms);
    return -1;
}

/* ── TCP connect ── */

#ifdef _WIN32
static SOCKET tcp_connect(const char *host, uint16_t port) {
    struct addrinfo *result = NULL;

    NT_LOG_INFO("ws: resolving %s:%u", host, port);
    /* SB-05：解析最多等 WS_DNS_TIMEOUT_MS（见 `resolve_bounded` 的说明）。 */
    if (resolve_bounded(host, port, &result, WS_DNS_TIMEOUT_MS) != 0 || !result) {
        NT_LOG("ws: getaddrinfo failed/timeout for %s:%u", host, port);
        return INVALID_SOCKET;
    }

    NT_LOG_INFO("ws: connecting to %s:%u (family=%d)", host, port, result->ai_family);
    SOCKET fd = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (fd == INVALID_SOCKET) {
        NT_LOG("ws: socket() failed (err=%d)", WSAGetLastError());
        freeaddrinfo(result);
        return INVALID_SOCKET;
    }

    /* SB-05：非阻塞 connect + select 超时。阻塞式 connect 的默认超时是
     * 内核定的（Windows ≈21 s，重试可到 ~75 s），在"协调器地址打错/黑洞"时
     * 会把 `catcher_start()` 和 `catcher_destroy()` 一起拖住。 */
    if (ws_set_nonblocking((intptr_t)fd, 1) != 0) {
        NT_LOG("ws: ioctlsocket(FIONBIO) failed (err=%d)", WSAGetLastError());
        closesocket(fd); freeaddrinfo(result);
        return INVALID_SOCKET;
    }
    int conn_rc = connect(fd, result->ai_addr, (int)result->ai_addrlen);
    if (conn_rc == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            NT_LOG("ws: connect() failed (err=%d)", err);
            closesocket(fd); freeaddrinfo(result);
            return INVALID_SOCKET;
        }
        int ready = ws_wait_fd((intptr_t)fd, 1, WS_CONNECT_TIMEOUT_MS);
        if (ready <= 0) {
            NT_LOG_ERROR("ws: connect to %s:%u %s after %u ms", host, port,
                         ready == 0 ? "timed out" : "failed", WS_CONNECT_TIMEOUT_MS);
            closesocket(fd); freeaddrinfo(result);
            return INVALID_SOCKET;
        }
        int sock_err = 0;
        int err_len = sizeof(sock_err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&sock_err, &err_len);
        if (sock_err != 0) {
            NT_LOG("ws: connect() failed (err=%d)", sock_err);
            closesocket(fd); freeaddrinfo(result);
            return INVALID_SOCKET;
        }
    }
    /* 恢复阻塞模式：其余读写路径按阻塞语义写的（它们的超时由 select 控制）。 */
    (void)ws_set_nonblocking((intptr_t)fd, 0);

    freeaddrinfo(result);
    NT_LOG_INFO("ws: TCP connected to %s:%u", host, port);
    return fd;
}
#else
static int tcp_connect(const char *host, uint16_t port) {
    struct addrinfo *result = NULL;
    /* SB-05：与 Win32 同形（有界解析 + 非阻塞 connect + select 超时）。 */
    if (resolve_bounded(host, port, &result, WS_DNS_TIMEOUT_MS) != 0 || !result) return -1;
    int fd = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (fd < 0) { freeaddrinfo(result); return -1; }

#ifdef __APPLE__
    /* macOS has no MSG_NOSIGNAL; suppress SIGPIPE per-socket (ws_client.c uses
     * plain send() and deliberately does not install a process signal handler). */
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    if (ws_set_nonblocking((intptr_t)fd, 1) != 0) { close(fd); freeaddrinfo(result); return -1; }
    int conn_rc = connect(fd, result->ai_addr, (socklen_t)result->ai_addrlen);
    if (conn_rc < 0 && errno != EINPROGRESS && errno != EWOULDBLOCK) {
        close(fd); freeaddrinfo(result); return -1;
    }
    if (conn_rc < 0) {
        int ready = ws_wait_fd((intptr_t)fd, 1, WS_CONNECT_TIMEOUT_MS);
        if (ready <= 0) {
            NT_LOG_ERROR("ws: connect to %s:%u %s after %u ms", host, port,
                         ready == 0 ? "timed out" : "failed", WS_CONNECT_TIMEOUT_MS);
            close(fd); freeaddrinfo(result); return -1;
        }
        int sock_err = 0;
        socklen_t err_len = sizeof(sock_err);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &sock_err, &err_len);
        if (sock_err != 0) { close(fd); freeaddrinfo(result); return -1; }
    }
    (void)ws_set_nonblocking((intptr_t)fd, 0);

    freeaddrinfo(result);
    return fd;
}
#endif

/* ── Send all bytes ── */

/* 🔴 Do not switch this to a bare UDP-style error check, and do not add
 * MSG_NOSIGNAL here without updating ws_shutdown(): on POSIX a send() to a
 * socket whose write side is shut down raises SIGPIPE, and this library has
 * no SIGPIPE handler — the default disposition kills the process.  That is
 * exactly why ws_shutdown() uses SHUT_RD rather than SHUT_RDWR. */
static int send_all_timeout(ws_client_t *ws, const void *data, size_t len, uint32_t timeout_ms) {
    const uint8_t *p = (const uint8_t *)data;
    /* SB-05：握手期的发送也要有界（对端接受 TCP 但不读 ⇒ 发送缓冲写满即阻塞）。 */
    uint32_t start = pal_get_tick_ms();
    while (len > 0) {
        if (timeout_ms != 0) {
            uint32_t elapsed = pal_get_tick_ms() - start;
            if (elapsed >= timeout_ms) {
                NT_LOG_ERROR("ws: send timed out after %u ms", elapsed);
                return -1;
            }
            int ready = ws_wait_fd((intptr_t)ws->fd, 1, timeout_ms - elapsed);
            if (ready == 0) {
                NT_LOG_ERROR("ws: send not writable after %u ms", timeout_ms - elapsed);
                return -1;
            }
            if (ready < 0) return -1;
        }
        int sent = send(ws->fd, (const char *)p, (int)len, 0);
        if (sent <= 0) return -1;
        p += sent;
        len -= (size_t)sent;
    }
    return 0;
}

static int send_all(ws_client_t *ws, const void *data, size_t len) {
    return send_all_timeout(ws, data, len, 0);   /* 0 = 不设超时（既有语义） */
}

/* ── Receive exact bytes (with leftover buffer support) ── */

static int recv_exact(ws_client_t *ws, void *buf, size_t len, uint32_t timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    size_t remaining = len;

    /* First, consume any leftover bytes from handshake buffer */
    while (remaining > 0 && ws->buf_pos < ws->buf_len) {
        size_t avail = ws->buf_len - ws->buf_pos;
        size_t to_copy = remaining < avail ? remaining : avail;
        memcpy(p, ws->buf + ws->buf_pos, to_copy);
        ws->buf_pos += to_copy;
        p += to_copy;
        remaining -= to_copy;
    }

    if (remaining == 0) return RECV_OK;

    /* Set receive timeout for socket reads.
     * - NT_TIMEOUT_NONBLOCK (0):      return immediately if no data (poll)
     * - NT_TIMEOUT_INFINITE (0xFFFF..): block indefinitely (no timeout)
     * - other positive values:         block with timeout
     *
     * Platform note: On POSIX (Linux/Android), SO_RCVTIMEO={0,0} means
     * "block forever" (disable timeout), NOT "return immediately".
     * This is the opposite of Windows behavior. For NT_TIMEOUT_NONBLOCK,
     * skip SO_RCVTIMEO on all platforms and use recv() flags instead. */
    if (timeout_ms != NT_TIMEOUT_INFINITE && timeout_ms != NT_TIMEOUT_NONBLOCK) {
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        setsockopt(ws->fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    }

    /* Read remaining bytes from socket */
    while (remaining > 0) {
#ifdef _WIN32
        /* On Windows, use select() to detect connection close before recv(). */
        fd_set read_fds, err_fds;
        struct timeval sel_tv;
        FD_ZERO(&read_fds);
        FD_ZERO(&err_fds);
        FD_SET(ws->fd, &read_fds);
        FD_SET(ws->fd, &err_fds);

        int sel_ret;
        if (timeout_ms == NT_TIMEOUT_INFINITE) {
            sel_ret = select(0, &read_fds, NULL, &err_fds, NULL);
        } else {
            sel_tv.tv_sec = timeout_ms / 1000;
            sel_tv.tv_usec = (timeout_ms % 1000) * 1000;
            sel_ret = select(0, &read_fds, NULL, &err_fds, &sel_tv);
        }
        if (sel_ret == 0) {
            if (timeout_ms == NT_TIMEOUT_NONBLOCK) {
                NT_LOG_INFO("ws: recv_exact: no data (non-blocking poll)");
            } else {
                /* ── 2026-10-30：**读超时不是错误**，降成 INFO ──
                 *
                 * 所有带时限的读（wait_candidates / recv_sdp / wait_ready /
                 * wait_start_phase2）在 SO-00 之后都会在返回时打一条
                 * `NT_LOG_TIMING(... budget=...)`，那条**在所有构建下都在**，
                 * 而且带耗时。所以这条不再是"别的等待唯一的超时信号"
                 * （channel.c 里那段权衡的前提已被 SO-00 取代）。
                 *
                 * 留在这个级别时，一台空闲 pitcher 每 30 s 往 stderr 写一行
                 * `select timeout`，看起来像故障 —— 而它只是"这一拍没人说话"。 */
                NT_LOG_INFO("ws: recv_exact: select timeout after %ums", timeout_ms);
            }
            /* 无数据的轮询与真超时都是"没人说话"，不是连接坏了 —— 见 RECV_TIMEOUT。 */
            return RECV_TIMEOUT;
        }
        if (sel_ret == SOCKET_ERROR) {
            NT_LOG("ws: recv_exact: select error %d", WSAGetLastError());
            return RECV_ERR;
        }
        if (FD_ISSET(ws->fd, &err_fds)) {
            int sock_err = 0;
            socklen_t err_len = sizeof(sock_err);
            getsockopt(ws->fd, SOL_SOCKET, SO_ERROR, (char *)&sock_err, &err_len);
            NT_LOG("ws: recv_exact: socket error %d", sock_err);
            return RECV_ERR;
        }
#endif

#ifndef _WIN32
        /* MSG_DONTWAIT: true non-blocking on POSIX (SO_RCVTIMEO={0,0}
         * means "block forever" on Linux/Android, so we use this flag
         * instead for NT_TIMEOUT_NONBLOCK). */
        int recv_flags = (timeout_ms == NT_TIMEOUT_NONBLOCK) ? MSG_DONTWAIT : 0;
        int received = recv(ws->fd, (char *)p, (int)remaining, recv_flags);
#else
        int received = recv(ws->fd, (char *)p, (int)remaining, 0);
#endif
        if (received < 0) {
#ifndef _WIN32
            /* EINTR: signal interrupted recv, retry (common on Android/Linux) */
            if (errno == EINTR) {
                continue;
            }
            /* EAGAIN/EWOULDBLOCK：非阻塞轮询没数据，**或者** SO_RCVTIMEO 到点。
             * 两者都是"没人说话"（连接还在）⇒ RECV_TIMEOUT，不是 RECV_ERR。 */
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return RECV_TIMEOUT;
            }
#endif
#ifdef _WIN32
            NT_LOG("ws: recv_exact: recv returned %d (err=%d)", received, WSAGetLastError());
#else
            NT_LOG_INFO("ws: recv_exact: recv returned %d (errno=%d)", received, errno);
#endif
            return RECV_ERR;
        }
        if (received == 0) {
            return RECV_CLOSED;
        }
        p += received;
        remaining -= (size_t)received;
    }
    return RECV_OK;
}

/* ── WebSocket handshake ── */

static int do_handshake(ws_client_t *ws, const char *host, uint16_t port, const char *path) {
    /* Generate random key (16 bytes, base64-encoded) */
    uint8_t key_raw[16];
    random_bytes(key_raw, sizeof(key_raw));
    char key[32];
    base64_encode(key_raw, sizeof(key_raw), key, sizeof(key));

    /* Compute expected accept key */
    const char *ws_guid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char accept_input[256];
    snprintf(accept_input, sizeof(accept_input), "%s%s", key, ws_guid);

    uint8_t digest[20];
    if (sha1_hash((const uint8_t *)accept_input, strlen(accept_input), digest) != 0) {
        NT_LOG("ws: SHA-1 failed");
        return -1;
    }
    char expected_accept[40];
    base64_encode(digest, 20, expected_accept, sizeof(expected_accept));

    /* Send HTTP upgrade request */
    char request[1024];
    int rlen = snprintf(request, sizeof(request),
        "GET %s HTTP/1.1\r\n"
        "Host: %s:%u\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "\r\n",
        path, host, port, key);

    if (send_all_timeout(ws, request, (size_t)rlen, WS_HANDSHAKE_TIMEOUT_MS) != 0) {
        NT_LOG("ws: send handshake failed");
        return -1;
    }

    /* Read response (up to 1024 bytes).
     * 🔴 SB-05：**整段握手**共用一个截止时间。原来是裸 `recv`，对端接受 TCP
     *    却不回 101 时这里**永久**阻塞 —— 而 `nt_signaling_open()` 是
     *    `catcher_start()` 的第一步，`nt_heartbeat_stop()` 又可能 join 在这条路上。 */
    char response[1024];
    int total = 0;
    uint32_t hs_start = pal_get_tick_ms();
    while (total < (int)sizeof(response) - 1) {
        uint32_t elapsed = pal_get_tick_ms() - hs_start;
        if (elapsed >= WS_HANDSHAKE_TIMEOUT_MS) {
            NT_LOG_ERROR("ws: handshake response timed out after %u ms", elapsed);
            return -1;
        }
        int ready = ws_wait_fd((intptr_t)ws->fd, 0, WS_HANDSHAKE_TIMEOUT_MS - elapsed);
        if (ready == 0) {
            NT_LOG_ERROR("ws: handshake response not readable (waited %u ms total, budget %u ms)",
                         elapsed, WS_HANDSHAKE_TIMEOUT_MS);
            return -1;
        }
        if (ready < 0) return -1;
        int n = recv(ws->fd, response + total, (int)sizeof(response) - 1 - total, 0);
        if (n <= 0) return -1;
        total += n;
        response[total] = '\0';
        char *header_end = strstr(response, "\r\n\r\n");
        if (header_end) {
            /* Save any extra bytes read past the HTTP headers (TCP coalescing) */
            int headers_len = (int)(header_end - response) + 4; /* +4 for \r\n\r\n */
            int extra = total - headers_len;
            if (extra > 0 && (size_t)extra <= WS_BUF_SIZE) {
                memcpy(ws->buf, response + headers_len, (size_t)extra);
                ws->buf_len = (size_t)extra;
                ws->buf_pos = 0;
                NT_LOG_INFO("ws: buffered %d leftover bytes from handshake", extra);
            }
            break;
        }
    }

    /* Verify 101 Switching Protocols */
    if (!strstr(response, "101")) {
        NT_LOG("ws: handshake failed (no 101): %.200s", response);
        return -1;
    }

    /* Verify Sec-WebSocket-Accept */
    char *accept_hdr = strstr(response, "Sec-WebSocket-Accept:");
    if (accept_hdr) {
        accept_hdr += 21;
        while (*accept_hdr == ' ') accept_hdr++;
        char accept_val[64] = {0};
        int i = 0;
        while (accept_hdr[i] && accept_hdr[i] != '\r' && i < 63) {
            accept_val[i] = accept_hdr[i];
            i++;
        }
        NT_LOG_INFO("ws: expected_accept=[%s]", expected_accept);
        NT_LOG_INFO("ws: server_accept =[%s]", accept_val);
        NT_LOG_INFO("ws: key=[%s]", key);
        if (strcmp(accept_val, expected_accept) != 0) {
            NT_LOG("ws: accept key mismatch");
            return -1;
        }
    }

    ws->connected = 1;
    return 0;
}

/* ── Public API ── */

ws_client_t *ws_connect(const char *url) {
    ws_url_t u;
    if (parse_url(url, &u) != 0) {
        NT_LOG("ws: invalid URL: %s", url);
        return NULL;
    }

#ifdef _WIN32
    SOCKET fd = tcp_connect(u.host, u.port);
#else
    int fd = tcp_connect(u.host, u.port);
#endif
#ifdef _WIN32
    if (fd == INVALID_SOCKET) {
        NT_LOG("ws: TCP connect failed to %s:%u", u.host, u.port);
        return NULL;
    }
#else
    if (fd < 0) {
        NT_LOG("ws: TCP connect failed to %s:%u", u.host, u.port);
        return NULL;
    }
#endif

    ws_client_t *ws = (ws_client_t *)calloc(1, sizeof(ws_client_t));
    if (!ws) {
#ifdef _WIN32
        closesocket(fd);
#else
        close(fd);
#endif
        return NULL;
    }
    ws->fd = fd;
    pal_mutex_init(&ws->send_mutex);

    if (do_handshake(ws, u.host, u.port, u.path) != 0) {
        ws_close(ws);
        return NULL;
    }

    NT_LOG_INFO("ws: connected to %s", url);
    return ws;
}

int ws_send_text(ws_client_t *ws, const char *text) {
    if (!ws || !ws->connected || !text) return -1;

    pal_mutex_lock(&ws->send_mutex);

    size_t payload_len = strlen(text);
    uint8_t header[10];
    int hlen = 0;

    /* FIN + TEXT opcode */
    header[0] = 0x81;

    /* Mask bit set + length */
    if (payload_len < 126) {
        header[1] = (uint8_t)(0x80 | payload_len);
        hlen = 2;
    } else if (payload_len < 65536) {
        header[1] = 0x80 | 126;
        header[2] = (uint8_t)(payload_len >> 8);
        header[3] = (uint8_t)(payload_len & 0xFF);
        hlen = 4;
    } else {
        header[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) {
            header[2 + i] = (uint8_t)(payload_len >> (56 - i * 8));
        }
        hlen = 10;
    }

    /* Masking key */
    uint8_t mask[4];
    random_bytes(mask, 4);
    memcpy(header + hlen, mask, 4);
    hlen += 4;

    /* Send header */
    int ret = send_all(ws, header, (size_t)hlen);
    if (ret != 0) {
        pal_mutex_unlock(&ws->send_mutex);
        return -1;
    }

    /* Send masked payload */
    uint8_t *masked = (uint8_t *)malloc(payload_len);
    if (!masked) {
        pal_mutex_unlock(&ws->send_mutex);
        return -1;
    }
    for (size_t i = 0; i < payload_len; i++) {
        masked[i] = (uint8_t)(text[i] ^ mask[i & 3]);
    }
    ret = send_all(ws, masked, payload_len);
    free(masked);

    pal_mutex_unlock(&ws->send_mutex);
    return ret;
}

/* 真正读一帧。外层 ws_recv_text 只在它外面套了单读者探针 —— 拆成两个函数是为了
 * 让探针**只有一个出口**：下面是十几个 return，逐个补标志清零迟早漏一个。 */
static int ws_recv_text_inner(ws_client_t *ws, char **out_text, uint32_t timeout_ms) {
    if (!ws || !out_text) return WS_RECV_ERROR;
    *out_text = NULL;

    /* Read header (2 bytes minimum) */
    uint8_t hdr[2];
    NT_LOG_INFO("ws: recv_text: buf_pos=%zu buf_len=%zu timeout=%u", ws->buf_pos, ws->buf_len, timeout_ms);
    int hdr_ret = recv_exact(ws, hdr, 2, timeout_ms);
    if (hdr_ret != RECV_OK) {
        if (hdr_ret == RECV_CLOSED) {
            /* TCP connection closed (recv returned 0) — same semantics as
             * receiving a WebSocket close frame. (Bug 29) */
            NT_LOG("ws: recv_text: connection closed by peer");
            ws->connected = 0;
            return WS_RECV_CLOSED;
        }
        if (hdr_ret == RECV_TIMEOUT) {
            /* 🔴 只是这一拍没人说话 ⇒ **不动 connected**，且必须是 TIMEOUT
             * 而不是 ERROR：调用方据此区分"等超时"与"连接坏了"（SB-02）。 */
            NT_LOG_INFO("ws: recv_text: header read timed out after %ums", timeout_ms);
            return WS_RECV_TIMEOUT;
        }
        if (timeout_ms == NT_TIMEOUT_NONBLOCK) {
            NT_LOG_INFO("ws: recv_text: no data (non-blocking poll)");
        } else {
            NT_LOG("ws: recv_text: failed to read header");
        }
        return WS_RECV_ERROR;
    }
    NT_LOG_INFO("ws: recv_text: header=%02x %02x", hdr[0], hdr[1]);

    uint8_t opcode = hdr[0] & 0x0F;
    int masked = (hdr[1] & 0x80) != 0;
    uint64_t payload_len = hdr[1] & 0x7F;

    /* Close frame */
    if (opcode == 0x08) {
        NT_LOG_INFO("ws: recv_text: got close frame (len=%llu)", (unsigned long long)payload_len);
        /* Read close frame payload (status code + reason) */
        if (payload_len > 0 && payload_len < 128) {
            uint8_t close_data[128];
            recv_exact(ws, close_data, (size_t)payload_len, 1000);
            if (payload_len >= 2) {
                uint16_t close_code = ((uint16_t)close_data[0] << 8) | close_data[1];
                (void)close_code; /* referenced only by NT_LOG_INFO (compiled out under NDEBUG) */
                NT_LOG_INFO("ws: close code=%u", close_code);
            }
        }
        ws->connected = 0;
        return WS_RECV_CLOSED;
    }

    /* Ping - respond with pong */
    if (opcode == 0x09) {
        /* Read extended length if needed */
        if (payload_len == 126) {
            uint8_t ext[2];
            recv_exact(ws, ext, 2, 1000);
            payload_len = ((uint64_t)ext[0] << 8) | ext[1];
        } else if (payload_len == 127) {
            uint8_t ext[8];
            recv_exact(ws, ext, 8, 1000);
            payload_len = 0;
            for (int i = 0; i < 8; i++)
                payload_len = (payload_len << 8) | ext[i];
        }
        /* Read and save ping payload */
        uint8_t mask_key[4] = {0};
        if (masked) {
            recv_exact(ws, mask_key, 4, 1000);
        }
        uint8_t ping_data[128];
        size_t ping_len = payload_len < sizeof(ping_data) ? payload_len : sizeof(ping_data);
        if (ping_len > 0) {
            recv_exact(ws, ping_data, ping_len, 1000);
            if (masked) {
                for (size_t i = 0; i < ping_len; i++)
                    ping_data[i] ^= mask_key[i & 3];
            }
        }
        /* Skip any remaining ping data */
        if (payload_len > ping_len) {
            uint8_t skip[256];
            size_t to_skip = payload_len - ping_len;
            while (to_skip > 0) {
                size_t chunk = to_skip < sizeof(skip) ? to_skip : sizeof(skip);
                recv_exact(ws, skip, chunk, 1000);
                to_skip -= chunk;
            }
        }
        /* Coordinator never sends pings; our pong would race ws_send_text.
         * Just skip the ping payload and signal caller to retry. */
        return WS_RECV_PING;
    }

    /* Extended length */
    if (payload_len == 126) {
        uint8_t ext[2];
        if (recv_exact(ws, ext, 2, 1000) != RECV_OK) return WS_RECV_ERROR;
        payload_len = ((uint64_t)ext[0] << 8) | ext[1];
    } else if (payload_len == 127) {
        uint8_t ext[8];
        if (recv_exact(ws, ext, 8, 1000) != RECV_OK) return WS_RECV_ERROR;
        payload_len = 0;
        for (int i = 0; i < 8; i++) {
            payload_len = (payload_len << 8) | ext[i];
        }
    }

    /* Mask key */
    uint8_t mask[4] = {0};
    if (masked) {
        if (recv_exact(ws, mask, 4, 1000) != RECV_OK) return WS_RECV_ERROR;
    }

    /* Payload */
    if (payload_len > 1024 * 1024) return WS_RECV_ERROR; /* 1MB limit */
    char *payload = (char *)malloc((size_t)payload_len + 1);
    if (!payload) return WS_RECV_ERROR;

    if (payload_len > 0) {
        if (recv_exact(ws, payload, (size_t)payload_len, 5000) != RECV_OK) {
            free(payload);
            return WS_RECV_ERROR;
        }
    }

    /* Unmask if needed */
    if (masked) {
        for (size_t i = 0; i < (size_t)payload_len; i++) {
            payload[i] ^= mask[i & 3];
        }
    }
    payload[payload_len] = '\0';

    *out_text = payload;
    return (int)payload_len;
}

/* ── 单读者探针的外壳 ──
 *
 * 🔴 **两个线程同时读同一条连接**正是 A1 的「帧状态互踩」那一半：`buf_pos/buf_len`
 *    无锁、`SO_RCVTIMEO` 互改，双方会把对方留下的半帧当成自己的帧头，按一个巨大的
 *    长度字段卡满 5 秒（实测读到过 31522，见 test_signaling_dispatch.c ⑤ 的证据）。
 *    这里**只报不改**：契约仍由调用方守，探针只负责让它**在日志里留下痕迹**。
 *
 * 判据（撤销探针即变红）：`tests/test_ws_single_reader.c`。
 */
int ws_recv_text(ws_client_t *ws, char **out_text, uint32_t timeout_ms) {
    int rc;

    if (!ws || !out_text) return WS_RECV_ERROR;

    if (ws->recv_in_progress) {
        ws->recv_violations++;
        /* 限流形状与 ice_agent.c 的截断日志一致：前 10 次必打，之后每 1000 次一次。
         * ⚠️ 用 NT_LOG_ERROR 而不是 NT_LOG_INFO —— 它在**所有构建下**都打
         *    （NT_LOG_INFO 过 NDEBUG，见 nat_traverse_internal.h），
         *    而这条日志的价值恰恰在 Release 真机上。 */
        if (ws->recv_violations <= 10 || ws->recv_violations % 1000 == 0) {
            NT_LOG_ERROR("ws: **两个线程同时在读同一条连接**（违反 single-reader 契约，"
                         "count=%d, timeout=%u）—— 帧状态会互踩，消息会被对方吃掉。"
                         "调用方见 signaling_client.h 的线程契约。",
                         ws->recv_violations, timeout_ms);
        }
    }
    ws->recv_in_progress = 1;
    rc = ws_recv_text_inner(ws, out_text, timeout_ms);
    ws->recv_in_progress = 0;
    return rc;
}

void ws_shutdown(ws_client_t *ws) {
    if (!ws) return;

    /* Clear the flag first: ws_close() uses it to decide whether to send a
     * close frame, and ws_send_text() uses it as an "is this socket still
     * usable" guard.  That guard is best-effort, not a lock — a sender can
     * pass the check just before this store.  The platform split below is
     * what actually makes a slipped-through send harmless. */
    ws->connected = 0;

    /* 🔴 The two platforms need *different* directions here, deliberately.
     *
     * Windows: the blocked call is the select() in recv_exact (not recv), and
     * only SD_BOTH reliably wakes it.  There is no SIGPIPE concept on Windows.
     *
     * POSIX: SHUT_RD, never SHUT_RDWR.  send_all() is a plain send(fd, …, 0)
     * (see the note above send_all) and nothing in this library sets
     * MSG_NOSIGNAL or ignores SIGPIPE, so shutting the *write* side down would
     * make a concurrent ws_send_text() take EPIPE — whose default disposition
     * terminates the process.  SHUT_RD still makes a blocked recv() return 0,
     * and it also makes ws_close()'s drain loop exit immediately. */
#ifdef _WIN32
    shutdown(ws->fd, SD_BOTH);
#else
    shutdown(ws->fd, SHUT_RD);
#endif
}

void ws_close(ws_client_t *ws) {
    if (!ws) return;
    NT_LOG_INFO("ws: close called, connected=%d", ws->connected);
    if (ws->connected) {
        /* Send close frame with status code 1000 (Normal Closure).
         * RFC 6455 §5.5.1: empty close body → receiver sees code 1005.
         * Including the 2-byte status code avoids 1005 on the server side. */
        uint8_t close_frame[8] = {
            0x88,       /* FIN + Close opcode */
            0x82,       /* MASK + payload length = 2 */
            0, 0, 0, 0, /* mask key (zero → no-op since status code is fixed) */
            0x03, 0xE8  /* status code 1000 (Normal Closure) */
        };
        int ret = send(ws->fd, (const char *)close_frame, 8, 0);
        (void)ret; /* referenced only by NT_LOG_INFO (compiled out under NDEBUG) */
        NT_LOG_INFO("ws: close frame sent, ret=%d", ret);
    }
#ifdef _WIN32
    closesocket(ws->fd);
#else
    /* Set a short receive timeout so the drain loop doesn't block
     * indefinitely if the peer is already dead (common during reconnect
     * or on mobile network switches). */
    {
        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        setsockopt(ws->fd, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));
    }

    /* Graceful shutdown: SHUT_WR sends TCP FIN, then drain the peer's
     * close-frame response before close(). This avoids a TCP RST that
     * would cause the server to see WebSocket close code 1006.
     *
     * Without shutdown()+drain, calling close() directly on a socket
     * with unread data triggers RST on POSIX (Linux/Android/macOS).
     * Windows' closesocket() handles this internally, hence #ifdef. */
    shutdown(ws->fd, SHUT_WR);
    {
        char dummy[256];
        while (recv(ws->fd, dummy, sizeof(dummy), 0) > 0) {}
    }
    close(ws->fd);
#endif
    pal_mutex_destroy(&ws->send_mutex);
    free(ws);
}
