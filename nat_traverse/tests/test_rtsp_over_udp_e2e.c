/*
 * test_rtsp_over_udp_e2e.c - End-to-end test for RTSP over UDP
 *
 * Usage:
 *   test_rtsp_over_udp_e2e.exe                     # Loopback test (both server + client on same machine)
 *   test_rtsp_over_udp_e2e.exe server              # Server mode (waits for remote client)
 *   test_rtsp_over_udp_e2e.exe client <server_ip>  # Client mode (connects to remote server)
 *
 * Tests:
 * 1. Full RTSP handshake sequence (OPTIONS→DESCRIBE→SETUP→ANNOUNCE→PLAY)
 * 2. Large message fragmentation (~6KB ANNOUNCE SDP, KCP auto-splits into ~5 segments)
 * 3. Timeout handling
 */
#include "rtsp_over_udp.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef HANDLE thread_handle_t;
#define THREAD_FUNC_RET DWORD WINAPI
typedef SOCKET socket_t;
#define INVALID_SOCK INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <pthread.h>
typedef pthread_t thread_handle_t;
#define THREAD_FUNC_RET void*
typedef int socket_t;
#define INVALID_SOCK (-1)
#endif

/* ── Test configuration ── */
#define SERVER_PORT     12345
#define CLIENT_PORT     12346
#define CONV_ID         0x47413031  /* "GA01" - must not start with 0x80 */
#define TEST_TIMEOUT_MS     10000   /* 10 seconds total test timeout (loopback) */
#define SERVER_STEP_TIMEOUT 60000   /* 60 seconds per-step timeout (server mode, waiting for remote client) */

/* ── Test mode ── */
typedef enum {
    MODE_LOOPBACK,      /* Both server + client on same machine */
    MODE_SERVER,        /* Server only (waits for remote client) */
    MODE_CLIENT,        /* Client only (connects to remote server) */
} test_mode_t;

/* ── Shared state ── */
typedef struct {
    socket_t server_sock;
    socket_t client_sock;
    struct sockaddr_in server_addr;
    struct sockaddr_in client_addr;
    int server_done;
    int client_done;
    int server_result;
    int client_result;
    char last_error[256];
} test_state_t;

static test_state_t g_state = {0};
static int g_step_timeout_ms = 5000;  /* per-step timeout, adjusted by mode */

/* ── RTSP test messages ── */

static const char *RTSP_OPTIONS_REQ =
    "OPTIONS rtsp://192.168.1.100:47998 RTSP/1.0\r\n"
    "CSeq: 1\r\n"
    "\r\n";

static const char *RTSP_OPTIONS_RESP =
    "RTSP/1.0 200 OK\r\n"
    "CSeq: 1\r\n"
    "Public: DESCRIBE, SETUP, PLAY, ANNOUNCE\r\n"
    "\r\n";

static const char *RTSP_DESCRIBE_REQ =
    "DESCRIBE rtsp://192.168.1.100:47998 RTSP/1.0\r\n"
    "CSeq: 2\r\n"
    "Accept: application/sdp\r\n"
    "\r\n";

static const char *RTSP_DESCRIBE_RESP =
    "RTSP/1.0 200 OK\r\n"
    "CSeq: 2\r\n"
    "Content-Type: application/sdp\r\n"
    "Content-Length: 178\r\n"
    "\r\n"
    "v=0\r\n"
    "o=- 0 0 IN IP4 192.168.1.100\r\n"
    "s=Sunshine\r\n"
    "c=IN IP4 0.0.0.0\r\n"
    "t=0 0\r\n"
    "a=tool:Sunshine\r\n"
    "m=video 0 RTP/AVP 96\r\n"
    "a=rtpmap:96 H265/90000\r\n";

static const char *RTSP_SETUP_AUDIO_REQ =
    "SETUP rtsp://192.168.1.100:47998/audio RTSP/1.0\r\n"
    "CSeq: 3\r\n"
    "Transport: RTP/AVP;unicast;client_port=48010-48011\r\n"
    "\r\n";

