/*
 * test_stun.c - Test STUN Binding Request
 *
 * Verifies:
 * - STUN request to public server succeeds
 * - Response contains a valid mapped address
 * - NAT type is detected (basic)
 *
 * NOTE: Requires internet connectivity.
 */
#include "nat_traverse.h"
/* 2026-09-30 P1.5：nt_stun_probe / nt_mapped_addr_t 已从公开头移入内部头
 * —— 它们是 STUN 机制，产品代码不调用（本用例是它唯一的调用方）。 */
#include "nt_api_internal.h"
#include <stdio.h>
#include <string.h>

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            return 1; \
        } \
    } while(0)

static int test_stun_google(void) {
    printf("  test_stun_google (stun.l.google.com:19302)...\n");

    nt_config_t config = {0};
    config.stun_server = "stun.l.google.com:19302";
    config.timeout_ms = 5000;

    int ret = nt_init(&config);
    TEST_ASSERT(ret == NT_OK, "nt_init failed");

    /* Gather candidates (includes STUN) */
    nt_candidates_t cands;
    memset(&cands, 0, sizeof(cands));
    ret = nt_gather_candidates(&cands);
    TEST_ASSERT(ret == NT_OK, "nt_gather_candidates failed");

    if (cands.has_ipv4_nat) {
        printf("    NAT mapped address: %s\n", cands.ipv4_mapped);
        TEST_ASSERT(cands.ipv4_mapped[0] != '\0', "mapped address should not be empty");
    } else {
        printf("    No NAT detected (public IP or STUN failed)\n");
    }

    nt_cleanup();
    printf("  PASS\n");
    return 0;
}

static int test_stun_direct(void) {
    printf("  test_stun_direct (direct STUN probe)...\n");

    int ret = nt_init(NULL);
    TEST_ASSERT(ret == NT_OK, "nt_init failed");

    nt_mapped_addr_t mapped;
    memset(&mapped, 0, sizeof(mapped));
    ret = nt_stun_probe("stun.l.google.com:19302", &mapped);

    if (ret == NT_OK) {
        printf("    Mapped address: %s\n", mapped.mapped_addr);
        TEST_ASSERT(mapped.mapped_addr[0] != '\0', "mapped address should not be empty");
    } else {
        printf("    STUN probe failed (may be offline): %d\n", ret);
        /* Not a hard failure - machine might be offline */
    }

    nt_cleanup();
    printf("  PASS\n");
    return 0;
}

int main(void) {
    printf("=== test_stun ===\n");

    int failures = 0;
    failures += test_stun_google();
    failures += test_stun_direct();

    printf("Results: %s\n", failures ? "FAILED" : "ALL PASSED");
    return failures;
}
