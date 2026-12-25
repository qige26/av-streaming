/*
 * pal_win.c - Windows Platform Abstraction Layer
 *
 * Uses Winsock2 for socket operations and GetAdaptersAddresses for
 * local address enumeration.
 */
#include "pal.h"
#include "../nat_traverse_internal.h"

#ifndef _WIN32
#error "pal_win.c is Windows-only"
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <stdio.h>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "advapi32.lib")

/* ── Internal socket struct ── */
struct pal_socket {
    SOCKET fd;
};

/* ── Initialization ── */

static int g_initialized = 0;

int pal_init(void) {
    if (g_initialized) return NT_OK;

    WSADATA wsa;
    int err = WSAStartup(MAKEWORD(2, 2), &wsa);
    if (err != 0) {
        NT_LOG("WSAStartup failed: %d", err);
        return NT_ERR_NETWORK;
    }
    g_initialized = 1;
    return NT_OK;
}

void pal_cleanup(void) {
    if (g_initialized) {
        WSACleanup();
        g_initialized = 0;
    }
}

/* ── Socket operations ── */

pal_socket_t *pal_socket_create(pal_af_t af) {
    int win_af = (af == PAL_AF_INET6) ? AF_INET6 : AF_INET;
    SOCKET fd = WSASocketW(win_af, SOCK_DGRAM, IPPROTO_UDP, NULL, 0, WSA_FLAG_OVERLAPPED);
    if (fd == INVALID_SOCKET) {
        NT_LOG("WSASocket failed: %d", WSAGetLastError());
        return NULL;
    }

    /* Allow IPv4 on IPv6 sockets (dual-stack) */
    if (af == PAL_AF_INET6) {
        int v6only = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));
    }

    /* Set non-blocking */
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);

    pal_socket_t *sock = (pal_socket_t *)calloc(1, sizeof(pal_socket_t));
    if (!sock) {
        closesocket(fd);
        return NULL;
    }
    sock->fd = fd;
    return sock;
}

void pal_socket_close(pal_socket_t *sock) {
    if (sock) {
        if (sock->fd != INVALID_SOCKET) {
            closesocket(sock->fd);
        }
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
        if (bind(sock->fd, (struct sockaddr *)&sa, sizeof(sa)) == SOCKET_ERROR) {
            NT_LOG("bind IPv6 failed: %d", WSAGetLastError());
            return NT_ERR_NETWORK;
        }
    } else {
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        sa.sin_addr.s_addr = INADDR_ANY;
        if (bind(sock->fd, (struct sockaddr *)&sa, sizeof(sa)) == SOCKET_ERROR) {
            NT_LOG("bind IPv4 failed: %d", WSAGetLastError());
            return NT_ERR_NETWORK;
        }
    }
    return NT_OK;
}

int pal_socket_sendto(pal_socket_t *sock, const void *data, size_t len,
                      const pal_addr_t *dest) {
    if (!sock || !data || !dest) return NT_ERR_INVALID;

    struct sockaddr_storage sa = {0};
    int sa_len = 0;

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

    WSABUF buf = { .len = (ULONG)len, .buf = (char *)data };
    DWORD sent = 0;
    int ret = WSASendTo(sock->fd, &buf, 1, &sent, 0,
                        (struct sockaddr *)&sa, sa_len, NULL, NULL);
    if (ret == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) return 0;
        NT_LOG("sendto failed: %d", err);
        return NT_ERR_NETWORK;
    }
    return (int)sent;
}

