/*
 * opensloshd — tests/test_scenarios.c
 *
 * Full daemon-lifecycle scenario tests driving the production executor
 * against the scripted mock backend with a fake clock. Every expected
 * watt value below is derived by hand from the specification equations:
 * budget 1600, headroom 50, avail = 1550.
 *
 * Where a card is present and the scenario exercises a live mode path, the
 * RTX draw sensor is scripted valid: per the specification the telemetry
 * stream is the health signal for the SMBPBI path, and its absence while a
 * card is detected is the fail-safe condition, not a normal input.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "harness.h"

#define DEV_GB VSLOSH_DEV_GB
#define DEV_RTX VSLOSH_DEV_RTX

static const char *R_FAILSAFE = "failsafe-stale-telemetry";
static const char *R_CAP = "cap-honoring";
static const char *R_NO_RTX = "no-rtx";
static const char *R_STATIC = "static-safe";
static const char *R_PASS = "passthrough";
static const char *R_PASS_DISARMED = "passthrough-disarmed";
static const char *R_DYN = "dynamic-rebalance";

static int g_fails_before;

static void begin(const char *name)
{
    h_set_name(name);
    g_fails_before = h_fail_count();
    printf("  scenario: %-46s ", name);
    fflush(stdout);
}

static void end(void)
{
    if (h_fail_count() == g_fails_before) {
        printf("PASS\n");
    } else {
        printf("FAIL\n");
    }
}

static void gb_std(harness_t *h, uint32_t enforced)
{
    h_set_gb(h, true, 200, 1600, enforced);
}

static void rtx_std(harness_t *h, uint32_t user_cap)
{
    h_set_rtx(h, true, 150, 600, user_cap);
}

/* ---------- 1. no card: full budget, then zero chatter ---------- */

static void t_no_card(void)
{
    harness_t *h;

    begin("no-card -> full budget, zero chatter");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 1, "exactly one enforcement write");
    h_expect(h_last_write(h, DEV_GB) == 1600, "target 1600W");
    h_expect(h_applied(h, DEV_GB) == 1600, "applied 1600W");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_NO_RTX) == 0,
             "reason no-rtx");

    harness_tick(h, 50);
    h_expect(h_writes(h, DEV_GB) == 1, "no further writes in steady state");
    h_expect(h_writes(h, DEV_RTX) == 0, "zero RTX writes");
    harness_free(h);
    end();
}

/* ---------- 2. card arrives late: never fail open, then recompute ---------- */

static void t_late_rtx(void)
{
    harness_t *h;

    begin("late RTX: never 1600W; control loss -> fail-safe");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    harness_tick(h, 60);
    h_expect(h_writes(h, DEV_GB) == 1, "one write during no-card phase");
    h_expect(h_last_write(h, DEV_GB) == 1600, "no-card target 1600W");

    /* the card appears with a healthy control path and no draw sensor:
     * cap-honoring operates on the enforced cap (never the full budget),
     * the missing sensor is visible in telemetry age but is not the
     * cap-honoring fail-safe condition */
    rtx_std(h, 600);
    harness_tick(h, 1);
    h_expect(!h_out(h)->failsafe, "missing draw sensor is not cap-honoring failsafe");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_CAP) == 0,
             "reason cap-honoring with healthy control path");
    h_expect(h_writes(h, DEV_GB) == 2, "recomputation writes once");
    h_expect(h_last_write(h, DEV_GB) == 950,
             "never 1600W with a seated card");
    h_expect(h_applied(h, DEV_GB) == 950, "applied 950W");
    h_expect(h_writes(h, DEV_RTX) == 0, "zero RTX writes");

    /* smbpbid crash: control path gone while the card was seen */
    h_set_rtx(h, false, 0, 0, 0);
    harness_tick(h, 1);
    h_expect(h_out(h)->failsafe, "control loss: failsafe active");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_FAILSAFE) == 0,
             "control loss: conservative reason");
    h_expect(h_last_write(h, DEV_GB) == 950,
             "control loss: conservative 950W, never 1600W");
    h_expect(h_log_has(h, "STATE cap-honoring -> failsafe-stale-telemetry"),
             "control-loss entry logged once");

    /* control path returns: clean recovery per mode */
    rtx_std(h, 600);
    harness_tick(h, 1);
    h_expect(!h_out(h)->failsafe, "control restored: failsafe cleared");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_CAP) == 0,
             "control restored: reason cap-honoring");
    h_expect(h_applied(h, DEV_GB) == 950, "still 950W after recovery");
    h_expect(h_log_has(h, "STATE failsafe-stale-telemetry -> cap-honoring"),
             "recovery logged once");

    harness_tick(h, 20);
    h_expect(h_writes(h, DEV_GB) == 2, "steady state quiet after recovery");
    harness_free(h);
    end();
}

static void t_card_600(void)
{
    harness_t *h;

    begin("card at 600W cap: 950W module, no RTX writes");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 600);
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_CAP) == 0,
             "reason cap-honoring");
    h_expect(h_last_write(h, DEV_GB) == 950, "module cut to 950W");
    h_expect(h_writes(h, DEV_RTX) == 0, "zero RTX writes ever");

    harness_tick(h, 100);
    h_expect(h_writes(h, DEV_GB) == 1, "zero chatter over 100 ticks");
    h_expect(h_writes(h, DEV_RTX) == 0, "still zero RTX writes");
    harness_free(h);
    end();
}

