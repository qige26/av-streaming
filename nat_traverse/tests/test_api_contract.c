/*
 * test_api_contract.c - contract tests for the P1 API freeze (2026-09-29).
 *
 * These cover the *promises* the public headers now make, not the transport.
 * Each one is written so that it fails loudly if the promise is broken again:
 *
 *   1. nt_strerror() covers every NT_ERR_*, and no two codes share a string.
 *   2. nt_strerror() answers for codes it does not know, with one stable string.
 *   3. NT_VERSION / nt_version_num() / nt_version_string() all agree.
 *   4. nt_channel_info_t.size is enforced: too small is rejected and writes
 *      NOTHING, exact is accepted, and the caller's own size is handed back.
 *
 * No network is touched: the channel is created but never connected.
 *
 * Run: ctest --test-dir <build dir> -R api_contract   (or the exe directly)
 */
#include "nat_traverse.h"
#include "channel.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, ...)                                        \
    do {                                                        \
        if (!(cond)) {                                          \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);         \
            printf(__VA_ARGS__);                                \
            printf("\n");                                       \
            g_failures++;                                       \
        }                                                       \
    } while (0)

/* ── 1 & 2: nt_strerror ── */

/* Every NT_ERR_* defined in nat_traverse.h. If one is added there without a
 * matching case in nat_core.c's switch, test_strerror_covers_every_code()
 * catches it below ("unknown error" for a known code). */
static const int kKnownCodes[] = {
    NT_OK,
    NT_ERR_INVALID,
    NT_ERR_NETWORK,
    NT_ERR_TIMEOUT,
    NT_ERR_NO_MEMORY,
    NT_ERR_NOT_INIT,
    NT_ERR_STUN,
    NT_ERR_ICE,
    NT_ERR_ALREADY,
    NT_ERR_CLOSED,
    NT_ERR_PEER_DISCONNECTED,
    NT_ERR_ABORTED,
    NT_ERR_SDP_TIMEOUT,
    NT_ERR_BUSY,
};

static void test_strerror_covers_every_code(void) {
    const size_t n = sizeof(kKnownCodes) / sizeof(kKnownCodes[0]);
    size_t i, j;

    for (i = 0; i < n; i++) {
        const char *s = nt_strerror(kKnownCodes[i]);

        CHECK(s != NULL, "nt_strerror(%d) returned NULL", kKnownCodes[i]);
        if (!s) continue;

        CHECK(s[0] != '\0', "nt_strerror(%d) returned an empty string", kKnownCodes[i]);

        /* The whole point of the table: a known code must never fall through to
         * the default arm. This is what catches "added a code, forgot the case". */
        CHECK(strcmp(s, "unknown error") != 0,
              "nt_strerror(%d) fell through to the unknown-code string -- "
              "is it missing from the switch in nat_core.c?", kKnownCodes[i]);

        /* Distinctness: two codes sharing a string means one of them lies. */
        for (j = 0; j < i; j++) {
            CHECK(strcmp(s, nt_strerror(kKnownCodes[j])) != 0,
                  "codes %d and %d both say '%s'", kKnownCodes[i], kKnownCodes[j], s);
        }
    }
}

static void test_strerror_unknown_codes(void) {
    const char *a = nt_strerror(-9999);
    const char *b = nt_strerror(12345);

    CHECK(a != NULL, "nt_strerror(-9999) returned NULL");
    CHECK(b != NULL, "nt_strerror(12345) returned NULL");
    if (!a || !b) return;

    /* One stable answer, whatever the input -- callers must never have to guard
     * against NULL just because they passed a code this version doesn't know. */
    CHECK(strcmp(a, b) == 0,
          "two unknown codes gave different strings ('%s' vs '%s')", a, b);

    /* ...and that answer must not masquerade as a real code's text. */
    {
        const size_t n = sizeof(kKnownCodes) / sizeof(kKnownCodes[0]);
        size_t i;
        for (i = 0; i < n; i++) {
            CHECK(strcmp(a, nt_strerror(kKnownCodes[i])) != 0,
                  "the unknown-code string collides with NT code %d", kKnownCodes[i]);
        }
    }
}

/* ── 3: version ── */

