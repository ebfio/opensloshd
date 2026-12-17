/*
 * opensloshd — backend_sdbus.c
 *
 * Real OpenBMC sd-bus backend (target build only). Maps the backend vtable
 * onto the public xyz.openbmc_project.* and com.nvidia.Async.* D-Bus surfaces:
 *
 *   - device control reads: org.freedesktop.DBus.Properties GetAll on
 *     xyz.openbmc_project.Control.Power.Cap (PowerCap / Min/MaxPowerCapValue)
 *   - module cap writes: com.nvidia.Async.Set.Set on the NSM control object,
 *     polling com.nvidia.Async.Status.Status on the returned status object
 *     until Success (falling back to org.freedesktop.DBus.Properties.Set only
 *     when the target object does not implement com.nvidia.Async.Set)
 *   - RTX cap writes: org.freedesktop.DBus.Properties.Set on com.Nvidia.SMBPBI
 *   - draw sensors: GetAll on xyz.openbmc_project.Sensor.Value ("Value")
 *   - module control/sensor destinations: resolved lazily through the public
 *     ObjectMapper GetObject interface; caches are cleared when the hosting
 *     service disappears so restarts re-resolve
 *
 * Absent objects, refused queries and transport errors are reported as
 * ENOENT/DENIED/ERROR; they never crash the daemon. The D-Bus event loop
 * is pumped by the executor's poll loop via sdbus_pump() so introspection
 * and property reads actually answer.
 *
 * Clean-room: derived solely from the functional specification and public
 * OpenBMC / NVIDIA NSM D-Bus interface contracts. MIT license.
 */
#include "backend_sdbus.h"
#include "async_status.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <systemd/sd-bus.h>

#define RTX_SERVICE "com.Nvidia.SMBPBI"
#define MAPPER_SERVICE "xyz.openbmc_project.ObjectMapper"
#define MAPPER_PATH "/xyz/openbmc_project/object_mapper"
#define MAPPER_IFACE "xyz.openbmc_project.ObjectMapper"
#define PROP_IFACE "org.freedesktop.DBus.Properties"
#define POWER_CAP_IFACE "xyz.openbmc_project.Control.Power.Cap"
#define SENSOR_IFACE "xyz.openbmc_project.Sensor.Value"
#define ASYNC_SET_IFACE "com.nvidia.Async.Set"
#define ASYNC_STATUS_IFACE "com.nvidia.Async.Status"
#define ASYNC_POLL_TIMEOUT_MS 5000ULL
#define ASYNC_POLL_INTERVAL_MS 50U
#define OBS_PATH "/com/nvidia/PowerSloshing"
#define OBS_IFACE "com.nvidia.PowerSloshing.Control"

struct sdbus_ctx {
    /* vtable must be first: ctx points back at this struct */
    vslosh_backend_t backend;
    const vslosh_cfg_t *cfg_ptr;
    sd_bus *bus;
    sd_bus_slot *obs_slot;

    char gb_service[128];
    char gb_draw_path[300];
    char gb_draw_service[128];
    char rtx_draw_path[300];
    char rtx_draw_service[128];

    bool obs_claimed;
    bool obs_exported;

    vslosh_arm_fn arm_fn;
    void *arm_ctx;

    /* observability snapshot served to D-Bus getters */
    struct {
        uint32_t gb_cap;
        uint32_t rtx_cap;
        uint32_t budget;
        int failsafe;
        int dry_run;
        int passthrough_armed;
        uint64_t age_ms;
        char mode[48];
        char reason[48];
    } obs;
};

static uint64_t monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/*
 * Error mapping. Service-gone conditions clear the caller's cached service
 * name so the next tick re-resolves; authorization refusals are DENIED.
 */
static int err_map(sd_bus_error *e, char *service_cache)
{
    const char *n;

    if (e == NULL || e->name == NULL) {
        return VSLOSH_BACKEND_ERROR;
    }
    n = e->name;
    if (strstr(n, "NameHasNoOwner") != NULL ||
        strstr(n, "ServiceUnknown") != NULL ||
        strstr(n, "UnknownObject") != NULL ||
        strstr(n, "UnknownInterface") != NULL) {
        if (service_cache != NULL) {
            service_cache[0] = '\0';
        }
        return VSLOSH_BACKEND_ENOENT;
    }
    if (strstr(n, "AccessDenied") != NULL) {
        return VSLOSH_BACKEND_DENIED;
    }
    return VSLOSH_BACKEND_ERROR;
}

