/*
 * pal_posix.c - POSIX Platform Abstraction Layer
 *
 * Linux, macOS, Android, iOS implementation.
 */
#include "pal.h"
#include "../nat_traverse_internal.h"

#ifdef _WIN32
/* This file is not compiled on Windows */
#else

#include <sys/socket.h>
#include <sys/select.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <ifaddrs.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>

/* ── Internal socket struct ── */
struct pal_socket {
    int fd;
};

/* ── Initialization ── */

int pal_init(void) {
    /* No-op on POSIX */
    return NT_OK;
}

void pal_cleanup(void) {
    /* No-op on POSIX */
}

/* ── Socket operations ── */

pal_socket_t *pal_socket_create(pal_af_t af) {
    int posix_af = (af == PAL_AF_INET6) ? AF_INET6 : AF_INET;
    int fd = socket(posix_af, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return NULL;

    /* Set non-blocking */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    /* Allow IPv4 on IPv6 sockets */
    if (af == PAL_AF_INET6) {
        int v6only = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }

    pal_socket_t *sock = (pal_socket_t *)calloc(1, sizeof(pal_socket_t));
    if (!sock) { close(fd); return NULL; }
    sock->fd = fd;
    return sock;
}

void pal_socket_close(pal_socket_t *sock) {
    if (sock) {
        if (sock->fd >= 0) close(sock->fd);
        free(sock);
    }
}

int pal_socket_bind(pal_socket_t *sock, pal_af_t af, uint16_t port) {
    if (!sock) return NT_ERR_INVALID;

    if (af == PAL_AF_INET6) {
        struct sockaddr_in6 sa = {0};
        sa.sin6_family = AF_INET6;
        sa.sin6_port = htons(port);
        sa.sin6_addr = in6addr_any;
        if (bind(sock->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
            return NT_ERR_NETWORK;
    } else {
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        sa.sin_addr.s_addr = INADDR_ANY;
        if (bind(sock->fd, (struct sockaddr *)&sa, sizeof(sa)) < 0)
            return NT_ERR_NETWORK;
    }
    return NT_OK;
}

int pal_socket_sendto(pal_socket_t *sock, const void *data, size_t len,
                      const pal_addr_t *dest) {
    if (!sock || !data || !dest) return NT_ERR_INVALID;

    struct sockaddr_storage sa = {0};
    socklen_t sa_len = 0;

    if (dest->family == PAL_AF_INET6) {
        struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&sa;
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port = htons(dest->port);
        memcpy(&sa6->sin6_addr, dest->addr.ipv6, 16);
        sa_len = sizeof(struct sockaddr_in6);
    } else {
        struct sockaddr_in *sa4 = (struct sockaddr_in *)&sa;
        sa4->sin_family = AF_INET;
        sa4->sin_port = htons(dest->port);
        memcpy(&sa4->sin_addr, dest->addr.ipv4, 4);
        sa_len = sizeof(struct sockaddr_in);
    }

    ssize_t sent = sendto(sock->fd, data, len, 0,
                          (struct sockaddr *)&sa, sa_len);
    if (sent < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return NT_ERR_NETWORK;
    }
    return (int)sent;
}

int pal_socket_recvfrom(pal_socket_t *sock, void *buf, size_t buf_len,
                        pal_addr_t *src, uint32_t timeout_ms) {
    if (!sock || !buf) return NT_ERR_INVALID;

    if (timeout_ms > 0) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sock->fd, &read_fds);

        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        int sel = select(sock->fd + 1, &read_fds, NULL, NULL, &tv);
        if (sel == 0) return NT_ERR_TIMEOUT;
        if (sel < 0) return NT_ERR_NETWORK;
    }

    struct sockaddr_storage sa = {0};
    socklen_t sa_len = sizeof(sa);
    ssize_t received = recvfrom(sock->fd, buf, buf_len, 0,
                                (struct sockaddr *)&sa, &sa_len);
    if (received < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
        return NT_ERR_NETWORK;
    }

    if (src) {
        if (sa.ss_family == AF_INET6) {
            struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)&sa;
            src->family = PAL_AF_INET6;
            src->port = ntohs(sa6->sin6_port);
            memcpy(src->addr.ipv6, &sa6->sin6_addr, 16);
        } else {
            struct sockaddr_in *sa4 = (struct sockaddr_in *)&sa;
            src->family = PAL_AF_INET;
            src->port = ntohs(sa4->sin_port);
            memcpy(src->addr.ipv4, &sa4->sin_addr, 4);
        }
    }
    return (int)received;
}

/* ── Address utilities ── */

