/*
 * opensloshd — tests/test_unit.c
 *
 * Pure unit tests: integer helpers, EMA asymmetry, backoff schedule, and the
 * config loader's acceptance, rejection, precedence and diff behavior.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/async_status.h"
#include "../src/config.h"
#include "../src/policy.h"

static int g_fails;
static const char *g_name;

static void expect(bool cond, const char *what)
{
    if (!cond) {
        g_fails++;
        fprintf(stderr, "FAIL [unit/%s]: %s\n", g_name, what);
    }
}

/* ---- policy helpers */

static void test_helpers(void)
{
    g_name = "helpers";

    expect(vslosh_sat_sub_u32(100, 30) == 70, "sat_sub normal");
    expect(vslosh_sat_sub_u32(30, 100) == 0, "sat_sub saturates low");
    expect(vslosh_sat_sub_u32(0, 0) == 0, "sat_sub zero");
    expect(vslosh_clamp_u32(50, 100, 200) == 100, "clamp low");
    expect(vslosh_clamp_u32(150, 100, 200) == 150, "clamp interior");
    expect(vslosh_clamp_u32(250, 100, 200) == 200, "clamp high");
    expect(vslosh_clamp_u32(50, 200, 100) == 200, "malformed range conservative");
}

/* ---- EMA: fast attack, slow release, deterministic floor */

static void test_ema(void)
{
    int64_t v;

    g_name = "ema";

    /* attack: 0.7 weight on the new sample */
    v = vslosh_ema_step(35.0, 600.0, 0.7, 0.1);
    expect(v == 430, "attack 35->600 with a=0.7 floors to 430");
    /* release: 0.1 weight on the new sample */
    v = vslosh_ema_step(430.0, 35.0, 0.7, 0.1);
    expect(v == 390, "release 430->35 with a=0.1 floors to 390");
    /* asymmetry from the same starting point: the attack step covers 70% of
     * the upward gap while the release step covers 10% of the downward gap */
    int64_t up = vslosh_ema_step(300.0, 600.0, 0.7, 0.1);
    int64_t dn = vslosh_ema_step(300.0, 0.0, 0.7, 0.1);
    expect(up == 510, "attack 300->600 floors to 510");
    expect(dn == 270, "release 300->0 floors to 270");
    expect((up - 300) == 7 * (300 - dn),
           "attack covers 70% of the gap, release 10%");
    /* falling below zero clamps */
    expect(vslosh_ema_step(0.0, 0.0, 0.7, 0.1) == 0, "zero stays zero");
}

/* ---- backoff schedule: 1,2,4,8,16,16..., reset on success */

static void test_backoff(void)
{
    vslosh_state_t st;
    vslosh_config_t cfg;
    static const unsigned want[] = {1, 2, 4, 8, 16, 16};

    g_name = "backoff";

    memset(&cfg, 0, sizeof(cfg));
    vslosh_policy_init(&st, &cfg);

    for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        vslosh_policy_report_write(&st, VSLOSH_DEV_GB, false);
        expect(st.write_skip_ticks[VSLOSH_DEV_GB] == want[i],
               "backoff step doubles, caps 16");
    }
    vslosh_policy_report_write(&st, VSLOSH_DEV_GB, true);
    expect(st.write_skip_ticks[VSLOSH_DEV_GB] == 0 &&
               st.backoff_mult[VSLOSH_DEV_GB] == 1,
           "success resets the backoff");
}

/* ---- config: strict parsing, precedence, rejection, diff */

static void env_set(const char *k, const char *v)
{
    if (v == NULL) {
        unsetenv(k);
    } else {
        setenv(k, v, 1);
    }
}

static void clear_all_env(void)
{
    static const char *keys[] = {
        "OPENSLOSHD_MODE", "OPENSLOSHD_TOTAL_BUDGET_W", "OPENSLOSHD_BASE_HEADROOM_W",
        "OPENSLOSHD_RTX_CAP_W", "OPENSLOSHD_POLL_MS", "OPENSLOSHD_DYNAMIC_HEADROOM_W",
        "OPENSLOSHD_DYNAMIC_STEP_W", "OPENSLOSHD_DYNAMIC_HYSTERESIS_W",
        "OPENSLOSHD_DYNAMIC_ATTACK_ALPHA", "OPENSLOSHD_DYNAMIC_RELEASE_ALPHA",
        "OPENSLOSHD_TELEMETRY_STALE_MS", "OPENSLOSHD_ALLOW_UNBOUNDED_PSU",
        "OPENSLOSHD_DRY_RUN", "OPENSLOSHD_PSU_HWMON_PATH", "OPENSLOSHD_BUS_NAME",
        "OPENSLOSHD_GB_CONTROL_PATH", "OPENSLOSHD_GB_DRAW_SENSOR",
        "OPENSLOSHD_RTX_CONTROL_PATH", "OPENSLOSHD_RTX_DRAW_SENSOR",
        "OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W",
        "OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM",
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        env_set(keys[i], NULL);
    }
    unsetenv("OPENSLOSHD_CONF");
}

