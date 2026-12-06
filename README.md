# VitalWatch: real-time patient-monitor alarm supervisor for QNX 8.0

**Category: Robotics & Medical** · QNX Global Hackathon 2026

VitalWatch is a pure-C, QNX-native patient-monitoring pipeline. Simulated
medical sensors (ECG, SpO2, NIBP) stream readings through a QNX resource
manager (`/dev/vitals`) using native message passing; every reading is
timestamped at the sensor so the pipeline's sensor→consumer latency is
measured, not assumed. On top of this pipeline, VitalWatch adds a
deadline-aware alarm supervisor and a watchdog that detects dead or
stalled components within a bounded time and restarts them, the
properties a real patient monitor needs and the reason it belongs on
a real-time microkernel.

## Status

Working today (verified on QNX 8.0 under QEMU, x86_64):

- `vitalsd`, resource manager publishing `/dev/vitals`; keeps the latest
  reading per sensor, counts readings, measures sensor→manager latency
  from the sender's `ClockCycles()` stamp, echoes every reading to the
  console, and serves a text state snapshot on read
  (`cat /dev/vitals`). Every reading is also mirrored into a
  shared-memory ring (`/dev/shmem/vitals_ring`) for subscribers.
- `sensor_sim`, sensor simulator (`ecg` 4 Hz, `spo2` 1 Hz, `nibp` 0.2 Hz)
  emitting `vital_reading_t` records (see `include/vitals.h`) with a
  plausible resting-patient signal model, plus out-of-envelope
  scenarios (`tachy`, `brady`, `desat`, `hyper`) that drive the patient
  through the alarm thresholds. A count of 0 runs continuously (how
  the watchdog runs its producers), and the one-shot `hang` scenario
  wedges the producer loop for fault-injection demos.
- `alarmd`, alarm supervisor. Subscribes to the vitals stream
  (devctl registration + per-reading pulses from `vitalsd`, drains the
  shared ring), evaluates clinical threshold rules for HR / SpO2 / NIBP
  with two-reading confirmation, runs `SCHED_FIFO`, and on a periodic
  timer pulse prints a sensor→alarm latency histogram and flags
  sensors that have gone silent. Verified on target: WARNING →
  CRITICAL → cleared lifecycle for both HR (tachy scenario) and SpO2
  (desat scenario), mean sensor→alarm latency ~0.35 ms under QEMU TCG.
- `watchdogd`, pipeline supervisor. Owns the whole pipeline: spawns
  `vitalsd`, `alarmd` and continuous sensor producers, and watches
  them via a shared-memory heartbeat table (each component bumps its
  slot while healthy) plus `waitpid` death detection on a 500 ms
  tick. A component that dies is restarted within ~1 s; one whose
  heartbeat freezes past its bound (4–5 s) is SIGKILLed and
  restarted; when `vitalsd` restarts, its dependents restart after
  it in dependency order. Repeated fast deaths back off and are
  eventually given up on. Verified on target: kill and stall faults
  injected into every component class were detected and recovered,
  and the recovered pipeline raised clinical alarms again.
- `fault_inject`, demo fault-injection tool (`kill` / `stall` /
  `resume` a named component, resolved through the watchdog's
  pidfiles). `sensor_sim` also has an in-band one-shot `hang`
  scenario that wedges its own producer loop.
- `vwdash`, console dashboard. A read-only observer: it drains the
  vitals ring from its own cursor (re-evaluating alarmd's clinical
  rules with the same two-reading confirmation), reads the watchdog
  heartbeat table for component liveness, and counts watchdog
  restarts from pidfile pid changes. ANSI in-place redraw at 1–2 Hz
  (or `--plain` frames for log capture), with a live sensor→eval
  latency readout on the same `ClockCycles()` basis as alarmd's
  histogram. Verified on target: frames showed the tachy scenario's
  CRITICAL state (`HR >150 bpm`) and, after `fault_inject kill
  alarmd`, the restarted alarmd's new pid with restarts=1.

The bring-up is written up as a codelab, see
[CODELAB.md](CODELAB.md), *"Zero to a QNX resource manager under
QEMU"*. On-target run logs are kept in `docs/evidence/`. The
demo video is built and verified (6 Dec 2026); next is the
Devpost submission (target 14 Dec 2026).

## Evidence of QNX use

- Native resource manager (`resmgr_attach`, `iofunc_*`) at `/dev/vitals`: `src/vitalsd.c`.
- Native message passing: sensor `write()` → manager `MsgReceive` via the
  resmgr framework; `ClockCycles()`/`SYSPAGE_ENTRY(qtime)` latency
  accounting, `src/vitalsd.c`, `src/sensor_sim.c`.
- Publish/subscribe the QNX way: `devctl` subscription registration,
  a shared-memory ring buffer (`shm_open`/`mmap`), and per-reading
  notification pulses (`MsgSendPulse`), `src/vitalsd.c`, `src/alarmd.c`.
- Real-time scheduling: the supervisor thread runs `SCHED_FIFO`
  (`sched_setscheduler`) and is driven by kernel timer pulses
  (`timer_create` + `SIGEV_PULSE`), `src/alarmd.c`.
- Watchdog supervision: shared-memory heartbeat table, process
  spawning (`posix_spawn`), death/stall detection with bounded-time
  restart, dependency-ordered failover, `src/watchdogd.c`; every
  component heartbeats while healthy (`include/vitals.h`).