/* ---------- 4. user lowers -pl to 300W, then raises back ---------- */

static void t_pl_lower_raise(void)
{
    harness_t *h;

    begin("-pl 300 honored (1250W), raise back cuts module");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 300);
    h_set_rtx_draw(h, true, 300);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1250,
             "freed budget to module 1250W");
    h_expect(h_writes(h, DEV_RTX) == 0, "no RTX write for lowered cap");

    rtx_std(h, 600);
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 950,
             "raise back cuts module to 950W");
    h_expect(h_writes(h, DEV_RTX) == 0, "still zero RTX writes");
    h_expect(h_applied(h, DEV_GB) == 950, "applied 950W");
    harness_free(h);
    end();
}

/* ---------- 5. budget-violation pushback (downward RTX only) ---------- */

static void t_pushback(void)
{
    harness_t *h;
    int dev;
    uint32_t w;

    begin("pushback: cut RTX first, then module floor");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    h_set_rtx(h, true, 300, 1500, 1500);
    h_set_rtx_draw(h, true, 1500);
    harness_tick(h, 1);

    h_expect(h_writes(h, DEV_RTX) == 1, "pushback writes RTX down");
    h_expect(h_writes(h, DEV_GB) == 1, "module floor write");
    h_expect(h_write_seq(h, 0, &dev, &w) == 0 && dev == DEV_RTX && w == 1350,
             "write 0: RTX cut to 1350W (avail - gb_min)");
    h_expect(h_write_seq(h, 1, &dev, &w) == 0 && dev == DEV_GB && w == 200,
             "write 1: module floor 200W (cut before raise)");
    h_expect(h_applied(h, DEV_RTX) == 1350, "RTX applied 1350W");
    h_expect(h_applied(h, DEV_GB) == 200, "GB applied 200W");
    harness_free(h);
    end();
}

/* ---------- 6. dynamic: walk, burst cut-first, bounded recovery ---------- */

static void t_dynamic(void)
{
    harness_t *h;
    int dev;
    uint32_t w;

    begin("dynamic: pair walk, burst cut-first, bounded recovery");
    h = harness_new("OPENSLOSHD_MODE=dynamic\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    /* stock pair on the hardware: module 950, card cap 600 */
    gb_std(h, 950);
    rtx_std(h, 600);
    h_set_gb_draw(h, true, 500);
    h_set_rtx_draw(h, true, 35);

    /* the walk: 16 ticks of one-step moves, then the deadband holds
     * (delta at tick 17 is 15W, inside the 20W deadband) */
    harness_tick(h, 20);
    int total = h_writes(h, DEV_GB) + h_writes(h, DEV_RTX);
    h_expect(total == 32, "16 walking ticks produced 32 writes, then held");
    for (int k = 1; k <= 16; k++) {
        h_expect(h_write_seq(h, 2 * (k - 1), &dev, &w) == 0 &&
                     dev == DEV_RTX && w == (uint32_t)(600 - 25 * k),
                 "walk tick %d: RTX cut first, exactly one step", k);
        h_expect(h_write_seq(h, 2 * (k - 1) + 1, &dev, &w) == 0 &&
                     dev == DEV_GB && w == (uint32_t)(950 + 25 * k),
                 "walk tick %d: GB raised second, exactly one step", k);
    }
    h_expect(h_applied(h, DEV_GB) + h_applied(h, DEV_RTX) == 1550u,
             "walk keeps the pair sum at avail");
    h_expect(h_applied(h, DEV_RTX) == 200u, "converged RTX 200W");

    /* burst: 35 -> 600W. EMA attacks to 430, reserve 580; the pair moves
     * one step: the module cut lands before the RTX raise. */
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(h_write_seq(h, total, &dev, &w) == 0 && dev == DEV_GB &&
                 w == 1325u,
             "burst tick: GB cut first (one step)");
    h_expect(h_write_seq(h, total + 1, &dev, &w) == 0 && dev == DEV_RTX &&
                 w == 225u,
             "burst tick: RTX raised only after the cut (one step)");
    h_expect(h_applied(h, DEV_RTX) == 225u, "burst: RTX raised one step only");
    h_expect(h_applied(h, DEV_GB) == 1325u, "burst: GB cut one step");
    h_expect(h_applied(h, DEV_RTX) <= 600u, "RTX never above the user cap");
    uint32_t burst_rtx = h_applied(h, DEV_RTX);
    uint32_t burst_gb = h_applied(h, DEV_GB);

    /* recovery: load falls back; over a window the pair returns toward the
     * idle allocation without ever breaking the invariant or the cap.
     * Cuts are immediate by design; raises stay step-limited. */
    h_set_rtx_draw(h, true, 35);
    harness_tick(h, 40);
    h_expect(h_applied(h, DEV_GB) + h_applied(h, DEV_RTX) == 1550u,
             "recovery keeps the pair sum at avail");
    h_expect(h_applied(h, DEV_RTX) < burst_rtx,
             "recovery: RTX net-descent over the window");
    h_expect(h_applied(h, DEV_GB) > burst_gb,
             "recovery: GB net-recovery over the window");
    h_expect(h_applied(h, DEV_RTX) <= 600u, "recovery: cap respected");

    /* no RTX raise in the whole log ever exceeded one step */
    uint32_t prev_rtx = 600;
    int n = h_writes(h, DEV_GB) + h_writes(h, DEV_RTX);
    for (int i = 0; i < n; i++) {
        if (h_write_seq(h, i, &dev, &w) == 0 && dev == DEV_RTX &&
            w > prev_rtx) {
            h_expect(w - prev_rtx <= 25u,
                     "no RTX raise beyond one step per tick");
        }
        if (h_write_seq(h, i, &dev, &w) == 0 && dev == DEV_RTX) {
            prev_rtx = w;
        }
    }
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_DYN) == 0,
             "reason dynamic-rebalance throughout");
    harness_free(h);
    end();
}