/*
 * One-shot protocol-error warning: a malformed or unexpected D-Bus reply
 * must never fail silently, but it also must not spam once per tick.
 */
static bool warned_protocol_error(const char *where)
{
    static bool warned_resolve = false;
    static bool warned_scan = false;
    bool *flag = (strcmp(where, "resolve_service") == 0) ? &warned_resolve
                                                         : &warned_scan;

    if (*flag) {
        return true;
    }
    *flag = true;
    return false;
}

/* ---- ObjectMapper resolution (public OpenBMC mechanism, lazy) */

static int resolve_service(sd_bus *bus, const char *obj_path,
                           const char *iface, char *out, size_t outsz)
{
    sd_bus_message *m = NULL;
    sd_bus_error e = SD_BUS_ERROR_NULL;
    const char *svc = NULL;
    int rc;

    rc = sd_bus_call_method(bus, MAPPER_SERVICE, MAPPER_PATH, MAPPER_IFACE,
                           "GetObject", &e, &m, "sas", obj_path, 1, iface);
    if (rc < 0) {
        int r = err_map(&e, out);
        sd_bus_error_free(&e);
        sd_bus_message_unref(m);
        return r;
    }

    /*
     * Reply signature: a{sas}; take the first service name. Entering the
     * ARRAY container returns 0 on success (negative only on error); only
     * the inner dict-entry enter returns > 0 when an element is present.
     * Every failure path leaves svc NULL.
     */
    rc = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sas}");
    if (rc < 0 && !warned_protocol_error("resolve_service")) {
        fprintf(stderr, "opensloshd: D-Bus protocol error in "
                        "resolve_service (rc=%d)\n", rc);
    }
    if (rc >= 0) {
        rc = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY,
                                        "sas");
        if (rc > 0) {
            (void)sd_bus_message_read(m, "s", &svc);
            (void)sd_bus_message_skip(m, "as");
            (void)sd_bus_message_exit_container(m);
        }
        (void)sd_bus_message_exit_container(m);
    }
    if (svc == NULL) {
        sd_bus_message_unref(m);
        out[0] = '\0';
        return VSLOSH_BACKEND_ENOENT;
    }
    snprintf(out, outsz, "%s", svc);
    sd_bus_message_unref(m);
    return VSLOSH_BACKEND_OK;
}

/* lazily resolve (and cache) the service for a mapped path */
static const char *service_for(sd_bus *bus, const char *path,
                               const char *iface, char *cache, size_t csz)
{
    if (cache[0] == '\0') {
        (void)resolve_service(bus, path, iface, cache, csz);
    }
    return cache[0] != '\0' ? cache : NULL;
}

/* ---- single-pass a{sv} scan: read only requested (key, type) pairs,
 * skip everything else. Never rewinds the message cursor. */

struct dict_want {
    const char *key;
    char type; /* 'u' or 'd' */
    void *out;
    bool found;
};

