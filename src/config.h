/*
 * opensloshd — config.h
 *
 * Configuration loader/validator. Sources, lowest to highest precedence:
 * built-in defaults, the KEY=VALUE config file, the environment, then CLI
 * flags (handled in main.c). Every load is fully validated; a rejected load
 * leaves the previous configuration untouched.
 */
#ifndef VSLOSH_CONFIG_H
#define VSLOSH_CONFIG_H

#include "policy.h"

#define VSLOSH_CONF_PATH_DEFAULT "/etc/default/opensloshd"
#define VSLOSH_CONF_PATH_ENV    "OPENSLOSHD_CONF"

typedef struct {
    vslosh_config_t pol;   /* policy view (first member) */

    uint32_t poll_ms;

    char bus_name[128];
    char gb_control_path[256];
    char gb_draw_sensor[128];
    char rtx_control_path[256];
    char rtx_draw_sensor[128];
    char psu_hwmon_path[256];
    bool   have_psu_hwmon_path;

    char conf_path[256];

    /* diagnostics from the last load attempt */
    char   reject_key[64];  /* offending key when vslosh_config_load fails */
    char   reject_detail[128];
} vslosh_cfg_t;

/* Fill cfg with defaults (no file/env reads). */
void vslosh_config_defaults(vslosh_cfg_t *cfg);

/*
 * Load defaults -> file -> environment, then validate everything.
 * Returns 0 on success. On failure returns -1, fills cfg->reject_key and
 * cfg->reject_detail, and the caller must keep its previous configuration.
 * conf_path_override: CLI --config path, or NULL.
 */
int vslosh_config_load(vslosh_cfg_t *cfg, const char *conf_path_override);

/*
 * One-line human diff of two configs for the SIGHUP reload log.
 * Writes into buf; returns buf.
 */
const char *vslosh_config_diff(const vslosh_cfg_t *old,
                              const vslosh_cfg_t *newc, char *buf,
                              size_t bufsize);

/* True when the two configs differ in any behavior-relevant field. */
bool vslosh_config_equal(const vslosh_cfg_t *a, const vslosh_cfg_t *b);

#endif /* VSLOSH_CONFIG_H */
