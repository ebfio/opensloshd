# opensloshd

A clean-room, MIT-licensed replacement for the stock OpenBMC power-allocation daemon (`vsloshd`) on **NVIDIA DGX Station GB300** ARMv7 OpenBMC controllers (AST2600).

Written in C11 against `libsystemd`'s `sd-bus` (already present on OpenBMC) — the stripped ARMv7 binary is **~26 KB**, has zero third-party runtime dependencies beyond `libc`/`libsystemd`, and installs **side-by-side** without overwriting the stock `/usr/bin/vsloshd`.

For background on how the stock firmware's static power-sloshing enforcement works, see the companion analysis repository: **[ebfio/dgx-station-vsloshd](https://github.com/ebfio/dgx-station-vsloshd)**.

---

## ⚠️ Electrical & Hardware Safety Warning

Read this before deploying any non-default power budget on a DGX Station:

- **Stock internal PSU = 1,600 W ceiling.** Never enable `passthrough` (`OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1`) or raise `OPENSLOSHD_TOTAL_BUDGET_W` above `1600` when a secondary >300 W GPU is powered from the internal 1,600 W PSU. A 1,600 W GB110 + 600 W secondary GPU = **2,200 W**, which can trip PSU over-current protection (OCP) or a 120 V branch breaker under concurrent load.
- **External GPU PSU:** Even when a secondary GPU's 12V-2x6 cable comes from an external PSU, the card can still draw **up to 75 W through the PCIe x16 slot** from the internal supply. `passthrough` reserves **75 W** by default (`OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W=75` → **1,525 W** GB110) to account for that slot draw, and the external PSU must be **power-sequenced with a shared common ground** (e.g., an Add2PSU `PS_ON#` relay) so it never backfeeds a powered-off motherboard.
- **Always shadow-test with `--dry-run` first** before masking the stock daemon.

---

## Clean-Room Statement

This codebase is derived solely from a clean functional specification and standard public OpenBMC D-Bus interfaces (`xyz.openbmc_project.*`, `org.freedesktop.DBus.*`, and the public `com.nvidia.Async.*` contract from `NVIDIA/nsmd`). No proprietary firmware images, binaries, symbols, disassemblies, or headers were copied or incorporated.

---

## Operating Modes

| Mode | Behavior |
|---|---|
| **`cap-honoring`** *(default)* | No add-in card: module gets the full budget (`1,600 W`). Card present: honors the card's currently enforced cap (e.g., host `nvidia-smi -pl`) or explicit `OPENSLOSHD_RTX_CAP_W`, and allocates `budget - headroom - card_cap` to the module. Never silently raises a user cap; cuts downward only if the combined sum would exceed budget. Zero 1 Hz OCP race because hardware enforces the card's own cap in microseconds. |
| **`dynamic`** *(opt-in)* | Asymmetric-EMA reallocation (fast attack on rising load, slow release on falling load) using live `RTX_0_Power` and `Chassis_0_TotalModule_Power_0` draw, with explicit burst headroom, single-step rate limits, symmetric hysteresis deadband, and pair-invariant sum enforcement. |
| **`static`** | Conservative fixed fallback: `module = budget - headroom - max(last_known_card_max, 600 W)`. |
| **`passthrough`** *(external/upgraded PSU only)* | Leaves the add-in card untouched and sets the module to `gb_max - OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W` (default `75 W` → **`1,525 W`**; set to `0` for `1,600 W` on an upgraded main PSU). Refuses to activate (falls back to `static`) unless `OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1` is set. By default (`OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=1`), it also starts **disarmed** on every start / chassis power-off (holding the conservative `static` cap with reason `passthrough-disarmed`) until armed in memory via `ArmPassthrough`. |

---

## Safety Model

