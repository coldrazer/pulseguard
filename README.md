# PulseGuard

**A bedside vital-signs monitor where a crashed screen can't silence an alarm.**

Built for QNX 8.0 (QNX Everywhere) for the QNX Global Hackathon, **Robotics & Medical** category.
Author: Christopher Guerrero, Apex Studio LLC. License: Apache-2.0 (see [LICENSE](LICENSE)).

> **Not a medical device.** PulseGuard is a hackathon demonstration only. It must not be used to monitor a patient.

## The problem

On many patient monitors the display, the alarm logic and the sensor driver all run in one big program. If the UI crashes, hangs or leaks memory, the alarms can go down with it, and nobody hears that the patient is desaturating.

PulseGuard splits the monitor into separate QNX processes with strict real-time priorities and one-way data flow. If the display crashes, hangs or is killed, the alarm core keeps checking the patient every 10 ms. When the display comes back, it shows what happened while it was gone.

![dashboard](docs/dashboard.png)

## Architecture

```
            MsgSend (sync, 250 Hz)                      shm /pg_state (PROT_READ)
 pg_sensor ───────────────────────►  pg_core  ─────────────────────────────►  pg_display ──► browser
 prio 45   name_open("pulseguard_   prio 50   sole writer of alarm state      prio 10      HTTP :8080
            core")                   │ 100 Hz timer pulse (SIGEV_PULSE)
                                     │ heartbeat
                                     ▼
                              pg_supervisor  prio 30
                              owns all shm · posix_spawn w/ RT priority · waitpid restart · heartbeat watchdog
```

| Process | Prio | Job | If it dies |
|---|---|---|---|
| `pg_core` | 50 | R-peak detection, HR/SpO₂, alarm evaluation with persistence + hysteresis, jitter accounting | Watchdog/supervisor restarts it; trends, log and counters survive in supervisor-owned shm; raises **ALARM CORE RESTARTED** |
| `pg_sensor` | 45 | MAX30102 pulse oximeter over I²C (or the synthetic model when no sensor is present / `--sim`) | Core raises **SENSOR SIGNAL LOST** within ~50 ms; restarted automatically |
| `pg_display` | 10 | Dashboard + JSON API; maps alarm state **read-only** | Nothing clinical happens. Alarms keep firing; the display restarts and shows a recap |
| `pg_supervisor` | 30 | Creates shm, spawns, restarts, executes fault drills | n/a (the root of the tree) |
| `pg_stress` | 9 | Optional all-core CPU hog, used to show timing under load | n/a |

Note for reviewers using `pidin`: while `pg_core` is receive-blocked it can show priority 45. That is QNX priority inheritance from the last `MsgSend` by `pg_sensor`; the timer pulse is delivered at priority 50 and raises it back for each tick.

## Where QNX is used (for reviewers)

| QNX feature | Where |
|---|---|
| `name_attach` / `name_open` pathname-space service discovery | `src/pg_platform.c` → `pg_srv_open`, `pg_cli_open` |
| Synchronous `MsgSend` / `MsgReceive` / `MsgReply`, `_IO_CONNECT` handling, `_PULSE_CODE_DISCONNECT` | `src/pg_platform.c` → `pg_srv_wait`, `pg_cli_send` |
| Timer → `SIGEV_PULSE` at core priority on the same channel (one deterministic receive loop) | `src/pg_platform.c` → `pg_srv_open` |
| `posix_spawn` with `SCHED_RR` priority set at birth | `src/pg_supervisor.c` → `spawn_child` |
| Shared memory with `PROT_READ` mapping for the untrusted UI | `src/pg_display.c` → `main` |
| I²C via `devctl(DCMD_I2C_SEND / DCMD_I2C_RECV)` | `src/pg_sensor.c` |
| `qcc -Vgcc_nto<arch>` toolchain | `Makefile` target `qnx` |
| `mkqnximage` QEMU image with PulseGuard baked in | `qnx/qemu/mkimage.sh`, `qnx/qemu/snippets/` |
| Launcher + IFS buildfile fragment | `qnx/pulseguard.sh`, `qnx/pulseguard.build` |

A POSIX shim (`#ifndef __QNXNTO__`) lets the same code run on Linux/macOS for UI work. The dashboard labels shim runs **HOST SHIM · NO RT**. Those runs have no timing guarantees.