int pal_addr_parse(pal_addr_t *out, const char *host_port) {
    if (!out || !host_port) return NT_ERR_INVALID;
    memset(out, 0, sizeof(*out));

    /* Try IPv6: [addr]:port */
    if (host_port[0] == '[') {
        const char *bracket = strchr(host_port, ']');
        if (!bracket) return NT_ERR_INVALID;

        char host[64] = {0};
        size_t hlen = bracket - host_port - 1;
        if (hlen >= sizeof(host)) return NT_ERR_INVALID;
        memcpy(host, host_port + 1, hlen);

        struct sockaddr_in6 sa6 = {0};
        if (inet_pton(AF_INET6, host, &sa6.sin6_addr) == 1) {
            out->family = PAL_AF_INET6;
            out->port = (uint16_t)atoi(bracket + 2);
            memcpy(out->addr.ipv6, &sa6.sin6_addr, 16);
            return NT_OK;
        }
    }

    /* Try IPv4: host:port */
    const char *colon = strrchr(host_port, ':');
    if (!colon) return NT_ERR_INVALID;

    char host[64] = {0};
    size_t hlen = colon - host_port;
    if (hlen >= sizeof(host)) return NT_ERR_INVALID;
    memcpy(host, host_port, hlen);

    struct sockaddr_in sa4 = {0};
    if (inet_pton(AF_INET, host, &sa4.sin_addr) == 1) {
        out->family = PAL_AF_INET;
        out->port = (uint16_t)atoi(colon + 1);
        memcpy(out->addr.ipv4, &sa4.sin_addr, 4);
        return NT_OK;
    }

    /* Try getaddrinfo for hostname resolution */
    struct addrinfo hints = {0}, *result = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    char port_str[8] = {0};
    snprintf(port_str, sizeof(port_str), "%s", colon + 1);

    char host_str[64] = {0};
    snprintf(host_str, sizeof(host_str), "%.*s", (int)hlen, host_port);

    if (getaddrinfo(host_str, port_str, &hints, &result) == 0 && result) {
        if (result->ai_family == AF_INET6) {
            struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)result->ai_addr;
            out->family = PAL_AF_INET6;
            out->port = ntohs(sa6->sin6_port);
            memcpy(out->addr.ipv6, &sa6->sin6_addr, 16);
        } else {
            struct sockaddr_in *sa4 = (struct sockaddr_in *)result->ai_addr;
            out->family = PAL_AF_INET;
            out->port = ntohs(sa4->sin_port);
            memcpy(out->addr.ipv4, &sa4->sin_addr, 4);
        }
        freeaddrinfo(result);
        return NT_OK;
    }

    return NT_ERR_INVALID;
}

int pal_addr_format(const pal_addr_t *addr, char *buf, size_t buf_len) {
    if (!addr || !buf || buf_len == 0) return NT_ERR_INVALID;

    if (addr->family == PAL_AF_INET6) {
        char host[INET6_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET6, addr->addr.ipv6, host, sizeof(host));
        snprintf(buf, buf_len, "[%s]:%u", host, addr->port);
    } else {
        char host[INET_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET, addr->addr.ipv4, host, sizeof(host));
        snprintf(buf, buf_len, "%s:%u", host, addr->port);
    }
    return NT_OK;
}

/* ── Local address enumeration ── */

int pal_enum_local_addrs(pal_if_addr_t *addrs, int max_count) {
    /* Simplified POSIX implementation using getifaddrs */
#include <ifaddrs.h>
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) < 0) return NT_ERR_NETWORK;

    int count = 0;
    for (struct ifaddrs *ifa = ifaddr; ifa && count < max_count; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;

        pal_if_addr_t *out = &addrs[count];
        int family = ifa->ifa_addr->sa_family;

        if (family == AF_INET6) {
            struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)ifa->ifa_addr;
            inet_ntop(AF_INET6, &sa6->sin6_addr, out->addr_str, sizeof(out->addr_str));
            out->family = PAL_AF_INET6;
            out->is_loopback = IN6_IS_ADDR_LOOPBACK(&sa6->sin6_addr);
            out->is_link_local = IN6_IS_ADDR_LINKLOCAL(&sa6->sin6_addr);
        } else if (family == AF_INET) {
            struct sockaddr_in *sa4 = (struct sockaddr_in *)ifa->ifa_addr;
            inet_ntop(AF_INET, &sa4->sin_addr, out->addr_str, sizeof(out->addr_str));
            out->family = PAL_AF_INET;
            out->is_loopback = (ntohl(sa4->sin_addr.s_addr) == 0x7F000001);
            out->is_link_local = ((ntohl(sa4->sin_addr.s_addr) & 0xFFFF0000) == 0xA9FE0000);
        } else {
            continue;
        }
        count++;
    }

    freeifaddrs(ifaddr);
    return count;
}

int pal_has_ipv6(void) {
    pal_if_addr_t addrs[32];
    int count = pal_enum_local_addrs(addrs, 32);
    for (int i = 0; i < count; i++) {
        if (addrs[i].family == PAL_AF_INET6 &&
            !addrs[i].is_loopback &&
            !addrs[i].is_link_local) {
            return 1;
        }
    }
    return 0;
}

uint32_t pal_get_tick_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void pal_sleep_ms(uint32_t ms) {
    usleep(ms * 1000);
}

/* ── Threading primitives (POSIX) ── */