static void t_dynamic_deadband(void)
{
    harness_t *h;

    begin("dynamic deadband: converged jitter writes nothing");
    h = harness_new("OPENSLOSHD_MODE=dynamic\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 950);
    rtx_std(h, 600);
    h_set_gb_draw(h, true, 500);
    h_set_rtx_draw(h, true, 35);
    harness_tick(h, 20);
    int settled = h_writes(h, DEV_GB) + h_writes(h, DEV_RTX);
    h_expect(settled > 0, "walk produced writes before convergence");

    /* +-10W jitter is inside the 20W deadband */
    for (int i = 0; i < 20; i++) {
        h_set_rtx_draw(h, true, (i % 2 == 0) ? 30 : 40);
        harness_tick(h, 1);
    }
    h_expect(h_writes(h, DEV_GB) + h_writes(h, DEV_RTX) == settled,
             "deadband: zero writes across jitter");
    harness_free(h);
    end();
}

/* ---------- 8. stale telemetry -> conservative fail-safe ---------- */

static void t_stale_failsafe(void)
{
    harness_t *h;

    begin("dynamic: stale draw sensor -> fail-safe, then recovery");
    h = harness_new("OPENSLOSHD_MODE=dynamic\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    /* settle dynamic with live telemetry */
    gb_std(h, 950);
    rtx_std(h, 600);
    h_set_gb_draw(h, true, 500);
    h_set_rtx_draw(h, true, 35);
    harness_tick(h, 20);
    h_expect(h_applied(h, DEV_GB) + h_applied(h, DEV_RTX) == 1550u,
             "dynamic settled at the avail sum");

    /* telemetry goes invalid: the dispatch guard drops to the
     * conservative posture IMMEDIATELY (the stale_ms delay only governs
     * age-based triggers; a hard invalid flag is never fail-open) */
    h_set_rtx_draw(h, false, 0);
    harness_tick(h, 1);
    h_expect(h_out(h)->failsafe, "stale telemetry: failsafe active");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_FAILSAFE) == 0,
             "stale telemetry: conservative reason");
    h_expect(h_last_write(h, DEV_GB) == 950,
             "fail-safe cap = avail - max(600, last-known)");
    h_expect(h_log_has(h, "STATE dynamic-rebalance -> failsafe-stale-telemetry"),
             "failsafe entry logged once");

    /* fresh telemetry resumes: clean recovery per mode */
    h_set_rtx_draw(h, true, 35);
    harness_tick(h, 1);
    h_expect(!h_out(h)->failsafe, "failsafe cleared on fresh telemetry");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_DYN) == 0,
             "recovered to dynamic");
    h_expect(h_log_has(h, "STATE failsafe-stale-telemetry -> dynamic-rebalance"),
             "recovery logged once");
    harness_free(h);
    end();
}

static void t_dynamic_no_telemetry(void)
{
    harness_t *h;

    begin("dynamic with no telemetry: conservative static cap");
    h = harness_new("OPENSLOSHD_MODE=dynamic\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 600);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 950, "conservative 950W");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_FAILSAFE) == 0,
             "reason failsafe, never dynamic");
    h_expect(h_out(h)->failsafe, "failsafe active");
    harness_tick(h, 10);
    h_expect(h_writes(h, DEV_GB) == 1, "no churn in misconfigured mode");
    harness_free(h);
    end();
}

/* ---------- 10. WriteFailure: bounded backoff, retry, no exit ---------- */

static void t_write_failure(void)
{
    harness_t *h;

    begin("WriteFailure: backoff 1,2,4 then success");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    h_fail_writes(h, DEV_GB, 3);

    /* attempts at ticks 1, 3, 6, 11; silence in between */
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 1, "first attempt at tick 1");
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 1, "tick 2: backoff, no attempt");
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 2, "retry at tick 3");
    harness_tick(h, 2);
    h_expect(h_writes(h, DEV_GB) == 2, "ticks 4-5: backoff");
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 3, "retry at tick 6");
    harness_tick(h, 4);
    h_expect(h_writes(h, DEV_GB) == 3, "ticks 7-10: backoff");
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 4, "final attempt at tick 11");
    h_expect(h_applied(h, DEV_GB) == 1600,
             "retry succeeded, cap enforced");
    h_expect(h_log_has(h, "WRITE FAILED"), "failures logged");
    harness_tick(h, 10);
    h_expect(h_writes(h, DEV_GB) == 4, "steady after success");
    harness_free(h);
    end();
}

