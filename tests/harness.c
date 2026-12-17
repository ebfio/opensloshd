/*
 * opensloshd — tests/harness.c
 */
#include "harness.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char g_test_name[128];
static int g_fail_count;

const char *h_name(void)
{
    return g_test_name;
}

void h_expect(bool cond, const char *fmt, ...)
{
    va_list ap;

    if (cond) {
        return;
    }
    g_fail_count++;
    fprintf(stderr, "FAIL [%s]: ", g_test_name);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
}

int h_fail_count(void)
{
    return g_fail_count;
}

void h_reset_fail_count(void)
{
    g_fail_count = 0;
}

void h_dump_logs(harness_t *h)
{
    fprintf(stderr, "--- logs for %s ---\n", g_test_name);
    for (int i = 0; i < h->n_logs; i++) {
        fprintf(stderr, "  [%d] %s\n", i, h->logs[i]);
    }
    fprintf(stderr, "--- end logs ---\n");
}

static void log_capture(void *ctx, const char *line)
{
    harness_t *h = (harness_t *)ctx;

    if (h->n_logs >= 1024) {
        return;
    }
    snprintf(h->logs[h->n_logs], 224, "%s", line);
    h->n_logs++;
}

static void write_conf_file(harness_t *h, const char *content)
{
    FILE *f;

    if (content == NULL) {
        return;
    }
    f = fopen(h->conf_path, "w");
    if (f == NULL) {
        return;
    }
    fputs(content, f);
    fclose(f);
}

harness_t *harness_new(const char *conf_lines)
{
    harness_t *h;

    h = calloc(1, sizeof(*h));
    if (h == NULL) {
        return NULL;
    }

    snprintf(h->conf_path, sizeof(h->conf_path),
             "/tmp/opensloshd-test-conf-%d", (int)getpid());
    write_conf_file(h, conf_lines);
    setenv("OPENSLOSHD_CONF", h->conf_path, 1);

    if (vslosh_config_load(&h->cfg, NULL) != 0) {
        fprintf(stderr, "harness: config rejected at load (key %s: %s)\n",
                h->cfg.reject_key, h->cfg.reject_detail);
        unlink(h->conf_path);
        free(h);
        return NULL;
    }

    h->backend = vslosh_backend_mock_new(&h->mock);
    vslosh_executor_init(&h->ex, h->backend, &h->cfg, false, log_capture, h);
    return h;
}

void harness_free(harness_t *h)
{
    if (h == NULL) {
        return;
    }
    unlink(h->conf_path);
    free(h);
}

void harness_tick(harness_t *h, int n)
{
    for (int i = 0; i < n; i++) {
        h->clock_ms += h->cfg.poll_ms;
        h->mock.clock_ms = h->clock_ms;
        (void)vslosh_executor_tick(&h->ex);
    }
}

void harness_reload(harness_t *h, const char *conf_lines)
{
    write_conf_file(h, conf_lines);
    h->reload_result = vslosh_executor_reload(&h->ex, NULL);
}

int harness_set_passthrough_armed(harness_t *h, bool armed)
{
    return vslosh_executor_set_passthrough_armed(&h->ex, armed);
}

bool harness_passthrough_armed(const harness_t *h)
{
    return vslosh_executor_passthrough_armed(&h->ex);
}

void h_set_gb(harness_t *h, bool present, uint32_t min_w, uint32_t max_w,
             uint32_t enforced_w)
{
    h->mock.present[VSLOSH_DEV_GB] = present;
    h->mock.min[VSLOSH_DEV_GB] = min_w;
    h->mock.max[VSLOSH_DEV_GB] = max_w;
    h->mock.enforced[VSLOSH_DEV_GB] = enforced_w;
}

void h_set_rtx(harness_t *h, bool present, uint32_t min_w, uint32_t max_w,
              uint32_t user_cap_w)
{
    h->mock.present[VSLOSH_DEV_RTX] = present;
    h->mock.min[VSLOSH_DEV_RTX] = min_w;
    h->mock.max[VSLOSH_DEV_RTX] = max_w;
    /* the user cap read is the enforcement-layer readback */
    h->mock.enforced[VSLOSH_DEV_RTX] = user_cap_w;
}

void h_set_gb_draw(harness_t *h, bool valid, uint32_t watts)
{
    h->mock.draw_valid[VSLOSH_DEV_GB] = valid;
    h->mock.draw[VSLOSH_DEV_GB] = watts;
}

void h_set_rtx_draw(harness_t *h, bool valid, uint32_t watts)
{
    h->mock.draw_valid[VSLOSH_DEV_RTX] = valid;
    h->mock.draw[VSLOSH_DEV_RTX] = watts;
}

void h_set_psu(harness_t *h, bool valid, uint32_t watts)
{
    h->mock.psu_valid = valid;
    h->mock.psu_w = watts;
}

void h_fail_writes(harness_t *h, int dev, int n)
{
    h->mock.write_result[dev] = VSLOSH_BACKEND_ERROR;
    h->mock.fail_next[dev] = n;
}

int h_writes(harness_t *h, int dev)
{
    return vslosh_mock_write_count(&h->mock, dev);
}

int h_write_seq(harness_t *h, int idx, int *dev, uint32_t *watts)
{
    if (idx < 0 || (size_t)idx >= h->mock.n_writes) {
        return -1;
    }
    *dev = h->mock.writes[idx].dev;
    *watts = h->mock.writes[idx].watts;
    return 0;
}

uint32_t h_last_write(harness_t *h, int dev)
{
    return vslosh_mock_last_write(&h->mock, dev);
}

uint32_t h_applied(harness_t *h, int dev)
{
    return h->ex.state.applied_w[dev];
}

const vslosh_output_t *h_out(harness_t *h)
{
    return vslosh_executor_output(&h->ex);
}

bool h_log_has(harness_t *h, const char *substr)
{
    for (int i = 0; i < h->n_logs; i++) {
        if (strstr(h->logs[i], substr) != NULL) {
            return true;
        }
    }
    return false;
}

int h_log_count(harness_t *h)
{
    return h->n_logs;
}

/* set the active test name for failure reporting */
void h_set_name(const char *name)
{
    snprintf(g_test_name, sizeof(g_test_name), "%s", name);
}