static int dict_scan(sd_bus_message *m, struct dict_want *wants,
                     size_t n_wants)
{
    const char *name = NULL;
    char type;
    const char *contents;
    int rc;

    rc = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    if (rc < 0) {
        if (!warned_protocol_error("dict_scan")) {
            fprintf(stderr, "opensloshd: D-Bus protocol error in "
                            "dict_scan (rc=%d)\n", rc);
        }
        return rc;
    }
    while ((rc = sd_bus_message_enter_container(m,
                                         SD_BUS_TYPE_DICT_ENTRY,
                                         "sv")) > 0) {
        struct dict_want *w = NULL;

        rc = sd_bus_message_read(m, "s", &name);
        if (rc < 0) {
            break;
        }
        /* decide on the key BEFORE consuming the value */
        for (size_t i = 0; i < n_wants; i++) {
            if (strcmp(wants[i].key, name) == 0) {
                w = &wants[i];
                break;
            }
        }
        rc = sd_bus_message_peek_type(m, &type, &contents);
        if (rc < 0) {
            break;
        }
        /*
         * Live-BMC parity: some control objects expose Min/MaxPowerCapValue
         * as D-Bus 't' (uint64) while PowerCap is 'u'; others expose all
         * three as 'u'. 'u'-typed wants therefore accept both, with the
         * uint64 read clamped to UINT32_MAX before storage (the policy
         * layer then applies its conservative bounds).
         */
        if (w != NULL && type == 'v' && contents != NULL &&
            contents[1] == '\0' &&
            (contents[0] == w->type ||
             (w->type == 'u' && contents[0] == 't'))) {
            rc = sd_bus_message_enter_container(m,
                                        SD_BUS_TYPE_VARIANT,
                                        contents);
            if (rc < 0) {
                break;
            }
            if (w->type == 'u' && contents[0] == 't') {
                uint64_t big = 0;

                rc = sd_bus_message_read(m, "t", &big);
                if (rc >= 0) {
                    *(uint32_t *)w->out =
                        big > (uint64_t)UINT32_MAX ? UINT32_MAX
                                                   : (uint32_t)big;
                }
            } else if (w->type == 'u') {
                rc = sd_bus_message_read(m, "u", (uint32_t *)w->out);
            } else {
                rc = sd_bus_message_read(m, "d", (double *)w->out);
            }
            if (rc < 0) {
                break;
            }
            (void)sd_bus_message_exit_container(m);
            w->found = true;
        } else {
            rc = sd_bus_message_skip(m, "v");
            if (rc < 0) {
                break;
            }
        }
        (void)sd_bus_message_exit_container(m);
    }
    if (rc < 0 && !warned_protocol_error("dict_scan")) {
        fprintf(stderr, "opensloshd: D-Bus protocol error in "
                        "dict_scan (rc=%d)\n", rc);
    }
    (void)sd_bus_message_exit_container(m);
    return 0;
}

/* ---- backend vtable */

static int get_all_on(sd_bus *bus, const char *dest, const char *path,
                      const char *iface, sd_bus_message **reply,
                      char *service_cache)
{
    sd_bus_error e = SD_BUS_ERROR_NULL;
    int rc;

    rc = sd_bus_call_method(bus, dest, path, PROP_IFACE, "GetAll", &e, reply,
                           "s", iface);
    if (rc < 0) {
        int r = err_map(&e, service_cache);
        sd_bus_error_free(&e);
        return r;
    }
    sd_bus_error_free(&e);
    return VSLOSH_BACKEND_OK;
}

static int sdbus_get_caps(void *ctx, int dev, bool *present, uint32_t *min_w,
                          uint32_t *max_w, uint32_t *enforced_w)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)ctx;
    sd_bus_message *m = NULL;
    const char *dest, *path;
    struct dict_want wants[3] = {
        {"MinPowerCapValue", 'u', NULL, false},
        {"MaxPowerCapValue", 'u', NULL, false},
        {"PowerCap", 'u', NULL, false},
    };
    uint32_t mn = 0, mx = 0, enf = 0;
    int rc;

    *present = false;
    *min_w = 0;
    *max_w = 0;
    *enforced_w = 0;

    if (dev == VSLOSH_DEV_GB) {
        dest = service_for(c->bus, c->cfg_ptr->gb_control_path,
                           POWER_CAP_IFACE, c->gb_service,
                           sizeof(c->gb_service));
        path = c->cfg_ptr->gb_control_path;
    } else {
        dest = RTX_SERVICE;
        path = c->cfg_ptr->rtx_control_path;
    }
    if (dest == NULL) {
        return VSLOSH_BACKEND_ENOENT;
    }

    rc = get_all_on(c->bus, dest, path, POWER_CAP_IFACE, &m,
                    dev == VSLOSH_DEV_GB ? c->gb_service : NULL);
    if (rc != VSLOSH_BACKEND_OK) {
        return rc;
    }

    wants[0].out = &mn;
    wants[1].out = &mx;
    wants[2].out = &enf;
    (void)dict_scan(m, wants, 3);
    sd_bus_message_unref(m);

    /* the object responded; presence is true even when limits are junk */
    *present = true;
    if (mn > 0 && mx >= mn) {
        *min_w = mn;
        *max_w = mx;
        *enforced_w = enf;
    }
    return VSLOSH_BACKEND_OK;
}