/* ---------- 11. passthrough refuses without opt-in and manual arm ---------- */

static void t_passthrough(void)
{
    harness_t *h;

    begin("passthrough requires opt-in and manual arm");
    h = harness_new("OPENSLOSHD_MODE=passthrough\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 600);
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_STATIC) == 0,
             "refused: acts as static");
    h_expect(h_last_write(h, DEV_GB) == 950, "refused: conservative 950W");
    h_expect(harness_set_passthrough_armed(h, true) ==
                 VSLOSH_ARM_NO_UNBOUNDED_PSU,
             "arm rejected without ALLOW_UNBOUNDED_PSU=1");
    h_expect(!harness_passthrough_armed(h), "remains disarmed after rejection");

    harness_reload(h, "OPENSLOSHD_MODE=passthrough\n"
                     "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1\n");
    h_expect(h->reload_result == 1, "reload applied");
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS_DISARMED) == 0,
             "opted-in but disarmed: reason passthrough-disarmed");
    h_expect(h_last_write(h, DEV_GB) == 950u,
             "disarmed: holds conservative 950W");
    h_expect(h_writes(h, DEV_RTX) == 0, "disarmed never touches RTX");

    h_expect(harness_set_passthrough_armed(h, true) == VSLOSH_ARM_OK,
             "arm accepted with ALLOW_UNBOUNDED_PSU=1");
    h_expect(harness_passthrough_armed(h), "armed flag set");
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS) == 0,
             "armed: reason passthrough");
    h_expect(h_last_write(h, DEV_GB) == 1525u,
             "armed: module max minus the default 75W slot reserve");
    h_expect(h_writes(h, DEV_RTX) == 0, "passthrough never touches RTX");

    /* an explicitly zeroed reserve moves the module to its full maximum
     * while staying armed across an unrelated reserve reload */
    harness_reload(h, "OPENSLOSHD_MODE=passthrough\n"
                     "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1\n"
                     "OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W=0\n");
    h_expect(h->reload_result == 1, "reserve reload applied");
    h_expect(h_log_has(h, "ext_psu_slot_reserve_w 75->0"),
             "diff names the reserve change");
    h_expect(harness_passthrough_armed(h), "stays armed across reserve reload");
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1600u,
             "explicit 0W reserve: module at hardware maximum");
    h_expect(h_writes(h, DEV_RTX) == 0, "still never touches RTX");

    /* disarm drops immediately back to the static safe cap */
    h_expect(harness_set_passthrough_armed(h, false) == VSLOSH_ARM_OK,
             "disarm accepted");
    h_expect(!harness_passthrough_armed(h), "armed flag cleared");
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS_DISARMED) == 0,
             "disarmed: reason passthrough-disarmed");
    h_expect(h_last_write(h, DEV_GB) == 950u, "disarmed: cut back to 950W");
    h_expect(h_writes(h, DEV_RTX) == 0, "disarm never touches RTX");
    harness_free(h);
    end();
}

/* ---------- 12. SIGHUP: change applies; invalid keeps last good ---------- */

static void t_sighup(void)
{
    harness_t *h;

    begin("SIGHUP: valid change applies, invalid rejected");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 300);
    h_set_rtx_draw(h, true, 300);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1250, "baseline cap-honoring 1250W");

    harness_reload(h, "OPENSLOSHD_MODE=static\n");
    h_expect(h->reload_result == 1, "valid reload accepted");
    h_expect(h_log_has(h, "mode cap-honoring->static"), "diff logged");
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 950, "static target enforced");
    int before = h_writes(h, DEV_GB);

    harness_reload(h, "OPENSLOSHD_MODE=static\nOPENSLOSHD_TOTAL_BUDGET_W=99999\n");
    h_expect(h->reload_result == -1, "invalid reload rejected");
    h_expect(h_log_has(h, "SIGHUP reload REJECTED"), "rejection logged");
    harness_tick(h, 5);
    h_expect(h_writes(h, DEV_GB) == before,
             "behavior unchanged after reject");
    h_expect(h_last_write(h, DEV_GB) == 950, "still static 950W");
    harness_free(h);
    end();
}

/* ---------- 13. dry-run: identical decisions, zero writes ---------- */