static const char *RTSP_SETUP_AUDIO_RESP =
    "RTSP/1.0 200 OK\r\n"
    "CSeq: 3\r\n"
    "Transport: RTP/AVP;unicast;client_port=48010-48011;server_port=48010-48011\r\n"
    "Session: 12345678\r\n"
    "\r\n";

static const char *RTSP_SETUP_VIDEO_REQ =
    "SETUP rtsp://192.168.1.100:47998/video RTSP/1.0\r\n"
    "CSeq: 4\r\n"
    "Transport: RTP/AVP;unicast;client_port=47998-47999\r\n"
    "Session: 12345678\r\n"
    "\r\n";

static const char *RTSP_SETUP_VIDEO_RESP =
    "RTSP/1.0 200 OK\r\n"
    "CSeq: 4\r\n"
    "Transport: RTP/AVP;unicast;client_port=47998-47999;server_port=47998-47999\r\n"
    "Session: 12345678\r\n"
    "\r\n";

static const char *RTSP_SETUP_CONTROL_REQ =
    "SETUP rtsp://192.168.1.100:47998/control RTSP/1.0\r\n"
    "CSeq: 5\r\n"
    "Transport: RTP/AVP;unicast;client_port=48000-48001\r\n"
    "Session: 12345678\r\n"
    "\r\n";

static const char *RTSP_SETUP_CONTROL_RESP =
    "RTSP/1.0 200 OK\r\n"
    "CSeq: 5\r\n"
    "Transport: RTP/AVP;unicast;client_port=48000-48001;server_port=48000-48001\r\n"
    "Session: 12345678\r\n"
    "\r\n";

/* Generate a large ANNOUNCE SDP (~6KB) to test fragmentation */
static char RTSP_ANNOUNCE_REQ[8192];
static char RTSP_ANNOUNCE_RESP[512];

static void generate_large_announce(void) {
    int pos = 0;

    /* RTSP header */
    pos += sprintf(RTSP_ANNOUNCE_REQ + pos,
        "ANNOUNCE rtsp://192.168.1.100:47998 RTSP/1.0\r\n"
        "CSeq: 6\r\n"
        "Content-Type: application/sdp\r\n"
        "Content-Length: 1850\r\n"
        "\r\n");

    /* SDP body (~1850 bytes) */
    pos += sprintf(RTSP_ANNOUNCE_REQ + pos,
        "v=0\r\n"
        "o=- 0 0 IN IP4 192.168.1.100\r\n"
        "s=Sunshine Game Stream\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "t=0 0\r\n"
        "a=tool:Sunshine v0.21.0\r\n"
        "a=recvonly\r\n"
        "a=type:broadcast\r\n"
        "a=charset:UTF-8\r\n");

    /* Add many attributes to reach ~6KB */
    for (int i = 0; i < 40; i++) {
        pos += sprintf(RTSP_ANNOUNCE_REQ + pos,
            "a=x-custom-attribute-%02d:This is a test value for attribute number %02d used to increase SDP size for fragmentation testing purposes\r\n",
            i, i);
    }

    /* Media descriptions */
    pos += sprintf(RTSP_ANNOUNCE_REQ + pos,
        "m=video 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 H265/90000\r\n"
        "a=fmtp:96 profile-id=1;level-id=120\r\n"
        "a=framesize:96 1920-1080\r\n"
        "a=framerate:60.0\r\n"
        "a=x-nv-video[0].clientViewportW:1920\r\n"
        "a=x-nv-video[0].clientViewportH:1080\r\n"
        "a=x-nv-video[0].maxFrameSize:3000000\r\n"
        "a=x-nv-video[0].maxFPS:120\r\n"
        "a=x-nv-video[0].maxBitrate:50000\r\n"
        "a=x-nv-video[0].slicesPerFrame:1\r\n"
        "a=x-nv-video[0].encodeCodec:0\r\n"
        "a=x-nv-video[0].10bit:0\r\n"
        "m=audio 0 RTP/AVP 97\r\n"
        "a=rtpmap:97 opus/48000/2\r\n"
        "a=fmtp:97 sprop-stereo=1\r\n"
        "a=x-nv-audio[0].clientPort:48010\r\n"
        "a=x-nv-audio[0].surround:0\r\n"
        "m=application 0 RTP/AVP 98\r\n"
        "a=rtpmap:98 vnd.nvidia.rtsp/1\r\n"
        "a=x-nv-control[0].clientPort:48000\r\n");

    /* Ensure null termination */
    RTSP_ANNOUNCE_REQ[pos] = '\0';

    /* Generate response */
    sprintf(RTSP_ANNOUNCE_RESP,
        "RTSP/1.0 200 OK\r\n"
        "CSeq: 6\r\n"
        "Session: 12345678\r\n"
        "\r\n");

    printf("  Generated ANNOUNCE SDP: %d bytes\n", pos);
}

