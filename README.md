# PulseGuard

**A fault-isolated bedside vital-signs monitor for QNX 8.0 where a crashed screen can't silence an alarm.**

Built for **QNX 8.0 (QNX Everywhere)** for the QNX Global Hackathon, **Robotics & Medical** category.  
Author: Christopher Guerrero, Apex Studio LLC. License: Apache-2.0 (see [LICENSE](LICENSE)).

> **Not a medical device.** PulseGuard is a hackathon demonstration only. It must not be used to monitor a patient.

![PulseGuard Live Telemetry Dashboard](docs/dashboard.png)

---

## What PulseGuard Does

On many monolithic patient monitors, the display, alarm evaluator, and sensor driver all run inside a single process. If the UI crashes, hangs, or leaks memory, the alarms can go down with it — and clinicians never see or hear that the patient is desaturating or entering asystole.

**PulseGuard eliminates that single point of failure** by splitting the monitor into isolated QNX microkernel processes with strict real-time `SCHED_RR` priorities, hardware-enforced memory boundaries, and one-way data flow:

1. **Real-Time Vital Acquisition (`pg_sensor`, prio 45):** Acquires 200 Hz RED/IR photoplethysmography from a **MAX30102** pulse oximeter over I²C (or a 250 Hz synthetic ECG/plethysmograph physiological model with `--sim`) and sends each sample synchronously to the alarm core via QNX `MsgSend()`.
2. **Deterministic Alarm Core (`pg_core`, prio 50):** Runs a single-channel `MsgReceive()` loop driven by a 100 Hz `SIGEV_PULSE` timer and synchronous sensor messages. Performs adaptive R-peak beat detection, heart rate and SpO₂ computation, clinical alarm evaluation with persistence and hysteresis (`ASYSTOLE`, `SpO2 CRITICAL`, `SpO2 LOW`, `TACHYCARDIA`, `BRADYCARDIA`, `SENSOR SIGNAL LOST`, `ALARM CORE RESTARTED`), and tick-jitter / IPC-latency accounting. It is the **sole writer** of `/pg_state`.
3. **Fault-Isolated Telemetry Workstation (`pg_display`, prio 10):** Serves a zero-dependency embedded HTTP/1.1 clinical telemetry dashboard and JSON API while mapping `/pg_state` and `/pg_sys` **`PROT_READ`**. Even if the display process segfaults, hangs, or is killed for 6 seconds during a patient desaturation, `pg_core` continues evaluating every 10 ms. When `pg_display` automatically restarts, it displays a blackout recap of every alarm raised while the screen was gone.
4. **Process Supervision & Heartbeat Watchdog (`pg_supervisor`, prio 30):** Creates and owns all POSIX shared memory segments (`/pg_state`, `/pg_sys`, `/pg_ctl` with `0600` permissions) so trends, event logs, and timing evidence outlive any child crash, remaps `/pg_state` read-only after initialization, spawns children at their real-time priorities via `posix_spawn()`, monitors `pg_core`'s atomic heartbeat watchdog (250 ms timeout), and executes operator fault-injection drills.
5. **Built-in Web Audio Bedside Alarms & Load Stress (`pg_stress`, prio 9):** Includes an offline, zero-dependency Web Audio API harmonic alarm annunciator (IEC-inspired 5-pulse High, 3-pulse Medium, and 2-tone Advisory patterns synchronized with the 2-minute Alarm Pause control) plus an optional all-core CPU load generator running below core priority to prove real-time timing resilience under load.

---

## Dashboard Tour

### Active High-Priority Alarm & Trend Callouts
When a clinical alarm fires (such as `SpO2 LOW · SpO2 CRITICAL` or `ASYSTOLE`), the dashboard surfaces a flashing high-priority alarm banner, illuminates the affected vital card, triggers the built-in Web Audio bedside tone pattern, and plots dashed alarm event callouts directly onto the rolling HR/SpO₂ trend timeline:

![Active High-Priority Alarm](docs/dashboard-alarm.png)

