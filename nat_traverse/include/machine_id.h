/*
 * machine_id.h - Hardware fingerprint generation and persistence
 *
 * Generates a stable machine identifier from hardware attributes,
 * persists it to a config file, and returns it on subsequent calls.
 * Used by both Pitcher and Catcher for coordinator registration.
 */
#ifndef MACHINE_ID_H
#define MACHINE_ID_H

#include <stddef.h>

#include "nt_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Compute the machine fingerprint (recomputed on every call on Windows/Linux;
 * on macOS it is derived from IOKit IOPlatformUUID, with a persisted random
 * fallback when IOKit is unavailable).
 *
 * Windows mirrors the diskless platform agent's algorithm bit-for-bit:
 *   sha256("<system_uuid>|<board_serial>|<mac1>,<mac2>,...")[:32]
 * See machine_id.c for why the two sides must agree exactly.
 *
 * @param out      Output buffer for the fingerprint hex string (33 bytes:
 *                 32 hex chars + null terminator).
 * @param out_len  Size of output buffer (must be >= 33).
 * @return 0 on success, -1 if probing failed (Windows/Linux never fabricate
 *         a random value; macOS falls back to a persisted random id).
 */
NT_API int nt_machine_id_get_or_create(char *out, size_t out_len);

/**
 * Write the fingerprint preimage ("<uuid>|<serial>|<mac1>,<mac2>,...") into out.
 *
 * Exists so the cross-project parity test can diff the individual components
 * against the platform agent's, instead of only the final hash.
 *
 * @return nothing; out is left empty if hardware probing failed.
 */
NT_API void nt_machine_id_dump_blob(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif

#endif /* MACHINE_ID_H */
