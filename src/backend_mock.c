/*
 * opensloshd — backend_mock.c
 *
 * In-memory scripted backend for host tests. Models the hardware truth the
 * executor would touch on a real BMC: cap writes land in `enforced[]` only
 * on success, reads reflect `enforced[]`, writes can be scripted to fail
 * N consecutive times, and every attempt is recorded for assertions.
 */
#include "backend_mock.h"

#include <string.h>
#include <time.h>

static int mock_get_caps(void *ctx, int dev, bool *present, uint32_t *min_w,
                         uint32_t *max_w, uint32_t *enforced_w)
{
    vslosh_mock_t *m = (vslosh_mock_t *)ctx;

    if (dev < 0 || dev >= VSLOSH_DEV_COUNT) {
        return VSLOSH_BACKEND_ERROR;
    }
    *present = m->present[dev];
    *min_w = m->min[dev];
    *max_w = m->max[dev];
    *enforced_w = m->enforced[dev];
    return VSLOSH_BACKEND_OK;
}

static int mock_get_draw(void *ctx, int dev, bool *valid, uint32_t *watts)
{
    vslosh_mock_t *m = (vslosh_mock_t *)ctx;

    if (dev < 0 || dev >= VSLOSH_DEV_COUNT) {
        return VSLOSH_BACKEND_ERROR;
    }
    *valid = m->draw_valid[dev];
    *watts = m->draw[dev];
    return VSLOSH_BACKEND_OK;
}

static int mock_get_psu_budget(void *ctx, bool *valid, uint32_t *watts)
{
    vslosh_mock_t *m = (vslosh_mock_t *)ctx;

    *valid = m->psu_valid;
    *watts = m->psu_w;
    return VSLOSH_BACKEND_OK;
}

static int mock_write_cap(void *ctx, int dev, uint32_t watts)
{
    vslosh_mock_t *m = (vslosh_mock_t *)ctx;

    if (dev < 0 || dev >= VSLOSH_DEV_COUNT) {
        return VSLOSH_BACKEND_ERROR;
    }
    /* record every attempt */
    if (m->n_writes < VSLOSH_MOCK_MAX_WRITES) {
        m->writes[m->n_writes].dev = dev;
        m->writes[m->n_writes].watts = watts;
        m->writes[m->n_writes].result = m->write_result[dev];
        m->writes[m->n_writes].at_ms = m->clock_ms;
        m->n_writes++;
    }
    if (m->write_result[dev] != VSLOSH_BACKEND_OK) {
        if (m->fail_next[dev] > 0) {
            m->fail_next[dev]--;
            if (m->fail_next[dev] == 0) {
                m->write_result[dev] = VSLOSH_BACKEND_OK;
            }
        }
        return m->write_result[dev] == VSLOSH_BACKEND_DENIED
                   ? VSLOSH_BACKEND_DENIED
                   : VSLOSH_BACKEND_ERROR;
    }
    /* success: the hardware now enforces the written cap */
    m->enforced[dev] = watts;
    return VSLOSH_BACKEND_OK;
}

static uint64_t mock_now_ms(void *ctx)
{
    vslosh_mock_t *m = (vslosh_mock_t *)ctx;
    struct timespec ts;

    /* CLI mode (the host opensloshd-mock binary) reads the real
     * monotonic clock so --dry-run ticks advance like the live daemon;
     * harness-created instances never set cli_mode and keep the
     * deterministic fake clock. */
    if (m->cli_mode && clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000ULL +
               (uint64_t)ts.tv_nsec / 1000000ULL;
    }
    return m->clock_ms;
}

static void mock_destroy(void *ctx)
{
    (void)ctx;
}

vslosh_backend_t *vslosh_backend_mock_new(vslosh_mock_t *m)
{
    memset(m, 0, sizeof(*m));
    m->backend.name = "mock";
    m->backend.ctx = m;
    m->backend.get_caps = mock_get_caps;
    m->backend.get_draw = mock_get_draw;
    m->backend.get_psu_budget = mock_get_psu_budget;
    m->backend.write_cap = mock_write_cap;
    m->backend.now_ms = mock_now_ms;
    m->backend.destroy = mock_destroy;
    return &m->backend;
}

static vslosh_mock_t g_mock_main;

vslosh_backend_t *vslosh_backend_mock_main(void)
{
    static vslosh_backend_t *b = NULL;

    if (b == NULL) {
        b = vslosh_backend_mock_new(&g_mock_main);
        g_mock_main.cli_mode = true;
    }
    return b;
}

int vslosh_mock_write_count(const vslosh_mock_t *m, int dev)
{
    int n = 0;

    for (size_t i = 0; i < m->n_writes; i++) {
        if (m->writes[i].dev == dev) {
            n++;
        }
    }
    return n;
}

uint32_t vslosh_mock_last_write(const vslosh_mock_t *m, int dev)
{
    uint32_t last = 0;

    for (size_t i = 0; i < m->n_writes; i++) {
        if (m->writes[i].dev == dev) {
            last = m->writes[i].watts;
        }
    }
    return last;
}

int vslosh_mock_last_result(const vslosh_mock_t *m, int dev)
{
    int last = 0;

    for (size_t i = 0; i < m->n_writes; i++) {
        if (m->writes[i].dev == dev) {
            last = m->writes[i].result;
        }
    }
    return last;
}
