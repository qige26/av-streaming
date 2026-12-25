/*
 * pal_utils.h - Public PAL utility functions
 *
 * Lightweight header for consumers who only need hostname/fingerprint
 * without pulling in the full pal.h (which includes platform headers
 * like <windows.h> that can cause conflicts in certain build environments).
 */
#ifndef PAL_UTILS_H
#define PAL_UTILS_H

#include <stddef.h>

#include "nt_export.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Get the system hostname/device name (UTF-8). Returns 0 on success, -1 on error. */
NT_API int pal_get_hostname(char *buf, size_t len);

/** Get a stable hardware fingerprint (16 bytes → 32 hex chars). Returns 0 on success. */
NT_API int pal_get_machine_fingerprint(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* PAL_UTILS_H */
