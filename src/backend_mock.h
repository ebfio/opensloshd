/*
 * opensloshd — backend_mock.h
 *
 * Scripted in-memory backend for host tests. Tests drive the fields directly
 * to script presence, caps, telemetry, and write failures, then assert on
 * the recorded write attempts.
 */
#ifndef VSLOSH_BACKEND_MOCK_H
#define VSLOSH_BACKEND_MOCK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "backend.h"

#define VSLOSH_MOCK_MAX_WRITES 512

typedef struct {
    int      dev;
    uint32_t watts;
    int      result;   /* VSLOSH_BACKEND_* of the attempt */
    uint64_t at_ms;
} vslosh_mock_write_t;

typedef struct {
    /* hardware truth model */
    bool     present[VSLOSH_DEV_COUNT];
    uint32_t min[VSLOSH_DEV_COUNT];
    uint32_t max[VSLOSH_DEV_COUNT];
    uint32_t enforced[VSLOSH_DEV_COUNT];

    bool     draw_valid[VSLOSH_DEV_COUNT];
    uint32_t draw[VSLOSH_DEV_COUNT];

    int      write_result[VSLOSH_DEV_COUNT]; /* OK / ERROR / DENIED */
    int      fail_next[VSLOSH_DEV_COUNT];    /* consecutive failures to serve */

    bool     psu_valid;
    uint32_t psu_w;

    bool     cli_mode;                       /* CLI runs read the real clock */
    uint64_t clock_ms;                       /* fake monotonic clock */

    /* recording */
    vslosh_mock_write_t writes[VSLOSH_MOCK_MAX_WRITES];
    size_t   n_writes;

    /* vtable (must be last; ctx points back at this struct) */
    vslosh_backend_t backend;
} vslosh_mock_t;

vslosh_backend_t *vslosh_backend_mock_new(vslosh_mock_t *m);

/* Host-build entry used by main.c when built without the sd-bus backend.
 * Backed by a single static instance; exists so main.c compiles and runs
 * on development hosts only. Never present in target builds. */
vslosh_backend_t *vslosh_backend_mock_main(void);

/* assertion helpers over the recorded attempts */
int      vslosh_mock_write_count(const vslosh_mock_t *m, int dev);
uint32_t vslosh_mock_last_write(const vslosh_mock_t *m, int dev);
int      vslosh_mock_last_result(const vslosh_mock_t *m, int dev);

#endif /* VSLOSH_BACKEND_MOCK_H */
