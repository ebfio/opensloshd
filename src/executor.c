/*
 * opensloshd — executor.c
 *
 * Write discipline per the specification: cut-before-raise ordering (abort
 * the remaining plan on any write failure), zero writes in dry-run (each
 * transition logs exactly once, then quiet), bounded backoff on
 * WriteFailure, and one-line structured logs on every state, budget or cap
 * transition. Unchanged ticks are silent.
 *
 * Clean-room: derived solely from the functional specification. MIT license.
 */
#include "executor.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char *DEV_NAME[VSLOSH_DEV_COUNT] = {
    "GB110_TMP", "RTX_0",
};

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void ex_log(const vslosh_executor_t *ex, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    int n;

    if (ex->log_fn == NULL) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    ex->log_fn(ex->logctx, line);
}

static bool effective_dry_run(const vslosh_executor_t *ex)
{
    return ex->cfg.pol.dry_run || ex->cli_dry_run;
}

static void policy_view(const vslosh_executor_t *ex, vslosh_config_t *pol)
{
    *pol = ex->cfg.pol;
    pol->dry_run = effective_dry_run(ex);
}

int vslosh_executor_init(vslosh_executor_t *ex, vslosh_backend_t *b,
                         const vslosh_cfg_t *cfg, bool cli_dry_run,
                         vslosh_log_fn log_fn, void *logctx)
{
    vslosh_config_t pol;

    memset(ex, 0, sizeof(*ex));
    ex->backend = b;
    ex->cfg = *cfg;
    ex->cli_dry_run = cli_dry_run;
    ex->log_fn = log_fn;
    ex->logctx = logctx;

    policy_view(ex, &pol);
    vslosh_policy_init(&ex->state, &pol);

    ex_log(ex,
           "START backend=%s mode=%s budget=%uW headroom=%uW poll=%ums "
           "dry-run=%s",
           b->name, vslosh_mode_str(pol.mode), pol.budget_w,
           pol.headroom_w, ex->cfg.poll_ms,
           pol.dry_run ? "1" : "0");
    if (pol.mode == VSLOSH_MODE_PASSTHROUGH && pol.allow_unbounded_psu &&
        pol.passthrough_require_arm) {
        ex_log(ex, "PASSTHROUGH disarmed on start (holding static safe cap "
                   "until ArmPassthrough is called)");
    }
    return 0;
}

void vslosh_executor_reconfig(vslosh_executor_t *ex, const vslosh_cfg_t *cfg)
{
    vslosh_config_t pol;
    char diff[512];
    bool was_armed = ex->state.passthrough_armed;

    vslosh_config_diff(&ex->cfg, cfg, diff, sizeof(diff));
    ex->cfg = *cfg;
    policy_view(ex, &pol);
    vslosh_policy_reconfig(&ex->state, &pol);
    ex_log(ex, "RECONFIG %s", diff);
    if (was_armed && !ex->state.passthrough_armed) {
        ex_log(ex, "PASSTHROUGH auto-disarmed by SIGHUP reconfig");
    }
}

int vslosh_executor_reload(vslosh_executor_t *ex, const char *conf_override)
{
    vslosh_cfg_t fresh;

    if (vslosh_config_load(&fresh, conf_override) != 0) {
        ex_log(ex, "SIGHUP reload REJECTED (key %s: %s), keeping last "
                  "good configuration",
               fresh.reject_key, fresh.reject_detail);
        return -1;
    }
    if (vslosh_config_equal(&ex->cfg, &fresh)) {
        ex_log(ex, "SIGHUP reload: no behavior change");
        return 0;
    }
    vslosh_executor_reconfig(ex, &fresh);
    return 1;
}

static void gather_input(vslosh_executor_t *ex, vslosh_input_t *in)
{
    vslosh_backend_t *b = ex->backend;
    bool present, valid;
    uint32_t mn, mx, enf, w;
    int rc;

    memset(in, 0, sizeof(*in));

    rc = b->get_caps(b->ctx, VSLOSH_DEV_GB, &present, &mn, &mx, &enf);
    if (rc != VSLOSH_BACKEND_OK) {
        present = false;
        mn = mx = enf = 0;
    }
    in->gb_present = present;
    in->gb_min_w = mn;
    in->gb_max_w = mx;
    in->gb_enforced_w = enf;

    rc = b->get_caps(b->ctx, VSLOSH_DEV_RTX, &present, &mn, &mx, &enf);
    if (rc != VSLOSH_BACKEND_OK) {
        present = false;
        mn = mx = enf = 0;
    }
    in->rtx_present = present;
    in->rtx_min_w = mn;
    in->rtx_max_w = mx;
    in->rtx_user_cap_w = enf;

    rc = b->get_draw(b->ctx, VSLOSH_DEV_GB, &valid, &w);
    if (rc != VSLOSH_BACKEND_OK) {
        valid = false;
        w = 0;
    }
    in->gb_draw_valid = valid;
    in->gb_draw_w = w;

    rc = b->get_draw(b->ctx, VSLOSH_DEV_RTX, &valid, &w);
    if (rc != VSLOSH_BACKEND_OK) {
        valid = false;
        w = 0;
    }
    in->rtx_draw_valid = valid;
    in->rtx_draw_w = w;

    rc = b->get_psu_budget(b->ctx, &valid, &w);
    if (rc != VSLOSH_BACKEND_OK) {
        valid = false;
        w = 0;
    }
    in->psu_budget_valid = valid;
    in->psu_budget_w = w;

    in->now_ms = b->now_ms(b->ctx);
}