- **Hard hardware clamps:** Every target is clamped to each device's reported `[MinPowerCapValue, MaxPowerCapValue]` — no exceptions.
- **Cut-before-raise ordering:** Whenever budget shifts between the module and the add-in card, the reduction is written and confirmed *before* the recipient's cap rises. If the cut fails, the raise is aborted so the live sum never exceeds budget.
- **Never fail open:** Losing the `smbpbid` control path after a card has been detected (or stale/missing draw telemetry in `dynamic` mode) drops immediately to the conservative static safe cap and raises `FailsafeActive=true`; recovery is automatic once valid reads resume.
- **Zero write churn & confirmed NSM enforcement:** Writes `Control.Power.Cap` only when the target differs from the last confirmed hardware cap (or on budget-violating drift). Module writes invoke `com.nvidia.Async.Set.Set` and poll `com.nvidia.Async.Status.Status` until `Success` so `nsmd` commits the cap to hardware rather than updating only its in-memory property cache (falling back to `org.freedesktop.DBus.Properties.Set` only if the control object lacks `com.nvidia.Async.Set`). Transient `WriteFailure` errors retry with per-device bounded backoff (`1, 2, 4, 8, 16` ticks) without stalling urgent safety cuts on the healthy device.
- **Atomic `SIGHUP` hot-reload:** `systemctl reload opensloshd` re-reads `/etc/default/opensloshd` without a reboot. Any malformed or out-of-range key rejects the entire reload and preserves the last-known-good configuration.

---

## Common Configuration Presets (`/etc/default/opensloshd`)

See [`packaging/opensloshd.env.example`](packaging/opensloshd.env.example) for every key, default, and valid range.

### 1. Stock PSU + 600 W Workstation RTX Clamped to 300 W (`1,250 W` GB110 + `300 W` RTX)
```ini
OPENSLOSHD_MODE=cap-honoring
OPENSLOSHD_TOTAL_BUDGET_W=1600
OPENSLOSHD_RTX_CAP_W=300
```

### 2. Stock PSU + Live Host `nvidia-smi -pl` Control (e.g., 300 W Max-Q or Dynamic Host Cap)
```ini
OPENSLOSHD_MODE=cap-honoring
OPENSLOSHD_TOTAL_BUDGET_W=1600
OPENSLOSHD_RTX_CAP_W=auto
```
With `OPENSLOSHD_RTX_CAP_W=auto`, running `nvidia-smi -i <rtx-uuid> -pl 250` on Linux lets the host dynamically shift freed watts to the GB110 within 1 second (`1,600 - 50 - 250 = 1,300 W`).

### 3. Stock PSU + Automatic Dynamic Reallocation (Idle RTX Frees Budget for GB110)
```ini
OPENSLOSHD_MODE=dynamic
OPENSLOSHD_TOTAL_BUDGET_W=1600
OPENSLOSHD_DYNAMIC_HEADROOM_W=150
OPENSLOSHD_DYNAMIC_STEP_W=25
OPENSLOSHD_DYNAMIC_HYSTERESIS_W=20
```

### 4. External GPU PSU (`1,525 W` GB110 w/ 75 W PCIe Slot Cushion; RTX Uncapped)
```ini
OPENSLOSHD_MODE=passthrough
OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1
OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=1
OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W=75
```
After power-on (or a daemon restart), confirm the external PSU is connected and arm passthrough for the current run:
```bash
busctl call com.nvidia.PowerSloshing /com/nvidia/PowerSloshing com.nvidia.PowerSloshing.Control ArmPassthrough
# Drop back to the static safe cap immediately without rebooting:
busctl call com.nvidia.PowerSloshing /com/nvidia/PowerSloshing com.nvidia.PowerSloshing.Control DisarmPassthrough
```
The arm latch is strictly in memory: a chassis power-off/on, AC cycle, BMC reboot, daemon restart, or `SIGHUP` leaving `passthrough` / clearing `OPENSLOSHD_ALLOW_UNBOUNDED_PSU` resets it to disarmed. *(For a permanently upgraded main chassis PSU, set `OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=0` and `OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W=0`.)*

---

## Quick Start (Shadow Test First)

Full step-by-step instructions (including ABI checks, cutover, `SIGHUP` tuning, rollback, and troubleshooting) live in **[docs/TUTORIAL.md](docs/TUTORIAL.md)**.

```bash
# 1. Cross-compile ARMv7 tarball (or download opensloshd-armv7.tar from Releases)
packaging/build-armv7.sh build/opensloshd-armv7.tar

# 2. Extract and run a zero-write --dry-run shadow test in BMC RAM (/tmp)
tar -xOf build/opensloshd-armv7.tar opensloshd | ssh root@<bmc-ip> 'cat > /tmp/opensloshd && chmod 755 /tmp/opensloshd'
ssh root@<bmc-ip> '
  /tmp/opensloshd --dry-run --claim-bus --verbose &
  PID=$!; sleep 5;
  busctl introspect com.nvidia.PowerSloshing.dryrun /com/nvidia/PowerSloshing;
  kill -TERM $PID; wait $PID;
  rm -f /tmp/opensloshd
'
```

