/*
 * opensloshd — config.c
 *
 * KEY=VALUE + environment configuration with strict validation. A load that
 * fails any check is rejected whole; the caller keeps the last good config.
 *
 * Clean-room: derived solely from the functional specification. MIT license.
 */
#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- strict scalar parsers */

static int parse_u32(const char *s, uint32_t *out)
{
    char *end;
    unsigned long v;

    if (s == NULL || *s == '\0' || *s == '-' || *s == '+' ||
        isspace((unsigned char)s[0])) {
        return -1;
    }
    errno = 0;
    v = strtoul(s, &end, 10);
    if (errno == ERANGE || end == s || *end != '\0' ||
        v > 0xFFFFFFFFUL) {
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_bool01(const char *s, bool *out)
{
    if (s == NULL) {
        return -1;
    }
    if (strcmp(s, "0") == 0) {
        *out = false;
        return 0;
    }
    if (strcmp(s, "1") == 0) {
        *out = true;
        return 0;
    }
    return -1;
}

static int parse_double_open01(const char *s, double *out)
{
    char *end;
    double v;

    if (s == NULL || *s == '\0') {
        return -1;
    }
    v = strtod(s, &end);
    if (end == s || *end != '\0') {
        return -1;
    }
    if (!(v > 0.0 && v < 1.0)) {
        return -1;
    }
    *out = v;
    return 0;
}

/* path-ish string: printable, no whitespace, fits the buffer */
static int parse_str(const char *s, char *buf, size_t bufsize)
{
    size_t n;

    if (s == NULL || *s == '\0') {
        return -1;
    }
    n = strlen(s);
    if (n == 0 || n >= bufsize) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c <= 0x20 || c >= 0x7f) {
            return -1;
        }
    }
    memcpy(buf, s, n + 1);
    return 0;
}

static void reject(vslosh_cfg_t *cfg, const char *key, const char *detail)
{
    snprintf(cfg->reject_key, sizeof(cfg->reject_key), "%s", key);
    snprintf(cfg->reject_detail, sizeof(cfg->reject_detail), "%s", detail);
}

static int u32_in_range(uint32_t v, uint32_t lo, uint32_t hi)
{
    return v >= lo && v <= hi;
}

/* ---- key application */

enum {
    K_MODE = 0, K_BUDGET, K_HEADROOM, K_RTXCAP, K_POLL, K_DYNHEAD, K_DYNSTEP,
    K_DYNHYST, K_ALPHA_ATT, K_ALPHA_REL, K_STALE, K_UNBOUNDED, K_DRYRUN,
    K_PSUPATH, K_BUSNAME, K_GBPATH, K_GBDRAW, K_RTXPATH, K_RTXDRAW,
    K_EXTRES, K_PASS_ARM, K_COUNT
};

static const char *KEY_NAMES[K_COUNT] = {
    "OPENSLOSHD_MODE",
    "OPENSLOSHD_TOTAL_BUDGET_W",
    "OPENSLOSHD_BASE_HEADROOM_W",
    "OPENSLOSHD_RTX_CAP_W",
    "OPENSLOSHD_POLL_MS",
    "OPENSLOSHD_DYNAMIC_HEADROOM_W",
    "OPENSLOSHD_DYNAMIC_STEP_W",
    "OPENSLOSHD_DYNAMIC_HYSTERESIS_W",
    "OPENSLOSHD_DYNAMIC_ATTACK_ALPHA",
    "OPENSLOSHD_DYNAMIC_RELEASE_ALPHA",
    "OPENSLOSHD_TELEMETRY_STALE_MS",
    "OPENSLOSHD_ALLOW_UNBOUNDED_PSU",
    "OPENSLOSHD_DRY_RUN",
    "OPENSLOSHD_PSU_HWMON_PATH",
    "OPENSLOSHD_BUS_NAME",
    "OPENSLOSHD_GB_CONTROL_PATH",
    "OPENSLOSHD_GB_DRAW_SENSOR",
    "OPENSLOSHD_RTX_CONTROL_PATH",
    "OPENSLOSHD_RTX_DRAW_SENSOR",
    "OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W",
    "OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM",
};