static void test_config_defaults_and_validation(void)
{
    vslosh_cfg_t cfg;

    g_name = "config-defaults";

    clear_all_env();
    expect(vslosh_config_load(&cfg, NULL) == 0, "defaults load");
    expect(cfg.pol.mode == VSLOSH_MODE_CAP_HONORING, "default mode");
    expect(cfg.pol.budget_w == 1600, "default budget 1600");
    expect(cfg.pol.headroom_w == 50, "default headroom 50");
    expect(cfg.pol.rtx_cap_w == 0, "default rtx cap auto");
    expect(cfg.poll_ms == 1000, "default poll 1000ms");
    expect(cfg.pol.stale_ms == 5000, "default stale 5000ms");
    expect(cfg.pol.dyn_step_w == 25, "default step 25");
    expect(cfg.pol.dyn_hysteresis_w == 20, "default hysteresis 20");
    expect(cfg.pol.dyn_attack_alpha == 0.7, "default attack 0.7");
    expect(cfg.pol.dyn_release_alpha == 0.1, "default release 0.1");
    expect(!cfg.pol.allow_unbounded_psu, "default unbounded 0");
    expect(cfg.pol.passthrough_require_arm,
           "default passthrough require-arm 1");
    expect(cfg.pol.ext_psu_slot_reserve_w == 75u,
           "default external-PSU slot reserve 75W");
    expect(!cfg.pol.dry_run, "default dry-run 0");
    expect(strncmp(cfg.bus_name, "com.nvidia.PowerSloshing", 25) == 0,
           "default bus name");
    expect(strstr(cfg.gb_control_path, "ProcessorModule_0") != NULL,
           "default GB control path");
    expect(strstr(cfg.rtx_control_path, "RTX_0") != NULL,
           "default RTX control path");

    /* rejects: out-of-range, malformed, partial */
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", "99999");
    expect(vslosh_config_load(&cfg, NULL) != 0, "budget 99999 rejected");
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", "100");
    expect(vslosh_config_load(&cfg, NULL) != 0, "budget 100 rejected");
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", "-5");
    expect(vslosh_config_load(&cfg, NULL) != 0, "negative budget rejected");
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", "abc");
    expect(vslosh_config_load(&cfg, NULL) != 0, "non-numeric rejected");
    env_set("OPENSLOSHD_MODE", "turbo");
    expect(vslosh_config_load(&cfg, NULL) != 0, "unknown mode rejected");
    env_set("OPENSLOSHD_MODE", "dynamic");
    env_set("OPENSLOSHD_DYNAMIC_ATTACK_ALPHA", "1.5");
    expect(vslosh_config_load(&cfg, NULL) != 0, "alpha 1.5 rejected");
    env_set("OPENSLOSHD_DYNAMIC_ATTACK_ALPHA", "0");
    expect(vslosh_config_load(&cfg, NULL) != 0, "alpha 0 rejected");
    env_set("OPENSLOSHD_DYNAMIC_ATTACK_ALPHA", NULL);
    env_set("OPENSLOSHD_ALLOW_UNBOUNDED_PSU", "yes");
    expect(vslosh_config_load(&cfg, NULL) != 0, "non-01 bool rejected");
    env_set("OPENSLOSHD_ALLOW_UNBOUNDED_PSU", NULL);

    /* slot reserve: range [0,300], default 75. Clear the leftover junk
     * from the reject probes above first: the accept checks must test the
     * reserve in isolation, not the accumulated env. */
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", NULL);
    env_set("OPENSLOSHD_MODE", NULL);
    env_set("OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W", "301");
    expect(vslosh_config_load(&cfg, NULL) != 0, "slot reserve 301 rejected");
    env_set("OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W", "-1");
    expect(vslosh_config_load(&cfg, NULL) != 0, "negative slot reserve rejected");
    env_set("OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W", "0");
    expect(vslosh_config_load(&cfg, NULL) == 0, "slot reserve 0 accepted");
    expect(cfg.pol.ext_psu_slot_reserve_w == 0u, "slot reserve 0 stored");
    env_set("OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W", "300");
    expect(vslosh_config_load(&cfg, NULL) == 0, "slot reserve 300 accepted");
    expect(cfg.pol.ext_psu_slot_reserve_w == 300u, "slot reserve 300 stored");
    env_set("OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W", NULL);
    env_set("OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM", "2");
    expect(vslosh_config_load(&cfg, NULL) != 0, "require-arm 2 rejected");
    env_set("OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM", "true");
    expect(vslosh_config_load(&cfg, NULL) != 0, "require-arm true rejected");
    env_set("OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM", "0");
    expect(vslosh_config_load(&cfg, NULL) == 0, "require-arm 0 accepted");
    expect(!cfg.pol.passthrough_require_arm, "require-arm 0 stored");
    env_set("OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM", "1");
    expect(vslosh_config_load(&cfg, NULL) == 0, "require-arm 1 accepted");
    expect(cfg.pol.passthrough_require_arm, "require-arm 1 stored");
    env_set("OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM", NULL);
    env_set("OPENSLOSHD_MODE", NULL);
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", NULL);

    /* a rejected load must not leak partial values: reload defaults after
     * clearing env and confirm the good values are back */
    clear_all_env();
    expect(vslosh_config_load(&cfg, NULL) == 0, "defaults reload after clear");
    expect(cfg.pol.budget_w == 1600, "no partial leak after rejection");
    expect(cfg.pol.ext_psu_slot_reserve_w == 75u,
           "slot reserve restored to default after clear");

    /* accepts: in-range values */
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", "2200");
    env_set("OPENSLOSHD_MODE", "passthrough");
    env_set("OPENSLOSHD_ALLOW_UNBOUNDED_PSU", "1");
    expect(vslosh_config_load(&cfg, NULL) == 0, "in-range values accepted");
    expect(cfg.pol.budget_w == 2200, "budget 2200 accepted");
    expect(cfg.pol.mode == VSLOSH_MODE_PASSTHROUGH, "passthrough accepted");
    expect(cfg.pol.allow_unbounded_psu, "unbounded=1 accepted");
    env_set("OPENSLOSHD_MODE", "cap-honoring");
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", NULL);
    env_set("OPENSLOSHD_ALLOW_UNBOUNDED_PSU", NULL);
}