static int sdbus_get_draw(void *ctx, int dev, bool *valid, uint32_t *watts)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)ctx;
    sd_bus_message *m = NULL;
    const char *dest;
    const char *path;
    struct dict_want wants[1] = {
        {"Value", 'd', NULL, false},
    };
    double value = 0.0;
    int rc;

    *valid = false;
    *watts = 0;

    if (dev == VSLOSH_DEV_GB) {
        if (c->gb_draw_path[0] == '\0') {
            return VSLOSH_BACKEND_ENOENT; /* sensor disabled */
        }
        dest = service_for(c->bus, c->gb_draw_path, SENSOR_IFACE,
                           c->gb_draw_service, sizeof(c->gb_draw_service));
        path = c->gb_draw_path;
    } else {
        if (c->rtx_draw_path[0] == '\0') {
            return VSLOSH_BACKEND_ENOENT; /* sensor disabled */
        }
        dest = service_for(c->bus, c->rtx_draw_path, SENSOR_IFACE,
                           c->rtx_draw_service,
                           sizeof(c->rtx_draw_service));
        path = c->rtx_draw_path;
    }
    if (dest == NULL) {
        return VSLOSH_BACKEND_ENOENT;
    }

    rc = get_all_on(c->bus, dest, path, SENSOR_IFACE, &m,
                    dev == VSLOSH_DEV_GB ? c->gb_draw_service
                                         : c->rtx_draw_service);
    if (rc != VSLOSH_BACKEND_OK) {
        return rc;
    }
    wants[0].out = &value;
    (void)dict_scan(m, wants, 1);
    sd_bus_message_unref(m);

    /* only a successful, finite, in-range read counts as a fresh sample */
    if (wants[0].found && isfinite(value) && value >= 0.0 &&
        value < 1000000.0) {
        *valid = true;
        *watts = (uint32_t)value;
    }
    return VSLOSH_BACKEND_OK;
}

static int sdbus_get_psu_budget(void *ctx, bool *valid, uint32_t *watts)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)ctx;
    FILE *f;
    unsigned long v;

    *valid = false;
    *watts = 0;
    if (!c->cfg_ptr->have_psu_hwmon_path ||
        c->cfg_ptr->psu_hwmon_path[0] == '\0') {
        return VSLOSH_BACKEND_OK;
    }
    f = fopen(c->cfg_ptr->psu_hwmon_path, "r");
    if (f == NULL) {
        return VSLOSH_BACKEND_OK;
    }
    if (fscanf(f, "%lu", &v) == 1 && v > 0 && v <= 100000UL) {
        *watts = (uint32_t)v;
        *valid = true;
    }
    fclose(f);
    return VSLOSH_BACKEND_OK;
}

static void sdbus_pump(void *ctx, uint32_t slice_ms);

/*
 * Hardware-enforced write via NVIDIA NSM's com.nvidia.Async.Set interface.
 *
 * Calls com.nvidia.Async.Set.Set(iface, prop, variant<uint32>) and polls
 * com.nvidia.Async.Status.Status on the returned status object path until
 * Success, a terminal failure status, or a bounded monotonic deadline.
 *
 * Sets *unsupported = true ONLY when the target object does not implement
 * com.nvidia.Async.Set (UnknownInterface / UnknownMethod), allowing the
 * caller to fall back to org.freedesktop.DBus.Properties.Set. UnknownObject
 * (absent control object), async failure statuses, and timeouts never set
 * *unsupported so they never silently degrade to an in-memory shadow write.
 */
