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

/* Refresh the read-only observability property values. dry_run is the
 * effective dry-run state (config OR CLI) supplied by the caller. */
void vslosh_backend_sdbus_update_observability(vslosh_backend_t *b,
                                              const vslosh_output_t *out,
                                              const char *mode_str,
                                              bool dry_run);

#endif /* VSLOSH_BACKEND_SDBUS_H */