static int apply_key(vslosh_cfg_t *cfg, int k, const char *value)
{
    uint32_t u;
    double d;
    bool b;

    switch (k) {
    case K_MODE:
        if (strcmp(value, "cap-honoring") == 0) {
            cfg->pol.mode = VSLOSH_MODE_CAP_HONORING;
        } else if (strcmp(value, "dynamic") == 0) {
            cfg->pol.mode = VSLOSH_MODE_DYNAMIC;
        } else if (strcmp(value, "static") == 0) {
            cfg->pol.mode = VSLOSH_MODE_STATIC;
        } else if (strcmp(value, "passthrough") == 0) {
            cfg->pol.mode = VSLOSH_MODE_PASSTHROUGH;
        } else {
            reject(cfg, KEY_NAMES[k], "unknown mode");
            return -1;
        }
        return 0;
    case K_BUDGET:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 200u, 10000u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [200,10000]");
            return -1;
        }
        cfg->pol.budget_w = u;
        return 0;
    case K_HEADROOM:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 0u, 500u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [0,500]");
            return -1;
        }
        cfg->pol.headroom_w = u;
        return 0;
    case K_RTXCAP:
        if (strcmp(value, "auto") == 0) {
            cfg->pol.rtx_cap_w = 0;
            return 0;
        }
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 50u, 1000u)) {
            reject(cfg, KEY_NAMES[k], "expected 'auto' or integer in [50,1000]");
            return -1;
        }
        cfg->pol.rtx_cap_w = u;
        return 0;
    case K_POLL:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 250u, 10000u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [250,10000]");
            return -1;
        }
        cfg->poll_ms = u;
        return 0;
    case K_DYNHEAD:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 0u, 500u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [0,500]");
            return -1;
        }
        cfg->pol.dyn_headroom_w = u;
        return 0;
    case K_DYNSTEP:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 1u, 200u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [1,200]");
            return -1;
        }
        cfg->pol.dyn_step_w = u;
        return 0;
    case K_DYNHYST:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 0u, 200u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [0,200]");
            return -1;
        }
        cfg->pol.dyn_hysteresis_w = u;
        return 0;
    case K_ALPHA_ATT:
        if (parse_double_open01(value, &d) != 0) {
            reject(cfg, KEY_NAMES[k], "expected real in (0,1)");
            return -1;
        }
        cfg->pol.dyn_attack_alpha = d;
        return 0;
    case K_ALPHA_REL:
        if (parse_double_open01(value, &d) != 0) {
            reject(cfg, KEY_NAMES[k], "expected real in (0,1)");
            return -1;
        }
        cfg->pol.dyn_release_alpha = d;
        return 0;
    case K_STALE:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 1000u, 600000u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [1000,600000]");
            return -1;
        }
        cfg->pol.stale_ms = u;
        return 0;
    case K_UNBOUNDED:
        if (parse_bool01(value, &b) != 0) {
            reject(cfg, KEY_NAMES[k], "expected 0 or 1");
            return -1;
        }
        cfg->pol.allow_unbounded_psu = b;
        return 0;
    case K_PASS_ARM:
        if (parse_bool01(value, &b) != 0) {
            reject(cfg, KEY_NAMES[k], "expected 0 or 1");
            return -1;
        }
        cfg->pol.passthrough_require_arm = b;
        return 0;
    case K_DRYRUN:
        if (parse_bool01(value, &b) != 0) {
            reject(cfg, KEY_NAMES[k], "expected 0 or 1");
            return -1;
        }
        cfg->pol.dry_run = b;
        return 0;
    case K_PSUPATH:
        if (value[0] == '\0') {
            /* empty disables the PSU hwmon input */
            cfg->psu_hwmon_path[0] = '\0';
            cfg->have_psu_hwmon_path = false;
            return 0;
        }
        if (parse_str(value, cfg->psu_hwmon_path,
                      sizeof(cfg->psu_hwmon_path)) != 0) {
            reject(cfg, KEY_NAMES[k], "expected a printable path");
            return -1;
        }
        cfg->have_psu_hwmon_path = true;
        return 0;
    case K_BUSNAME:
        if (parse_str(value, cfg->bus_name, sizeof(cfg->bus_name)) != 0) {
            reject(cfg, KEY_NAMES[k], "expected a printable bus name");
            return -1;
        }
        return 0;
    case K_GBPATH:
        if (parse_str(value, cfg->gb_control_path,
                      sizeof(cfg->gb_control_path)) != 0) {
            reject(cfg, KEY_NAMES[k], "expected a printable object path");
            return -1;
        }
        return 0;
    case K_GBDRAW:
        if (value[0] == '\0') {
            /* empty disables the module draw sensor */
            cfg->gb_draw_sensor[0] = '\0';
            return 0;
        }
        if (parse_str(value, cfg->gb_draw_sensor,
                      sizeof(cfg->gb_draw_sensor)) != 0) {
            reject(cfg, KEY_NAMES[k], "expected a printable sensor name");
            return -1;
        }
        return 0;
    case K_RTXPATH:
        if (parse_str(value, cfg->rtx_control_path,
                      sizeof(cfg->rtx_control_path)) != 0) {
            reject(cfg, KEY_NAMES[k], "expected a printable object path");
            return -1;
        }
        return 0;
    case K_EXTRES:
        if (parse_u32(value, &u) != 0 ||
            !u32_in_range(u, 0u, 300u)) {
            reject(cfg, KEY_NAMES[k], "expected integer in [0,300]");
            return -1;
        }
        cfg->pol.ext_psu_slot_reserve_w = u;
        return 0;
    case K_RTXDRAW:
        if (value[0] == '\0') {
            /* empty disables the RTX draw sensor */
            cfg->rtx_draw_sensor[0] = '\0';
            return 0;
        }
        if (parse_str(value, cfg->rtx_draw_sensor,
                      sizeof(cfg->rtx_draw_sensor)) != 0) {
            reject(cfg, KEY_NAMES[k], "expected a printable sensor name");
            return -1;
        }
        return 0;
    default:
        return -1;
    }
}

