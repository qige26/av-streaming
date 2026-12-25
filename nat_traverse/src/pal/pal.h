/*
 * pal.h - Platform Abstraction Layer
 *
 * Hides OS-specific socket and network API differences.
 * Each platform provides its own pal_xxx.c implementation.
 */
#ifndef PAL_H
#define PAL_H

#include <stdint.h>
#include <stddef.h>

/* ── Socket types ── */
typedef enum {
    PAL_AF_INET  = 1,
    PAL_AF_INET6 = 2
} pal_af_t;

/* 📌 **2026-09-30 P1.5 删除了 `pal_sock_type_t` / `PAL_SOCK_STREAM`。**
 * 它声明了一个 TCP 插座类型，但 `pal_socket_create(pal_af_t)` **没有类型参数**
 * 且硬编码 `SOCK_DGRAM` —— 枚举从未被任何一个 `pal_*.c` 读过，
 * 在 av-streaming 与原项目 game-anywhere 里都是零引用。
 * ⇒ 它是一个**被弃用的抽象桩**，不是"待完成的抽象"。TCP 只存在于
 * `ws_client.c`（它是平台相关文件，与 pal_win.c/pal_posix.c 并列），
 * 不在这层抽象之下；见 SPEC §7.2 #8 的订正。 */

/* Opaque socket handle */
typedef struct pal_socket pal_socket_t;

/* Socket address (enough for IPv4 and IPv6) */
typedef struct {
    pal_af_t family;
    uint16_t port;
    union {
        uint8_t  ipv4[4];
        uint8_t  ipv6[16];
        char     raw[28];   /* sockaddr_storage sized */
    } addr;
} pal_addr_t;

/* ── Threading primitives ── */

#ifdef _WIN32
#include <windows.h>
typedef CRITICAL_SECTION    pal_mutex_t;
typedef CONDITION_VARIABLE  pal_cond_t;
typedef HANDLE              pal_thread_t;
#else
#include <pthread.h>
typedef pthread_mutex_t  pal_mutex_t;
typedef pthread_cond_t   pal_cond_t;
typedef pthread_t        pal_thread_t;
#endif

int  pal_mutex_init(pal_mutex_t *m);
void pal_mutex_destroy(pal_mutex_t *m);
void pal_mutex_lock(pal_mutex_t *m);
void pal_mutex_unlock(pal_mutex_t *m);

int  pal_cond_init(pal_cond_t *c);
void pal_cond_destroy(pal_cond_t *c);
void pal_cond_signal(pal_cond_t *c);

/** Wake **all** waiters, not just one.
 *
 *  Needed when the predicate a waiter is waiting on can change for every
 *  waiter at once (e.g. "this object is being destroyed").  With only
 *  pal_cond_signal that state change would wake one waiter and leave the
 *  rest asleep. */
void pal_cond_broadcast(pal_cond_t *c);
/**
 * Wait on condition variable with timeout.
 * @return NT_OK if signaled, NT_ERR_TIMEOUT if timed out.
 */
int  pal_cond_timedwait(pal_cond_t *c, pal_mutex_t *m, uint32_t timeout_ms);

typedef void *(*pal_thread_func)(void *arg);

/** Create a thread.  On failure *t is set to "no thread" so it is always
 *  safe to pass to pal_thread_join(). */
int  pal_thread_create(pal_thread_t *t, pal_thread_func func, void *arg);

/** Block until the thread ends and release its handle.  Safe on a NULL/zero
 *  handle (no-op) and on an already-exited thread. */
void pal_thread_join(pal_thread_t *t);

/** Release the handle WITHOUT joining — the caller promises never to join
 *  it afterwards.
 *
 *  For a thread that decides to exit on its own (and therefore has nobody
 *  left to join it): it must hand the handle over, or the OS resource leaks,
 *  yet it cannot join itself.  Releasing a running thread's handle is legal
 *  on both platforms. */
void pal_thread_detach(pal_thread_t *t);

/* ── Lifecycle ── */

/** Initialize platform networking (e.g. WSAStartup on Windows). */
int pal_init(void);

/** Cleanup platform networking. */
void pal_cleanup(void);

/* ── Socket operations ── */

/** Create a UDP socket. Returns NULL on failure. */
pal_socket_t *pal_socket_create(pal_af_t af);

/** Close and destroy a socket. */
void pal_socket_close(pal_socket_t *sock);

/** Bind socket to local address:port. port=0 for ephemeral. */
int pal_socket_bind(pal_socket_t *sock, pal_af_t af, uint16_t port);

/** Send data to a specific address. Returns bytes sent or negative error. */
int pal_socket_sendto(pal_socket_t *sock, const void *data, size_t len,
                      const pal_addr_t *dest);

/**
 * Receive data. Returns bytes received or negative error.
 * @param timeout_ms  0 = non-blocking, >0 = wait up to N ms.
 */
int pal_socket_recvfrom(pal_socket_t *sock, void *buf, size_t buf_len,
                        pal_addr_t *src, uint32_t timeout_ms);

/* ── Address utilities ── */

/** Parse "host:port" string into pal_addr_t. */
int pal_addr_parse(pal_addr_t *out, const char *host_port);

/** Format pal_addr_t into "host:port" string. Returns NT_OK or error. */
int pal_addr_format(const pal_addr_t *addr, char *buf, size_t buf_len);

/* ── Local address enumeration ── */

typedef struct {
    char     addr_str[64];   /* "192.168.1.100" or "2408:xxxx::1" */
    pal_af_t family;
    int      is_loopback;
    int      is_link_local;
} pal_if_addr_t;

/**
 * Enumerate local network interfaces.
 * @param addrs      Output array.
 * @param max_count  Max entries to write.
 * @return Number of addresses found, or negative error.
 */
int pal_enum_local_addrs(pal_if_addr_t *addrs, int max_count);

/** Check if the system has a global IPv6 address. */
int pal_has_ipv6(void);

/** Get monotonic tick count in milliseconds (wraps after ~49 days). */
uint32_t pal_get_tick_ms(void);

/** Sleep for the specified number of milliseconds. */
void pal_sleep_ms(uint32_t ms);

/* ── Public PAL utilities (lightweight header, no platform deps) ── */
#include "pal_utils.h"

#endif /* PAL_H */