static void test_config_precedence_and_diff(void)
{
    vslosh_cfg_t a, b;
    char diff[512];
    char path[] = "/tmp/opensloshd-unit-conf-XXXXXX";

    g_name = "config-precedence";

    clear_all_env();
    expect(vslosh_config_load(&a, NULL) == 0, "baseline defaults");

    /* file provides a value, env overrides it */
    int fd = mkstemp(path);
    expect(fd >= 0, "mkstemp");
    if (fd < 0) {
        return;
    }
    dprintf(fd, "OPENSLOSHD_TOTAL_BUDGET_W=2000\n");
    close(fd);
    setenv("OPENSLOSHD_CONF", path, 1);
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", "3000");
    expect(vslosh_config_load(&b, NULL) == 0, "file+env load");
    expect(b.pol.budget_w == 3000, "env overrides file");
    env_set("OPENSLOSHD_TOTAL_BUDGET_W", NULL);
    expect(vslosh_config_load(&b, NULL) == 0, "file-only load");
    expect(b.pol.budget_w == 2000, "file value applies without env");

    /* diff names exactly what changed */
    vslosh_config_diff(&a, &b, diff, sizeof(diff));
    expect(strstr(diff, "budget_w 1600->2000") != NULL,
           "diff names the budget change");
    expect(vslosh_config_equal(&a, &b) == false, "configs differ");

    /* identical configs: no change */
    vslosh_config_diff(&a, &a, diff, sizeof(diff));
    expect(strcmp(diff, "no behavior change") == 0, "self-diff is a no-op");
    expect(vslosh_config_equal(&a, &a) == true, "self-compare equal");

    unlink(path);
    clear_all_env();
}

static void test_config_dynamic_crossvalidation(void)
{
    vslosh_cfg_t cfg;

    g_name = "config-dynamic-crosscheck";

    clear_all_env();
    env_set("OPENSLOSHD_MODE", "dynamic");
    env_set("OPENSLOSHD_DYNAMIC_STEP_W", "20");
    env_set("OPENSLOSHD_DYNAMIC_HYSTERESIS_W", "20");
    expect(vslosh_config_load(&cfg, NULL) != 0,
           "dynamic with step == hysteresis rejected (no recovery possible)");
    env_set("OPENSLOSHD_DYNAMIC_STEP_W", "25");
    expect(vslosh_config_load(&cfg, NULL) == 0,
           "dynamic with step > hysteresis accepted");
    env_set("OPENSLOSHD_MODE", NULL);
    env_set("OPENSLOSHD_DYNAMIC_STEP_W", NULL);
    env_set("OPENSLOSHD_DYNAMIC_HYSTERESIS_W", NULL);
    clear_all_env();
}