static int key_index(const char *name)
{
    for (int i = 0; i < K_COUNT; i++) {
        if (strcmp(name, KEY_NAMES[i]) == 0) {
            return i;
        }
    }
    return -1;
}

/* strip optional matching quotes around a value */
static const char *unquote(const char *v, char *scratch, size_t n)
{
    size_t len;

    if (v == NULL) {
        return NULL;
    }
    len = strlen(v);
    if (len >= 2 && ((v[0] == '"' && v[len - 1] == '"') ||
                     (v[0] == '\'' && v[len - 1] == '\''))) {
        if (len - 2 >= n) {
            return NULL;
        }
        memcpy(scratch, v + 1, len - 2);
        scratch[len - 2] = '\0';
        return scratch;
    }
    return v;
}

/* apply one KEY=VALUE source line; returns 0 ok, -1 reject, 1 ignore */
static int apply_line(vslosh_cfg_t *cfg, const char *line)
{
    char work[1024];
    char key[128];
    char scratch[512];
    const char *eq, *val;
    char *w;
    size_t n, klen;
    int k;

    w = work;
    while (*line == ' ' || *line == '\t') {
        line++;
    }
    if (*line == '\0' || *line == '#') {
        return 1; /* blank or comment */
    }
    n = strlen(line);
    if (n >= sizeof(work)) {
        return 1; /* overlong lines are ignored */
    }
    memcpy(work, line, n + 1);

    /* strip trailing whitespace, inline comments (a '#' at line start or
     * preceded by whitespace), then trailing whitespace again */
    n = strlen(w);
    while (n > 0 && isspace((unsigned char)w[n - 1])) {
        w[--n] = '\0';
    }
    for (size_t i = 0; i < n; i++) {
        if (w[i] == '#' &&
            (i == 0 || isspace((unsigned char)w[i - 1]))) {
            w[i] = '\0';
            break;
        }
    }
    n = strlen(w);
    while (n > 0 && isspace((unsigned char)w[n - 1])) {
        w[--n] = '\0';
    }
    if (n == 0) {
        return 1;
    }

    eq = strchr(w, '=');
    if (eq == NULL || eq == w) {
        return 1; /* not KEY=VALUE; ignore */
    }
    klen = (size_t)(eq - w);
    if (klen >= sizeof(key)) {
        return 1;
    }
    memcpy(key, w, klen);
    key[klen] = '\0';
    val = unquote(eq + 1, scratch, sizeof(scratch));
    k = key_index(key);
    if (k < 0) {
        return 1; /* unknown keys are ignored, not fatal */
    }
    return apply_key(cfg, k, val);
}

