/*
 * opensloshd — tests/harness.h
 *
 * Scenario driver: wraps the real mock backend, config loader, policy and
 * executor, with a fake clock and full log capture, so every scenario test
 * exercises the production decision path exactly as main.c does.
 */
#ifndef VSLOSH_TEST_HARNESS_H
#define VSLOSH_TEST_HARNESS_H

#include <stdbool.h>
#include <stdint.h>

#include "../src/backend_mock.h"
#include "../src/config.h"
#include "../src/executor.h"

typedef struct {
    vslosh_mock_t mock;
    vslosh_backend_t *backend;
    vslosh_cfg_t cfg;
    vslosh_executor_t ex;
    char conf_path[256];
    uint64_t clock_ms;
    int reload_result;

    char logs[1024][224];
    int n_logs;
} harness_t;

/* conf_lines: KEY=VALUE text for the config file, or NULL for defaults. */
harness_t *harness_new(const char *conf_lines);
void harness_free(harness_t *h);

/* Run n ticks; the fake clock advances cfg.poll_ms per tick. */
void harness_tick(harness_t *h, int n);

/* Rewrite the config file and run the production SIGHUP decision. */
void harness_reload(harness_t *h, const char *conf_lines);

/* Invoke the production in-memory passthrough arm/disarm handler. */
int harness_set_passthrough_armed(harness_t *h, bool armed);
bool harness_passthrough_armed(const harness_t *h);

/* device scripting */
void h_set_gb(harness_t *h, bool present, uint32_t min_w, uint32_t max_w,
              uint32_t enforced_w);
void h_set_rtx(harness_t *h, bool present, uint32_t min_w, uint32_t max_w,
               uint32_t user_cap_w);
void h_set_gb_draw(harness_t *h, bool valid, uint32_t watts);
void h_set_rtx_draw(harness_t *h, bool valid, uint32_t watts);
void h_set_psu(harness_t *h, bool valid, uint32_t watts);
void h_fail_writes(harness_t *h, int dev, int n);

/* assertions */
int h_writes(harness_t *h, int dev);
/* seq[i] = the i-th recorded attempt across both devices, in order:
 * returns 0 and fills dev/watts when in range, -1 otherwise. */
int h_write_seq(harness_t *h, int idx, int *dev, uint32_t *watts);
uint32_t h_last_write(harness_t *h, int dev);
uint32_t h_applied(harness_t *h, int dev);
const vslosh_output_t *h_out(harness_t *h);
bool h_log_has(harness_t *h, const char *substr);
int h_log_count(harness_t *h);

/* failure-counting expects: h_expect records a failure and continues */
void h_expect(bool cond, const char *fmt, ...);
int h_fail_count(void);
void h_reset_fail_count(void);
void h_dump_logs(harness_t *h);
void h_set_name(const char *name);
const char *h_name(void);

#endif /* VSLOSH_TEST_HARNESS_H */