int vslosh_executor_tick(vslosh_executor_t *ex)
{
    vslosh_input_t in;
    bool dry;
    uint32_t readback[VSLOSH_DEV_COUNT];

    gather_input(ex, &in);
    readback[VSLOSH_DEV_GB] = in.gb_enforced_w;
    readback[VSLOSH_DEV_RTX] = in.rtx_user_cap_w;
    dry = effective_dry_run(ex);

    vslosh_policy_tick(&ex->state, &in, &ex->last_out);

    if (ex->last_out.reason_changed) {
        ex_log(ex, "STATE %s -> %s budget=%uW failsafe=%d",
               vslosh_reason_str(ex->last_out.prev_reason),
               vslosh_reason_str(ex->last_out.reason),
               ex->last_out.effective_budget_w,
               ex->last_out.failsafe ? 1 : 0);
    }

    if (ex->last_out.effective_budget_w != ex->prev_budget_w) {
        ex_log(ex, "BUDGET %uW -> %uW", ex->prev_budget_w,
               ex->last_out.effective_budget_w);
        ex->prev_budget_w = ex->last_out.effective_budget_w;
    }

    /*
     * Dry-run drift surfacing: the readback never converges with our
     * would-be writes, so report each hardware-state change once. This is
     * the primary output of a shadow run: it shows exactly what deploy
     * would change on the live chassis.
     */
    for (size_t i = 0; i < ex->last_out.n_writes; i++) {
        int dev = ex->last_out.writes[i].dev;
        uint32_t watts = ex->last_out.writes[i].watts;
        uint32_t old = ex->state.applied_w[dev];

        if (dry) {
            ex_log(ex, "WOULD WRITE %s %uW -> %uW (%s)", DEV_NAME[dev], old,
                   watts, vslosh_reason_str(ex->last_out.reason));
            /* would-be history: each transition logs exactly once */
            ex->state.applied_w[dev] = watts;
            vslosh_policy_report_write(&ex->state, dev, true);
        } else {
            int rc = ex->backend->write_cap(ex->backend->ctx, dev, watts);
            if (rc == VSLOSH_BACKEND_OK) {
                ex->state.applied_w[dev] = watts;
                vslosh_policy_report_write(&ex->state, dev, true);
                ex_log(ex, "WROTE %s %uW -> %uW (%s)", DEV_NAME[dev], old,
                       watts, vslosh_reason_str(ex->last_out.reason));
            } else {
                vslosh_policy_report_write(&ex->state, dev, false);
                ex_log(ex,
                       "WRITE FAILED %s target=%uW rc=%d, backoff %u ticks",
                       DEV_NAME[dev], watts, rc,
                       ex->state.write_skip_ticks[dev]);
                /* cut-before-raise: never proceed past a failed write */
                break;
            }
        }
    }
    for (int dev = 0; dev < VSLOSH_DEV_COUNT; dev++) {
        /* applied_w == 0 means "no would-be plan for this device", not a
         * target of zero: nothing to compare against. Fire once per change
         * of the mismatch state or of the readback value while mismatched,
         * so a shadow run reports exactly the transitions a deploy would
         * change, without per-tick spam. */
        bool mismatch = readback[dev] > 0 &&
                        ex->state.applied_w[dev] > 0 &&
                        readback[dev] != ex->state.applied_w[dev];
        if (dry && mismatch &&
            (!ex->prev_mismatch[dev] ||
             readback[dev] != ex->prev_readback_w[dev])) {
            ex_log(ex,
                   "DRIFT %s hardware enforces %uW, daemon target %uW "
                   "(dry-run)",
                   DEV_NAME[dev], readback[dev],
                   ex->state.applied_w[dev]);
        }
        ex->prev_mismatch[dev] = mismatch;
        ex->prev_readback_w[dev] = readback[dev];
    }

    return 0;
}

const vslosh_output_t *vslosh_executor_output(const vslosh_executor_t *ex)
{
    return &ex->last_out;
}

bool vslosh_executor_dry_run(const vslosh_executor_t *ex)
{
    return effective_dry_run(ex);
}

int vslosh_executor_set_passthrough_armed(vslosh_executor_t *ex, bool armed)
{
    bool was = ex->state.passthrough_armed;
    int rc = vslosh_policy_set_passthrough_armed(&ex->state, armed);

    if (rc != VSLOSH_ARM_OK) {
        ex_log(ex, "PASSTHROUGH %s REJECTED (rc=%d)",
               armed ? "ARM" : "DISARM", rc);
        return rc;
    }
    if (armed && !was) {
        ex_log(ex, "PASSTHROUGH ARMED (external PSU confirmed, volatile "
                   "until stop/restart)");
    } else if (!armed && was) {
        ex_log(ex, "PASSTHROUGH DISARMED (returning to static safe cap)");
    }
    return VSLOSH_ARM_OK;
}

bool vslosh_executor_passthrough_armed(const vslosh_executor_t *ex)
{
    return ex->state.passthrough_armed;
}