/* ---- defaults */

void vslosh_config_defaults(vslosh_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));

    cfg->pol.mode = VSLOSH_MODE_CAP_HONORING;
    cfg->pol.budget_w = 1600u;
    cfg->pol.headroom_w = 50u;
    cfg->pol.rtx_cap_w = 0; /* auto */
    cfg->pol.stale_ms = 5000u;
    cfg->pol.dyn_headroom_w = 150u;
    cfg->pol.dyn_step_w = 25u;
    cfg->pol.dyn_hysteresis_w = 20u;
    cfg->pol.dyn_attack_alpha = 0.7;
    cfg->pol.dyn_release_alpha = 0.1;
    cfg->pol.allow_unbounded_psu = false;
    cfg->pol.passthrough_require_arm = true;
    cfg->pol.ext_psu_slot_reserve_w = 75u;
    cfg->pol.dry_run = false;

    cfg->poll_ms = 1000u;

    snprintf(cfg->bus_name, sizeof(cfg->bus_name), "com.nvidia.PowerSloshing");
    snprintf(cfg->gb_control_path, sizeof(cfg->gb_control_path),
             "/xyz/openbmc_project/inventory/system/chassis/power/control/"
             "ProcessorModule_0");
    snprintf(cfg->gb_draw_sensor, sizeof(cfg->gb_draw_sensor),
             "Chassis_0_TotalModule_Power_0");
    snprintf(cfg->rtx_control_path, sizeof(cfg->rtx_control_path),
             "/xyz/openbmc_project/control/power/RTX_0");
    snprintf(cfg->rtx_draw_sensor, sizeof(cfg->rtx_draw_sensor), "RTX_0_Power");
    cfg->psu_hwmon_path[0] = '\0';
    cfg->have_psu_hwmon_path = false;

    snprintf(cfg->conf_path, sizeof(cfg->conf_path), VSLOSH_CONF_PATH_DEFAULT);
}

/* ---- load from file, then environment */

static int load_file(vslosh_cfg_t *cfg, const char *path)
{
    FILE *f;
    char line[1024];
    int rc = 0;

    f = fopen(path, "r");
    if (f == NULL) {
        return 0; /* missing file is fine: defaults + env still apply */
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        size_t n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[--n] = '\0';
        }
        rc = apply_line(cfg, line);
        if (rc < 0) {
            break;
        }
    }
    fclose(f);
    return rc;
}

static int load_env(vslosh_cfg_t *cfg)
{
    int rc = 0;

    for (int i = 0; i < K_COUNT; i++) {
        const char *v = getenv(KEY_NAMES[i]);
        if (v != NULL) {
            rc = apply_key(cfg, i, v);
            if (rc < 0) {
                break;
            }
        }
    }
    return rc;
}