### Fault Isolation & Process Supervision
The **Fault Isolation** view expands the rolling 120-second process timeline (green = running, crimson hatching = down, amber tick = supervisor restart) alongside the live process supervision table:

![Fault Isolation View](docs/fault-isolation.png)

### Real-Time 100 Hz Timing & Jitter Evidence
The **Timing & Jitter** view displays deadline misses (`≥ 2,000 µs`), worst tick jitter, average sample-to-core IPC latency, sensor-loss detection latency, an 8-bin wake-up jitter histogram, and a live 120-tick jitter oscilloscope:

![Timing and Jitter View](docs/timing-jitter.png)

---

## Architecture

```
            MsgSend (sync, 250 Hz)                      shm /pg_state (PROT_READ)
 pg_sensor ───────────────────────►  pg_core  ─────────────────────────────►  pg_display ──► browser
 prio 45   name_open("pulseguard_   prio 50   sole writer of alarm state      prio 10      HTTP :8080
            core")                   │ 100 Hz timer pulse (SIGEV_PULSE)                    Web Audio alarms
                                     │ atomic heartbeat
                                     ▼
                              pg_supervisor  prio 30
                              owns shm (0600) · remaps /pg_state RO · posix_spawn w/ RT prio · watchdog
```

| Process | Priority | Job | If it dies |
|---|---|---|---|
| `pg_core` | 50 (`SCHED_RR`) | R-peak detection, HR/SpO₂, alarm evaluation with persistence + hysteresis, seqlock + atomic state publication, jitter accounting | Watchdog/supervisor restarts it immediately (`hold` is strictly forbidden on `pg_core`); seqlock parity recovers automatically; trends, alarm log, and counters survive in supervisor-owned shm; raises **ALARM CORE RESTARTED** and re-derives live alarms (including **ASYSTOLE**) |
| `pg_sensor` | 45 (`SCHED_RR`) | MAX30102 pulse oximeter over I²C (`DCMD_I2C_SEND`/`SENDRECV` on QNX, `i2c-dev` on Linux) or synthetic ECG/pleth model (`--sim`) | Core raises **SENSOR SIGNAL LOST** within ~50 ms; supervisor restarts automatically; on real hardware I²C bus error, output halts safely (never fakes normal vitals) and retries re-init |
| `pg_display` | 10 (`SCHED_RR`) | Embedded HTTP/1.1 dashboard + JSON API + Web Audio UI; maps `/pg_state` and `/pg_sys` **`PROT_READ`** | Zero clinical impact. Alarms keep firing in `pg_core`; supervisor restarts `pg_display` and the UI displays a blackout recap of missed alarms |
| `pg_supervisor` | 30 (`SCHED_RR`) | Creates `0600` shm, prevents duplicate-instance clobbering, spawns/restarts children, enforces watchdog & fault drills (`--monitor-only` locks drills) | Root of the process tree; children detect supervisor exit via `sup_pid` check and shut down cleanly without orphans |
| `pg_stress` | 9 (`SCHED_RR`) | Optional all-core CPU + cache hog below core priority for real-time timing proof | Stopped cleanly via `SIGTERM` (with `SIGKILL` fallback) |

> **Note for reviewers using `pidin`:** while `pg_core` is receive-blocked it can show priority 45. That is QNX priority inheritance from the last `MsgSend` by `pg_sensor`; the timer pulse is delivered at priority 50 and raises it back for each tick.

