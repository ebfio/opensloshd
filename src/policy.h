/*
 * opensloshd — policy.h
 *
 * Pure power-allocation state machine and math. No I/O, no D-Bus, no clock,
 * no logging: this module maps (state, per-tick device inputs) to an ordered
 * write plan. All system interaction lives in the backend and the executor.
 *
 * Clean-room: derived solely from the functional specification and public
 * xyz.openbmc_project.* interface names. MIT license, see LICENSE.
 */
#ifndef VSLOSH_POLICY_H
#define VSLOSH_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- configuration snapshot (validated by config.c before it reaches here) */

typedef enum {
    VSLOSH_MODE_CAP_HONORING = 0,
    VSLOSH_MODE_DYNAMIC,
    VSLOSH_MODE_STATIC,
    VSLOSH_MODE_PASSTHROUGH,
} vslosh_mode_t;

typedef struct {
    vslosh_mode_t mode;
    uint32_t budget_w;            /* OPENSLOSHD_TOTAL_BUDGET_W */
    uint32_t headroom_w;          /* OPENSLOSHD_BASE_HEADROOM_W */
    uint32_t rtx_cap_w;           /* OPENSLOSHD_RTX_CAP_W: 0 = auto (honor enforced cap) */
    uint32_t stale_ms;            /* OPENSLOSHD_TELEMETRY_STALE_MS */
    uint32_t dyn_headroom_w;      /* OPENSLOSHD_DYNAMIC_HEADROOM_W */
    uint32_t dyn_step_w;          /* OPENSLOSHD_DYNAMIC_STEP_W */
    uint32_t dyn_hysteresis_w;    /* OPENSLOSHD_DYNAMIC_HYSTERESIS_W */
    double   dyn_attack_alpha;    /* (0,1) */
    double   dyn_release_alpha;   /* (0,1) */
    bool     allow_unbounded_psu; /* OPENSLOSHD_ALLOW_UNBOUNDED_PSU */
    bool     passthrough_require_arm; /* OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM:
                                       * default true; passthrough stays in
                                       * static safe cap until armed in memory */
    uint32_t ext_psu_slot_reserve_w; /* OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W:
                                      * PCIe x16 edge-connector draw that
                                      * stays on the internal PSU even with
                                      * an externally powered card */
    bool     dry_run;
} vslosh_config_t;

/* ---- devices */

enum { VSLOSH_DEV_GB = 0, VSLOSH_DEV_RTX = 1, VSLOSH_DEV_COUNT = 2 };

/* ---- per-tick inputs (gathered by the backend, owned by the executor) */

typedef struct {
    bool     gb_present;
    uint32_t gb_min_w, gb_max_w;      /* reported control limits, 0 when unreadable */
    uint32_t gb_enforced_w;           /* module control's current PowerCap, 0 when unreadable */
    bool     rtx_present;
    uint32_t rtx_min_w, rtx_max_w;    /* reported control limits, 0 when unreadable */
    uint32_t rtx_user_cap_w;          /* currently enforced PowerCap, 0 when unreadable */
    bool     rtx_draw_valid;          /* fresh draw sample this tick */
    uint32_t rtx_draw_w;
    bool     gb_draw_valid;
    uint32_t gb_draw_w;
    bool     psu_budget_valid;        /* PSU hwmon rating readable this tick */
    uint32_t psu_budget_w;
    uint64_t now_ms;                  /* backend monotonic clock */
} vslosh_input_t;

/* ---- per-tick output: ordered write plan + observability view */

typedef enum {
    VSLOSH_REASON_STARTUP = 0,        /* caps not yet readable, no writes issued */
    VSLOSH_REASON_NO_RTX,             /* no card present: full budget to module */
    VSLOSH_REASON_CAP_HONORING,       /* card cap honored, residual to module */
    VSLOSH_REASON_DYNAMIC_REBALANCE,  /* EMA-driven reallocation */
    VSLOSH_REASON_STATIC_SAFE,        /* conservative fallback (static/passthrough refused/failsafe pre-state) */
    VSLOSH_REASON_FAILSAFE_STALE,     /* stale/missing telemetry safe cap */
    VSLOSH_REASON_PASSTHROUGH,        /* unbounded external PSU confirmed */
    VSLOSH_REASON_UNREADY,            /* device caps unreadable, waiting */
    VSLOSH_REASON_PASSTHROUGH_DISARMED, /* passthrough opted-in, awaiting manual arm */
} vslosh_reason_t;

typedef struct {
    int      dev;        /* VSLOSH_DEV_GB / VSLOSH_DEV_RTX */
    uint32_t watts;      /* target for the hardware cap */
} vslosh_write_t;

