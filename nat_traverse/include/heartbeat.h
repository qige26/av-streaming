/*
 * heartbeat.h - Independent heartbeat module (Phase B)
 *
 * Runs a dedicated thread that sends periodic heartbeat messages
 * to the coordinator via the signaling WebSocket connection.
 * Callbacks inject machine_id, display_name, status, and resources
 * from the upper layer. RTT is measured via heartbeat_ack interception.
 *
 * Used by both Pitcher and Catcher.
 */
#ifndef HEARTBEAT_H
#define HEARTBEAT_H

#include <stdint.h>

#include "nt_export.h"

/* Opaque types */
typedef struct nt_signaling nt_signaling_t;

#ifdef __cplusplus
extern "C" {
#endif

/* ── Callback types ── */

/** Return the display_name string. Return NULL to skip display_name. */
typedef const char *(*hb_display_name_cb)(void *user_data);

/** Return status string: "idle", "busy", "offline". Must be non-NULL. */
typedef const char *(*hb_status_cb)(void *user_data);

/** Fill resource usage values (0.0-100.0). Return 0 if populated, non-zero if no data. */
typedef int (*hb_resources_cb)(float *cpu, float *gpu, float *mem, void *user_data);

/* ── Configuration ── */

typedef struct {
    nt_signaling_t    *sig;               /* signaling handle (required) */
    const char        *machine_id;        /* machine identifier (required) */
    hb_display_name_cb get_display_name;  /* callback (optional, can be NULL) */
    hb_status_cb       get_status;        /* callback (required) */
    hb_resources_cb    get_resources;     /* callback (optional, can be NULL) */
    void              *user_data;         /* passed to all callbacks */
    uint32_t           interval_ms;       /* heartbeat interval, default 10000 */
} nt_heartbeat_config_t;

/* ── Lifecycle ── */

/**
 * Start the heartbeat thread.
 * The first heartbeat is sent after interval_ms.
 * Call after the signaling handle it is given is connected and registered
 * (i.e. after nt_signaling_open() / nt_channel_connect() succeeded).
 * Returns 0 on success, -1 if already started or config invalid.
 */
NT_API int nt_heartbeat_start(const nt_heartbeat_config_t *config);

/**
 * Stop the heartbeat thread and wait for it to exit.
 * Safe to call even if heartbeat was never started.
 */
NT_API void nt_heartbeat_stop(void);

/**
 * Check if the heartbeat thread is currently running.
 * Returns 1 if running, 0 otherwise.
 */
NT_API int nt_heartbeat_is_running(void);

#ifdef __cplusplus
}
#endif

#endif /* HEARTBEAT_H */