static int sdbus_async_set_u32(struct sdbus_ctx *c, const char *dest,
                               const char *path, const char *iface,
                               const char *prop, uint32_t val,
                               char *service_cache, bool *unsupported)
{
    sd_bus_error e = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    const char *async_path = NULL;
    char status_path[256];
    uint64_t deadline;
    int rc;

    if (unsupported != NULL) {
        *unsupported = false;
    }

    rc = sd_bus_call_method(c->bus, dest, path, ASYNC_SET_IFACE, "Set", &e,
                            &reply, "ssv", iface, prop, "u", val);
    if (rc < 0) {
        if (sd_bus_error_has_name(&e, SD_BUS_ERROR_UNKNOWN_INTERFACE) ||
            sd_bus_error_has_name(&e, SD_BUS_ERROR_UNKNOWN_METHOD)) {
            if (unsupported != NULL) {
                *unsupported = true;
            }
            sd_bus_error_free(&e);
            sd_bus_message_unref(reply);
            return VSLOSH_BACKEND_ENOENT;
        }
        {
            int r = err_map(&e, service_cache);
            fprintf(stderr, "opensloshd: async set %s=%u rejected (%s)\n",
                    prop, (unsigned)val,
                    e.name != NULL ? e.name : strerror(-rc));
            sd_bus_error_free(&e);
            sd_bus_message_unref(reply);
            return r;
        }
    }
    sd_bus_error_free(&e);

    rc = sd_bus_message_read(reply, "o", &async_path);
    if (rc < 0 || !vslosh_async_copy_path(async_path, status_path,
                                          sizeof(status_path))) {
        fprintf(stderr,
                "opensloshd: async set %s=%u returned invalid status path "
                "(rc=%d)\n",
                prop, (unsigned)val, rc);
        sd_bus_message_unref(reply);
        return VSLOSH_BACKEND_ERROR;
    }
    sd_bus_message_unref(reply);

    deadline = monotonic_ms() + ASYNC_POLL_TIMEOUT_MS;
    for (;;) {
        sd_bus_message *st_reply = NULL;
        const char *status_str = NULL;
        vslosh_async_status_t st;
        uint64_t now;
        uint64_t remain;
        uint32_t wait_ms;
        struct timespec ts;

        e = SD_BUS_ERROR_NULL;
        rc = sd_bus_call_method(c->bus, dest, status_path, PROP_IFACE, "Get",
                                &e, &st_reply, "ss", ASYNC_STATUS_IFACE,
                                "Status");
        if (rc < 0) {
            int r = err_map(&e, service_cache);
            fprintf(stderr,
                    "opensloshd: async status poll failed on %s (%s)\n",
                    status_path, e.name != NULL ? e.name : strerror(-rc));
            sd_bus_error_free(&e);
            sd_bus_message_unref(st_reply);
            return r;
        }
        sd_bus_error_free(&e);

        rc = sd_bus_message_enter_container(st_reply, SD_BUS_TYPE_VARIANT, "s");
        if (rc > 0) {
            rc = sd_bus_message_read(st_reply, "s", &status_str);
            (void)sd_bus_message_exit_container(st_reply);
        } else if (rc == 0) {
            rc = -EBADMSG;
        }
        if (rc < 0 || status_str == NULL) {
            fprintf(stderr,
                    "opensloshd: async status reply malformed on %s (rc=%d)\n",
                    status_path, rc);
            sd_bus_message_unref(st_reply);
            return VSLOSH_BACKEND_ERROR;
        }

        st = vslosh_async_classify_status(status_str);
        if (st == VSLOSH_ASYNC_SUCCESS) {
            sd_bus_message_unref(st_reply);
            return VSLOSH_BACKEND_OK;
        }
        if (st != VSLOSH_ASYNC_IN_PROGRESS) {
            fprintf(stderr,
                    "opensloshd: async set %s=%u failed on %s: %s\n", prop,
                    (unsigned)val, status_path, status_str);
            sd_bus_message_unref(st_reply);
            return VSLOSH_BACKEND_ERROR;
        }
        sd_bus_message_unref(st_reply);

        now = monotonic_ms();
        if (now >= deadline) {
            fprintf(stderr,
                    "opensloshd: async set %s=%u timed out after %llu ms "
                    "on %s\n",
                    prop, (unsigned)val,
                    (unsigned long long)ASYNC_POLL_TIMEOUT_MS, status_path);
            return VSLOSH_BACKEND_ERROR;
        }

        /* Keep observability getters responsive while waiting on NSM */
        sdbus_pump(c, 0);

        remain = deadline - now;
        wait_ms = remain < ASYNC_POLL_INTERVAL_MS ? (uint32_t)remain
                                                  : ASYNC_POLL_INTERVAL_MS;
        ts.tv_sec = (time_t)(wait_ms / 1000u);
        ts.tv_nsec = (long)(wait_ms % 1000u) * 1000000L;
        (void)nanosleep(&ts, NULL);
    }
}

