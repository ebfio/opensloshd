# opensloshd — Step-by-Step Deployment & Operations Guide

This guide walks through verifying compatibility on a **DGX Station GB300** OpenBMC controller, shadow-testing `opensloshd` in zero-write `--dry-run` mode alongside stock `vsloshd`, installing it side-by-side without modifying NVIDIA's stock binary, tuning modes live via `SIGHUP`, and rolling back in one command.

> **Safety reminder:** Never enable `passthrough` (`OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1`) or raise `OPENSLOSHD_TOTAL_BUDGET_W` above `1600` if a secondary >300 W GPU draws power from the stock internal 1,600 W PSU. See the electrical safety section in [`README.md`](../README.md).

---

## Step 0 — Verify BMC Compatibility (Read-Only)

SSH into your OpenBMC controller (note: AMI OpenBMC ships `dropbear`; if your workstation OpenSSH client hits a Dropbear password packet quirk, SSH from the DGX Station's own Ubuntu host OS):

```bash
ssh root@<bmc-ip> '
  uname -a
  df -h /
  strings /lib/libc.so.6 | grep "^GLIBC_" | sort -V | tail -n 5
  strings /usr/lib/libsystemd.so.0 | grep "^LIBSYSTEMD_" | sort -V | tail -n 5
  busctl introspect com.nvidia.PowerSloshing /com/nvidia/PowerSloshing
  busctl introspect com.Nvidia.SMBPBI /xyz/openbmc_project/control/power/RTX_0
'
```

Confirm:
1. Architecture is **`armv7l`**.
2. `libc.so.6` provides **`GLIBC_2.34`** or newer (verified `GLIBC_2.39` on `S4290011T0.i08`) and `libsystemd.so.0` provides **`LIBSYSTEMD_243`** or newer (verified `LIBSYSTEMD_255`). If your BMC is older, rebuild with `BASE_IMAGE=debian:bullseye packaging/build-armv7.sh`.
3. Free space on `/` (`jffs2` overlay) is at least a few hundred KB (`opensloshd` is ~26 KB).

---

## Step 1 — Risk-Free `--dry-run` Shadow Test (Zero Writes, RAM Only)

Always run `opensloshd` in `--dry-run` from `/tmp` (RAM `tmpfs`) before installing anything onto persistent BMC flash. In `--dry-run`:
- **Zero** `Control.Power.Cap` D-Bus writes are issued.
- Stock `vsloshd` keeps running undisturbed.
- Passing `--claim-bus` exports read-only telemetry under the suffixed name `com.nvidia.PowerSloshing.dryrun` so it never collides with `com.nvidia.PowerSloshing`.

```bash
# Copy only the binary into BMC RAM (/tmp)
tar -xOf opensloshd-armv7.tar opensloshd \
  | ssh root@<bmc-ip> 'cat > /tmp/opensloshd && chmod 755 /tmp/opensloshd'

# Shadow-test default cap-honoring mode for 5 seconds
ssh root@<bmc-ip> '
  /tmp/opensloshd --dry-run --claim-bus --verbose &
  PID=$!; sleep 5;
  busctl introspect com.nvidia.PowerSloshing.dryrun /com/nvidia/PowerSloshing;
  kill -TERM $PID; wait $PID;
  rm -f /tmp/opensloshd
'
```

### How to Read the Shadow Output
- **Zero `DRIFT` lines:** `opensloshd` agrees with the hardware's current enforced caps (e.g., `1250 W` GB110 / `300 W` RTX Max-Q).
- **`WOULD WRITE ...` / `DRIFT ...` lines:** shows the *exact* cap changes a real cutover would make (for example, clamping a 600 W card to 300 W and raising GB110 from 950 W to 1,250 W when testing `OPENSLOSHD_RTX_CAP_W=300`).
- **Test any mode safely in `--dry-run`:**
  ```bash
  OPENSLOSHD_MODE=dynamic /tmp/opensloshd --dry-run --claim-bus --verbose
  OPENSLOSHD_RTX_CAP_W=300 /tmp/opensloshd --dry-run --claim-bus --verbose
  ```

---

## Step 2 — Choose Your Configuration (`/etc/default/opensloshd`)

Pick the preset that matches your physical hardware and PSU setup:

### A. Stock 1,600 W PSU + RTX PRO 6000 Max-Q (300 W) — *Live Host `-pl` Knob*
```ini
OPENSLOSHD_MODE=cap-honoring
OPENSLOSHD_TOTAL_BUDGET_W=1600
OPENSLOSHD_BASE_HEADROOM_W=50
OPENSLOSHD_RTX_CAP_W=auto
```
- Default steady state: **1,250 W GB110 + 300 W RTX** (`1,550 W` combined).
- On Linux, lowering the RTX cap via `nvidia-smi -i <rtx-uuid> -pl 250` automatically raises GB110 to **`1,300 W`** within 1 second — with zero 1 Hz OCP race because the RTX PMU enforces `250 W` in microseconds.

### B. Stock 1,600 W PSU + 600 W Workstation RTX — *Deterministic 300 W Clamp*
```ini
OPENSLOSHD_MODE=cap-honoring
OPENSLOSHD_TOTAL_BUDGET_W=1600
OPENSLOSHD_BASE_HEADROOM_W=50
OPENSLOSHD_RTX_CAP_W=300
```
- `opensloshd` cuts `RTX_0` to **300 W first** (cut-before-raise), confirms the write, and then raises GB110 from 950 W to **1,250 W** (`1,550 W` combined — identical to the stock Max-Q thermal/power envelope). *(Verified live on DGX Station GB300 + RTX PRO 6000 Workstation Edition, whose hardware `MinPowerCapValue` is `150 W` — allowing caps as low as `150 W` for up to `1,400 W` on GB110.)*

### C. Stock 1,600 W PSU + Mostly-Idle Add-In RTX — *Dynamic Reallocation*
```ini
OPENSLOSHD_MODE=dynamic
OPENSLOSHD_TOTAL_BUDGET_W=1600
OPENSLOSHD_BASE_HEADROOM_W=50
OPENSLOSHD_DYNAMIC_HEADROOM_W=150
OPENSLOSHD_DYNAMIC_STEP_W=25
OPENSLOSHD_DYNAMIC_HYSTERESIS_W=20
OPENSLOSHD_DYNAMIC_ATTACK_ALPHA=0.7
OPENSLOSHD_DYNAMIC_RELEASE_ALPHA=0.1
OPENSLOSHD_GB_DRAW_SENSOR=Chassis_0_TotalModule_Power_0
OPENSLOSHD_RTX_DRAW_SENSOR=RTX_0_Power
```
- Uses live `RTX_0_Power` and `Chassis_0_TotalModule_Power_0` telemetry with fast-attack / slow-release EMA, `150 W` transient burst margin, and `25 W/s` bounded steps. If either draw sensor goes stale for >5 seconds, it automatically drops to the conservative static cap (`FailsafeActive=true`).

### D. External GPU PSU (600 W RTX Powered Externally) — *`passthrough` w/ 75 W Slot Cushion*
```ini
OPENSLOSHD_MODE=passthrough
OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1
OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=1
OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W=75
```
- Starts **disarmed** on every daemon start / chassis power-off (holding `950 W` GB110 / RTX untouched, reason `passthrough-disarmed`). After confirming the external PSU is connected, arm it for the current run:
  `busctl call com.nvidia.PowerSloshing /com/nvidia/PowerSloshing com.nvidia.PowerSloshing.Control ArmPassthrough` (use `DisarmPassthrough` to drop back immediately).
- Once armed, leaves the externally powered RTX completely untouched and sets GB110 to **`1,525 W`** (`1,600 W - 75 W` PCIe x16 edge-connector reserve).
- **Hardware requirement:** Ensure the external PSU is power-sequenced with the Station PSU and shares a common ground (e.g., an Add2PSU `PS_ON#` relay).
- If you have an **upgraded main internal PSU** rather than an external GPU PSU, set `OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=0` and `OPENSLOSHD_EXTERNAL_PSU_SLOT_RESERVE_W=0` for the full `1,600 W` GB110 cap.

---

## Step 3 — Side-by-Side Non-Destructive Install & Cutover

`opensloshd` installs at `/usr/bin/opensloshd` with its own systemd unit (`opensloshd.service`, carrying `Conflicts=vsloshd.service obmc-chassis-poweroff@0.target`). NVIDIA's stock `/usr/bin/vsloshd` and `/usr/lib/systemd/system/vsloshd.service` are **never overwritten**.

```bash
# 1. Transfer the release tarball to BMC /tmp
ssh root@<bmc-ip> 'cat > /tmp/opensloshd-armv7.tar' < opensloshd-armv7.tar

# 2. Install binary, unit, and config on the persistent BMC overlay
#    (OpenBMC BusyBox omits `install`, so use `cp` + `chmod`)
ssh root@<bmc-ip> '
  set -eu
  mkdir -p /tmp/opensloshd-pkg
  tar -xf /tmp/opensloshd-armv7.tar -C /tmp/opensloshd-pkg
  cp /tmp/opensloshd-pkg/opensloshd /usr/bin/opensloshd
  chmod 0755 /usr/bin/opensloshd
  cp /tmp/opensloshd-pkg/opensloshd.service /etc/systemd/system/opensloshd.service
  chmod 0644 /etc/systemd/system/opensloshd.service
  if [ ! -f /etc/default/opensloshd ]; then
    cp /tmp/opensloshd-pkg/opensloshd.env.example /etc/default/opensloshd
    chmod 0644 /etc/default/opensloshd
  fi
  rm -rf /tmp/opensloshd-pkg /tmp/opensloshd-armv7.tar
  systemctl daemon-reload
'
```

Edit `/etc/default/opensloshd` on the BMC to match your chosen preset from Step 2, then cut over cleanly:

```bash
ssh root@<bmc-ip> '
  systemctl stop vsloshd.service
  systemctl mask vsloshd.service
  systemctl enable --now opensloshd.service
'
```

### Verify Live State
```bash
ssh root@<bmc-ip> '
  systemctl is-enabled opensloshd.service
  systemctl is-active opensloshd.service
  journalctl -u opensloshd.service -n 25 --no-pager
  busctl introspect com.nvidia.PowerSloshing /com/nvidia/PowerSloshing
'
```
You should see:
- `enabled` and `active`.
- One `WROTE ...` line per transition followed by silence (zero 1 Hz chatter).
- `com.nvidia.PowerSloshing.Control` reporting your expected `GB110TmpPowerCapWatts`, `RTXPowerCapWatts`, `Mode`, `ActiveCapReason`, and `FailsafeActive = false`.
- On the host Linux OS, `nvidia-smi -q -d POWER` reflects the enforced caps cleanly (and survives host power cycles under `obmc-chassis-poweron@0.target`).

---

## Step 4 — Live Tuning (`SIGHUP`) & Instant Rollback

### Hot-Reload Configuration Without Restarting
Edit `/etc/default/opensloshd`, then reload:
```bash
ssh root@<bmc-ip> 'systemctl reload opensloshd.service && journalctl -u opensloshd.service -n 10 --no-pager'
```
- Valid edits log the exact field diff (`SIGHUP reload: mode cap-honoring->dynamic ...`) and take effect on the next tick.
- Any typo or out-of-range value logs the offending key, **rejects the entire reload**, and keeps running on the last-known-good configuration.

### Instant 1-Command Rollback to Stock `vsloshd`
Because stock `/usr/bin/vsloshd` was never modified, rollback is immediate:
```bash
ssh root@<bmc-ip> '
  systemctl disable --now opensloshd.service
  systemctl unmask vsloshd.service
  systemctl start vsloshd.service
'
```
To completely remove `opensloshd` from the `jffs2` overlay afterward:
```bash
ssh root@<bmc-ip> 'rm -f /usr/bin/opensloshd /etc/systemd/system/opensloshd.service /etc/default/opensloshd && systemctl daemon-reload'
```

---

## Step 5 — Troubleshooting

| Symptom | Likely Cause & Fix |
|---|---|
| `GLIBC_2.34 not found` when launching `/tmp/opensloshd` | Older OpenBMC image (`glibc < 2.34`). Rebuild with `BASE_IMAGE=debian:bullseye packaging/build-armv7.sh`. |
| `scp` fails against OpenBMC | Dropbear SSH may omit the `scp` server binary. Stream over SSH instead: `ssh root@<bmc-ip> 'cat > /tmp/opensloshd && chmod 755 /tmp/opensloshd' < opensloshd`. |
| `passthrough` logs `static-safe` instead of `passthrough` | Safety interlock engaged: set `OPENSLOSHD_ALLOW_UNBOUNDED_PSU=1` explicitly in `/etc/default/opensloshd` and reload. |
| `passthrough` logs `passthrough-disarmed` (`950 W`) | Waiting for manual in-memory arm after start/power-off (`OPENSLOSHD_PASSTHROUGH_REQUIRE_ARM=1`). Verify the external PSU is attached, then call `ArmPassthrough` via `busctl`. |
| `FailsafeActive = true` in `dynamic` mode | Verify both draw sensors exist and return finite values: `busctl get-property com.Nvidia.SMBPBI /xyz/openbmc_project/sensors/power/RTX_0_Power xyz.openbmc_project.Sensor.Value Value` and `busctl get-property xyz.openbmc_project.NSM /xyz/openbmc_project/sensors/power/Chassis_0_TotalModule_Power_0 xyz.openbmc_project.Sensor.Value Value`. |
| `SIGHUP reload: rejected configuration (...)` | Check `journalctl -u opensloshd.service` for the exact offending key and valid range in [`opensloshd.env.example`](../packaging/opensloshd.env.example); the daemon remains safely on its previous config. |