static const char *RTSP_PLAY_REQ =
    "PLAY rtsp://192.168.1.100:47998 RTSP/1.0\r\n"
    "CSeq: 7\r\n"
    "Session: 12345678\r\n"
    "\r\n";

static const char *RTSP_PLAY_RESP =
    "RTSP/1.0 200 OK\r\n"
    "CSeq: 7\r\n"
    "Session: 12345678\r\n"
    "\r\n";

/* ── Send/Receive callbacks using real sockets ── */

typedef struct {
    socket_t sock;
    struct sockaddr_in peer_addr;
} socket_user_data_t;

static int real_send(const uint8_t *data, size_t len, void *user_data) {
    socket_user_data_t *ud = (socket_user_data_t *)user_data;
    int sent = sendto(ud->sock, (const char *)data, (int)len, 0,
                      (struct sockaddr *)&ud->peer_addr, sizeof(ud->peer_addr));
    return (sent == (int)len) ? 0 : -1;
}

static int real_recv(uint8_t *data, size_t len, int timeout_ms, void *user_data) {
    socket_user_data_t *ud = (socket_user_data_t *)user_data;
    struct sockaddr_in src;
    socklen_t src_len = sizeof(src);
    int n;

#ifdef _WIN32
    /* Windows: SO_RCVTIMEO takes a DWORD in milliseconds */
    DWORD timeout_dw = (DWORD)timeout_ms;
    setsockopt(ud->sock, SOL_SOCKET, SO_RCVTIMEO,
               (const char *)&timeout_dw, sizeof(timeout_dw));

    n = recvfrom(ud->sock, (char *)data, (int)len, 0,
                 (struct sockaddr *)&src, &src_len);

    if (n > 0) {
        ud->peer_addr = src;
        return n;
    }
    if (n == SOCKET_ERROR) {
        int err = WSAGetLastError();
        if (err == WSAETIMEDOUT) {
            return 0;  /* Timeout, no data */
        }
        return -1;
    }
    return 0;
#else
    /* POSIX: SO_RCVTIMEO takes struct timeval */
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(ud->sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    n = recvfrom(ud->sock, (char *)data, (int)len, 0,
                 (struct sockaddr *)&src, &src_len);

    if (n > 0) {
        ud->peer_addr = src;
        return n;
    }
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
    return 0;
#endif
}

/* ── Server thread ── */

static THREAD_FUNC_RET server_thread_func(void *arg) {
    (void)arg;
    char request[8192];
    rtsp_udp_error_t err;
    int step = 0;
    const char *bind_ip = (const char *)arg;

    printf("[SERVER] Starting on %s:%d\n", bind_ip, SERVER_PORT);

    /* Create socket */
    g_state.server_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_state.server_sock == INVALID_SOCK) {
        snprintf(g_state.last_error, sizeof(g_state.last_error),
                 "[SERVER] Failed to create socket");
        g_state.server_result = -1;
        return 0;
    }

    /* Bind to address */
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(SERVER_PORT);
    inet_pton(AF_INET, bind_ip, &bind_addr.sin_addr);

    if (bind(g_state.server_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        snprintf(g_state.last_error, sizeof(g_state.last_error),
                 "[SERVER] Failed to bind to %s:%d", bind_ip, SERVER_PORT);
        g_state.server_result = -1;
        return 0;
    }

    /* Set up user data for callbacks */
    socket_user_data_t ud;
    memset(&ud, 0, sizeof(ud));
    ud.sock = g_state.server_sock;
    memset(&ud.peer_addr, 0, sizeof(ud.peer_addr));

    /* Create RTSP over UDP context */
    rtsp_udp_config_t config;
    memset(&config, 0, sizeof(config));
    config.conv_id = CONV_ID;
    config.total_timeout_ms = g_step_timeout_ms;
    config.recv_poll_ms = 10;

    rtsp_udp_context_t *ctx = rtsp_udp_create_with_config(
        real_send, real_recv, &ud, &config);
    if (!ctx) {
        snprintf(g_state.last_error, sizeof(g_state.last_error),
                 "[SERVER] Failed to create RTSP over UDP context");
        g_state.server_result = -1;
        return 0;
    }

    printf("[SERVER] Waiting for RTSP requests (timeout=%ds per step)...\n",
           g_step_timeout_ms / 1000);

    /* Process RTSP requests in sequence */
    const char *responses[] = {
        RTSP_OPTIONS_RESP,
        RTSP_DESCRIBE_RESP,
        RTSP_SETUP_AUDIO_RESP,
        RTSP_SETUP_VIDEO_RESP,
        RTSP_SETUP_CONTROL_RESP,
        RTSP_ANNOUNCE_RESP,
        RTSP_PLAY_RESP,
    };
    const char *step_names[] = {
        "OPTIONS",
        "DESCRIBE",
        "SETUP audio",
        "SETUP video",
        "SETUP control",
        "ANNOUNCE",
        "PLAY",
    };
    int num_steps = sizeof(responses) / sizeof(responses[0]);

    for (step = 0; step < num_steps; step++) {
        printf("[SERVER] Waiting for %s request...\n", step_names[step]);

        /* Wait for request */
        err = rtsp_udp_server_wait_request(ctx, request, sizeof(request), g_step_timeout_ms);
        if (err != RTSP_UDP_OK) {
            snprintf(g_state.last_error, sizeof(g_state.last_error),
                     "[SERVER] Timeout waiting for %s request (err=%d)",
                     step_names[step], err);
            g_state.server_result = -1;
            break;
        }

        printf("[SERVER] Received %s request (%zu bytes)\n",
               step_names[step], strlen(request));

        /* Send response */
        err = rtsp_udp_server_send_response(ctx, responses[step]);
        if (err != RTSP_UDP_OK) {
            snprintf(g_state.last_error, sizeof(g_state.last_error),
                     "[SERVER] Failed to send %s response (err=%d)",
                     step_names[step], err);
            g_state.server_result = -1;
            break;
        }

        printf("[SERVER] Sent %s response (%zu bytes)\n",
               step_names[step], strlen(responses[step]));
    }

    if (step == num_steps) {
        printf("\n[SERVER] All RTSP steps completed successfully!\n");
        g_state.server_result = 0;
    }

    rtsp_udp_destroy(ctx);
    g_state.server_done = 1;
    return 0;
}

/* ── Client thread ── */

static THREAD_FUNC_RET client_thread_func(void *arg) {
    (void)arg;
    char response[8192];
    rtsp_udp_error_t err;
    int step = 0;

    printf("[CLIENT] Starting on 0.0.0.0:%d\n", CLIENT_PORT);

    /* Small delay to let server start first */
#ifdef _WIN32
    Sleep(100);
#else
    usleep(100000);
#endif

    /* Create socket */
    g_state.client_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_state.client_sock == INVALID_SOCK) {
        snprintf(g_state.last_error, sizeof(g_state.last_error),
                 "[CLIENT] Failed to create socket");
        g_state.client_result = -1;
        return 0;
    }

    /* Bind to local address (0.0.0.0 for remote mode, loopback for local) */
    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(CLIENT_PORT);

    if (bind(g_state.client_sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        snprintf(g_state.last_error, sizeof(g_state.last_error),
                 "[CLIENT] Failed to bind to port %d", CLIENT_PORT);
        g_state.client_result = -1;
        return 0;
    }

    /* Set up user data for callbacks */
    socket_user_data_t ud;
    memset(&ud, 0, sizeof(ud));
    ud.sock = g_state.client_sock;
    ud.peer_addr = g_state.server_addr;

    /* Create RTSP over UDP context */
    rtsp_udp_config_t config;
    memset(&config, 0, sizeof(config));
    config.conv_id = CONV_ID;
    config.total_timeout_ms = TEST_TIMEOUT_MS;
    config.recv_poll_ms = 10;

    rtsp_udp_context_t *ctx = rtsp_udp_create_with_config(
        real_send, real_recv, &ud, &config);
    if (!ctx) {
        snprintf(g_state.last_error, sizeof(g_state.last_error),
                 "[CLIENT] Failed to create RTSP over UDP context");
        g_state.client_result = -1;
        return 0;
    }

    printf("[CLIENT] Starting RTSP handshake...\n");

    /* RTSP request/response pairs */
    const char *requests[] = {
        RTSP_OPTIONS_REQ,
        RTSP_DESCRIBE_REQ,
        RTSP_SETUP_AUDIO_REQ,
        RTSP_SETUP_VIDEO_REQ,
        RTSP_SETUP_CONTROL_REQ,
        RTSP_ANNOUNCE_REQ,
        RTSP_PLAY_REQ,
    };
    const char *step_names[] = {
        "OPTIONS",
        "DESCRIBE",
        "SETUP audio",
        "SETUP video",
        "SETUP control",
        "ANNOUNCE",
        "PLAY",
    };
    int num_steps = sizeof(requests) / sizeof(requests[0]);

    for (step = 0; step < num_steps; step++) {
        printf("[CLIENT] Sending %s request (%zu bytes)...\n",
               step_names[step], strlen(requests[step]));

        /* Send request and wait for response */
        err = rtsp_udp_client_request(ctx, requests[step],
                                       response, sizeof(response));
        if (err != RTSP_UDP_OK) {
            snprintf(g_state.last_error, sizeof(g_state.last_error),
                     "[CLIENT] Failed %s request (err=%d)",
                     step_names[step], err);
            g_state.client_result = -1;
            break;
        }

        printf("[CLIENT] Received %s response (%zu bytes)\n",
               step_names[step], strlen(response));
    }

    if (step == num_steps) {
        printf("\n[CLIENT] All RTSP steps completed successfully!\n");
        g_state.client_result = 0;
    }

    rtsp_udp_destroy(ctx);
    g_state.client_done = 1;
    return 0;
}

/* ── Helper: print usage ── */

static void print_usage(const char *prog) {
    printf("Usage:\n");
    printf("  %s                       Loopback test (server + client on same machine)\n", prog);
    printf("  %s server                Server mode (waits for remote client on 0.0.0.0:%d)\n", prog, SERVER_PORT);
    printf("  %s client <server_ip>    Client mode (connects to server_ip:%d)\n", prog, SERVER_PORT);
    printf("\n");
    printf("Examples:\n");
    printf("  Machine A (server):  %s server\n", prog);
    printf("  Machine B (client):  %s client 192.168.1.100\n", prog);
}

/* ── Run loopback test ── */

static int run_loopback_test(void) {
    thread_handle_t server_thread, client_thread;

    printf("\n=== RTSP over UDP Loopback Test ===\n");
    printf("Server: 127.0.0.1:%d\n", SERVER_PORT);
    printf("Client: 127.0.0.1:%d\n", CLIENT_PORT);
    printf("Conv ID: 0x%08X\n", CONV_ID);
    printf("ANNOUNCE SDP size: %zu bytes\n", strlen(RTSP_ANNOUNCE_REQ));
    printf("\n");

    /* Set up addresses */
    memset(&g_state.server_addr, 0, sizeof(g_state.server_addr));
    g_state.server_addr.sin_family = AF_INET;
    g_state.server_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_state.server_addr.sin_port = htons(SERVER_PORT);

    memset(&g_state.client_addr, 0, sizeof(g_state.client_addr));
    g_state.client_addr.sin_family = AF_INET;
    g_state.client_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_state.client_addr.sin_port = htons(CLIENT_PORT);

    /* Create threads */
#ifdef _WIN32
    const char *loopback_ip = "127.0.0.1";
    server_thread = CreateThread(NULL, 0, server_thread_func, (void *)loopback_ip, 0, NULL);
    client_thread = CreateThread(NULL, 0, client_thread_func, NULL, 0, NULL);
#else
    const char *loopback_ip = "127.0.0.1";
    pthread_create(&server_thread, NULL, server_thread_func, (void *)loopback_ip);
    pthread_create(&client_thread, NULL, client_thread_func, NULL);
#endif

    /* Wait for both threads to complete */
#ifdef _WIN32
    WaitForSingleObject(server_thread, TEST_TIMEOUT_MS + 5000);
    WaitForSingleObject(client_thread, TEST_TIMEOUT_MS + 5000);
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (TEST_TIMEOUT_MS + 5000) / 1000;
    pthread_timedjoin_np(server_thread, NULL, &ts);
    pthread_timedjoin_np(client_thread, NULL, &ts);
#endif

    /* Check results */
    int result = 0;

    if (!g_state.server_done) {
        printf("\nERROR: Server thread did not complete\n");
        result = -1;
    } else if (g_state.server_result != 0) {
        printf("\nERROR: Server failed: %s\n", g_state.last_error);
        result = -1;
    }

    if (!g_state.client_done) {
        printf("\nERROR: Client thread did not complete\n");
        result = -1;
    } else if (g_state.client_result != 0) {
        printf("\nERROR: Client failed: %s\n", g_state.last_error);
        result = -1;
    }

    if (result == 0) {
        printf("\n=== LOOPBACK TEST PASSED ===\n");
    } else {
        printf("\n=== LOOPBACK TEST FAILED ===\n");
    }

    return result;
}

/* ── Run server-only test ── */

static int run_server_only(const char *bind_ip) {
    thread_handle_t server_thread;

    /* Server mode: use longer per-step timeout for real-machine testing */
    g_step_timeout_ms = SERVER_STEP_TIMEOUT;

    printf("\n=== RTSP over UDP Server Mode ===\n");
    printf("Bind: %s:%d\n", bind_ip, SERVER_PORT);
    printf("Conv ID: 0x%08X\n", CONV_ID);
    printf("Step timeout: %d seconds\n", g_step_timeout_ms / 1000);
    printf("Waiting for client to connect...\n\n");

#ifdef _WIN32
    server_thread = CreateThread(NULL, 0, server_thread_func, (void *)bind_ip, 0, NULL);
    WaitForSingleObject(server_thread, SERVER_STEP_TIMEOUT * 8 + 5000);
#else
    pthread_create(&server_thread, NULL, server_thread_func, (void *)bind_ip);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (SERVER_STEP_TIMEOUT * 8 + 5000) / 1000;
    pthread_timedjoin_np(server_thread, NULL, &ts);
#endif

    int result = 0;
    if (!g_state.server_done) {
        printf("\nERROR: Server thread did not complete\n");
        result = -1;
    } else if (g_state.server_result != 0) {
        printf("\nERROR: Server failed: %s\n", g_state.last_error);
        result = -1;
    }

    if (result == 0) {
        printf("\n=== SERVER TEST PASSED ===\n");
    } else {
        printf("\n=== SERVER TEST FAILED ===\n");
    }

    return result;
}

/* ── Run client-only test ── */

static int run_client_only(const char *server_ip) {
    thread_handle_t client_thread;

    printf("\n=== RTSP over UDP Client Mode ===\n");
    printf("Server: %s:%d\n", server_ip, SERVER_PORT);
    printf("Conv ID: 0x%08X\n", CONV_ID);
    printf("ANNOUNCE SDP size: %zu bytes\n", strlen(RTSP_ANNOUNCE_REQ));
    printf("\n");

    /* Set up server address */
    memset(&g_state.server_addr, 0, sizeof(g_state.server_addr));
    g_state.server_addr.sin_family = AF_INET;
    g_state.server_addr.sin_port = htons(SERVER_PORT);
    if (inet_pton(AF_INET, server_ip, &g_state.server_addr.sin_addr) != 1) {
        printf("ERROR: Invalid server IP: %s\n", server_ip);
        return -1;
    }

#ifdef _WIN32
    client_thread = CreateThread(NULL, 0, client_thread_func, NULL, 0, NULL);
    WaitForSingleObject(client_thread, TEST_TIMEOUT_MS + 5000);
#else
    pthread_create(&client_thread, NULL, client_thread_func, NULL);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (TEST_TIMEOUT_MS + 5000) / 1000;
    pthread_timedjoin_np(client_thread, NULL, &ts);
#endif

    int result = 0;
    if (!g_state.client_done) {
        printf("\nERROR: Client thread did not complete\n");
        result = -1;
    } else if (g_state.client_result != 0) {
        printf("\nERROR: Client failed: %s\n", g_state.last_error);
        result = -1;
    }

    if (result == 0) {
        printf("\n=== CLIENT TEST PASSED ===\n");
    } else {
        printf("\n=== CLIENT TEST FAILED ===\n");
    }

    return result;
}

/* ── Cleanup sockets ── */

static void cleanup_sockets(void) {
    if (g_state.server_sock != INVALID_SOCK) {
#ifdef _WIN32
        closesocket(g_state.server_sock);
#else
        close(g_state.server_sock);
#endif
    }
    if (g_state.client_sock != INVALID_SOCK) {
#ifdef _WIN32
        closesocket(g_state.client_sock);
#else
        close(g_state.client_sock);
#endif
    }
}

/* ── Main ── */

int main(int argc, char *argv[]) {
    test_mode_t mode = MODE_LOOPBACK;
    const char *server_ip = NULL;

    printf("=== RTSP over UDP End-to-End Test ===\n\n");

    /* Parse arguments */
    if (argc >= 2) {
        if (strcmp(argv[1], "server") == 0) {
            mode = MODE_SERVER;
        } else if (strcmp(argv[1], "client") == 0) {
            mode = MODE_CLIENT;
            if (argc < 3) {
                printf("ERROR: client mode requires server IP\n\n");
                print_usage(argv[0]);
                return 1;
            }
            server_ip = argv[2];
        } else if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            printf("ERROR: Unknown argument: %s\n\n", argv[1]);
            print_usage(argv[0]);
            return 1;
        }
    }

#ifdef _WIN32
    /* Initialize Winsock */
    WSADATA wsaData;
    int wsa_err = WSAStartup(MAKEWORD(2, 2), &wsaData);
    if (wsa_err != 0) {
        printf("ERROR: Failed to initialize Winsock (error %d)\n", wsa_err);
        return 1;
    }
    printf("Winsock initialized successfully\n");
#endif

    /* Generate test data */
    generate_large_announce();

    /* Initialize state */
    memset(&g_state, 0, sizeof(g_state));
    g_state.server_sock = INVALID_SOCK;
    g_state.client_sock = INVALID_SOCK;

    /* Run test based on mode */
    int result = 0;
    switch (mode) {
        case MODE_LOOPBACK:
            result = run_loopback_test();
            break;
        case MODE_SERVER:
            result = run_server_only("0.0.0.0");
            break;
        case MODE_CLIENT:
            result = run_client_only(server_ip);
            break;
    }

    /* Cleanup */
    cleanup_sockets();

#ifdef _WIN32
    WSACleanup();
#endif

    return (result == 0) ? 0 : 1;
}