int pal_mutex_init(pal_mutex_t *m) {
    if (!m) return NT_ERR_INVALID;
    return pthread_mutex_init(m, NULL) == 0 ? NT_OK : NT_ERR_NETWORK;
}

void pal_mutex_destroy(pal_mutex_t *m) {
    if (m) pthread_mutex_destroy(m);
}

void pal_mutex_lock(pal_mutex_t *m) {
    if (m) pthread_mutex_lock(m);
}

void pal_mutex_unlock(pal_mutex_t *m) {
    if (m) pthread_mutex_unlock(m);
}

int pal_cond_init(pal_cond_t *c) {
    if (!c) return NT_ERR_INVALID;
    return pthread_cond_init(c, NULL) == 0 ? NT_OK : NT_ERR_NETWORK;
}

void pal_cond_destroy(pal_cond_t *c) {
    if (c) pthread_cond_destroy(c);
}

void pal_cond_signal(pal_cond_t *c) {
    if (c) pthread_cond_signal(c);
}

void pal_cond_broadcast(pal_cond_t *c) {
    if (c) pthread_cond_broadcast(c);
}

int pal_cond_timedwait(pal_cond_t *c, pal_mutex_t *m, uint32_t timeout_ms) {
    if (!c || !m) return NT_ERR_INVALID;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += timeout_ms / 1000;
    ts.tv_nsec += (timeout_ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }

    int ret = pthread_cond_timedwait(c, m, &ts);
    if (ret == ETIMEDOUT) return NT_ERR_TIMEOUT;
    return ret == 0 ? NT_OK : NT_ERR_NETWORK;
}

int pal_thread_create(pal_thread_t *t, pal_thread_func func, void *arg) {
    if (!t) return NT_ERR_INVALID;

    /* T-09: never leave *t indeterminate on failure.  Callers declare
     * `pal_thread_t t1, t2;` on the stack and join them unconditionally
     * (channel.c establish_audio_control_*), so a failed create must leave a
     * value that pal_thread_join() recognises as "nothing to join". */
    *t = 0;
    if (!func) return NT_ERR_INVALID;
    return pthread_create(t, NULL, func, arg) == 0 ? NT_OK : NT_ERR_NETWORK;
}

void pal_thread_join(pal_thread_t *t) {
    if (t && *t) {
        pthread_join(*t, NULL);
        /* Zero the handle, like pal_win.c does: joining the same thread twice
         * is undefined, and the two platforms should not differ on whether a
         * later join/detach is a harmless no-op. */
        *t = 0;
    }
}

void pal_thread_detach(pal_thread_t *t) {
    if (t && *t) {
        pthread_detach(*t);
        *t = 0;
    }
}

/* ── Hostname ── */

int pal_get_hostname(char *buf, size_t len) {
    if (!buf || len == 0) return -1;
    if (gethostname(buf, len) != 0) return -1;
    buf[len - 1] = '\0';
    return 0;
}

/* ── Hardware fingerprint (FNV-1a hash of machine-id + first MAC) ── */

#include <sys/socket.h>
#include <net/if.h>
#include <ifaddrs.h>
#include <stdint.h>

int pal_get_machine_fingerprint(char *buf, size_t len) {
    char hw[1024];
    size_t total = 0;
    hw[0] = '\0';

    /* 1. /etc/machine-id */
    FILE *f = fopen("/etc/machine-id", "r");
    if (!f) f = fopen("/var/lib/dbus/machine-id", "r");
    if (f) {
        size_t n = fread(hw, 1, sizeof(hw) - 2, f);
        fclose(f);
        if (n > 0) {
            while (n > 0 && (hw[n-1] == '\n' || hw[n-1] == '\r')) n--;
            total = n;
            hw[total++] = '|';
        }
    }

    /* 2. First interface name */
    struct ifaddrs *ifaddr;
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
            if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_INET &&
                !(ifa->ifa_flags & IFF_LOOPBACK) && (ifa->ifa_flags & IFF_UP)) {
                size_t n = strlen(ifa->ifa_name);
                if (total + n < sizeof(hw)) {
                    memcpy(hw + total, ifa->ifa_name, n);
                    total += n;
                }
                break;
            }
        }
        freeifaddrs(ifaddr);
    }
    hw[total] = '\0';

    if (total == 0) return -1;

    /* FNV-1a 64-bit hash → 16 hex chars */
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < total; i++) {
        hash ^= (uint8_t)hw[i];
        hash *= 0x100000001b3ULL;
    }
    uint64_t hash2 = 0xcbf29ce484222325ULL;
    uint8_t hash_bytes[8];
    for (int i = 0; i < 8; i++) hash_bytes[i] = (uint8_t)(hash >> (i * 8));
    for (int i = 0; i < 8; i++) {
        hash2 ^= hash_bytes[i];
        hash2 *= 0x100000001b3ULL;
    }
    snprintf(buf, len, "%016llx%016llx", (unsigned long long)hash, (unsigned long long)hash2);
    return 0;
}

#endif /* !_WIN32 */
