/*
 * priority.c - ICE candidate priority calculation
 *
 * Implements priority assignment per RFC 8445 guidelines.
 * Higher priority = preferred path.
 */
#include "nat_traverse_internal.h"

/* ── Priority values (following RFC 8445 recommendations) ── */

#define PRIO_IPV6_DIRECT    1000  /* IPv6 global ↔ IPv6 global */
#define PRIO_IPV6_FW         900  /* IPv6 through firewall */
#define PRIO_IPV4_HOST       800  /* Same LAN */
#define PRIO_IPV4_SRFLX      600  /* NAT hole punching */
#define PRIO_IPV4_SRFLX_V6   500  /* Cross-protocol (one side no IPv6) */
#define PRIO_TURN            100  /* Relay fallback */

/* ── Public API ── */

int nt_candidate_priority(nt_conn_mode_t mode) {
    switch (mode) {
    case NT_MODE_IPV6_DIRECT:  return PRIO_IPV6_DIRECT;
    case NT_MODE_IPV4_DIRECT:  return PRIO_IPV4_HOST;
    case NT_MODE_IPV4_P2P:     return PRIO_IPV4_SRFLX;
    case NT_MODE_TURN:         return PRIO_TURN;
    default:                   return 0;
    }
}

int nt_should_try_turn(int attempt_count) {
    /* Try direct modes first, then fallback to TURN */
    return attempt_count >= 2;
}