- Read-only observability: a second, independent consumer of the
  ring + heartbeat table renders the live console dashboard,
  `src/vwdash.c`.
- Built with the QNX SDP 8.0 toolchain (`qcc -Vgcc_ntox86_64`), baked
  into a `mkqnximage` QEMU system image, `Makefile`, `vm/`.
- Measured on target, logs kept in `docs/evidence/` (latency chart in
  `docs/latency-chart.svg`): the full alarm lifecycle, watchdog
  fault-injection recoveries, dashboard frames, and a 6 Dec 2026
  hardening re-run of the whole supervised pipeline.

## Build & run

Requirements: QNX SDP 8.0 (free QNX Everywhere non-commercial license),
host QEMU (x86_64).

```sh
source ~/qnx/qnx800/qnxsdp-env.sh   # SDP 8.0 environment
make                                # -> build/x86_64/{vitalsd,sensor_sim,alarmd,watchdogd,fault_inject,vwdash}

# Bake the binaries into the QEMU image's data partition and rebuild:
cd vm && mkqnximage --build=all --noprompt && cd ..

# Boot the image headless (serial console on /tmp/vw-serial.sock):
tools/run-vm.sh

# Supervised pipeline (recommended): the watchdog spawns and
# supervises vitalsd + alarmd + continuous ECG/SpO2 producers:
tools/serial.py --send "/data/vitalwatch/watchdogd &"
tools/serial.py --send "/data/vitalwatch/fault_inject kill alarmd"  # watchdog restarts it
tools/serial.py --send "/data/vitalwatch/fault_inject stall ecg"    # heartbeat stall -> restart
tools/serial.py --send "/data/vitalwatch/fault_inject kill vitalsd" # dependency-ordered failover
tools/serial.py --send "slay watchdogd"                             # clean pipeline shutdown

# Console dashboard on the target (q quits in the foreground;
# --plain emits log-friendly frames instead of ANSI redraws):
tools/serial.py --send "/data/vitalwatch/vwdash"

# Long supervised sessions are better driven with the duplex console:
# it logs everything the guest prints and sends commands appended to
# a command file (serial.py's read loop never idles out while the
# continuous producers are running):
tools/console.py --log vm/output/session.log --cmdfile /tmp/vw-cmd &
echo '/data/vitalwatch/watchdogd ecg=tachy spo2 nibp &' >> /tmp/vw-cmd

# Latency / recovery charts from the on-target logs (Devpost-ready):
tools/latency_chart.py              # text report + vm/output/latency-chart.svg

# Or run the components by hand:
tools/serial.py --send "/data/vitalwatch/vitalsd &"
tools/serial.py --send "/data/vitalwatch/alarmd &"
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 8"
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 24 tachy"   # HR alarm fires
tools/serial.py --send "cat /dev/vitals"
```

Target: QNX 8.0.0, x86_64, QEMU (2 vCPU / 1 GB), serial console.

Reproducibility notes (verified from a fresh clone, 6 Dec 2026):

- `make` and `mkqnximage --build=all` work from the tracked files
  alone. `build/`, `vm/output/` and `vm/local/qemu-options` are
  generated by the build and are gitignored.
- The image build finds the VitalWatch binaries through paths
  relative to the `vm/` project dir (`vm/local/snippets/
  data_files.custom`), so a clone at any path bakes its own build.
- The stock `mkqnximage` template ships `vm/local/misc_files/`
  (sample SSH host keys, a sample qtd key and a template shadow
  file). No snippet in this project references it, the image builds
  identically without it, and it is deliberately not tracked: sample
  private keys do not belong in a public repo.
- `tools/run-vm.sh` resolves the VM directory from its own location
  and uses a system `qemu-system-x86_64` unless the pinned QEMU
  extraction in `~/qnx/qemu-host` is present (a quirk of the dev
  machine this project was built on).

## Layout

- `CODELAB.md`, "Zero to a QNX resource manager under QEMU"
  tutorial (SDP install → image build → resource manager →
  pub/sub, scheduling, watchdog)
- `include/vitals.h`, shared vitals data model / wire format /
  subscription interface
- `src/vitalsd.c`, `/dev/vitals` resource manager
- `src/sensor_sim.c`, sensor simulator (alarm scenarios, continuous
  mode, `hang` fault-injection scenario)
- `src/alarmd.c`, alarm supervisor (clinical rules, SCHED_FIFO,
  timer pulses, latency histogram)
- `src/watchdogd.c`, pipeline watchdog (heartbeat supervision,
  bounded-time restart, dependency-ordered failover)
- `src/fault_inject.c`, fault-injection tool for watchdog demos
- `src/vwdash.c`, console dashboard (ring consumer, heartbeat /
  pidfile observer, ANSI + plain renderers)
- `vm/`, `mkqnximage` project (image definition + local snippets)
- `tools/`, host-side VM launcher, serial-console drivers
  (`serial.py` one-shot, `console.py` duplex session console) and
  `latency_chart.py` (log → text/SVG latency + recovery charts)

## License

MIT, see `LICENSE`. This repository contains only VitalWatch source and
build files; the QNX SDP and QNX runtime are BlackBerry IP under the QNX
Development License and are **not** included.