### Security & Isolation Hardening
- **Kernel-enforced read-only alarm state:** Both `pg_display` and `pg_supervisor` (post-init) map `/pg_state` `PROT_READ`; `pg_core` is the only process with a writable mapping.
- **Scoped `0600` IPC & SHM:** Shared memory segments and host-shim Unix sockets use owner-only `0600` permissions, live-supervisor conflict detection prevents clobbering a running instance, and `PG_INSTANCE=<tag>` supports isolated parallel instances.
- **CSRF & control-plane protection:** `POST /api/ctl` enforces `X-PG-Ctl: 1`, `Origin`/`Host` matching, and `Sec-Fetch-Site` validation, strict query-parameter checks, `16 KB` header buffering with `431` protection, `SO_RCVTIMEO`/`SO_SNDTIMEO`, CSP/security headers, and an optional `--monitor-only` mode that disables all fault drills and scenario injection in both `pg_display` and `pg_supervisor`.
- **Core safety invariant:** Operator fault drills can never hold `pg_core` down (`hold=0` is enforced independently in both `pg_display` and `pg_supervisor`).

---

## Where QNX Is Used (for Reviewers)

| QNX feature | Where |
|---|---|
| `name_attach` / `name_open` pathname-space service discovery | `src/pg_platform.c` → `pg_srv_open`, `pg_cli_open` |
| Synchronous `MsgSend` / `MsgReceive` / `MsgReply`, `struct _msg_info` payload length validation, `_IO_CONNECT`, `_PULSE_CODE_DISCONNECT` | `src/pg_platform.c` → `pg_srv_wait`, `pg_cli_send` |
| Timer → `SIGEV_PULSE` at core priority on the same channel (one deterministic receive loop) with O(1) overrun resync | `src/pg_platform.c` → `pg_srv_open`, `pg_srv_wait` |
| `posix_spawn` with `SCHED_RR` priority set at birth (plus graceful `EPERM` fallback) | `src/pg_supervisor.c` → `spawn_child` |
| Shared memory (`0600`) with `PROT_READ` mapping for the untrusted UI and post-init supervisor | `src/pg_display.c`, `src/pg_supervisor.c`, `src/pg_platform.c` |
| I²C via atomic `devctl(DCMD_I2C_SEND / DCMD_I2C_SENDRECV)` with `I2C_ADDRFMT_7BIT` | `src/pg_sensor.c` |
| `qcc -Vgcc_nto<arch>` toolchain | `Makefile` target `qnx` |
| `mkqnximage` QEMU image with PulseGuard baked in | `qnx/qemu/mkimage.sh`, `qnx/qemu/snippets/` |
| Launcher + IFS buildfile fragment | `qnx/pulseguard.sh`, `qnx/pulseguard.build` |

A POSIX host shim (`#ifndef __QNXNTO__`) lets the same codebase run on Linux/macOS for UI work and rapid iteration. The dashboard clearly badges shim runs **`HOST SHIM · NO RT`**.

---

## Evidence of Real QNX Use

PulseGuard was compiled with `qcc` from QNX SDP 8.0 and run on QNX 8.0 (`aarch64le` on Raspberry Pi 5 and `x86_64` in QEMU):

- VM console: `QNX pulseguard-qnx 8.0.0 2026/06/05-16:26:03EDT x86pc x86_64`
- Supervisor log on target:
  ```
  [super] PulseGuard on QNX 8.0 / x86_64 - dashboard on 0.0.0.0:8080
  [super] started pg_core    pid 1626135 (prio 50)
  [core] pid 1626135 boot #1 on QNX 8.0 / x86_64
  [display] pid 1626137 serving http://0.0.0.0:8080
  ```