static int sdbus_write_cap(void *ctx, int dev, uint32_t watts)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)ctx;
    sd_bus_error e = SD_BUS_ERROR_NULL;
    const char *dest, *path;
    int rc;

    if (dev == VSLOSH_DEV_GB) {
        dest = service_for(c->bus, c->cfg_ptr->gb_control_path,
                           POWER_CAP_IFACE, c->gb_service,
                           sizeof(c->gb_service));
        path = c->cfg_ptr->gb_control_path;
    } else {
        dest = RTX_SERVICE;
        path = c->cfg_ptr->rtx_control_path;
    }
    if (dest == NULL) {
        return VSLOSH_BACKEND_ERROR;
    }

    if (dev == VSLOSH_DEV_GB) {
        bool unsupported = false;

        rc = sdbus_async_set_u32(c, dest, path, POWER_CAP_IFACE, "PowerCap",
                                 watts, c->gb_service, &unsupported);
        if (rc == VSLOSH_BACKEND_OK || !unsupported) {
            return rc;
        }
        /* Target control object does not implement com.nvidia.Async.Set:
         * fall back to org.freedesktop.DBus.Properties.Set. */
    }

    rc = sd_bus_call_method(c->bus, dest, path, PROP_IFACE, "Set", &e, NULL,
                            "ssv", POWER_CAP_IFACE, "PowerCap", "u", watts);
    if (rc < 0) {
        int r = err_map(&e, dev == VSLOSH_DEV_GB ? c->gb_service : NULL);
        sd_bus_error_free(&e);
        return r;
    }
    sd_bus_error_free(&e);
    return VSLOSH_BACKEND_OK;
}

static uint64_t sdbus_now_ms(void *ctx)
{
    (void)ctx;
    return monotonic_ms();
}

static void sdbus_pump(void *ctx, uint32_t slice_ms)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)ctx;

    if (c == NULL || c->bus == NULL) {
        return;
    }
    /* drain pending D-Bus work so registered property getters answer */
    for (;;) {
        if (sd_bus_process(c->bus, NULL) <= 0) {
            break;
        }
    }
    /* block until the next event or the slice expires; a dead bus must
     * not busy-spin the pump, so sleep the slice on hard errors */
    {
        int rc = sd_bus_wait(c->bus, (uint64_t)slice_ms * 1000ULL);
        if (rc < 0 && rc != -EINTR) {
            struct timespec ts = {(time_t)(slice_ms / 1000u),
                                  (long)(slice_ms % 1000u) * 1000000L};
            nanosleep(&ts, NULL);
        }
    }
    /* drain again: queued requests are answered within the slice */
    for (;;) {
        if (sd_bus_process(c->bus, NULL) <= 0) {
            break;
        }
    }
}

static void sdbus_destroy(void *ctx)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)ctx;

    if (c != NULL) {
        if (c->obs_slot != NULL) {
            sd_bus_slot_unref(c->obs_slot);
        }
        if (c->bus != NULL) {
            sd_bus_unref(c->bus);
        }
        free(c);
    }
}

/* ---- observability object (read-only properties, no setters) */

/* Real sd-bus property getter signature: the callback receives the
 * property NAME, so dispatch is by name against the ctx snapshot. The
 * vtable entries carry offset 0 (userdata passes through unchanged) and
 * flags 0 (no UNPRIVILEGED: reads require the system-bus privileges). */
static int obs_get(sd_bus *bus, const char *path, const char *interface,
                   const char *property, sd_bus_message *reply,
                   void *userdata, sd_bus_error *ret_error)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)userdata;

    (void)bus;
    (void)path;
    (void)interface;
    if (strcmp(property, "GB110TmpPowerCapWatts") == 0) {
        return sd_bus_message_append_basic(reply, 'u', &c->obs.gb_cap);
    }
    if (strcmp(property, "RTXPowerCapWatts") == 0) {
        return sd_bus_message_append_basic(reply, 'u', &c->obs.rtx_cap);
    }
    if (strcmp(property, "Mode") == 0) {
        return sd_bus_message_append_basic(reply, 's', c->obs.mode);
    }
    if (strcmp(property, "TotalBudgetWatts") == 0) {
        return sd_bus_message_append_basic(reply, 'u', &c->obs.budget);
    }
    if (strcmp(property, "ActiveCapReason") == 0) {
        return sd_bus_message_append_basic(reply, 's', c->obs.reason);
    }
    if (strcmp(property, "FailsafeActive") == 0) {
        return sd_bus_message_append_basic(reply, 'b', &c->obs.failsafe);
    }
    if (strcmp(property, "DryRun") == 0) {
        return sd_bus_message_append_basic(reply, 'b', &c->obs.dry_run);
    }
    if (strcmp(property, "PassthroughArmed") == 0) {
        return sd_bus_message_append_basic(reply, 'b',
                                           &c->obs.passthrough_armed);
    }
    if (strcmp(property, "LastTelemetryAgeMs") == 0) {
        return sd_bus_message_append_basic(reply, 't', &c->obs.age_ms);
    }
    return sd_bus_error_set(ret_error, SD_BUS_ERROR_INVALID_ARGS,
                            "unknown property");
}

