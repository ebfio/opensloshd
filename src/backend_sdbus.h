/*
 * opensloshd — backend_sdbus.h
 *
 * Target-only OpenBMC sd-bus backend. Built exclusively in the ARMv7
 * cross-build (OPENSLOSHD_WITH_SDBUS); host builds never compile this.
 */
#ifndef VSLOSH_BACKEND_SDBUS_H
#define VSLOSH_BACKEND_SDBUS_H

#include <stdbool.h>

#include "backend.h"
#include "config.h"
#include "policy.h"

vslosh_backend_t *vslosh_backend_sdbus_new(const vslosh_cfg_t *cfg);

/*
 * Claim the observability bus name. dry_run_suffix selects the suffixed
 * ".dryrun" name so a shadow run can never collide with the stock daemon.
 * The vtable is exported before the name is requested. Failure is logged
 * and non-fatal (observability degrades, enforcement continues).
 */
void vslosh_backend_sdbus_claim(vslosh_backend_t *b, bool dry_run_suffix);

/*
 * SIGHUP reconfiguration: repoint the backend at the live validated
 * configuration, rebuild the sensor paths, and clear the service caches
 * (they re-resolve lazily against the new paths).
 */
void vslosh_backend_sdbus_reconfig(vslosh_backend_t *b,
                                   const vslosh_cfg_t *cfg);

/* Callback invoked when a privileged D-Bus caller invokes ArmPassthrough or
 * DisarmPassthrough. Must return a VSLOSH_ARM_* code and must not perform
 * re-entrant backend I/O (sdbus_pump runs while waiting on async NSM writes). */
typedef int (*vslosh_arm_fn)(void *ctx, bool armed);

void vslosh_backend_sdbus_set_arm_handler(vslosh_backend_t *b,
                                          vslosh_arm_fn fn, void *ctx);

/* Refresh the read-only observability property values. dry_run is the
 * effective dry-run state (config OR CLI) supplied by the caller. */
void vslosh_backend_sdbus_update_observability(vslosh_backend_t *b,
                                               const vslosh_output_t *out,
                                               const char *mode_str,
                                               bool dry_run,
                                               bool passthrough_armed);

#endif /* VSLOSH_BACKEND_SDBUS_H */