static void t_dry_run(void)
{
    harness_t *h;

    begin("dry-run: zero writes; drift surfaced only on real change");
    h = harness_new("OPENSLOSHD_DRY_RUN=1\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    /* shadow the stock state: hardware enforces 950, card capped 600 */
    gb_std(h, 950);
    rtx_std(h, 600);
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(vslosh_executor_dry_run(&h->ex), "dry-run active");
    h_expect(h_writes(h, DEV_GB) == 0, "zero GB writes");
    h_expect(h_writes(h, DEV_RTX) == 0, "zero RTX writes");
    h_expect(h_out(h)->gb_target_w == 950, "computed target unchanged");
    h_expect(h_log_has(h, "WOULD WRITE"), "WOULD WRITE surfaced");
    h_expect(!h_log_has(h, "DRIFT"),
             "no drift line when the decision matches the stock state");

    /* user lowers the card cap: the freed budget shows up in dry-run */
    rtx_std(h, 300);
    h_set_rtx_draw(h, true, 300);
    harness_tick(h, 1);
    h_expect(h_out(h)->gb_target_w == 1250, "dry-run tracks -pl 300");
    h_expect(h_log_has(h, "DRIFT"),
             "drift surfaced: deploy would raise the module cap");
    h_expect(h_writes(h, DEV_GB) == 0, "still zero writes");
    h_expect(h_writes(h, DEV_RTX) == 0, "still zero RTX writes");
    harness_free(h);
    end();
}

/* ---------- 14. PSU hwmon caps the budget from below ---------- */

static void t_psu_budget(void)
{
    harness_t *h;

    begin("PSU hwmon: budget follows the rating down and back");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    h_set_psu(h, true, 1200);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1200, "budget follows PSU 1200W");
    h_expect(h_out(h)->effective_budget_w == 1200, "effective budget 1200W");
    h_expect(h_log_has(h, "BUDGET 0W -> 1200W"), "budget cut logged");

    h_set_psu(h, false, 0);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1600,
             "unreadable PSU: configured 1600W");
    h_expect(h_out(h)->effective_budget_w == 1600, "budget restored");
    h_expect(h_log_has(h, "BUDGET 1200W -> 1600W"),
             "budget restore logged");
    harness_free(h);
    end();
}

/* ---------- 15. drift enforcement: re-assert after external change ---------- */

static void t_drift(void)
{
    harness_t *h;

    begin("external cap drift: re-enforced immediately");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 600);
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(h_applied(h, DEV_GB) == 950, "steady 950W");
    int before = h_writes(h, DEV_GB);

    h->mock.enforced[DEV_GB] = 1600;
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == before + 1, "drift re-enforced once");
    h_expect(h_last_write(h, DEV_GB) == 950, "re-asserted 950W");
    harness_free(h);
    end();
}

/* ---------- 16. unreadable card cap intent: assume the worst ---------- */

static void t_unknown_intent(void)
{
    harness_t *h;

    begin("unknown card cap intent: conservative 950W");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 0);
    h_set_rtx_draw(h, true, 0);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 950, "assume the card maximum");
    h_expect(h_writes(h, DEV_RTX) == 0, "no RTX write without a target");
    harness_free(h);
    end();
}

/* ---------- 17. late RTX in dynamic mode never fails open ---------- */

static void t_dynamic_late_card(void)
{
    harness_t *h;

    begin("dynamic + late card: conservative, never fail open");
    h = harness_new("OPENSLOSHD_MODE=dynamic\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    harness_tick(h, 30);
    h_expect(h_last_write(h, DEV_GB) == 950,
             "dynamic without a card: static-safe, not full budget");
    rtx_std(h, 600);
    h_set_rtx_draw(h, false, 0);
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_RTX) == 0, "no RTX writes without telemetry");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_FAILSAFE) == 0,
             "still conservative after the card appears");
    harness_free(h);
    end();
}


/* ================= audit regression tests ================= */

/* r1: the shipped env example must load through the real config loader */
static void r1_env_example_loads(void)
{
    vslosh_cfg_t cfg;
    vslosh_cfg_t defaults;
    char path[] = "/tmp/opensloshd-r1-conf-XXXXXX";
    char content[8192];
    FILE *f;
    int fd;
    long n;

    begin("audit r1: env.example loads through the config loader");
    f = fopen("packaging/opensloshd.env.example", "r");
    h_expect(f != NULL, "env.example readable");
    if (f == NULL) { end(); return; }
    n = (long)fread(content, 1, sizeof(content) - 1, f);
    fclose(f);
    content[n] = '\0';

    fd = mkstemp(path);
    h_expect(fd >= 0, "mkstemp");
    if (fd < 0) { end(); return; }
    if (write(fd, content, (size_t)n) != n) {
        h_expect(false, "write staging file");
        close(fd);
        unlink(path);
        end();
        return;
    }
    close(fd);
    setenv("OPENSLOSHD_CONF", path, 1);
    h_expect(vslosh_config_load(&cfg, NULL) == 0,
             "env.example accepted by the loader");
    vslosh_config_defaults(&defaults);
    if (vslosh_config_load(&(vslosh_cfg_t){0}, NULL) == 0) {}
    h_expect(cfg.pol.budget_w == defaults.pol.budget_w,
             "budget equals the default");
    h_expect(cfg.pol.mode == VSLOSH_MODE_CAP_HONORING, "mode default");
    h_expect(strcmp(cfg.gb_draw_sensor,
                    "Chassis_0_TotalModule_Power_0") == 0,
             "module draw sensor defaults to the live NSM sensor name");
    h_expect(strcmp(cfg.rtx_draw_sensor, "RTX_0_Power") == 0,
             "rtx draw sensor parsed");
    h_expect(!cfg.pol.allow_unbounded_psu, "unbounded stays 0");
    h_expect(cfg.pol.dry_run == false, "dry-run stays 0");

    /* an explicit empty value still disables the module draw sensor */
    {
        char disable_line[] = "OPENSLOSHD_GB_DRAW_SENSOR=\n";
        FILE *f2 = fopen(path, "w");

        h_expect(f2 != NULL, "reopen staging file");
        if (f2 != NULL) {
            fputs(content, f2);
            fputs(disable_line, f2);
            fclose(f2);
            setenv("OPENSLOSHD_CONF", path, 1);
            h_expect(vslosh_config_load(&cfg, NULL) == 0,
                     "empty sensor override loads");
            h_expect(cfg.gb_draw_sensor[0] == '\0',
                     "empty module draw sensor = disabled");
        }
    }
    unlink(path);
    end();
}