- `/api/state` on QNX reports `"platform":"QNX 8.0 / aarch64"` (or `"QNX 8.0 / x86_64"`), `"qnx":true`, `"sched":"SCHED_RR, QNX priorities 50/45/30/10"`, and the dashboard badge shows the native QNX RT platform.
- Running on real QNX caught four real compile/runtime bugs that the POSIX host shim hid — see [Bugs found by running on real QNX](#bugs-found-by-running-on-real-qnx).

---

## Build & Run

### Requirements
- **QNX SDP 8.0** (free non-commercial license from [qnx.com/getqnx](https://www.qnx.com/getqnx)), installed into `~/qnx800`, including **QNX Image Builder** (`mkqnximage`) for QEMU images.
- **Toolchain:** `qcc` from SDP 8.0 (`-Vgcc_ntoaarch64le` for Raspberry Pi 5 or `-Vgcc_ntox86_64` for QEMU x86_64).
- `make`, `python3` (generates `build/ui_html.h` and runs `scripts/chaos_test.py`).
- On macOS, use QNX Software Center for macOS plus the official QNX Docker build environment ([gitlab.com/qnx/projects/docker-mac](https://gitlab.com/qnx/projects/docker-mac)) to run `make qnx`.

### Target 1 (verified 15/15): Raspberry Pi 5, QNX 8.0 `aarch64le`

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx                                  # ARCH=aarch64le is the default
make deploy TARGET=root@<pi-ip>           # copies build/qnx-aarch64le/pg_* + pulseguard.sh
ssh root@<pi-ip> /data/pulseguard/pulseguard.sh
# open http://<pi-ip>:8080
```

Use the official QNX 8.0 Raspberry Pi 5 BSP / target image. To launch PulseGuard automatically at boot, include [qnx/pulseguard.build](qnx/pulseguard.build) in the board's buildfile and rebuild with `mkifs`.

### Target 2 (verified): QNX 8.0 `x86_64` in QEMU

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx ARCH=x86_64                      # builds build/qnx-x86_64/pg_*

# Build the VM image (needs an ssh public key; create one with ssh-keygen -t ed25519)
./qnx/qemu/mkimage.sh qnxvm ~/.ssh/id_ed25519.pub

# Boot headless with QEMU user-mode networking (SSH :2222, dashboard :8088)
./qnx/qemu/run_vm.sh qnxvm

# Wait for "Startup complete" in qnxvm/output/qemu.out, then deploy and start
./qnx/qemu/deploy.sh 2222                 # set PG_SSH_KEY=~/.ssh/id_ed25519 if needed
# open http://127.0.0.1:8088/
```

### Host Shim (Linux / macOS, for UI & dev work)

```sh
make && make run                          # http://127.0.0.1:8080 (badge: HOST SHIM · NO RT)
```

No SDP installed yet? `./scripts/qnx_syntax_check.sh` syntax-checks all 6 C files in the `__QNXNTO__` branch against the stub headers in `qnx/stub/` (works on both Linux and macOS).

### CLI Options & HTTP API

```sh
./build/host/pg_supervisor \
  [--port 8080] \
  [--bind 127.0.0.1] \        # defaults to 0.0.0.0 on QNX, 127.0.0.1 on host shim
  [--monitor-only] \          # locks fault drills & scenario injection (allows Alarm Pause only)
  [--sim] \                   # force synthetic ECG/pleth model
  [--i2c=/dev/i2c1] \         # override I2C bus path
  [--addr=0x57]               # override MAX30102 7-bit I2C address (0x08..0x77)
```

| Endpoint | Method | Purpose |
|---|---|---|
| `/` | `GET`, `HEAD` | Embedded clinical telemetry dashboard (`src/ui/index.html`) |
| `/api/state` | `GET`, `HEAD` | Vitals, active alarms, core timing/jitter histogram, process table, event log, rolling trends |
| `/api/wave?from=N` | `GET`, `HEAD` | Incremental 250 Hz ECG & plethysmograph ring samples since index `N` |
| `/api/ctl?...` | `POST` | Operator controls (`scenario`, `kill`, `inject`, `hold`, `crash=1`, `stress=0\|1`, `silence=0\|1`); requires header `X-PG-Ctl: 1` |

Example CLI control call:
```sh
curl -X POST -H 'X-PG-Ctl: 1' 'http://127.0.0.1:8080/api/ctl?stress=1'
```

---

## Prove It (15/15 Chaos & Safety Suite)

```sh
./scripts/chaos_test.py http://<target>:<port>     # e.g. http://127.0.0.1:8080 or http://<pi-ip>:8080
```

`chaos_test.py` executes 15 end-to-end fault-isolation, clinical-safety, and security checks:
1. Quiet baseline with plausible HR and SpO₂.
2. **Headline test:** kills `pg_display` for 6 s while simultaneously injecting a desaturation — verifies HTTP is genuinely refused, supervisor restarts `pg_display`, `pg_core` never restarts, `SpO2 LOW` is raised by `pg_core`, and that the alarm timestamp occurred **while the display was dead**.
3. Triggers a `SIGSEGV` inside `pg_display` and verifies full containment (`pg_core` unaffected).
4. Kills `pg_sensor` for 3 s — verifies `SENSOR SIGNAL LOST` triggers near the 50 ms timeout and auto-recovers cleanly.
5. Kills `pg_core` with `hold=30000` — verifies `hold` is rejected on `pg_core` (immediate watchdog restart), `ALARM CORE RESTARTED` is announced, and trend history survives in shared memory.
6. **Asystole core-restart survival:** puts the patient in `ASYSTOLE`, kills `pg_core`, and verifies the restarted core re-raises `ASYSTOLE` with `HR = 0` even with zero beats since restart.
7. Verifies `asystole → normal` recovery restores SpO₂ cleanly with zero false `SpO2 CRITICAL` alarms.
8. Verifies `POST /api/ctl` without `X-PG-Ctl: 1` is rejected (`HTTP 403`) and `HEAD /api/state` returns an empty body (`0 bytes`).

### Reference Run (QNX 8.0 x86_64 QEMU/TCG & Host Shim)

```text
PASS baseline: no alarms, HR plausible - HR 71.44, SpO2 98.01
PASS display was really dead (HTTP refused)
PASS display restarted by supervisor - pid 67159 -> 67718, down 6003 ms
PASS alarm core never restarted - core pid 67157
PASS SpO2 LOW alarm raised by core - eval latency 27 us
PASS alarm raised WHILE the display was dead - display down 6.0 s
PASS display segfault contained - display 67718 -> 67737
PASS sensor loss detected - detect latency 52.8 ms (timeout 50 ms)
PASS sensor restarted and signal restored
PASS core restarted immediately (hold ignored) and boot incremented - pid 67157 -> 67746 in 0.21 s
PASS trend history preserved across core restart
PASS ASYSTOLE re-raised after core restart - core pid 67746 -> 67758, HR 0
PASS asystole -> normal recovery has no false SpO2 CRITICAL - HR 70.42, SpO2 98
PASS CSRF guard rejects POST /api/ctl without X-PG-Ctl header - HTTP 403
PASS HEAD /api/state returns empty body - 0 bytes

timing: 10982 ticks, 0 deadline misses, worst jitter 1034 us, sample->core avg 46 us, sample gaps 0

15/15 checks passed
```

> **Note on QEMU/TCG timing:** Emulated QEMU/TCG measurements prove functional fault isolation on real QNX, not bare-metal RT jitter (host vCPU descheduling introduces occasional spikes). Real-time timing proofs come from bare-metal Raspberry Pi 5 (`aarch64le`) or KVM runs.

---

## Real Sensor: MAX30102 over I²C

`pg_sensor` probes for a **MAX30102** pulse oximeter at startup (default 7-bit I²C address `0x57`) and falls back to the synthetic physiological simulator when no hardware is detected (or when `--sim` is passed).

- **Configuration (`0x2B`):** SpO₂ mode (RED + IR), 4096 nA ADC full-scale range, 200 Hz sample rate, 411 µs pulse width (18-bit resolution), FIFO rollover enabled, ~6.2 mA LED drive (`MAX_LED_AMP` in `src/pg_sensor.c`).
- **Wiring (Pi 5 / Linux / QNX):** `VIN → 3.3 V`, `GND → GND`, `SCL → SCL1`, `SDA → SDA1`.
- **QNX 8.0 (`aarch64le` on Pi 5):** Uses atomic `devctl(DCMD_I2C_SEND / DCMD_I2C_SENDRECV)` with `I2C_ADDRFMT_7BIT` against `/dev/i2c1` (override via `--i2c=` or `PG_I2C_BUS`).
- **Linux / Raspberry Pi OS:** Uses `i2c-dev` (`ioctl(I2C_SLAVE)`) on `/dev/i2c-1`.
- **Signal pipeline & fault safety:** DC removal (EMA) + RMS extraction on RED and IR, smooth adaptive peak detection on IR for HR (down to 0.3% perfusion index), ratio-of-ratios SpO₂ (`110 − 25·R`) seeded on first good sample, FIFO overflow recovery, and a quality gate (`POOR SIGNAL`) for probe-off/motion. If an I²C bus error occurs mid-monitoring, `pg_sensor` halts output cleanly so `pg_core` raises `SENSOR SIGNAL LOST` rather than inventing simulated vitals, and periodically attempts to re-initialize the sensor.

---

## Bugs Found by Running on Real QNX & Auditing

Building with real SDP 8.0 and auditing on live targets caught critical bugs that initial stub checks hid:

1. **Compile error: `EOK` undeclared** (`src/pg_sensor.c`) — added `#include <errno.h>`.
2. **Watchdog killed a healthy alarm core** (`src/pg_supervisor.c`) — multicore QNX could update `core_heartbeat_ns` after supervisor sampled `now`, causing unsigned underflow; fixed with atomic acquire reads and `now > hb` guards.
3. **Core restart loop after backoff** (`src/pg_supervisor.c`) — watchdog grace period now starts when the new core spawns, not when the old core exits.
4. **Coalesced timer pulse caused cascading deadline misses** (`src/pg_platform.c`) — fixed with O(1) grid resync so `next_tick_ns` is always the next grid boundary after `now`.
5. **QNX I²C addressing & MAX30102 register config** (`src/pg_sensor.c`) — set `slave.fmt = I2C_ADDRFMT_7BIT`, switched register reads to atomic `DCMD_I2C_SENDRECV`, corrected `MAX_SPO2CONF_VAL` to `0x2B` (4096 nA / 200 Hz / 18-bit), and halted output on bus error instead of silently falling back to fake normal vitals.
6. **Asystole survival & seqlock parity recovery** (`src/pg_core.c`) — tracked `no_beat_since_ns` so `ASYSTOLE` re-raises after core restarts/dropouts without needing a prior R-peak, and normalized odd `S->seq` on core startup after mid-write `SIGKILL`.

---

## Status

- ✅ **Raspberry Pi 5 (QNX 8.0 `aarch64le`):** compiles and passes all tests **15/15**.
- ✅ **MAX30102 I²C front end:** implemented for Linux `i2c-dev` and QNX `devctl`, **validated on hardware**.
- ✅ **QNX 8.0 `x86_64` (QEMU):** built with SDP 8.0 `qcc`, verified on QNX 8.0 VM.
- ✅ **Host shim (Linux/macOS):** builds with zero warnings under `-Wall -Wextra -Wpedantic -Wconversion`, zero Clang static analyzer warnings, passes ASan/UBSan and `chaos_test.py` **15/15**.
- ✅ **Clinical Telemetry UI & Web Audio:** redesigned clinical workstation dashboard with built-in IEC-style Web Audio alarms, offline zero-CDN assets, and CSRF-hardened operator controls.

---

## Repository Layout

```text
src/            the five isolated processes + shared platform layer (QNX native and POSIX shim)
src/ui/         clinical telemetry dashboard & Web Audio synthesizer (embedded into pg_display)
scripts/        chaos_test.py (15 checks), embed_ui.py, qnx_syntax_check.sh
qnx/            pulseguard.sh launcher, pulseguard.build IFS fragment, QNX 8.0 stub headers
qnx/qemu/       mkimage.sh, run_vm.sh, deploy.sh, mkqnximage snippet templates
docs/           dashboard screenshots (normal, active alarm, fault isolation, timing & jitter)
```

---

## License

Copyright 2026 Christopher Guerrero, Apex Studio LLC. Licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE).

**Not a medical device.** This is a hackathon demonstration only.