static int obs_set_arm(sd_bus_message *m, struct sdbus_ctx *c, bool armed,
                       sd_bus_error *ret_error)
{
    int rc;

    if (c->arm_fn == NULL) {
        return sd_bus_error_set(ret_error, SD_BUS_ERROR_NOT_SUPPORTED,
                                "passthrough control unavailable");
    }
    rc = c->arm_fn(c->arm_ctx, armed);
    if (rc == VSLOSH_ARM_OK) {
        c->obs.passthrough_armed = armed ? 1 : 0;
        return sd_bus_reply_method_return(m, "");
    }
    if (rc == VSLOSH_ARM_NOT_PASSTHROUGH) {
        return sd_bus_error_set(ret_error, SD_BUS_ERROR_FAILED,
                                "OPENSLOSHD_MODE is not passthrough");
    }
    if (rc == VSLOSH_ARM_NO_UNBOUNDED_PSU) {
        return sd_bus_error_set(ret_error, SD_BUS_ERROR_FAILED,
                                "OPENSLOSHD_ALLOW_UNBOUNDED_PSU is not 1");
    }
    if (rc == VSLOSH_ARM_NOT_REQUIRED) {
        c->obs.passthrough_armed = 0;
        return sd_bus_error_set(
            ret_error, SD_BUS_ERROR_FAILED,
            "cannot disarm while OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=0; "
            "set it to 1 or change OPENSLOSHD_MODE and reload");
    }
    return sd_bus_error_set(ret_error, SD_BUS_ERROR_FAILED,
                            "passthrough state change rejected");
}

static int obs_arm_passthrough(sd_bus_message *m, void *userdata,
                               sd_bus_error *ret_error)
{
    return obs_set_arm(m, (struct sdbus_ctx *)userdata, true, ret_error);
}

static int obs_disarm_passthrough(sd_bus_message *m, void *userdata,
                                  sd_bus_error *ret_error)
{
    return obs_set_arm(m, (struct sdbus_ctx *)userdata, false, ret_error);
}

static const sd_bus_vtable OBS_VTABLE[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("GB110TmpPowerCapWatts", "u", obs_get, 0, 0),
    SD_BUS_PROPERTY("RTXPowerCapWatts", "u", obs_get, 0, 0),
    SD_BUS_PROPERTY("Mode", "s", obs_get, 0, 0),
    SD_BUS_PROPERTY("TotalBudgetWatts", "u", obs_get, 0, 0),
    SD_BUS_PROPERTY("ActiveCapReason", "s", obs_get, 0, 0),
    SD_BUS_PROPERTY("FailsafeActive", "b", obs_get, 0, 0),
    SD_BUS_PROPERTY("DryRun", "b", obs_get, 0, 0),
    SD_BUS_PROPERTY("PassthroughArmed", "b", obs_get, 0, 0),
    SD_BUS_PROPERTY("LastTelemetryAgeMs", "t", obs_get, 0, 0),
    SD_BUS_METHOD("ArmPassthrough", "", "", obs_arm_passthrough, 0),
    SD_BUS_METHOD("DisarmPassthrough", "", "", obs_disarm_passthrough, 0),
    SD_BUS_VTABLE_END,
};

void vslosh_backend_sdbus_set_arm_handler(vslosh_backend_t *b,
                                          vslosh_arm_fn fn, void *ctx)
{
    struct sdbus_ctx *c;

    if (b == NULL || b->ctx == NULL) {
        return;
    }
    c = (struct sdbus_ctx *)b->ctx;
    c->arm_fn = fn;
    c->arm_ctx = ctx;
}