/* r2: explicit OPENSLOSHD_RTX_CAP_W below the enforced cap cuts RTX FIRST */
static void r2_explicit_cap_cut_first(void)
{
    harness_t *h;
    int dev;
    uint32_t w;

    begin("audit r2: explicit 300W cap cuts RTX before GB raise");
    h = harness_new("OPENSLOSHD_RTX_CAP_W=300\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 600);
    h_set_rtx_draw(h, true, 600);
    harness_tick(h, 1);
    h_expect(h_write_seq(h, 0, &dev, &w) == 0 && dev == DEV_RTX && w == 300u,
             "write 0: RTX cut to 300W first");
    h_expect(h_write_seq(h, 1, &dev, &w) == 0 && dev == DEV_GB && w == 1250u,
             "write 1: GB raise to 1250W only after the cut");
    h_expect(h_applied(h, DEV_RTX) == 300u, "RTX enforced at 300W");
    h_expect(h_applied(h, DEV_GB) == 1250u, "GB at 1250W");
    h_expect(h_applied(h, DEV_GB) + h_applied(h, DEV_RTX) == 1550u,
             "post-transition sum equals avail, never 1850W");

    harness_tick(h, 20);
    int settled = h_writes(h, DEV_GB) + h_writes(h, DEV_RTX);
    h_expect(settled == 2, "steady state quiet after the paired transition");
    harness_free(h);
    end();
}

/* r3: smbpbid crash after rtx_ever_seen -> 950W, never 1600W */
static void r3_smbpbid_crash(void)
{
    harness_t *h;

    begin("audit r3: smbpbid crash after ever-seen -> 950W");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 300);
    h_set_rtx_draw(h, true, 300);
    harness_tick(h, 1);
    h_expect(h_applied(h, DEV_GB) == 1250u, "baseline 1250W (card capped)");

    h_set_rtx(h, false, 0, 0, 0);
    harness_tick(h, 1);
    h_expect(h_out(h)->failsafe, "crash: failsafe active");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_FAILSAFE) == 0,
             "crash: conservative reason");
    h_expect(h_last_write(h, DEV_GB) == 950u,
             "crash: cut to 950W, never 1600W");
    h_expect(h_out(h)->gb_target_w == 950u, "target 950W");
    h_expect(h_log_has(h, "STATE cap-honoring -> failsafe-stale-telemetry"),
             "crash transition logged");

    rtx_std(h, 300);
    h_set_rtx_draw(h, true, 300);
    harness_tick(h, 1);
    h_expect(!h_out(h)->failsafe, "recovery: failsafe cleared");
    h_expect(h_last_write(h, DEV_GB) == 1250u, "recovery to mode target");
    h_expect(h_log_has(h, "STATE failsafe-stale-telemetry -> cap-honoring"),
             "recovery logged");
    harness_free(h);
    end();
}

/* r4: dynamic + dry-run tick-1 output is clamped, not a 25W artifact */
static void r4_dynamic_dryrun_tick1(void)
{
    harness_t *h;

    begin("audit r4: dynamic dry-run tick-1 clamped (>= 200W)");
    h = harness_new("OPENSLOSHD_MODE=dynamic\nOPENSLOSHD_DRY_RUN=1\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 950);
    rtx_std(h, 600);
    h_set_gb_draw(h, true, 500);
    h_set_rtx_draw(h, true, 35);
    harness_tick(h, 1);
    h_expect(h_applied(h, DEV_GB) >= 200u,
             "tick-1 module plan is clamped, never a 25W artifact");
    h_expect(h_applied(h, DEV_GB) == 975u,
             "tick-1 module plan is the seeded step (975W)");
    h_expect(h_applied(h, DEV_RTX) == 575u,
             "tick-1 card plan is the seeded step (575W)");
    h_expect(h_applied(h, DEV_GB) + h_applied(h, DEV_RTX) == 1550u,
             "pair sum stays at avail");
    h_expect(h_writes(h, DEV_GB) == 0 && h_writes(h, DEV_RTX) == 0,
             "dry-run: zero hardware writes");
    h_expect(h_log_has(h, "WOULD WRITE"), "WOULD WRITE surfaced");
    harness_free(h);
    end();
}

/* r5: PowerCap = UINT32_MAX (uncapped card) never wraps */
static void r5_uint32max_cap(void)
{
    harness_t *h;

    begin("audit r5: UINT32_MAX cap read clamps to the card max");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    h_set_rtx(h, true, 150, 600, 0xFFFFFFFFu);
    h_set_rtx_draw(h, true, 0);
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 950u,
             "uncapped read treated as the card max: 950W");
    h_expect(h_out(h)->rtx_target_w == 600u,
             "effective view clamped to 600W, never UINT32_MAX");
    h_expect(h_writes(h, DEV_RTX) == 0, "no RTX write, no wrap artifact");
    harness_tick(h, 10);
    h_expect(h_writes(h, DEV_GB) == 1, "steady after the clamp");
    harness_free(h);
    end();
}