---

## Observability (D-Bus)

Read-only properties are exported at path `/com/nvidia/PowerSloshing` on interface **`com.nvidia.PowerSloshing.Control`** (drop-in compatible with stock `vsloshd`; bus name defaults to `com.nvidia.PowerSloshing`, or `com.nvidia.PowerSloshing.dryrun` when `--dry-run --claim-bus` is used):

- `GB110TmpPowerCapWatts` (`u`)
- `RTXPowerCapWatts` (`u`)
- `Mode` (`s`)
- `TotalBudgetWatts` (`u`)
- `ActiveCapReason` (`s`)
- `FailsafeActive` (`b`)
- `DryRun` (`b`)
- `PassthroughArmed` (`b`)
- `LastTelemetryAgeMs` (`t`)

No D-Bus property setters exist; persistent configuration changes go exclusively through `/etc/default/opensloshd` + `SIGHUP` (or host-side `nvidia-smi -pl` in `cap-honoring` mode). Two privileged system-bus methods (no `UNPRIVILEGED` flag) control only the volatile in-memory passthrough latch: `ArmPassthrough` and `DisarmPassthrough` (returning a D-Bus error if the active config does not permit arming or if `OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=0` prevents disarming).

---

## Repository Layout

```text
src/policy.c              Pure allocation state machine (no I/O, fully unit-tested)
src/config.c              KEY=VALUE + env loader with strict whole-load validation
src/backend.h             Opaque hardware/clock/D-Bus backend vtable
src/backend_mock.c        Scripted in-memory backend for deterministic host tests
src/executor.c            Write discipline: cut-before-raise, dry-run, backoff, logging
src/async_status.h        Pure com.nvidia.Async.Status classifier & path guard
src/backend_sdbus.c       Real OpenBMC sd-bus backend (target ARMv7 build only)
src/main.c                CLI, signals (SIGHUP/SIGTERM/SIGINT), deadline-paced poll loop
tests/                    Unit suite + 25 scenario tests (normal & ASan+UBSan clean)
packaging/                opensloshd.service, opensloshd.env.example, ARMv7 Docker builder
docs/TUTORIAL.md          End-to-end BMC shadow-test, install, tuning, and rollback guide
```

---

## Building & Testing

### Host Suite (macOS / Linux — No BMC Required)
```bash
make test      # runs unit + 25 scenario tests against the mock backend (-Wall -Wextra -Werror)
make all       # also builds build/host/opensloshd-mock
```

### ARMv7 Target Cross-Build
```bash
packaging/build-armv7.sh build/opensloshd-armv7.tar
```
Builds inside a `debian:bookworm` container (`gcc-arm-linux-gnueabihf` + `libsystemd-dev:armhf`), strips the binary, verifies ELF architecture, required symbol ceilings (`GLIBC_2.34` / `LIBSYSTEMD_243` — tested against live OpenBMC `GLIBC_2.39` / `LIBSYSTEMD_255`), and enforces a `256 KB` size gate (`~26 KB` actual). For older OpenBMC images, pass `BASE_IMAGE=debian:bullseye packaging/build-armv7.sh`.

---

## Roadmap (v0.2+)

- **Host-side control CLI (`opensloshd-ctl`):** planned zero-listener control plane from the Station host OS (or a management workstation) to OpenBMC over a least-privilege Dropbear/OpenSSH forced-command key (`command="/usr/bin/opensloshd-ctl-bmc",no-port-forwarding,no-agent-forwarding,no-X11-forwarding,no-pty`):
  - Add `opensloshd --check-config <path>` so the BMC dispatcher reuses the C config validator before committing changes.
  - Strictly allowlisted verbs (`status`, `show-config`, `set-mode`, `set-rtx-cap`, `set-budget`, `set-dry-run`, `set-dynamic`, `reload`) with no shell `eval`, explicit `--ack-external-psu` interlock for `passthrough` / budgets `> 1600 W`, atomic `/etc/default/opensloshd` staging + `SIGHUP` reload (zero reboot drift), and live D-Bus readback.
  - Zero new listening sockets on OpenBMC and zero coupling to vendor `bmcweb`/`ipmid` plugins.

## License

MIT — see [LICENSE](LICENSE).
