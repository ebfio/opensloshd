/*
 * opensloshd — async_status.h
 *
 * Pure helpers for the public OpenBMC / NSM com.nvidia.Async.Set and
 * com.nvidia.Async.Status D-Bus contract: status-string classification and
 * bounded D-Bus object-path validation/copy. No I/O and no libsystemd
 * dependency, so host unit tests exercise the exact logic compiled into
 * backend_sdbus.c.
 *
 * Clean-room: derived solely from the public com.nvidia.Async.* D-Bus
 * interface contract. MIT license.
 */
#ifndef VSLOSH_ASYNC_STATUS_H
#define VSLOSH_ASYNC_STATUS_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#define VSLOSH_ASYNC_STATUS_SUCCESS \
    "com.nvidia.Async.Status.AsyncOperationStatus.Success"
#define VSLOSH_ASYNC_STATUS_IN_PROGRESS \
    "com.nvidia.Async.Status.AsyncOperationStatus.InProgress"

typedef enum {
    VSLOSH_ASYNC_IN_PROGRESS = 0,
    VSLOSH_ASYNC_SUCCESS,
    VSLOSH_ASYNC_FAILED,
} vslosh_async_status_t;

/*
 * Classify a com.nvidia.Async.Status.Status property value.
 * Only the exact documented Success and InProgress enum strings match;
 * NULL, empty, unknown, and all terminal failure enum values (WriteFailure,
 * InvalidArgument, InternalFailure, Unavailable, Timeout, etc.) classify as
 * VSLOSH_ASYNC_FAILED.
 */
static inline vslosh_async_status_t
vslosh_async_classify_status(const char *status)
{
    if (status == NULL) {
        return VSLOSH_ASYNC_FAILED;
    }
    if (strcmp(status, VSLOSH_ASYNC_STATUS_SUCCESS) == 0) {
        return VSLOSH_ASYNC_SUCCESS;
    }
    if (strcmp(status, VSLOSH_ASYNC_STATUS_IN_PROGRESS) == 0) {
        return VSLOSH_ASYNC_IN_PROGRESS;
    }
    return VSLOSH_ASYNC_FAILED;
}

/*
 * Validate and copy a non-root D-Bus object path returned by
 * com.nvidia.Async.Set.Set into a fixed caller buffer. Rejects NULL, empty,
 * non-leading-'/', bare "/", and any path that would be truncated.
 */
static inline bool vslosh_async_copy_path(const char *src, char *dst,
                                          size_t dst_sz)
{
    size_t len;

    if (dst == NULL || dst_sz == 0) {
        return false;
    }
    dst[0] = '\0';
    if (src == NULL || src[0] != '/' || src[1] == '\0') {
        return false;
    }
    len = strlen(src);
    if (len >= dst_sz) {
        return false;
    }
    memcpy(dst, src, len + 1);
    return true;
}

#endif /* VSLOSH_ASYNC_STATUS_H */
