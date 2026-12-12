/*
 * opensloshd — backend.h
 *
 * Opaque system-interaction vtable. The policy module never sees a backend;
 * the executor gathers inputs through it and applies the policy's write plan
 * through it. Implementations: backend_mock.c (host tests), backend_sdbus.c
 * (real OpenBMC sd-bus, target build only).
 */
#ifndef VSLOSH_BACKEND_H
#define VSLOSH_BACKEND_H

#include <stdbool.h>
#include <stdint.h>

#include "policy.h"

enum {
    VSLOSH_BACKEND_OK = 0,
    VSLOSH_BACKEND_ENOENT = -1, /* object absent / query refused */
    VSLOSH_BACKEND_ERROR = -2,  /* transient transport error */
    VSLOSH_BACKEND_DENIED = -3,  /* permanent authorization failure */
};

struct vslosh_backend;
typedef struct vslosh_backend vslosh_backend_t;

struct vslosh_backend {
    const char *name;
    void *ctx;

    /*
     * Read one device's control object. Fills presence and the reported
     * [min, max] limits and the currently enforced cap. Zero limits or a
     * zero enforced value mean "present but unreadable". Returns
     * VSLOSH_BACKEND_OK when the query itself completed.
     */
    int (*get_caps)(void *ctx, int dev, bool *present, uint32_t *min_w,
                    uint32_t *max_w, uint32_t *enforced_w);

    /*
     * Read one device's live draw sensor. valid=false when no fresh sample
     * exists this tick. Returns VSLOSH_BACKEND_OK when the query completed.
     */
    int (*get_draw)(void *ctx, int dev, bool *valid, uint32_t *watts);

    /*
     * Read the PSU rating when a PSU hwmon path is configured.
     * valid=false otherwise. Never synthesizes a value.
     */
    int (*get_psu_budget)(void *ctx, bool *valid, uint32_t *watts);

    /*
     * Apply a hardware cap write. Returns OK on success, ERROR on a
     * transient WriteFailure (retryable), DENIED on a permanent refusal.
     */
    int (*write_cap)(void *ctx, int dev, uint32_t watts);

    /* Monotonic milliseconds for this backend's clock. */
    uint64_t (*now_ms)(void *ctx);

    /*
     * D-Bus event pump: process queued bus work for up to slice_ms so
     * registered interfaces answer. NULL when the backend needs no pump
     * (mock); the caller then sleeps the slice instead.
     */
    void (*pump)(void *ctx, uint32_t slice_ms);

    void (*destroy)(void *ctx);
};

#endif /* VSLOSH_BACKEND_H */