int pal_socket_recvfrom(pal_socket_t *sock, void *buf, size_t buf_len,
                        pal_addr_t *src, uint32_t timeout_ms) {
    if (!sock || !buf) return NT_ERR_INVALID;

    /* Wait for data if timeout requested */
    if (timeout_ms > 0) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(sock->fd, &read_fds);

        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        int sel = select(0, &read_fds, NULL, NULL, &tv);
        if (sel == 0) return NT_ERR_TIMEOUT;
        if (sel == SOCKET_ERROR) return NT_ERR_NETWORK;
    }

    struct sockaddr_storage sa = {0};
    int sa_len = sizeof(sa);
    WSABUF wbuf = { .len = (ULONG)buf_len, .buf = (char *)buf };
    DWORD received = 0;
    DWORD flags = 0;

    int ret = WSARecvFrom(sock->fd, &wbuf, 1, &received, &flags,
                          (struct sockaddr *)&sa, &sa_len, NULL, NULL);
    if (ret == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAEWOULDBLOCK) return 0;
        return NT_ERR_NETWORK;
    }

    /* Fill source address */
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
        int addr_len = sizeof(sa6);
        /* WSAStringToAddress needs the address without brackets */
        if (WSAStringToAddressA(host, AF_INET6, NULL,
                                (struct sockaddr *)&sa6, &addr_len) == 0) {
            out->family = PAL_AF_INET6;
            out->port = (uint16_t)atoi(bracket + 2); /* skip ]: */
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

    /* Named sa4_buf (not sa4) so it does not shadow — and is not shadowed by — the
     * `sockaddr_in *sa4` further down, which pairs with `sockaddr_in6 *sa6`. (C4456) */
    struct sockaddr_in sa4_buf = {0};
    int addr_len = sizeof(sa4_buf);
    if (WSAStringToAddressA(host, AF_INET, NULL,
                            (struct sockaddr *)&sa4_buf, &addr_len) == 0) {
        out->family = PAL_AF_INET;
        out->port = (uint16_t)atoi(colon + 1);
        memcpy(out->addr.ipv4, &sa4_buf.sin_addr, 4);
        return NT_OK;
    }

    /* Try getaddrinfo for hostname resolution */
    struct addrinfo hints = {0}, *result = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    char port_str[8] = {0};
    memcpy(port_str, colon + 1, strlen(colon + 1));

    char host_str[64] = {0};
    memcpy(host_str, host_port, hlen);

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
        WSAAddressToStringA((struct sockaddr *)&(struct sockaddr_in6){
            .sin6_family = AF_INET6,
            .sin6_port = htons(addr->port),
            /* copy addr */
        }, sizeof(struct sockaddr_in6), NULL, host, &(DWORD){sizeof(host)});
        /* Simplified: use inet_ntop directly */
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
    if (!addrs || max_count <= 0) return NT_ERR_INVALID;

    ULONG buf_len = 15000;
    IP_ADAPTER_ADDRESSES *buf = (IP_ADAPTER_ADDRESSES *)malloc(buf_len);
    if (!buf) return NT_ERR_NO_MEMORY;

    DWORD ret = GetAdaptersAddresses(AF_UNSPEC,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
        GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME,
        NULL, buf, &buf_len);

    if (ret == ERROR_BUFFER_OVERFLOW) {
        free(buf);
        buf = (IP_ADAPTER_ADDRESSES *)malloc(buf_len);
        if (!buf) return NT_ERR_NO_MEMORY;
        ret = GetAdaptersAddresses(AF_UNSPEC,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
            GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME,
            NULL, buf, &buf_len);
    }

    if (ret != NO_ERROR) {
        free(buf);
        return NT_ERR_NETWORK;
    }

    int count = 0;
    for (IP_ADAPTER_ADDRESSES *adapter = buf; adapter && count < max_count;
         adapter = adapter->Next) {

        /* Skip loopback and down interfaces */
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (adapter->OperStatus != IfOperStatusUp) continue;

        for (IP_ADAPTER_UNICAST_ADDRESS *ua = adapter->FirstUnicastAddress;
             ua && count < max_count; ua = ua->Next) {

            struct sockaddr *sa = ua->Address.lpSockaddr;
            pal_if_addr_t *out = &addrs[count];

            if (sa->sa_family == AF_INET6) {
                struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)sa;
                inet_ntop(AF_INET6, &sa6->sin6_addr, out->addr_str, sizeof(out->addr_str));
                out->family = PAL_AF_INET6;
                out->is_loopback = IN6_IS_ADDR_LOOPBACK(&sa6->sin6_addr);
                out->is_link_local = IN6_IS_ADDR_LINKLOCAL(&sa6->sin6_addr);
            } else if (sa->sa_family == AF_INET) {
                struct sockaddr_in *sa4 = (struct sockaddr_in *)sa;
                inet_ntop(AF_INET, &sa4->sin_addr, out->addr_str, sizeof(out->addr_str));
                out->family = PAL_AF_INET;
                out->is_loopback = (ntohl(sa4->sin_addr.s_addr) == 0x7F000001);
                out->is_link_local = ((ntohl(sa4->sin_addr.s_addr) & 0xFFFF0000) == 0xA9FE0000);
            } else {
                continue;
            }
            count++;
        }
    }

    free(buf);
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
    return (uint32_t)GetTickCount64();
}

void pal_sleep_ms(uint32_t ms) {
    Sleep(ms);
}

/* ── Threading primitives (Windows) ── */

int pal_mutex_init(pal_mutex_t *m) {
    if (!m) return NT_ERR_INVALID;
    InitializeCriticalSection(m);
    return NT_OK;
}

void pal_mutex_destroy(pal_mutex_t *m) {
    if (m) DeleteCriticalSection(m);
}

void pal_mutex_lock(pal_mutex_t *m) {
    if (m) EnterCriticalSection(m);
}

void pal_mutex_unlock(pal_mutex_t *m) {
    if (m) LeaveCriticalSection(m);
}