/* r6: armed passthrough with a missing draw sensor still operates;
 * while disarmed, smbpbid control-path loss still trips failsafe */
static void r6_passthrough_no_draw(void)
{
    harness_t *h;

    begin("audit r6: passthrough arm + missing telemetry/ctrl");
    h = harness_new("OPENSLOSHD_MODE=passthrough\n"
                    "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    rtx_std(h, 600);
    /* draw sensor never valid; disarmed holds static safe cap */
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS_DISARMED) == 0,
             "disarmed: holds passthrough-disarmed");
    h_expect(h_last_write(h, DEV_GB) == 950u, "disarmed: 950W");

    /* control-path loss while disarmed must still enter failsafe */
    h_set_rtx(h, false, 0, 0, 0);
    harness_tick(h, 1);
    h_expect(h_out(h)->failsafe,
             "disarmed: smbpbid loss triggers failsafe");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_FAILSAFE) == 0,
             "disarmed: reason failsafe-stale-telemetry");

    /* restore card, arm passthrough, draw sensor still absent */
    rtx_std(h, 600);
    h_expect(harness_set_passthrough_armed(h, true) == VSLOSH_ARM_OK,
             "arm accepted");
    harness_tick(h, 1);
    h_expect(!h_out(h)->failsafe,
             "armed passthrough: no failsafe on missing telemetry");
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS) == 0,
             "armed passthrough: reason passthrough");
    h_expect(h_last_write(h, DEV_GB) == 1525u,
             "module max minus the default 75W slot reserve");
    h_expect(h_writes(h, DEV_RTX) == 0, "passthrough never touches RTX");
    harness_free(h);
    end();
}

/* r9: passthrough arm latch lifecycle (mode guard, restart cut, SIGHUP
 * auto-disarm, require_arm=0 opt-out, no-RTX startup) */
static void r9_passthrough_arm_lifecycle(void)
{
    harness_t *h;
    const char *pass_cfg = "OPENSLOSHD_MODE=passthrough\n"
                           "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1\n";

    begin("r9: passthrough arm latch lifecycle");

    /* 1. Rejected in cap-honoring; disarm is idempotent */
    h = harness_new("OPENSLOSHD_MODE=cap-honoring\n");
    h_expect(h != NULL, "harness cap-honoring");
    if (h == NULL) { end(); return; }
    h_expect(harness_set_passthrough_armed(h, true) ==
                 VSLOSH_ARM_NOT_PASSTHROUGH,
             "arm rejected outside passthrough");
    h_expect(harness_set_passthrough_armed(h, false) == VSLOSH_ARM_OK,
             "disarm outside passthrough is idempotent OK");
    harness_free(h);

    /* 2. Fresh start with hardware left at 1525W (restart/power cycle) and
     * no RTX yet must stay disarmed and cut to 950W (never fail open) */
    h = harness_new(pass_cfg);
    h_expect(h != NULL, "harness restart");
    if (h == NULL) { end(); return; }
    h_expect(h_log_has(h, "PASSTHROUGH disarmed on start"),
             "startup logs disarmed notice");
    gb_std(h, 1525);
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS_DISARMED) == 0,
             "no-RTX disarmed: passthrough-disarmed");
    h_expect(h_last_write(h, DEV_GB) == 950u,
             "restart while armed cuts 1525W -> 950W");

    /* 3. Arm, then SIGHUP leaves passthrough -> auto-disarms; returning
     * to passthrough stays disarmed until manually re-armed */
    rtx_std(h, 600);
    h_expect(harness_set_passthrough_armed(h, true) == VSLOSH_ARM_OK,
             "arm before mode switch");
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1525u, "armed at 1525W");
    harness_reload(h, "OPENSLOSHD_MODE=cap-honoring\n"
                      "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1\n");
    h_expect(!harness_passthrough_armed(h),
             "SIGHUP leaving passthrough clears arm");
    h_expect(h_log_has(h, "PASSTHROUGH auto-disarmed"),
             "auto-disarm logged");
    harness_reload(h, pass_cfg);
    harness_tick(h, 1);
    h_expect(!harness_passthrough_armed(h),
             "returning to passthrough remains disarmed");
    h_expect(h_last_write(h, DEV_GB) == 950u,
             "returning to passthrough holds 950W");

    /* 4. Arm, then SIGHUP clears ALLOW_UNBOUNDED_PSU -> auto-disarms */
    h_expect(harness_set_passthrough_armed(h, true) == VSLOSH_ARM_OK,
             "re-arm before unbounded clear");
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 1525u, "re-armed at 1525W");
    harness_reload(h, "OPENSLOSHD_MODE=passthrough\n"
                      "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=0\n");
    h_expect(!harness_passthrough_armed(h),
             "clearing ALLOW_UNBOUNDED_PSU auto-disarms");
    harness_tick(h, 1);
    h_expect(h_last_write(h, DEV_GB) == 950u, "unbounded cleared -> 950W");
    harness_free(h);

    /* 5. REQUIRE_ARM=0 activates immediately; disarm refuses loudly;
     * flipping REQUIRE_ARM 0->1 via SIGHUP disarms even if armed was called */
    h = harness_new("OPENSLOSHD_MODE=passthrough\n"
                    "OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1\n"
                    "OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=0\n");
    h_expect(h != NULL, "harness require_arm=0");
    if (h == NULL) { end(); return; }
    gb_std(h, 950);
    rtx_std(h, 600);
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS) == 0,
             "require_arm=0 activates immediately");
    h_expect(h_last_write(h, DEV_GB) == 1525u, "require_arm=0 -> 1525W");
    h_expect(harness_set_passthrough_armed(h, false) ==
                 VSLOSH_ARM_NOT_REQUIRED,
             "disarm reports NOT_REQUIRED when require_arm=0");
    h_expect(harness_set_passthrough_armed(h, true) == VSLOSH_ARM_OK,
             "arm succeeds under require_arm=0");
    harness_reload(h, pass_cfg);
    h_expect(h_log_has(h, "passthrough_require_arm 0->1"),
             "diff logs require_arm 0->1");
    h_expect(!harness_passthrough_armed(h),
             "enabling require_arm on reload clears armed latch");
    harness_tick(h, 1);
    h_expect(strcmp(vslosh_reason_str(h_out(h)->reason), R_PASS_DISARMED) == 0,
             "enabling require_arm drops to passthrough-disarmed");
    h_expect(h_last_write(h, DEV_GB) == 950u, "drops 1525W -> 950W");
    harness_free(h);
    end();
}

