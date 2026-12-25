/*
 * test_loopback.c - Local UDP loopback test
 *
 * Verifies:
 * - Socket creation and binding
 * - UDP send/recv on localhost
 * - Address parsing
 */
#include "nat_traverse.h"
#include "pal/pal.h"
#include <stdio.h>
#include <string.h>

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            return 1; \
        } \
    } while(0)

static int test_addr_parse(void) {
    printf("  test_addr_parse...\n");

    int ret = pal_init();
    TEST_ASSERT(ret == NT_OK, "pal_init failed");

    /* IPv4 */
    pal_addr_t addr;
    ret = pal_addr_parse(&addr, "127.0.0.1:12345");
    TEST_ASSERT(ret == NT_OK, "parse 127.0.0.1:12345");
    TEST_ASSERT(addr.family == PAL_AF_INET, "should be IPv4");
    TEST_ASSERT(addr.port == 12345, "port should be 12345");

    /* IPv6 */
    ret = pal_addr_parse(&addr, "[::1]:54321");
    TEST_ASSERT(ret == NT_OK, "parse [::1]:54321");
    TEST_ASSERT(addr.family == PAL_AF_INET6, "should be IPv6");
    TEST_ASSERT(addr.port == 54321, "port should be 54321");

    /* Invalid */
    ret = pal_addr_parse(&addr, "invalid");
    TEST_ASSERT(ret != NT_OK, "should fail on invalid");

    pal_cleanup();
    printf("  PASS\n");
    return 0;
}

static int test_udp_loopback(void) {
    printf("  test_udp_loopback...\n");

    int ret = pal_init();
    TEST_ASSERT(ret == NT_OK, "pal_init failed");

    /* Create sender socket */
    pal_socket_t *sender = pal_socket_create(PAL_AF_INET);
    TEST_ASSERT(sender != NULL, "create sender");

    /* Create receiver socket */
    pal_socket_t *receiver = pal_socket_create(PAL_AF_INET);
    TEST_ASSERT(receiver != NULL, "create receiver");

    /* Bind receiver to ephemeral port */
    ret = pal_socket_bind(receiver, PAL_AF_INET, 0);
    TEST_ASSERT(ret == NT_OK, "bind receiver");

    /* Get receiver's bound port (we need to query it) */
    /* For simplicity, use a known port */
    uint16_t test_port = 47998;
    pal_socket_close(receiver);

    receiver = pal_socket_create(PAL_AF_INET);
    ret = pal_socket_bind(receiver, PAL_AF_INET, test_port);
    if (ret != NT_OK) {
        printf("    Port %u busy, trying 47999\n", test_port);
        test_port = 47999;
        pal_socket_close(receiver);
        receiver = pal_socket_create(PAL_AF_INET);
        ret = pal_socket_bind(receiver, PAL_AF_INET, test_port);
    }
    TEST_ASSERT(ret == NT_OK, "bind receiver to test port");

    /* Send data to receiver */
    const char *test_msg = "hello nat_traverse";
    pal_addr_t dest;
    ret = pal_addr_parse(&dest, "127.0.0.1:47998");
    if (ret != NT_OK) {
        char addr_str[32];
        snprintf(addr_str, sizeof(addr_str), "127.0.0.1:%u", test_port);
        ret = pal_addr_parse(&dest, addr_str);
    }
    TEST_ASSERT(ret == NT_OK, "parse dest addr");

    int sent = pal_socket_sendto(sender, test_msg, strlen(test_msg), &dest);
    TEST_ASSERT(sent > 0, "send should succeed");

    /* Receive data */
    char recv_buf[256] = {0};
    pal_addr_t from;
    int received = pal_socket_recvfrom(receiver, recv_buf, sizeof(recv_buf), &from, 1000);
    TEST_ASSERT(received > 0, "recv should succeed");
    TEST_ASSERT(memcmp(recv_buf, test_msg, strlen(test_msg)) == 0, "data should match");

    printf("    Sent %d bytes, received %d bytes\n", sent, received);

    pal_socket_close(sender);
    pal_socket_close(receiver);
    pal_cleanup();
    printf("  PASS\n");
    return 0;
}

int main(void) {
    printf("=== test_loopback ===\n");

    int failures = 0;
    failures += test_addr_parse();
    failures += test_udp_loopback();

    printf("Results: %s\n", failures ? "FAILED" : "ALL PASSED");
    return failures;
}