int pal_cond_init(pal_cond_t *c) {
    if (!c) return NT_ERR_INVALID;
    InitializeConditionVariable(c);
    return NT_OK;
}

void pal_cond_destroy(pal_cond_t *c) {
    /* Windows CONDITION_VARIABLE needs no destruction */
    (void)c;
}

void pal_cond_signal(pal_cond_t *c) {
    if (c) WakeConditionVariable(c);
}

void pal_cond_broadcast(pal_cond_t *c) {
    if (c) WakeAllConditionVariable(c);
}

int pal_cond_timedwait(pal_cond_t *c, pal_mutex_t *m, uint32_t timeout_ms) {
    if (!c || !m) return NT_ERR_INVALID;
    BOOL ok = SleepConditionVariableCS(c, m, timeout_ms);
    return ok ? NT_OK : NT_ERR_TIMEOUT;
}

int pal_thread_create(pal_thread_t *t, pal_thread_func func, void *arg) {
    if (!t) return NT_ERR_INVALID;
    /* T-09: *t must be "no thread" on **every** failure path, not just the
     * CreateThread one — callers declare `pal_thread_t t1, t2;` on the stack
     * and join them unconditionally (channel.c establish_audio_control_*).
     * CreateThread returning NULL covers the create-failure path; the argument
     * check below returns early and used to leave *t untouched, which is why
     * the two platforms disagreed on whether a failed create was joinable. */
    *t = NULL;
    if (!func) return NT_ERR_INVALID;
    *t = CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)func, arg, 0, NULL);
    return *t ? NT_OK : NT_ERR_NETWORK;
}

void pal_thread_join(pal_thread_t *t) {
    if (t && *t) {
        WaitForSingleObject(*t, INFINITE);
        CloseHandle(*t);
        *t = NULL;
    }
}

void pal_thread_detach(pal_thread_t *t) {
    if (t && *t) {
        /* Closing a handle to a *running* thread is legal: the thread object
         * stays alive until the thread itself terminates and every handle on
         * it is closed.  We are only dropping our reference. */
        CloseHandle(*t);
        *t = NULL;
    }
}

/* ── Hostname ── */

int pal_get_hostname(char *buf, size_t len) {
    if (!buf || len == 0) return -1;
    wchar_t wbuf[256];
    DWORD size = (DWORD)(sizeof(wbuf) / sizeof(wbuf[0]));
    if (!GetComputerNameW(wbuf, &size)) return -1;
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)size, buf, (int)(len - 1), NULL, NULL);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return 0;
}

/* ── Hardware fingerprint (delegates to machine_id.c for persistence) ── */

#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")

int pal_get_machine_fingerprint(char *buf, size_t len) {
    /* Collect hardware identifiers into a buffer */
    char hw[1024];
    size_t total = 0;
    hw[0] = '\0';

    /* 1. MachineGuid from registry */
    HKEY hKey;
    if (RegOpenKeyExA(HKEY_LOCAL_MACHINE,
            "SOFTWARE\\Microsoft\\Cryptography", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        char guid[256] = {0};
        DWORD guidSize = sizeof(guid) - 1;
        if (RegQueryValueExA(hKey, "MachineGuid", NULL, NULL, (LPBYTE)guid, &guidSize) == ERROR_SUCCESS) {
            size_t n = (size_t)guidSize;
            if (total + n + 1 < sizeof(hw)) {
                memcpy(hw + total, guid, n);
                total += n;
                hw[total++] = '|';
            }
        }
        RegCloseKey(hKey);
    }

    /* 2. First MAC address */
    ULONG adapterSize = 0;
    GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, NULL, &adapterSize);
    if (adapterSize > 0) {
        IP_ADAPTER_ADDRESSES *adapters = (IP_ADAPTER_ADDRESSES *)malloc(adapterSize);
        if (adapters) {
            if (GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, NULL, adapters, &adapterSize) == ERROR_SUCCESS) {
                for (IP_ADAPTER_ADDRESSES *a = adapters; a; a = a->Next) {
                    if (a->PhysicalAddressLength >= 6 && a->OperStatus == IfOperStatusUp) {
                        for (ULONG i = 0; i < a->PhysicalAddressLength; i++) {
                            int w = snprintf(hw + total, sizeof(hw) - total, "%02X", a->PhysicalAddress[i]);
                            if (w > 0) total += w;
                        }
                        break;
                    }
                }
            }
            free(adapters);
        }
    }
    hw[total] = '\0';

    if (total == 0) return -1;

    /* Simple FNV-1a 64-bit hash → 16 hex chars (no crypto dependency for fingerprint) */
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < total; i++) {
        hash ^= (uint8_t)hw[i];
        hash *= 0x100000001b3ULL;
    }
    /* Mix in more entropy: hash it twice */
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
