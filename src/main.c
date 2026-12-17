/*
 * opensloshd — main.c
 *
 * Daemon entry point: CLI, configuration, backend selection, signal
 * handling, the poll loop, and (on target builds) the D-Bus observability
 * surface. All allocation decisions live in policy.c; all write discipline
 * in executor.c; all system interaction in the backend.
 *
 * The executor owns the live validated configuration (ex.cfg); after a
 * SIGHUP reload everything in this loop reads ex.cfg and the effective
 * dry-run state from the executor, never the stale startup copy.
 *
 * Clean-room: derived solely from the functional specification. MIT license.
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "executor.h"
#include "policy.h"

#if defined(OPENSLOSHD_WITH_SDBUS)
#include "backend_sdbus.h"
#else
#include "backend_mock.h"
#endif

static volatile sig_atomic_t g_reload = 0;
static volatile sig_atomic_t g_quit = 0;
#if defined(OPENSLOSHD_WITH_SDBUS)
static bool g_wake = false;

static int on_passthrough_arm(void *ctx, bool armed)
{
    vslosh_executor_t *ex = (vslosh_executor_t *)ctx;
    int rc = vslosh_executor_set_passthrough_armed(ex, armed);

    if (rc == VSLOSH_ARM_OK) {
        g_wake = true;
    }
    return rc;
}
#endif

static void on_signal(int sig)
{
    if (sig == SIGHUP) {
        g_reload = 1;
    } else {
        g_quit = 1;
    }
}

static void log_stderr(void *ctx, const char *line)
{
    (void)ctx;
    fprintf(stderr, "opensloshd: %s\n", line);
    fflush(stderr);
}

static void usage(FILE *out)
{
    fprintf(out,
            "usage: opensloshd [--dry-run] [--verbose] [--config PATH] "
            "[--claim-bus] [--help] [--version]\n");
}

int main(int argc, char **argv)
{
    vslosh_cfg_t cfg;
    vslosh_executor_t ex;
    bool cli_dry_run = false;
    bool claim_bus = false;
    const char *conf_override = NULL;
    struct sigaction sa;
    int rc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dry-run") == 0) {
            cli_dry_run = true;
        } else if (strcmp(argv[i], "--verbose") == 0) {
            /* verbose pass-through: the executor is quiet on unchanged
             * ticks by design; --verbose is accepted for operator parity */
        } else if (strcmp(argv[i], "--claim-bus") == 0) {
            claim_bus = true;
        } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            conf_override = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("opensloshd 1.0.0\n");
            return 0;
        } else {
            usage(stderr);
            return 2;
        }
    }

    rc = vslosh_config_load(&cfg, conf_override);
    if (rc != 0) {
        fprintf(stderr,
                "opensloshd: rejected configuration (key %s: %s), "
                "refusing to start\n",
                cfg.reject_key, cfg.reject_detail);
        return EXIT_FAILURE;
    }

#if defined(OPENSLOSHD_WITH_SDBUS)
    vslosh_backend_t *backend = vslosh_backend_sdbus_new(&cfg);
    if (backend == NULL) {
        fprintf(stderr, "opensloshd: D-Bus backend unavailable\n");
        return EXIT_FAILURE;
    }
#else
    /* host builds: the mock backend exists for local dry-run development */
    vslosh_backend_t *backend = vslosh_backend_mock_main();
    if (backend == NULL) {
        fprintf(stderr, "opensloshd: mock backend unavailable\n");
        return EXIT_FAILURE;
    }
    (void)claim_bus;
#endif

    if (vslosh_executor_init(&ex, backend, &cfg, cli_dry_run, log_stderr,
                            NULL) != 0) {
        return EXIT_FAILURE;
    }

#if defined(OPENSLOSHD_WITH_SDBUS)
    /* the backend must read the executor's live configuration copy, not the
     * startup snapshot: repoint it and rebuild the sensor paths now, and
     * again after every applied SIGHUP reload */
    vslosh_backend_sdbus_reconfig(backend, &ex.cfg);
    vslosh_backend_sdbus_set_arm_handler(backend, on_passthrough_arm, &ex);

    /* bus-name claim policy: never claim in dry-run unless explicitly asked,
     * and then only under a suffixed name so a shadow run can never
     * collide with the stock daemon's bus name. The vtable is exported
     * before the name is requested. */
    if (vslosh_executor_dry_run(&ex)) {
        if (claim_bus) {
            vslosh_backend_sdbus_claim(backend, true);
        }
    } else {
        vslosh_backend_sdbus_claim(backend, false);
    }
#endif

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    while (!g_quit) {
        if (g_reload) {
            int rr;

            g_reload = 0;
            rr = vslosh_executor_reload(&ex, conf_override);
#if defined(OPENSLOSHD_WITH_SDBUS)
            if (rr == 1) {
                vslosh_backend_sdbus_reconfig(backend, &ex.cfg);
            }
#else
            (void)rr;
#endif
        }

#if defined(OPENSLOSHD_WITH_SDBUS)
        g_wake = false;
#endif
        (void)vslosh_executor_tick(&ex);

#if defined(OPENSLOSHD_WITH_SDBUS)
        vslosh_backend_sdbus_update_observability(
            backend, vslosh_executor_output(&ex),
            vslosh_mode_str(ex.cfg.pol.mode),
            vslosh_executor_dry_run(&ex),
            vslosh_executor_passthrough_armed(&ex));
#endif

        /* Poll interval paced against a real CLOCK_MONOTONIC deadline:
         * the D-Bus pump can return early on events, so counting slices
         * would collapse the interval. The deadline is re-armed every
         * tick; slices cap at 100ms so signals land promptly. */
        {
            uint64_t deadline =
                backend->now_ms(backend->ctx) + ex.cfg.poll_ms;

            for (;;) {
                uint64_t now;
                uint64_t remain_ms;
                uint32_t slice;

                if (g_quit || g_reload) {
                    break;
                }
#if defined(OPENSLOSHD_WITH_SDBUS)
                if (g_wake) {
                    break;
                }
#endif
                now = backend->now_ms(backend->ctx);
                if (now >= deadline) {
                    break;
                }
                remain_ms = deadline - now;
                slice = remain_ms > 100 ? 100 : (uint32_t)remain_ms;
                if (backend->pump != NULL) {
                    backend->pump(backend->ctx, slice);
                } else {
                    struct timespec ts = {
                        (time_t)(slice / 1000u),
                        (long)(slice % 1000u) * 1000000L};
                    nanosleep(&ts, NULL);
                }
            }
        }
    }

    fprintf(stderr, "opensloshd: shutting down\n");
    if (backend->destroy != NULL) {
        backend->destroy(backend->ctx);
    }
    return 0;
}