/* r7: an RTX WriteFailure storm never stalls safety-critical GB cuts */
static void r7_per_device_backoff(void)
{
    harness_t *h;

    begin("audit r7: RTX failure storm does not stall GB cuts");
    h = harness_new(NULL);
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    h_set_rtx(h, true, 300, 1500, 1500);
    h_set_rtx_draw(h, true, 1500);
    h_fail_writes(h, DEV_RTX, 99);

    /* the pushback cut fails and its paired raise is correctly aborted */
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 0,
             "paired GB raise aborted while the RTX cut fails");
    /* backoff on RTX suppresses raises entirely */
    harness_tick(h, 2);
    h_expect(h_writes(h, DEV_GB) == 0,
             "no raise sneaks through while RTX backoff is armed");

    /* an external actor raises the module cap: the safety-critical GB cut
     * must land even though RTX is deep in its own backoff */
    h->mock.enforced[DEV_GB] = 1600;
    harness_tick(h, 1);
    h_expect(h_writes(h, DEV_GB) == 1,
             "GB drift cut executes despite the RTX backoff storm");
    h_expect(h_last_write(h, DEV_GB) == 200u, "re-asserted 200W floor");
    h_expect(h_writes(h, DEV_RTX) >= 2,
             "RTX retries continued failing on their own schedule");
    harness_free(h);
    end();
}


/* r8: explicit cap with a missing cap read still cuts RTX first */
static void r8_explicit_cap_missing_read(void)
{
    harness_t *h;
    int dev;
    uint32_t w;

    begin("audit r8: explicit 300W cap, missing read -> cut first");
    h = harness_new("OPENSLOSHD_RTX_CAP_W=300\n");
    h_expect(h != NULL, "harness");
    if (h == NULL) { end(); return; }

    gb_std(h, 0);
    /* card present, limits readable, cap readback MISSING */
    h_set_rtx(h, true, 150, 600, 0);
    h_set_rtx_draw(h, true, 0);
    harness_tick(h, 1);
    h_expect(h_write_seq(h, 0, &dev, &w) == 0 && dev == DEV_RTX && w == 300u,
             "write 0: RTX cut to 300W first (missing read = card max)");
    h_expect(h_write_seq(h, 1, &dev, &w) == 0 && dev == DEV_GB && w == 1250u,
             "write 1: GB raise only after the cut");
    h_expect(h_applied(h, DEV_RTX) == 300u, "RTX enforced at 300W");
    h_expect(h_applied(h, DEV_GB) == 1250u, "GB at 1250W");
    h_expect(h_applied(h, DEV_GB) + h_applied(h, DEV_RTX) == 1550u,
             "post-transition sum equals avail, never 1850W");
    harness_tick(h, 20);
    h_expect(h_writes(h, DEV_GB) + h_writes(h, DEV_RTX) == 2,
             "steady state quiet after the paired transition");
    harness_free(h);
    end();
}

int main(void)
{
    printf("test_scenarios:\n");
    t_no_card();
    t_late_rtx();
    t_card_600();
    t_pl_lower_raise();
    t_pushback();
    t_dynamic();
    t_dynamic_deadband();
    t_stale_failsafe();
    t_dynamic_no_telemetry();
    t_write_failure();
    t_passthrough();
    t_sighup();
    t_dry_run();
    t_psu_budget();
    t_drift();
    t_unknown_intent();
    t_dynamic_late_card();
    r1_env_example_loads();
    r2_explicit_cap_cut_first();
    r3_smbpbid_crash();
    r4_dynamic_dryrun_tick1();
    r5_uint32max_cap();
    r6_passthrough_no_draw();
    r7_per_device_backoff();
    r8_explicit_cap_missing_read();
    r9_passthrough_arm_lifecycle();

    if (h_fail_count() == 0) {
        printf("test_scenarios: PASS\n");
        return 0;
    }
    printf("test_scenarios: FAIL (%d)\n", h_fail_count());
    return 1;
}
