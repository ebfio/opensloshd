#!/bin/sh
# opensloshd — ARMv7 (armhf) cross-build.
#
# Cross-compiles the real target binary (the sd-bus backend) with
# gcc-arm-linux-gnueabihf against libsystemd:armhf, strips it, reports the
# architecture, the required symbol-version ceilings and the sd_bus imports,
# and enforces the 256 KB size budget before packing the binary with the
# systemd unit and env example.
#
# Usage: [BASE_IMAGE=debian:bullseye] packaging/build-armv7.sh [output.tar]
#   BASE_IMAGE defaults to debian:bookworm; drop to debian:bullseye when the
#   target BMC's libc.so.6 is older than glibc 2.36.
#
# The container is ephemeral (--rm, no GPUs); the toolchain dies with it.
# Staged artifacts are chowned to the invoking user so nothing root-owned is
# ever left in the staging directory.

set -eu

OUT="${1:-opensloshd-armv7.tar}"
BASE_IMAGE="${BASE_IMAGE:-debian:bookworm}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST_UID="$(id -u)"
HOST_GID="$(id -g)"

# host-side build dir owned by the invoking user, never by root
mkdir -p "$ROOT/build"

docker run --rm \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    -v "$ROOT":/src -w /src "$BASE_IMAGE" sh -eu -c '
set -eu
echo "==> toolchain: armhf multiarch, cross gcc, libsystemd:armhf, file"
dpkg --add-architecture armhf
apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    file crossbuild-essential-armhf libsystemd-dev:armhf >/dev/null

echo "==> compile (arm-linux-gnueabihf-gcc -Werror)"
arm-linux-gnueabihf-gcc -std=c11 -O2 -Wall -Wextra -Werror \
    -D_POSIX_C_SOURCE=200809L -DOPENSLOSHD_WITH_SDBUS -Isrc \
    -o /tmp/opensloshd \
    src/main.c src/policy.c src/config.c src/executor.c src/backend_sdbus.c \
    -lsystemd -lm
arm-linux-gnueabihf-strip /tmp/opensloshd

echo "==> binary report"
file /tmp/opensloshd
ls -l /tmp/opensloshd
echo "--- architecture ---"
arm-linux-gnueabihf-objdump -f /tmp/opensloshd | grep -E "architecture|file format"
echo "--- required symbol-version ceilings ---"
for lib in GLIBC LIBSYSTEMD; do
    max=$(arm-linux-gnueabihf-readelf -V /tmp/opensloshd 2>/dev/null \
        | grep -oE "${lib}_[0-9][0-9.]*" | sort -uV | tail -1)
    echo "max required ${lib}: ${max:-none}"
done
arm-linux-gnueabihf-objdump -p /tmp/opensloshd | grep -A20 "Version References" || true
echo "--- sd_bus dynamic imports ---"
arm-linux-gnueabihf-objdump -T /tmp/opensloshd | grep "sd_bus" || true
echo "--- size budget ---"
size=$(stat -c %s /tmp/opensloshd)
echo "stripped size: ${size} bytes (budget 262144)"
if [ "$size" -gt 262144 ]; then
    echo "SIZE BUDGET EXCEEDED"
    exit 1
fi

echo "==> stage artifacts as the invoking user (chown, never root-owned)"
mkdir -p /src/build
cp /tmp/opensloshd /src/build/opensloshd
cp /src/packaging/opensloshd.service /src/build/
cp /src/packaging/opensloshd.env.example /src/build/
chown "$HOST_UID:$HOST_GID" /src/build/opensloshd \
    /src/build/opensloshd.service /src/build/opensloshd.env.example
'

tar -cf "$OUT" -C "$ROOT/build" opensloshd opensloshd.service opensloshd.env.example
echo "==> artifact: $OUT"
tar -tf "$OUT"
