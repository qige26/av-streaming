/*
 * test_candidate.c - Test ICE candidate gathering
 *
 * Verifies:
 * - Library init/cleanup
 * - Local IPv4 address detection
 * - IPv6 detection (if available)
 * - Candidate structure is properly filled
 */
#include "nat_traverse.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            return 1; \
        } \
    } while(0)

static int test_init_cleanup(void) {
    printf("  test_init_cleanup...\n");

    /* Init with default config */
    int ret = nt_init(NULL);
    TEST_ASSERT(ret == NT_OK, "nt_init should succeed");

    /* Double init should succeed (auto-cleanup + re-init) */
    ret = nt_init(NULL);
    TEST_ASSERT(ret == NT_OK, "double init should succeed (auto-cleanup)");

    /* Cleanup */
    nt_cleanup();

    /* Operations after cleanup should fail */
    nt_candidates_t cands;
    ret = nt_gather_candidates(&cands);
    TEST_ASSERT(ret == NT_ERR_NOT_INIT, "gather after cleanup should fail");

    printf("  PASS\n");
    return 0;
}

static int test_gather_candidates(void) {
    printf("  test_gather_candidates...\n");

    int ret = nt_init(NULL);
    TEST_ASSERT(ret == NT_OK, "nt_init failed");

    nt_candidates_t cands;
    memset(&cands, 0, sizeof(cands));

    ret = nt_gather_candidates(&cands);
    TEST_ASSERT(ret == NT_OK, "nt_gather_candidates failed");

    /* Must have at least one local address */
    TEST_ASSERT(cands.ipv4_local[0] != '\0' || cands.has_ipv6,
                "should have at least one local address");

    /* Print what we found */
    printf("    IPv6:   %s\n", cands.has_ipv6 ? cands.ipv6_global : "(none)");
    printf("    IPv4:   %s\n", cands.ipv4_local[0] ? cands.ipv4_local : "(none)");
    printf("    NAT:    %s\n", cands.has_ipv4_nat ? cands.ipv4_mapped : "(none)");
    printf("    NType:  %s\n",
           cands.nat_type == NT_NAT_NONE ? "NONE" :
           cands.nat_type == NT_NAT_CONE ? "CONE" :
           cands.nat_type == NT_NAT_SYMMETRIC ? "SYMMETRIC" :
           cands.nat_type == NT_NAT_UDP_BLOCKED ? "UDP_BLOCKED" : "UNKNOWN");
    printf("    Relay:  %s\n", cands.has_relay ? cands.relay_addr : "(none)");

    nt_cleanup();
    printf("  PASS\n");
    return 0;
}

int main(void) {
    printf("=== test_candidate ===\n");

    int failures = 0;
    failures += test_init_cleanup();
    failures += test_gather_candidates();

    printf("Results: %s\n", failures ? "FAILED" : "ALL PASSED");
    return failures;
}
