/*
 * opensloshd — policy.c
 *
 * Pure power-allocation state machine. See policy.h for the contract.
 * Every target is clamped to the device's reported [min, max]. The write
 * plan is ordered cuts-first so the enforced sum never rises past budget
 * during a transition. RTX cap writes are downward-only outside dynamic mode.
 *
 * Safety invariants (audited):
 *  - out-of-range RTX cap readbacks (e.g. UINT32_MAX when uncapped) are
 *    treated as the card maximum, never wrapped;
 *  - an operator cap below the enforced value is cut FIRST, before the
 *    module raise it pays for (cut-before-raise, sum stays at budget);
 *  - once a card has been seen, loss of its control path is fail-safe
 *    (never a silent return to the full no-card budget);
 *  - budget-compliance cuts are never deadbanded; recovery stays
 *    step-limited and deadbanded;
 *  - backoff is per-device and an active backoff suppresses all raises,
 *    so an RTX WriteFailure storm can neither stall safety-critical
 *    module cuts nor enable an unpaired raise.
 *
 * Clean-room: derived solely from the functional specification. MIT license.
 */
#include "policy.h"

#include <string.h>

/* ---- integer helpers (exposed for unit tests) */

uint32_t vslosh_sat_sub_u32(uint32_t a, uint32_t b)
{
    return a > b ? a - b : 0u;
}

uint32_t vslosh_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    if (lo > hi) {
        return lo; /* malformed range: be conservative */
    }
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

int64_t vslosh_ema_step(double prev, double sample, double attack_alpha,
                        double release_alpha)
{
    double a = sample > prev ? attack_alpha : release_alpha;
    double next = a * sample + (1.0 - a) * prev;
    if (next < 0.0) {
        next = 0.0;
    }
    return (int64_t)next; /* floor toward zero, deterministic in watts */
}

/* ---- strings */

static const char *MODE_STR[] = {
    "cap-honoring", "dynamic", "static", "passthrough",
};

static const char *REASON_STR[] = {
    "startup",              "no-rtx",      "cap-honoring",
    "dynamic-rebalance",    "static-safe", "failsafe-stale-telemetry",
    "passthrough",          "unready",     "passthrough-disarmed",
};

const char *vslosh_mode_str(vslosh_mode_t m)
{
    if ((unsigned)m > VSLOSH_MODE_PASSTHROUGH) {
        return "?";
    }
    return MODE_STR[m];
}

const char *vslosh_reason_str(vslosh_reason_t r)
{
    if ((unsigned)r >= sizeof(REASON_STR) / sizeof(REASON_STR[0])) {
        return "?";
    }
    return REASON_STR[r];
}

/* ---- init / reconfig */

void vslosh_policy_init(vslosh_state_t *st, const vslosh_config_t *cfg)
{
    memset(st, 0, sizeof(*st));
    st->cfg = *cfg;
    st->last_reason = VSLOSH_REASON_STARTUP;
    st->backoff_mult[VSLOSH_DEV_GB] = 1;
    st->backoff_mult[VSLOSH_DEV_RTX] = 1;
}

static bool passthrough_active(const vslosh_state_t *st)
{
    return st->cfg.mode == VSLOSH_MODE_PASSTHROUGH &&
           st->cfg.allow_unbounded_psu &&
           (!st->cfg.passthrough_require_arm || st->passthrough_armed);
}

void vslosh_policy_reconfig(vslosh_state_t *st, const vslosh_config_t *cfg)
{
    bool enabling_arm_gate =
        !st->cfg.passthrough_require_arm && cfg->passthrough_require_arm;

    st->cfg = *cfg;
    if (cfg->mode != VSLOSH_MODE_PASSTHROUGH ||
        !cfg->allow_unbounded_psu || enabling_arm_gate) {
        st->passthrough_armed = false;
    }
}

int vslosh_policy_set_passthrough_armed(vslosh_state_t *st, bool armed)
{
    if (armed) {
        if (st->cfg.mode != VSLOSH_MODE_PASSTHROUGH) {
            return VSLOSH_ARM_NOT_PASSTHROUGH;
        }
        if (!st->cfg.allow_unbounded_psu) {
            return VSLOSH_ARM_NO_UNBOUNDED_PSU;
        }
        st->passthrough_armed = true;
        return VSLOSH_ARM_OK;
    }

    st->passthrough_armed = false;
    if (st->cfg.mode == VSLOSH_MODE_PASSTHROUGH &&
        st->cfg.allow_unbounded_psu && !st->cfg.passthrough_require_arm) {
        return VSLOSH_ARM_NOT_REQUIRED;
    }
    return VSLOSH_ARM_OK;
}

