/*
 * opensloshd — executor.h
 *
 * The write-discipline engine: gathers backend inputs, runs the policy tick,
 * and applies the ordered write plan with dry-run, backoff, cut-before-raise
 * and one-line transition logging. main.c and the test harness both drive
 * the real executor, so the discipline is tested against production code.
 */
#ifndef VSLOSH_EXECUTOR_H
#define VSLOSH_EXECUTOR_H

#include <stdbool.h>

#include "backend.h"
#include "config.h"
#include "policy.h"

typedef void (*vslosh_log_fn)(void *ctx, const char *line);

typedef struct {
    vslosh_backend_t *backend;
    vslosh_state_t    state;
    vslosh_output_t   last_out;
    vslosh_cfg_t      cfg;
    bool              cli_dry_run;
    vslosh_log_fn     log_fn;
    void             *logctx;
    uint32_t          prev_readback_w[VSLOSH_DEV_COUNT];
    bool             prev_mismatch[VSLOSH_DEV_COUNT];
    uint32_t          prev_budget_w;
} vslosh_executor_t;

int  vslosh_executor_init(vslosh_executor_t *ex, vslosh_backend_t *b,
                          const vslosh_cfg_t *cfg, bool cli_dry_run,
                          vslosh_log_fn log_fn, void *logctx);

/* Swap in a newly validated configuration (SIGHUP path). Logs the diff. */
void vslosh_executor_reconfig(vslosh_executor_t *ex, const vslosh_cfg_t *cfg);

/*
 * The full SIGHUP decision, shared by main.c and the tests: load fresh,
 * reject-and-keep on validation failure, no-op when nothing changed,
 * reconfig otherwise. Returns 0 when the live configuration changed.
 */
int vslosh_executor_reload(vslosh_executor_t *ex, const char *conf_override);

/* One loop iteration. Never exits on backend errors. */
int  vslosh_executor_tick(vslosh_executor_t *ex);

const vslosh_output_t *vslosh_executor_output(const vslosh_executor_t *ex);

bool vslosh_executor_dry_run(const vslosh_executor_t *ex);

/* Arm or disarm passthrough mode in memory. Logs transitions/rejections and
 * returns a VSLOSH_ARM_* code. */
int vslosh_executor_set_passthrough_armed(vslosh_executor_t *ex, bool armed);

bool vslosh_executor_passthrough_armed(const vslosh_executor_t *ex);

#endif /* VSLOSH_EXECUTOR_H */