typedef struct {
    vslosh_write_t writes[4];   /* ordered: cuts first, then raises */
    size_t         n_writes;
    uint32_t       gb_target_w;   /* current allocation view (for D-Bus) */
    uint32_t       rtx_target_w;  /* current card-cap view (for D-Bus) */
    uint32_t       effective_budget_w; /* PSU-capped budget in force (for D-Bus) */
    vslosh_reason_t prev_reason;   /* reason in force before this tick */
    vslosh_reason_t reason;
    bool           failsafe;
    uint64_t       telemetry_age_ms;
    bool           reason_changed;
} vslosh_output_t;

/* ---- daemon state (opaque to the executor except for the fields tests need) */

typedef struct {
    vslosh_config_t cfg;

    /* last confirmed device control limits */
    uint32_t gb_min_w, gb_max_w;
    uint32_t rtx_min_w, rtx_max_w;
    uint32_t rtx_user_intent_w;  /* sticky card-side cap intent (see policy.c) */
    bool     rtx_ever_seen;
    uint32_t last_known_rtx_max_w;

    /* last confirmed hardware caps (what the executor last wrote successfully,
     * or the value confirmed by the backend at startup) */
    uint32_t applied_w[VSLOSH_DEV_COUNT];

    /* telemetry */
    uint64_t now_ms;
    uint64_t rtx_fresh_ms;     /* last fresh draw sample time */
    bool     rtx_ever_fresh;   /* any fresh draw sample ever arrived */
    double   ema_rtx_w;
    bool     ema_initialized;  /* EMA seeded from the first valid sample */

    /* volatile in-memory arm latch for passthrough mode (never persisted;
     * cleared on startup, leaving passthrough, clearing allow_unbounded_psu,
     * or enabling passthrough_require_arm on reload) */
    bool     passthrough_armed;

    /* failsafe + backoff (per-device: an RTX WriteFailure storm must
     * never stall safety-critical GB110 cuts) */
    bool     failsafe_active;
    vslosh_reason_t last_reason;
    unsigned write_skip_ticks[VSLOSH_DEV_COUNT];
    unsigned backoff_mult[VSLOSH_DEV_COUNT];
} vslosh_state_t;

/* ---- API */

/* Initialize state with a validated config. Does not touch hardware. */
void vslosh_policy_init(vslosh_state_t *st, const vslosh_config_t *cfg);

/* Swap in a newly validated config on SIGHUP; device/telemetry state is kept. */
void vslosh_policy_reconfig(vslosh_state_t *st, const vslosh_config_t *cfg);

enum {
    VSLOSH_ARM_OK = 0,
    VSLOSH_ARM_NOT_PASSTHROUGH = -1,
    VSLOSH_ARM_NO_UNBOUNDED_PSU = -2,
    VSLOSH_ARM_NOT_REQUIRED = -3,
};

/*
 * Set the volatile in-memory passthrough arm latch.
 * Arming requires mode=passthrough and allow_unbounded_psu=true; otherwise
 * returns a negative VSLOSH_ARM_* code without changing state. Disarming
 * always clears the latch, and returns VSLOSH_ARM_NOT_REQUIRED if passthrough
 * remains active because passthrough_require_arm is false.
 */
int vslosh_policy_set_passthrough_armed(vslosh_state_t *st, bool armed);

/*
 * One decision tick. Pure: identical (state, inputs) yields identical output.
 * Never writes; the executor applies out->writes through the backend and then
 * reports the result via vslosh_policy_report_write().
 */
void vslosh_policy_tick(vslosh_state_t *st, const vslosh_input_t *in,
                        vslosh_output_t *out);

/*
 * Executor reports the outcome of applying writes[i]: ok=true updates the
 * confirmed hardware cap (so the plan is never re-armed); ok=false arms the
 * bounded retry backoff. In --dry-run the executor reports ok=true without
 * touching hardware, so each transition logs exactly once and nothing repeats.
 */
void vslosh_policy_report_write(vslosh_state_t *st, int dev, bool ok);

/* Integer helpers exposed for unit tests. Saturating on the low end. */
uint32_t vslosh_sat_sub_u32(uint32_t a, uint32_t b);
uint32_t vslosh_clamp_u32(uint32_t v, uint32_t lo, uint32_t hi);
int64_t  vslosh_ema_step(double prev, double sample, double attack_alpha,
                         double release_alpha);

const char *vslosh_mode_str(vslosh_mode_t m);
const char *vslosh_reason_str(vslosh_reason_t r);

#endif /* VSLOSH_POLICY_H */