/* ---- internal: per-device view */

struct dev_view {
    bool     ready;       /* limits readable this tick */
    uint32_t min_w, max_w;
    uint32_t enforced_w;  /* bounded effective cap (see header invariants) */
};

static void update_views(vslosh_state_t *st, const vslosh_input_t *in,
                         struct dev_view *gb, struct dev_view *rtx)
{
    memset(gb, 0, sizeof(*gb));
    memset(rtx, 0, sizeof(*rtx));

    if (in->gb_present && in->gb_min_w > 0 && in->gb_max_w >= in->gb_min_w) {
        st->gb_min_w = in->gb_min_w;
        st->gb_max_w = in->gb_max_w;
        gb->ready = true;
        gb->min_w = st->gb_min_w;
        gb->max_w = st->gb_max_w;
        /* readback adoption: real mode only. In dry-run applied_w tracks our
         * would-be history so each transition logs exactly once. */
        if (in->gb_enforced_w > 0 && !st->cfg.dry_run) {
            st->applied_w[VSLOSH_DEV_GB] = in->gb_enforced_w;
        }
    }

    if (in->rtx_present && in->rtx_min_w > 0 && in->rtx_max_w >= in->rtx_min_w) {
        st->rtx_ever_seen = true;
        st->rtx_min_w = in->rtx_min_w;
        st->rtx_max_w = in->rtx_max_w;
        if (in->rtx_max_w > st->last_known_rtx_max_w) {
            st->last_known_rtx_max_w = in->rtx_max_w;
        }
        rtx->ready = true;
        rtx->min_w = st->rtx_min_w;
        rtx->max_w = st->rtx_max_w;
        /*
         * Intent rule: a readback that is not an echo of our own last
         * confirmed write is card-side user intent and updates the sticky
         * value. Echoes (readback == applied) leave intent untouched.
         */
        if (in->rtx_user_cap_w > 0 &&
            in->rtx_user_cap_w != st->applied_w[VSLOSH_DEV_RTX]) {
            st->rtx_user_intent_w = in->rtx_user_cap_w;
        }
        if (!st->cfg.dry_run && in->rtx_user_cap_w > 0) {
            st->applied_w[VSLOSH_DEV_RTX] = in->rtx_user_cap_w;
        }
        /*
         * Bounded effective view: out-of-range intent (e.g. UINT32_MAX on
         * an uncapped card, or junk below min) is the card maximum,
         * conservatively. Never propagated unclamped.
         */
        if (st->rtx_user_intent_w > 0 &&
            (st->rtx_user_intent_w < rtx->min_w ||
             st->rtx_user_intent_w > rtx->max_w)) {
            rtx->enforced_w = rtx->max_w;
        } else {
            rtx->enforced_w = st->rtx_user_intent_w;
        }
    }
}

/* effective budget: PSU hwmon rating caps the configured budget from below;
 * an unreadable PSU path falls back to the configured budget (never above). */
static uint32_t effective_budget(const vslosh_state_t *st,
                                const vslosh_input_t *in)
{
    if (in->psu_budget_valid && in->psu_budget_w > 0 &&
        in->psu_budget_w < st->cfg.budget_w) {
        return in->psu_budget_w;
    }
    return st->cfg.budget_w;
}

/* ---- internal: one mode computation */

struct alloc {
    uint32_t        gb_w;
    uint32_t        rtx_w;      /* desired enforced cap, 0 = leave alone */
    bool            rtx_write;  /* rtx_w requires a hardware write */
    bool            rtx_is_cut; /* rtx_w cuts the effective cap: ordered in
                                * the cut phase even when the confirmed
                                * baseline is missing (applied_w == 0) */
    vslosh_reason_t reason;
};

static void alloc_no_rtx(vslosh_state_t *st, uint32_t budget,
                         struct alloc *a)
{
    a->gb_w = vslosh_clamp_u32(budget, st->gb_min_w, st->gb_max_w);
    a->rtx_w = 0;
    a->rtx_write = false;
    a->rtx_is_cut = false;
    a->reason = VSLOSH_REASON_NO_RTX;
}