static void test_version_agrees(void) {
    char expect[64];

    CHECK(NT_VERSION == ((NT_VERSION_MAJOR << 16) | (NT_VERSION_MINOR << 8) | NT_VERSION_PATCH),
          "NT_VERSION does not equal its three components packed together");

    /* Header vs binary. A stale .lib/.dll against new headers is otherwise
     * invisible until some call starts misbehaving. */
    CHECK(nt_version_num() == NT_VERSION,
          "binary reports version %d, headers say %d (stale library?)",
          nt_version_num(), NT_VERSION);

    snprintf(expect, sizeof(expect), "%d.%d.%d",
             NT_VERSION_MAJOR, NT_VERSION_MINOR, NT_VERSION_PATCH);
    CHECK(strcmp(nt_version_string(), expect) == 0,
          "NT_VERSION_STRING is '%s' but the macros say '%s' -- bump both together",
          nt_version_string(), expect);
}

/* ── 4: nt_channel_info_t.size ── */

#define CANARY 0xA5

static void test_channel_info_size_contract(void) {
    nt_channel_config_t cfg;
    nt_channel_t *ch;
    nt_channel_info_t info;
    int ret;

    /* This URL is never dialed: nt_channel_create() only records it, and we
     * never call nt_channel_connect(). */
    memset(&cfg, 0, sizeof(cfg));
    cfg.role = NT_ROLE_SERVER;
    cfg.coordinator_url = "ws://127.0.0.1:1";

    ch = nt_channel_create(&cfg);
    CHECK(ch != NULL, "nt_channel_create failed -- cannot test the size contract");
    if (!ch) return;

    /* (a) size = 0: the "forgot to set it" case. Must be refused, and must not
     * touch the caller's struct -- a half-filled struct is the failure mode the
     * size field exists to prevent. */
    memset(&info, CANARY, sizeof(info));
    info.size = 0;
    ret = nt_channel_get_info(ch, &info);
    CHECK(ret == NT_ERR_INVALID, "size=0: expected NT_ERR_INVALID, got %d", ret);
    CHECK((unsigned char)info.session_id[0] == CANARY,
          "size=0: the rejected call wrote into the caller's struct (session_id[0]=0x%02X)",
          (unsigned char)info.session_id[0]);

    /* (b) one byte short of the current struct: also refused. */
    memset(&info, CANARY, sizeof(info));
    info.size = (uint32_t)(sizeof(nt_channel_info_t) - 1);
    ret = nt_channel_get_info(ch, &info);
    CHECK(ret == NT_ERR_INVALID, "size=sizeof-1: expected NT_ERR_INVALID, got %d", ret);

    /* (c) exact size: accepted, and the caller's size comes back unchanged. */
    memset(&info, 0, sizeof(info));
    info.size = (uint32_t)sizeof(nt_channel_info_t);
    ret = nt_channel_get_info(ch, &info);
    CHECK(ret == NT_OK, "size=sizeof: expected NT_OK, got %d", ret);
    CHECK(info.size == sizeof(nt_channel_info_t),
          "the caller's size was overwritten (got %u, expected %u)",
          (unsigned)info.size, (unsigned)sizeof(nt_channel_info_t));

    /* A freshly created, never-connected channel carries no session. */
    CHECK(info.session_id[0] == '\0', "a fresh channel reported session_id '%s'", info.session_id);
    CHECK(info.conv_id == 0, "a fresh channel reported conv_id 0x%08X", info.conv_id);

    /* (d) a larger size (a future caller's struct) is fine -- the library writes
     * only the prefix it knows and leaves the caller's size alone. */
    memset(&info, 0, sizeof(info));
    info.size = (uint32_t)(sizeof(nt_channel_info_t) + 64);
    ret = nt_channel_get_info(ch, &info);
    CHECK(ret == NT_OK, "size=sizeof+64: expected NT_OK, got %d", ret);
    CHECK(info.size == sizeof(nt_channel_info_t) + 64,
          "the caller's larger size was overwritten (got %u)", (unsigned)info.size);

    nt_channel_destroy(ch);
}

int main(void) {
    printf("nat_traverse API contract tests (header NT_VERSION %s)\n", NT_VERSION_STRING);

    /* nt_channel_create() does not need nt_init(), but nt_channel_destroy()
     * runs the same teardown path a connected channel would, so initialise
     * properly rather than relying on that. */
    if (nt_init(NULL) != NT_OK) {
        printf("FAIL: nt_init(NULL) failed -- cannot run the channel tests\n");
        return 1;
    }

    test_strerror_covers_every_code();
    test_strerror_unknown_codes();
    test_version_agrees();
    test_channel_info_size_contract();

    nt_cleanup();

    if (g_failures) {
        printf("\n%d check(s) FAILED\n", g_failures);
        return 1;
    }
    printf("all checks passed\n");
    return 0;
}