static int validate_all(vslosh_cfg_t *cfg)
{
    if (!u32_in_range(cfg->pol.budget_w, 200u, 10000u) ||
        !u32_in_range(cfg->pol.headroom_w, 0u, 500u) ||
        !u32_in_range(cfg->poll_ms, 250u, 10000u) ||
        !u32_in_range(cfg->pol.dyn_headroom_w, 0u, 500u) ||
        !u32_in_range(cfg->pol.dyn_step_w, 1u, 200u) ||
        !u32_in_range(cfg->pol.dyn_hysteresis_w, 0u, 200u) ||
        !u32_in_range(cfg->pol.ext_psu_slot_reserve_w, 0u, 300u) ||
        !u32_in_range(cfg->pol.stale_ms, 1000u, 600000u) ||
        cfg->pol.rtx_cap_w > 1000u ||
        !(cfg->pol.dyn_attack_alpha > 0.0 && cfg->pol.dyn_attack_alpha < 1.0) ||
        !(cfg->pol.dyn_release_alpha > 0.0 && cfg->pol.dyn_release_alpha < 1.0) ||
        cfg->bus_name[0] == '\0' ||
        cfg->gb_control_path[0] == '\0' ||
        cfg->rtx_control_path[0] == '\0' ||
        (cfg->pol.mode == VSLOSH_MODE_DYNAMIC &&
         cfg->pol.dyn_step_w <= cfg->pol.dyn_hysteresis_w)) {
        reject(cfg, "<final-validation>", "configuration failed validation");
        return -1;
    }
    return 0;
}

int vslosh_config_load(vslosh_cfg_t *cfg, const char *conf_path_override)
{
    const char *env_path;
    int rc;

    vslosh_config_defaults(cfg);

    env_path = getenv(VSLOSH_CONF_PATH_ENV);
    if (conf_path_override != NULL) {
        snprintf(cfg->conf_path, sizeof(cfg->conf_path), "%s",
                 conf_path_override);
    } else if (env_path != NULL && *env_path != '\0') {
        snprintf(cfg->conf_path, sizeof(cfg->conf_path), "%s", env_path);
    }

    rc = load_file(cfg, cfg->conf_path);
    if (rc == 0) {
        rc = load_env(cfg);
    }
    if (rc == 0) {
        rc = validate_all(cfg);
    }
    return rc;
}

/* ---- diff for the SIGHUP log */

bool vslosh_config_equal(const vslosh_cfg_t *a, const vslosh_cfg_t *b)
{
    if (a->pol.mode != b->pol.mode ||
        a->pol.budget_w != b->pol.budget_w ||
        a->pol.headroom_w != b->pol.headroom_w ||
        a->pol.rtx_cap_w != b->pol.rtx_cap_w ||
        a->poll_ms != b->poll_ms ||
        a->pol.dyn_headroom_w != b->pol.dyn_headroom_w ||
        a->pol.dyn_step_w != b->pol.dyn_step_w ||
        a->pol.dyn_hysteresis_w != b->pol.dyn_hysteresis_w ||
        a->pol.dyn_attack_alpha != b->pol.dyn_attack_alpha ||
        a->pol.dyn_release_alpha != b->pol.dyn_release_alpha ||
        a->pol.stale_ms != b->pol.stale_ms ||
        a->pol.allow_unbounded_psu != b->pol.allow_unbounded_psu ||
        a->pol.passthrough_require_arm != b->pol.passthrough_require_arm ||
        a->pol.ext_psu_slot_reserve_w != b->pol.ext_psu_slot_reserve_w ||
        a->pol.dry_run != b->pol.dry_run ||
        strcmp(a->bus_name, b->bus_name) != 0 ||
        strcmp(a->gb_control_path, b->gb_control_path) != 0 ||
        strcmp(a->gb_draw_sensor, b->gb_draw_sensor) != 0 ||
        strcmp(a->rtx_control_path, b->rtx_control_path) != 0 ||
        strcmp(a->rtx_draw_sensor, b->rtx_draw_sensor) != 0 ||
        strcmp(a->psu_hwmon_path, b->psu_hwmon_path) != 0) {
        return false;
    }
    return true;
}