static void alloc_cap_honoring(vslosh_state_t *st, uint32_t budget,
                              const struct dev_view *rtx, struct alloc *a)
{
    uint32_t avail = vslosh_sat_sub_u32(budget, st->cfg.headroom_w);
    uint32_t rtx_eff;
    uint32_t ceiling = rtx->max_w;
    uint32_t cur_rtx;
    uint32_t rtx_cut = 0;

    if (rtx->enforced_w > 0 && rtx->enforced_w < ceiling) {
        ceiling = rtx->enforced_w; /* never above the user's cap */
    }

    if (st->cfg.rtx_cap_w > 0) {
        rtx_eff = vslosh_clamp_u32(st->cfg.rtx_cap_w, rtx->min_w, ceiling);
    } else if (rtx->enforced_w > 0) {
        rtx_eff = rtx->enforced_w; /* auto: honor the user's cap */
    } else {
        rtx_eff = rtx->max_w; /* unknown intent: assume the worst */
    }

    a->gb_w = vslosh_clamp_u32(vslosh_sat_sub_u32(avail, rtx_eff),
                               st->gb_min_w, st->gb_max_w);
    a->rtx_w = 0;
    a->rtx_write = false;
    a->reason = VSLOSH_REASON_CAP_HONORING;

    /*
     * An explicit operator cap below the effective current cap is enforced
     * FIRST: the RTX cut enters the plan before the module raise it pays
     * for, so the post-transition sum equals the budget, never exceeds it.
     * A missing cap read counts as the card maximum (the uncapped state),
     * so an explicit cut is still ordered ahead of the raise. Auto mode
     * never orders a cut here.
     */
    cur_rtx = rtx->enforced_w > 0 ? rtx->enforced_w : rtx->max_w;
    if (st->cfg.rtx_cap_w > 0 && rtx_eff < cur_rtx) {
        rtx_cut = rtx_eff;
    }

    /* push back when the module floor still overflows the sum (uint64:
     * no uint32 wrap). Downward only. */
    if ((uint64_t)rtx_eff + (uint64_t)a->gb_w > (uint64_t)avail) {
        uint32_t t = vslosh_clamp_u32(
            vslosh_sat_sub_u32(avail, a->gb_w), rtx->min_w, ceiling);
        if (t < rtx_eff && (rtx_cut == 0 || t < rtx_cut)) {
            rtx_cut = t;
        }
    }
    if (rtx_cut > 0 && rtx_cut < cur_rtx) {
        a->rtx_w = rtx_cut;
        a->rtx_write = true;
        a->rtx_is_cut = true;
    }
}