## Evidence of real QNX use

PulseGuard was compiled with `qcc` from QNX SDP 8.0 and run on a QNX 8.0 x86_64 virtual machine (QEMU). From that run:

- VM console: `QNX pulseguard-qnx 8.0.0 2026/06/05-16:26:03EDT x86pc x86_64`
- Supervisor log on the target:
  ```
  [super] PulseGuard on QNX 8.0 / x86_64 - dashboard on port 8080
  [super] started pg_core    pid 1626135 (prio 50)
  [core] pid 1626135 boot #1 on QNX 8.0 / x86_64
  [display] pid 1626137 serving http://0.0.0.0:8080
  ```
- `/api/state` on the target reports `"platform":"QNX 8.0 / x86_64","qnx":true,"sched":"SCHED_RR, QNX priorities 50/45/30/10"`, and the dashboard badge reads `QNX 8.0 / x86_64` (not `HOST SHIM`).
- Running on QNX found three real bugs that the Linux shim never showed. See [Bugs found by running on real QNX](#bugs-found-by-running-on-real-qnx).

## Build & run

### Requirements

- **QNX SDP 8.0** (free non-commercial license from [qnx.com/getqnx](https://www.qnx.com/getqnx)), installed with QNX Software Center into `~/qnx800`, including the **QNX Image Builder** (`mkqnximage`) package.
- **Toolchain:** `qcc` from the SDP, `-Vgcc_ntox86_64` for x86_64 or `-Vgcc_ntoaarch64le` for aarch64. The Makefile adds `-O2 -g -Wall -std=gnu11 -D_QNX_SOURCE` and links `-lm -lsocket`.
- `make`, `python3` (generates `build/ui_html.h` and runs the chaos test).
- For the QEMU target: `qemu-system-x86_64` (tested with QEMU 10.0.13 on a Debian 13 x86_64 Linux host) and an ssh key pair.

QNX SDP 8.0 host tools run on Linux and Windows. On a Mac, use QNX Software Center for macOS plus the official Docker build environment ([gitlab.com/qnx/projects/docker-mac](https://gitlab.com/qnx/projects/docker-mac)) and run `make qnx` inside the container.

### Target 1 (verified): QNX 8.0 x86_64 in QEMU

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx ARCH=x86_64                      # builds build/qnx-x86_64/pg_*

# Build the VM image (needs an ssh public key; create one with ssh-keygen -t ed25519)
qnx/qemu/mkimage.sh qnxvm ~/.ssh/id_ed25519.pub

# Boot it headless with QEMU user-mode networking
qnx/qemu/run_vm.sh qnxvm                  # ssh on 127.0.0.1:2222, dashboard on 127.0.0.1:8088

# Wait for "Startup complete" in qnxvm/output/qemu.out, then deploy and start
qnx/qemu/deploy.sh 2222                   # set PG_SSH_KEY=~/.ssh/id_ed25519 if needed
# open http://127.0.0.1:8088/
```

What the helper scripts do, if you want to run the steps by hand:

1. **Image.** `qnx/qemu/mkimage.sh` runs, inside the VM directory:
   ```sh
   mkqnximage --noprompt --force --type=qemu --arch=x86_64 --cpu=4 --ram=1G \
       --hostname=pulseguard-qnx --ssh-ident=$HOME/.ssh/id_ed25519.pub --build
   ```
   Before that it writes two `mkqnximage` snippet files into `<vm-dir>/local/snippets/`:
   - `system_files.custom` adds `bin/sshd-auth=usr/libexec/sshd-auth` and installs the PulseGuard binaries and launcher under `/system/pulseguard`.
   - `ifs_files.custom` adds the link `/usr/libexec/sshd-auth=/system/bin/sshd-auth`.

   **Why the sshd-auth fix is needed:** the default image ships `sshd` and `sshd-session` but not `sshd-auth`. That `sshd` looks for `/usr/libexec/sshd-auth`, so it logs `/usr/libexec/sshd-auth does not exist or is not executable` at boot and every ssh connection is reset. The two snippets put the binary in the image and link it to the path `sshd` expects. Templates are in `qnx/qemu/snippets/`.

2. **Networking.** `mkqnximage --run` uses a host bridge (`-netdev bridge`), which needs root and a configured `br0`/`virbr0`. `qnx/qemu/run_vm.sh` instead starts QEMU itself with user-mode networking and two host forwards:
   ```
   -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:8088-:8080
   -device virtio-net-pci,netdev=net0
   ```
   Change the ports with `PG_SSH_PORT` / `PG_HTTP_PORT`. It uses KVM when `/dev/kvm` is writable and falls back to TCG software emulation otherwise (`PG_NO_KVM=1` forces TCG). Stop the VM with `kill $(cat qnxvm/output/qemu.pid)`.

3. **Deploy and start.** `qnx/qemu/deploy.sh` copies `build/qnx-x86_64/pg_*` and `qnx/pulseguard.sh` to `/data/pulseguard` on the VM over scp and starts `pulseguard.sh` as root (needed for the RT priorities), logging to `/data/pulseguard/pg.log`. The binaries are also baked into the image at `/system/pulseguard`, so `ssh -p 2222 root@127.0.0.1 /system/pulseguard/pulseguard.sh` works too.

### Target 2 (compiles, not yet run): Raspberry Pi 5, QNX 8.0 aarch64le

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx                                  # ARCH=aarch64le is the default
make deploy TARGET=root@<pi-ip>           # copies to /data/pulseguard over ssh
ssh root@<pi-ip> /data/pulseguard/pulseguard.sh
# open http://<pi-ip>:8080
```

Use the official QNX 8.0 Raspberry Pi 5 BSP / target image. To start PulseGuard at boot, paste `qnx/pulseguard.build` into the board's buildfile and rebuild with `mkifs`. The aarch64le build compiles cleanly with the SDP 8.0 `qcc`; it has **not** been run on Pi 5 hardware yet.

### Host shim (Linux/macOS, for UI work only)

```sh
make && make run                          # http://localhost:8080, badge shows HOST SHIM · NO RT
```

No SDP yet? `./scripts/qnx_syntax_check.sh` syntax-checks the QNX branch against stub headers in `qnx/stub/`. It does not replace a real `qcc` build.

## Prove it

```sh
python3 scripts/chaos_test.py http://<target>:<port>     # e.g. http://127.0.0.1:8088 for the QEMU VM
```

The test kills the display for 6 s **while starting a desaturation**. Then it crashes the display with a NULL dereference, kills the sensor, and kills the alarm core. It checks that the alarm was raised while the display was dead, that the alarm core never restarted for the UI faults, that sensor loss is detected, and that trend history survives a core restart. It prints the tick-jitter and deadline-miss numbers (a miss is a core tick more than 2000 us late).

> **How these numbers were measured.** QNX 8.0 x86_64 guest under **QEMU software emulation (TCG, no KVM)**, 4 vCPUs and 1 GB RAM, on an x86_64 Linux VM. `clock_getres(CLOCK_MONOTONIC)` on the guest reports **1 ms** timer resolution. The pass/fail results show correct fault isolation on real QNX. The timing numbers are **not real-time proof**: emulated vCPUs can be descheduled by the host, which shows up as occasional multi-millisecond spikes. Real timing claims need a Pi 5 or KVM run.

### Chaos test on QNX 8.0 x86_64 (QEMU/TCG), stress off

```
PASS baseline: no alarms, HR plausible - HR 71.77, SpO2 98.01
PASS display was really dead (HTTP refused)
PASS display restarted by supervisor - pid 2011156 -> 2015252, down 6023 ms
PASS alarm core never restarted - core pid 2011138
PASS SpO2 LOW alarm raised by core - eval latency 2358 us
PASS alarm raised WHILE the display was dead - display down 6.0 s
PASS display segfault contained - display 2015252 -> 2019348
PASS sensor loss detected - detect latency 53.9 ms (timeout 50 ms)
PASS sensor restarted and signal restored
PASS core restarted, boot count incremented - pid 2011138 -> 2027522
PASS trend history preserved across core restart

timing: 2917 ticks, 6 deadline misses, worst jitter 7185 us, sample->core avg 64 us, sample gaps 0

11/11 checks passed
```

### Chaos test on QNX 8.0 x86_64 (QEMU/TCG), CPU stress on (`/api/ctl?stress=1`)

```
PASS baseline: no alarms, HR plausible - HR 71.43, SpO2 98
PASS display was really dead (HTTP refused)
PASS display restarted by supervisor - pid 2211861 -> 2277397, down 6016 ms
PASS alarm core never restarted - core pid 2211842
PASS SpO2 LOW alarm raised by core - eval latency 2007 us
PASS alarm raised WHILE the display was dead - display down 6.0 s
PASS display segfault contained - display 2277397 -> 2281493
PASS sensor loss detected - detect latency 52.0 ms (timeout 50 ms)
PASS sensor restarted and signal restored
PASS core restarted, boot count incremented - pid 2211842 -> 2289666
PASS trend history preserved across core restart

timing: 3778 ticks, 5 deadline misses, worst jitter 30102 us, sample->core avg 61 us, sample gaps 0

11/11 checks passed
```

The 30102 us worst case was a single spike recorded right after `pg_stress` started, before the chaos test began. Shortly after the test the counters read 5459 ticks and 7 misses, with 26 ticks more than 1 ms late.

### Timing summary (QEMU/TCG, not real-time proof)

| Measurement | Result |
|---|---|
| Tick rate | 100 Hz held (about 200 ticks per 2 s window) |
| Steady-state tick jitter | about 0.55 to 1.4 ms, consistent with the 1 ms timer resolution |
| Deadline misses, stress off | 6 of 2917 ticks, worst 7185 us |
| Deadline misses, stress on | 5 of 3778 ticks, worst 30102 us (one spike at stress start) |
| SpO2 LOW alarm evaluation latency | 2358 us (stress off), 2007 us (stress on) |
| Sensor-loss detection | 53.9 ms (stress off), 52.0 ms (stress on), against a 50 ms timeout |
| Sensor sample → core, average | 64 us (stress off), 61 us (stress on) |
| Sensor sample gaps | 0 |

For comparison, the Linux host shim (no RT) ran the same test 11/11 with 1739 ticks, 0 misses and 909 us worst jitter. That run uses a different, clock-driven tick, so the numbers are not directly comparable.

The steady 0.5 to 1.4 ms jitter on QNX comes from timer granularity: the 10 ms timer starts at an arbitrary absolute time, and expirations are delivered on the 1 ms clock tick. Aligning the first expiry to a tick boundary or lowering `ClockPeriod()` should shrink it; that has not been done or measured yet.

## Bugs found by running on real QNX

The code had only been syntax-checked against stub headers before. Building with the real SDP and running on QNX found one compile error and three runtime bugs. The Linux shim hid all three runtime bugs. The first QNX chaos run failed (`timeout waiting for SpO2 alarm after display restart`); after the fixes it passes 11/11.

1. **Compile error: `EOK` undeclared** (`src/pg_sensor.c`). `EOK` comes from `<errno.h>`, which the file did not include. The stub headers had hidden this. Fix: `#include <errno.h>`.

2. **Watchdog killed a healthy alarm core** (`src/pg_supervisor.c`). The supervisor read the time, then read the core's heartbeat timestamp. On multicore QNX, `pg_core` (priority 50, another CPU) can tick in between, so the heartbeat is newer than "now". The unsigned `now - heartbeat` then wrapped to a huge value and looked like a stall, and the supervisor sent SIGKILL. The core was being killed every few seconds (41 boots within about a minute). Fix: snapshot the heartbeat once and only treat it as stalled when `now > hb && now - hb > 250 ms`.

3. **Core restart loop after a backoff** (`src/pg_supervisor.c`). The 500 ms watchdog grace period started when the old core *exited*. After the 1 s crash-loop backoff, the grace had already expired when the new core spawned, so the dead core's stale heartbeat got the fresh core killed about 20 ms after start, before its first tick, over and over. Fix: start the grace period when the new core is *spawned*.

4. **One lost timer pulse turned every later tick into a "deadline miss"** (`src/pg_platform.c`, QNX branch). When the core is late, QNX does not queue a second timer pulse while one is still pending (the expirations are coalesced). The resync test `next + period <= now` allowed up to two periods of lag, so after one lost pulse every following tick was measured about 16 ms late until the core restarted. With fixes 2 and 3 but not this one, a run reported 1722 misses in 5980 ticks; after the fix the same test reports 6 in 2917. Fix: resync while `next <= now`, so the next expected tick is always the next grid point after now.

The full diff is small (3 files). After the fixes the host shim build still passes 11/11.

## Real sensor: MAX30102 over I²C

`pg_sensor` uses a **MAX30102** pulse oximeter by default (I²C address `0x57`) and falls back to the synthetic model when no sensor answers. It is configured for SpO₂ mode (RED + IR), 200 Hz, 411 µs pulse width, 4096 nA ADC range, rollover FIFO, ~6 mA LED current (raise `MAX_LED_AMP` in `src/pg_sensor.c` if the signal is weak).

**Wiring** (both platforms): VIN → 3.3 V, GND → GND, SCL → SCL1, SDA → SDA1.

- **Linux / Raspberry Pi OS**: enable I²C (`dtparam=i2c_arm=on`), device `/dev/i2c-1` (override with `--i2c=` or `PG_I2C_BUS`).
- **QNX on the Pi 5**: start the BSP's I²C resource manager; the default device is **`/dev/i2c1`**. The QNX transport uses `devctl(DCMD_I2C_SEND / DCMD_I2C_RECV)` per the [QNX I2C framework](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.custom_bsp/topic/i2c/i2c_framework_DCMD_I2C_SEND.html). It compiles with the real SDP headers but has not been exercised on hardware; if your BSP differs, this is the one place to adjust.

**What runs where:** the sensor removes the DC component (EMA) from both channels, feeds the *IR* pulsatile waveform to the alarm core (whose peak detector produces heart rate, the same pipeline as the simulated ECG), and computes SpO₂ by ratio-of-ratios, `SpO₂ ≈ 110 − 25·R` with R smoothed over ~3 s. A quality gate (probe off, weak or over-modulated signal) marks samples "no reading" so the core suppresses false alarms instead of announcing bradycardia on an empty finger. Only the **dropout** scenario works on real hardware (it mimics the probe falling off); the other scenarios need `--sim`.

`--sim` forces the synthetic model; `--addr=0x57` overrides the I²C address. In the QEMU VM there is no I²C bus, so the sensor logs `no MAX30102 on /dev/i2c1 - running SIMULATOR` and uses the synthetic model.

## Demo video plan (under 3 min)

1. 0:00 Normal sinus on QNX 8.0 (QEMU x86_64, or a Pi 5 if hardware is ready). Point at the `QNX 8.0 / x86_64` badge and show `uname`/`pidin` in a terminal.
2. 0:20 Trigger tachycardia, then asystole: alarm bar, latency in the log.
3. 0:50 **Headline:** "Kill display for 6 s + start desaturation". The screen goes dark, the patient desaturates, the display returns, and the recap shows the SpO₂ alarms raised during the outage.
4. 1:40 Turn on CPU stress. Show the jitter histogram and deadline-miss counter; on QEMU, say plainly that this is emulated timing.
5. 2:10 Kill the alarm core. The watchdog restarts it, with history intact.
6. 2:40 Architecture slide and the "bugs found on real QNX" list.

## Status

- ✅ **QNX 8.0 x86_64: verified in QEMU.** Built with SDP 8.0 `qcc`, run on a QNX 8.0 x86_64 VM, chaos test 11/11 with stress off and on. Timing measured only under TCG software emulation, so it is not real-time proof.
- 🟡 **Raspberry Pi 5 (QNX 8.0 aarch64le): compiles, not yet run on hardware.**
- 🟡 **MAX30102 I²C front end: implemented for Linux i2c-dev and QNX `devctl`, compiles for QNX, not validated on hardware.** Falls back to the simulator automatically when no sensor is found.
- ✅ Host shim: builds warning-free; `chaos_test.py` passes 11/11.
- The demo signal is synthetic. `acquire()` in `src/pg_sensor.c` is the one function to replace for another front end.

## Repository layout

```
src/            the five processes + shared platform layer (QNX native and POSIX shim)
src/ui/         dashboard (embedded into pg_display at build time)
scripts/        chaos_test.py, embed_ui.py, qnx_syntax_check.sh
qnx/            pulseguard.sh launcher, pulseguard.build IFS fragment, stub headers
qnx/qemu/       mkimage.sh, run_vm.sh, deploy.sh, mkqnximage snippet templates
docs/           screenshot
```

## License

Copyright 2026 Christopher Guerrero, Apex Studio LLC. Licensed under the Apache License, Version 2.0. See [LICENSE](LICENSE).

**Not a medical device.** This is a hackathon demonstration only.