const char *vslosh_config_diff(const vslosh_cfg_t *old,
                              const vslosh_cfg_t *newc, char *buf,
                              size_t bufsize)
{
    size_t used = 0;
    int n;

    buf[0] = '\0';
#define DIFF_U32(label, field)                                                 \
    do {                                                                      \
        if (old->field != newc->field) {                                       \
            n = snprintf(buf + used, bufsize - used, "%s%s %lu->%lu",          \
                         used ? "; " : "", label,                              \
                         (unsigned long)old->field,                            \
                         (unsigned long)newc->field);                          \
            if (n > 0 && (size_t)n < bufsize - used) {                        \
                used += (size_t)n;                                            \
            }                                                                 \
        }                                                                     \
    } while (0)
#define DIFF_STR(label, field)                                                 \
    do {                                                                      \
        if (strcmp(old->field, newc->field) != 0) {                            \
            n = snprintf(buf + used, bufsize - used, "%s%s changed",           \
                         used ? "; " : "", label);                             \
            if (n > 0 && (size_t)n < bufsize - used) {                        \
                used += (size_t)n;                                            \
            }                                                                 \
        }                                                                     \
    } while (0)

    DIFF_U32("budget_w", pol.budget_w);
    DIFF_U32("headroom_w", pol.headroom_w);
    DIFF_U32("rtx_cap_w", pol.rtx_cap_w);
    DIFF_U32("poll_ms", poll_ms);
    DIFF_U32("dyn_headroom_w", pol.dyn_headroom_w);
    DIFF_U32("dyn_step_w", pol.dyn_step_w);
    DIFF_U32("dyn_hysteresis_w", pol.dyn_hysteresis_w);
    DIFF_U32("stale_ms", pol.stale_ms);
    if (old->pol.dyn_attack_alpha != newc->pol.dyn_attack_alpha ||
        old->pol.dyn_release_alpha != newc->pol.dyn_release_alpha) {
        n = snprintf(buf + used, bufsize - used, "%sdyn_alphas changed",
                     used ? "; " : "");
        if (n > 0 && (size_t)n < bufsize - used) {
            used += (size_t)n;
        }
    }
    DIFF_STR("bus_name", bus_name);
    DIFF_STR("gb_control_path", gb_control_path);
    DIFF_STR("gb_draw_sensor", gb_draw_sensor);
    DIFF_STR("rtx_control_path", rtx_control_path);
    DIFF_STR("rtx_draw_sensor", rtx_draw_sensor);
    DIFF_STR("psu_hwmon_path", psu_hwmon_path);
    if (old->pol.mode != newc->pol.mode) {
        n = snprintf(buf + used, bufsize - used, "%smode %s->%s",
                     used ? "; " : "", vslosh_mode_str(old->pol.mode),
                     vslosh_mode_str(newc->pol.mode));
        if (n > 0 && (size_t)n < bufsize - used) {
            used += (size_t)n;
        }
    }
    DIFF_U32("ext_psu_slot_reserve_w", pol.ext_psu_slot_reserve_w);
    if (old->pol.allow_unbounded_psu != newc->pol.allow_unbounded_psu) {
        n = snprintf(buf + used, bufsize - used, "%sallow_unbounded_psu %d->%d",
                     used ? "; " : "", old->pol.allow_unbounded_psu ? 1 : 0,
                     newc->pol.allow_unbounded_psu ? 1 : 0);
        if (n > 0 && (size_t)n < bufsize - used) {
            used += (size_t)n;
        }
    }
    if (old->pol.passthrough_require_arm != newc->pol.passthrough_require_arm) {
        n = snprintf(buf + used, bufsize - used,
                     "%spassthrough_require_arm %d->%d",
                     used ? "; " : "",
                     old->pol.passthrough_require_arm ? 1 : 0,
                     newc->pol.passthrough_require_arm ? 1 : 0);
        if (n > 0 && (size_t)n < bufsize - used) {
            used += (size_t)n;
        }
    }
    if (old->pol.dry_run != newc->pol.dry_run) {
        n = snprintf(buf + used, bufsize - used, "%sdry_run %d->%d",
                     used ? "; " : "", old->pol.dry_run ? 1 : 0,
                     newc->pol.dry_run ? 1 : 0);
        if (n > 0 && (size_t)n < bufsize - used) {
            used += (size_t)n;
        }
    }
    if (used == 0) {
        snprintf(buf, bufsize, "no behavior change");
    }
#undef DIFF_U32
#undef DIFF_STR
    return buf;
}