static void alloc_dynamic(vslosh_state_t *st, uint32_t budget,
                         const struct dev_view *gb, const struct dev_view *rtx,
                         const vslosh_input_t *in, struct alloc *a)
{
    uint32_t avail = vslosh_sat_sub_u32(budget, st->cfg.headroom_w);
    uint32_t user_ceiling;
    uint32_t reserve, rtx_new, gb_new, rtx_base, gb_base;

    user_ceiling = rtx->max_w;
    if (rtx->enforced_w > 0 && rtx->enforced_w < user_ceiling) {
        user_ceiling = rtx->enforced_w;
    }

    /* seed the EMA from the first valid sample so the reserve is sane on
     * tick 1 instead of climbing from zero */
    if (!st->ema_initialized) {
        st->ema_rtx_w = (double)in->rtx_draw_w;
        st->ema_initialized = true;
    } else {
        st->ema_rtx_w = (double)vslosh_ema_step(
            st->ema_rtx_w, (double)in->rtx_draw_w,
            st->cfg.dyn_attack_alpha, st->cfg.dyn_release_alpha);
    }

    /*
     * Bases: last confirmed values, or clamped readbacks when unconfirmed
     * (dry-run never adopts readbacks into applied_w, and the walk must
     * still start from the real hardware state, not from zero).
     */
    gb_base = st->applied_w[VSLOSH_DEV_GB] != 0
                  ? st->applied_w[VSLOSH_DEV_GB]
                  : vslosh_clamp_u32(in->gb_enforced_w, gb->min_w,
                                     gb->max_w);
    rtx_base = st->applied_w[VSLOSH_DEV_RTX] != 0
                   ? st->applied_w[VSLOSH_DEV_RTX]
                   : vslosh_clamp_u32(rtx->enforced_w, rtx->min_w,
                                      user_ceiling);

    /* burst headroom under the user ceiling */
    reserve = vslosh_clamp_u32((uint32_t)st->ema_rtx_w +
                                   st->cfg.dyn_headroom_w,
                               rtx->min_w, user_ceiling);

    /* step-limit raises, symmetric deadband for small jitter, immediate
     * large cuts (spikes). */
    if (reserve > rtx_base) {
        uint32_t delta = reserve - rtx_base;
        rtx_new = delta > st->cfg.dyn_hysteresis_w
                      ? rtx_base + (delta < st->cfg.dyn_step_w
                                        ? delta : st->cfg.dyn_step_w)
                      : rtx_base;
    } else if (reserve < rtx_base) {
        uint32_t delta = rtx_base - reserve;
        rtx_new = delta > st->cfg.dyn_hysteresis_w ? reserve : rtx_base;
    } else {
        rtx_new = rtx_base;
    }
    rtx_new = vslosh_clamp_u32(rtx_new, rtx->min_w, user_ceiling);

    /* pair invariant: the plan always sums to avail while interior, so the
     * enforced sum can never exceed the budget during the transition. */
    gb_new = vslosh_clamp_u32(vslosh_sat_sub_u32(avail, rtx_new),
                              gb->min_w, gb->max_w);
    rtx_new = vslosh_clamp_u32(vslosh_sat_sub_u32(avail, gb_new),
                               rtx->min_w, user_ceiling);

    /* module side: recovery is step-limited and deadbanded; cuts are only
     * deadbanded when holding leaves the pair budget-compliant (it never
     * does: a cut here is always the shadow of a raise, and compliance
     * cuts are never suppressed). */
    if (gb_new != gb_base) {
        uint32_t delta = gb_new > gb_base ? gb_new - gb_base
                                         : gb_base - gb_new;
        if (gb_new > gb_base) {
            gb_new = delta > st->cfg.dyn_hysteresis_w
                         ? gb_base + (delta < st->cfg.dyn_step_w
                                          ? delta : st->cfg.dyn_step_w)
                         : gb_base;
        } else {
            if (delta <= st->cfg.dyn_hysteresis_w &&
                (uint64_t)gb_base + (uint64_t)rtx_new <=
                    (uint64_t)avail) {
                gb_new = gb_base; /* deadband: hold (compliant) */
            }
            /* otherwise: the cut stands */
        }
        rtx_new = vslosh_clamp_u32(vslosh_sat_sub_u32(avail, gb_new),
                                   rtx->min_w, user_ceiling);
    }

    /* final re-clamp of both sides */
    a->gb_w = vslosh_clamp_u32(gb_new, gb->min_w, gb->max_w);
    a->rtx_w = vslosh_clamp_u32(rtx_new, rtx->min_w, user_ceiling);
    a->rtx_write = true;
    a->reason = VSLOSH_REASON_DYNAMIC_REBALANCE;
}

static void alloc_static(vslosh_state_t *st, uint32_t budget,
                         const struct dev_view *rtx, struct alloc *a)
{
    uint32_t avail = vslosh_sat_sub_u32(budget, st->cfg.headroom_w);
    uint32_t assumed = st->last_known_rtx_max_w;

    if (assumed < 600u) {
        assumed = 600u;
    }
    if (rtx->ready && rtx->max_w > assumed) {
        assumed = rtx->max_w;
    }
    a->gb_w = vslosh_clamp_u32(vslosh_sat_sub_u32(avail, assumed),
                               st->gb_min_w, st->gb_max_w);
    a->rtx_w = 0;
    a->rtx_write = false;
    a->rtx_is_cut = false;
    a->reason = VSLOSH_REASON_STATIC_SAFE;
}

static void alloc_failsafe(vslosh_state_t *st, uint32_t budget,
                          struct alloc *a)
{
    uint32_t avail = vslosh_sat_sub_u32(budget, st->cfg.headroom_w);
    uint32_t assumed = st->last_known_rtx_max_w;

    if (assumed < 600u) {
        assumed = 600u;
    }
    a->gb_w = vslosh_clamp_u32(vslosh_sat_sub_u32(avail, assumed),
                               st->gb_min_w, st->gb_max_w);
    a->rtx_w = 0;
    a->rtx_write = false;
    a->rtx_is_cut = false;
    a->reason = VSLOSH_REASON_FAILSAFE_STALE;
}