static void test_config_diff_alphas(void)
{
    vslosh_cfg_t a, b;
    char diff[512];

    g_name = "config-diff-alphas";

    clear_all_env();
    expect(vslosh_config_load(&a, NULL) == 0, "baseline for alpha diff");
    env_set("OPENSLOSHD_DYNAMIC_ATTACK_ALPHA", "0.9");
    env_set("OPENSLOSHD_DYNAMIC_RELEASE_ALPHA", "0.2");
    expect(vslosh_config_load(&b, NULL) == 0, "changed alphas load");
    vslosh_config_diff(&a, &b, diff, sizeof(diff));
    expect(strstr(diff, "dyn_alphas changed") != NULL,
           "diff names dynamic alpha changes");
    env_set("OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W", "300");
    expect(vslosh_config_load(&b, NULL) == 0, "changed reserve loads");
    vslosh_config_diff(&a, &b, diff, sizeof(diff));
    expect(strstr(diff, "ext_psu_slot_reserve_w 75->300") != NULL,
           "diff names the slot reserve change");
    env_set("OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM", "0");
    expect(vslosh_config_load(&b, NULL) == 0, "changed require-arm loads");
    expect(!vslosh_config_equal(&a, &b), "require-arm diff detected");
    vslosh_config_diff(&a, &b, diff, sizeof(diff));
    expect(strstr(diff, "passthrough_require_arm 1->0") != NULL,
           "diff names the require-arm change");
    clear_all_env();
}

static void test_async_status(void)
{
    char buf[32];
    char small[8];

    g_name = "async-status";

    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.Success") ==
               VSLOSH_ASYNC_SUCCESS,
           "Success classified as success");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.InProgress") ==
               VSLOSH_ASYNC_IN_PROGRESS,
           "InProgress classified as in-progress");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.WriteFailure") ==
               VSLOSH_ASYNC_FAILED,
           "WriteFailure classified as failed");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.InvalidArgument") ==
               VSLOSH_ASYNC_FAILED,
           "InvalidArgument classified as failed");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.InternalFailure") ==
               VSLOSH_ASYNC_FAILED,
           "InternalFailure classified as failed");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.Unavailable") ==
               VSLOSH_ASYNC_FAILED,
           "Unavailable classified as failed");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.Timeout") ==
               VSLOSH_ASYNC_FAILED,
           "Timeout classified as failed");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.UnsupportedRequest") ==
               VSLOSH_ASYNC_FAILED,
           "UnsupportedRequest classified as failed");
    expect(vslosh_async_classify_status(NULL) == VSLOSH_ASYNC_FAILED,
           "NULL classified as failed");
    expect(vslosh_async_classify_status("") == VSLOSH_ASYNC_FAILED,
           "empty string classified as failed");
    expect(vslosh_async_classify_status("Success") == VSLOSH_ASYNC_FAILED,
           "unqualified status rejected");
    expect(vslosh_async_classify_status(
               "com.nvidia.Async.Status.AsyncOperationStatus.SuccessX") ==
               VSLOSH_ASYNC_FAILED,
           "trailing suffix rejected");

    /* object path validation and bounded copy */
    expect(vslosh_async_copy_path("/com/nvidia/nsmd/AsyncOperation", buf,
                                  sizeof(buf)),
           "valid path copied");
    expect(strcmp(buf, "/com/nvidia/nsmd/AsyncOperation") == 0,
           "copied path matches source");
    expect(!vslosh_async_copy_path(NULL, buf, sizeof(buf)) && buf[0] == '\0',
           "NULL path rejected and buffer cleared");
    expect(!vslosh_async_copy_path("", buf, sizeof(buf)) && buf[0] == '\0',
           "empty path rejected");
    expect(!vslosh_async_copy_path("/", buf, sizeof(buf)) && buf[0] == '\0',
           "bare root path rejected");
    expect(!vslosh_async_copy_path("com/nvidia/nsmd/0", buf, sizeof(buf)) &&
               buf[0] == '\0',
           "relative path rejected");
    expect(vslosh_async_copy_path("/123456", small, sizeof(small)) &&
               strcmp(small, "/123456") == 0,
           "exact-fit path accepted");
    expect(!vslosh_async_copy_path("/1234567", small, sizeof(small)) &&
               small[0] == '\0',
           "truncating path rejected");
    expect(!vslosh_async_copy_path("/ok", NULL, 16), "NULL dst rejected");
    expect(!vslosh_async_copy_path("/ok", small, 0), "zero-size dst rejected");
}

int main(void)
{
    test_helpers();
    test_ema();
    test_backoff();
    test_config_defaults_and_validation();
    test_config_precedence_and_diff();
    test_config_dynamic_crossvalidation();
    test_config_diff_alphas();
    test_async_status();

    if (g_fails == 0) {
        printf("test_unit: PASS\n");
        return 0;
    }
    printf("test_unit: FAIL (%d)\n", g_fails);
    return 1;
}