void vslosh_backend_sdbus_claim(vslosh_backend_t *b, bool dry_run_suffix)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)b->ctx;
    char name[256];
    int rc;

    if (c->bus == NULL) {
        return;
    }
    /*
     * Export the vtable BEFORE claiming the bus name: the interface must
     * answer from the moment the name resolves. There is no separate
     * add_object() call — add_object_vtable registers the path+interface.
     */
    rc = sd_bus_add_object_vtable(c->bus, &c->obs_slot, OBS_PATH,
                                 OBS_IFACE, OBS_VTABLE, c);
    if (rc < 0) {
        fprintf(stderr,
                "opensloshd: observability vtable export failed (%s); "
                "not claiming the bus name\n",
                strerror(-rc));
        return;
    }
    c->obs_exported = true;

    if (dry_run_suffix) {
        snprintf(name, sizeof(name), "%s.dryrun", c->cfg_ptr->bus_name);
    } else {
        snprintf(name, sizeof(name), "%s", c->cfg_ptr->bus_name);
    }
    rc = sd_bus_request_name(c->bus, name, 0);
    if (rc < 0) {
        fprintf(stderr,
                "opensloshd: observability bus name %s unavailable (%s); "
                "enforcement continues\n",
                name, strerror(-rc));
        return;
    }
    c->obs_claimed = true;
    fprintf(stderr, "opensloshd: observability claimed on %s\n", name);
}

void vslosh_backend_sdbus_update_observability(
    vslosh_backend_t *b, const vslosh_output_t *out, const char *mode_str,
    bool dry_run, bool passthrough_armed)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)b->ctx;

    if (c == NULL || out == NULL) {
        return;
    }
    c->obs.gb_cap = out->gb_target_w;
    c->obs.rtx_cap = out->rtx_target_w;
    c->obs.budget = out->effective_budget_w;
    c->obs.failsafe = out->failsafe ? 1 : 0;
    c->obs.dry_run = dry_run ? 1 : 0;
    c->obs.passthrough_armed = passthrough_armed ? 1 : 0;
    c->obs.age_ms = out->telemetry_age_ms;
    snprintf(c->obs.mode, sizeof(c->obs.mode), "%s",
             mode_str != NULL ? mode_str : "?");
    snprintf(c->obs.reason, sizeof(c->obs.reason), "%s",
             vslosh_reason_str(out->reason));
}

/* ---- reconfiguration (SIGHUP): live config pointer + rebuilt paths */

void vslosh_backend_sdbus_reconfig(vslosh_backend_t *b,
                                   const vslosh_cfg_t *cfg)
{
    struct sdbus_ctx *c = (struct sdbus_ctx *)b->ctx;

    if (c == NULL) {
        return;
    }
    c->cfg_ptr = cfg;
    /* rebuilt sensor paths from the live config */
    if (cfg->gb_draw_sensor[0] != '\0') {
        snprintf(c->gb_draw_path, sizeof(c->gb_draw_path),
                 "/xyz/openbmc_project/sensors/power/%s",
                 cfg->gb_draw_sensor);
    } else {
        c->gb_draw_path[0] = '\0';
    }
    if (cfg->rtx_draw_sensor[0] != '\0') {
        snprintf(c->rtx_draw_path, sizeof(c->rtx_draw_path),
                 "/xyz/openbmc_project/sensors/power/%s",
                 cfg->rtx_draw_sensor);
    } else {
        c->rtx_draw_path[0] = '\0';
    }
    /* service caches are cleared: they re-resolve lazily against the new
     * paths on the next tick */
    c->gb_service[0] = '\0';
    c->gb_draw_service[0] = '\0';
    c->rtx_draw_service[0] = '\0';
}

/* ---- construction */

vslosh_backend_t *vslosh_backend_sdbus_new(const vslosh_cfg_t *cfg)
{
    struct sdbus_ctx *c;
    int rc;

    c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }
    c->cfg_ptr = cfg;
    c->backend.name = "sdbus";
    c->backend.ctx = c;
    c->backend.get_caps = sdbus_get_caps;
    c->backend.get_draw = sdbus_get_draw;
    c->backend.get_psu_budget = sdbus_get_psu_budget;
    c->backend.write_cap = sdbus_write_cap;
    c->backend.now_ms = sdbus_now_ms;
    c->backend.pump = sdbus_pump;
    c->backend.destroy = sdbus_destroy;

    rc = sd_bus_open_system(&c->bus);
    if (rc < 0) {
        fprintf(stderr, "opensloshd: system bus unavailable (%s)\n",
                strerror(-rc));
        free(c);
        return NULL;
    }
    /* sensor paths from the initial config; services resolve lazily */
    vslosh_backend_sdbus_reconfig(&c->backend, cfg);
    return &c->backend;
}