/* ---- write-plan assembly (cuts first, then raises) */

static void plan_push(vslosh_output_t *out, int dev, uint32_t watts)
{
    if (out->n_writes >= sizeof(out->writes) / sizeof(out->writes[0])) {
        return;
    }
    out->writes[out->n_writes].dev = dev;
    out->writes[out->n_writes].watts = watts;
    out->n_writes++;
}

/* ---- main tick */

void vslosh_policy_tick(vslosh_state_t *st, const vslosh_input_t *in,
                        vslosh_output_t *out)
{
    struct dev_view gb, rtx;
    struct alloc a;
    uint32_t budget;
    uint64_t age_ms;
    bool ctrl_lost, draw_stale, stale;
    bool want_gb, want_rtx;
    bool skip_gb, skip_rtx;

    memset(out, 0, sizeof(*out));
    out->reason = VSLOSH_REASON_STARTUP;
    out->prev_reason = st->last_reason;
    st->now_ms = in->now_ms;

    update_views(st, in, &gb, &rtx);

    budget = effective_budget(st, in);
    out->effective_budget_w = budget;

    /* telemetry bookkeeping */
    if (in->rtx_draw_valid) {
        st->rtx_ever_fresh = true;
        st->rtx_fresh_ms = in->now_ms;
    }
    if (!st->rtx_ever_fresh) {
        age_ms = st->rtx_ever_seen ? UINT64_MAX : 0;
    } else if (in->now_ms >= st->rtx_fresh_ms) {
        age_ms = in->now_ms - st->rtx_fresh_ms;
    } else {
        age_ms = 0;
    }
    out->telemetry_age_ms = age_ms;

    /*
     * Fail-safe triggers:
     *  - control-path loss: the enforcement path for a detected card is
     *    gone (smbpbid crash/restart) — any mode;
     *  - draw-sensor staleness: strict, dynamic mode only (cap-honoring
     *    never consumes draw telemetry; its control path is gated above);
     *  - opted-in passthrough (unbounded external PSU) bypasses both: the
     *    card is externally powered and the module is unbounded by design.
     */
    ctrl_lost = st->rtx_ever_seen && !rtx.ready;
    draw_stale = false;
    if (st->cfg.mode == VSLOSH_MODE_DYNAMIC && st->rtx_ever_seen) {
        draw_stale = !in->rtx_draw_valid || !in->gb_draw_valid ||
                     age_ms > st->cfg.stale_ms;
    }
    stale = ctrl_lost || draw_stale;
    if (passthrough_active(st)) {
        stale = false;
    }

    if (stale) {
        st->failsafe_active = true;
    } else {
        st->failsafe_active = false;
    }
    out->failsafe = st->failsafe_active;

    /* zero-initialize the alloc: every field the plan assembly reads
     * (including the bool classification flags) must be a defined value;
     * each mode function then sets its own fields */
    memset(&a, 0, sizeof(a));

    /* mode dispatch */
    if (st->failsafe_active) {
        alloc_failsafe(st, budget, &a);
    } else {
        switch (st->cfg.mode) {
        case VSLOSH_MODE_CAP_HONORING:
            if (!rtx.ready) {
                if (st->rtx_ever_seen) {
                    /* detected card, control path gone: never fall back to
                     * the full no-card budget */
                    alloc_failsafe(st, budget, &a);
                } else {
                    alloc_no_rtx(st, budget, &a);
                }
            } else {
                alloc_cap_honoring(st, budget, &rtx, &a);
            }
            break;
        case VSLOSH_MODE_DYNAMIC:
            if (!rtx.ready || rtx.enforced_w == 0 || !in->rtx_draw_valid ||
                !in->gb_draw_valid) {
                /* dynamic without fully fresh inputs: conservative static
                 * safe cap, never fail open */
                alloc_static(st, budget, &rtx, &a);
                a.reason = VSLOSH_REASON_FAILSAFE_STALE;
            } else {
                alloc_dynamic(st, budget, &gb, &rtx, in, &a);
            }
            break;
        case VSLOSH_MODE_STATIC:
            if (!rtx.ready) {
                if (st->rtx_ever_seen) {
                    alloc_failsafe(st, budget, &a);
                } else {
                    alloc_no_rtx(st, budget, &a);
                }
            } else {
                alloc_static(st, budget, &rtx, &a);
            }
            break;
        case VSLOSH_MODE_PASSTHROUGH:
            if (!st->cfg.allow_unbounded_psu) {
                if (!rtx.ready && st->rtx_ever_seen) {
                    alloc_failsafe(st, budget, &a);
                } else {
                    alloc_static(st, budget, &rtx, &a);
                }
            } else if (!passthrough_active(st)) {
                if (!rtx.ready && st->rtx_ever_seen) {
                    alloc_failsafe(st, budget, &a);
                } else {
                    alloc_static(st, budget, &rtx, &a);
                    a.reason = VSLOSH_REASON_PASSTHROUGH_DISARMED;
                }
            } else {
                /* unbounded external PSU confirmed: the module gets its
                 * hardware maximum minus the PCIe x16 edge-connector draw,
                 * which stays on the internal PSU even with an externally
                 * powered card (default reserve 75W). */
                a.gb_w = vslosh_clamp_u32(
                    vslosh_sat_sub_u32(st->gb_max_w,
                                       st->cfg.ext_psu_slot_reserve_w),
                    st->gb_min_w, st->gb_max_w);
                a.rtx_w = 0;
                a.rtx_write = false;
                a.reason = VSLOSH_REASON_PASSTHROUGH;
            }
            break;
        default:
            alloc_static(st, budget, &rtx, &a);
            break;
        }
    }

    out->reason = a.reason;
    out->reason_changed = (a.reason != out->prev_reason);
    st->last_reason = a.reason;
    out->gb_target_w = a.gb_w;
    /* effective RTX cap view when the card path is live: the planned cap
     * when we write one, otherwise the enforced cap we honor. */
    if (rtx.ready) {
        out->rtx_target_w = (a.rtx_write && a.rtx_w > 0) ? a.rtx_w
                                                        : rtx.enforced_w;
    } else {
        out->rtx_target_w = 0;
    }

    /* write-plan assembly: never write for an unreadable device, never
     * write a no-op (target == last confirmed). Backoff is per-device;
     * while ANY device is in backoff, raises are suppressed entirely and
     * only cuts may proceed. */
    want_gb = gb.ready && a.gb_w > 0 &&
              a.gb_w != st->applied_w[VSLOSH_DEV_GB];
    want_rtx = rtx.ready && a.rtx_write && a.rtx_w > 0 &&
               a.rtx_w != st->applied_w[VSLOSH_DEV_RTX];

    skip_gb = st->write_skip_ticks[VSLOSH_DEV_GB] > 0;
    skip_rtx = st->write_skip_ticks[VSLOSH_DEV_RTX] > 0;
    if (skip_gb) {
        st->write_skip_ticks[VSLOSH_DEV_GB]--;
        want_gb = false;
    }
    if (skip_rtx) {
        st->write_skip_ticks[VSLOSH_DEV_RTX]--;
        want_rtx = false;
    }

    /* cuts first (per-device gating), then raises (gated on any backoff) */
    if (want_gb && a.gb_w < st->applied_w[VSLOSH_DEV_GB]) {
        plan_push(out, VSLOSH_DEV_GB, a.gb_w);
    }
    if (want_rtx &&
        (a.rtx_is_cut || a.rtx_w < st->applied_w[VSLOSH_DEV_RTX])) {
        plan_push(out, VSLOSH_DEV_RTX, a.rtx_w);
    }
    if (!(skip_gb || skip_rtx)) {
        if (want_gb && a.gb_w > st->applied_w[VSLOSH_DEV_GB]) {
            plan_push(out, VSLOSH_DEV_GB, a.gb_w);
        }
        if (want_rtx && !a.rtx_is_cut &&
            a.rtx_w > st->applied_w[VSLOSH_DEV_RTX]) {
            plan_push(out, VSLOSH_DEV_RTX, a.rtx_w);
        }
    }
}

void vslosh_policy_report_write(vslosh_state_t *st, int dev, bool ok)
{
    if (dev < 0 || dev >= VSLOSH_DEV_COUNT) {
        return;
    }
    if (ok) {
        st->backoff_mult[dev] = 1;
        st->write_skip_ticks[dev] = 0;
    } else {
        st->write_skip_ticks[dev] = st->backoff_mult[dev];
        if (st->backoff_mult[dev] < 16) {
            st->backoff_mult[dev] *= 2;
        }
    }
}
