# VitalWatch — real-time patient-monitor alarm supervisor for QNX 8.0

**Category: Robotics & Medical** · QNX Global Hackathon 2026

VitalWatch is a pure-C, QNX-native patient-monitoring pipeline. Simulated
medical sensors (ECG, SpO₂, NIBP) stream readings through a QNX resource
manager (`/dev/vitals`) using native message passing; every reading is
timestamped at the sensor so the pipeline's sensor→consumer latency is
measured, not assumed. On top of this pipeline, VitalWatch adds a
deadline-aware alarm supervisor and a watchdog with bounded-time failover
(roadmap below) — the properties a real patient monitor needs and the
reason it belongs on a real-time microkernel.

## Status

Working today (verified on QNX 8.0 under QEMU, x86_64):

- `vitalsd` — resource manager publishing `/dev/vitals`; keeps the latest
  reading per sensor, counts readings, measures sensor→manager latency
  from the sender's `ClockCycles()` stamp, echoes every reading to the
  console, and serves a text state snapshot on read
  (`cat /dev/vitals`). Every reading is also mirrored into a
  shared-memory ring (`/dev/shmem/vitals_ring`) for subscribers.
- `sensor_sim` — sensor simulator (`ecg` 4 Hz, `spo2` 1 Hz, `nibp` 0.2 Hz)
  emitting `vital_reading_t` records (see `include/vitals.h`) with a
  plausible resting-patient signal model, plus out-of-envelope
  scenarios (`tachy`, `brady`, `desat`, `hyper`) that drive the patient
  through the alarm thresholds.
- `alarmd` — alarm supervisor. Subscribes to the vitals stream
  (devctl registration + per-reading pulses from `vitalsd`, drains the
  shared ring), evaluates clinical threshold rules for HR / SpO₂ / NIBP
  with two-reading confirmation, runs `SCHED_FIFO`, and on a periodic
  timer pulse prints a sensor→alarm latency histogram and flags
  sensors that have gone silent. Verified on target: WARNING →
  CRITICAL → cleared lifecycle for both HR (tachy scenario) and SpO₂
  (desat scenario), mean sensor→alarm latency ~0.35 ms under QEMU TCG.

Roadmap: fault injection + watchdog failover → console dashboard →
demo video.

## Evidence of QNX use

- Native resource manager (`resmgr_attach`, `iofunc_*`) at `/dev/vitals`
  — `src/vitalsd.c`.
- Native message passing: sensor `write()` → manager `MsgReceive` via the
  resmgr framework; `ClockCycles()`/`SYSPAGE_ENTRY(qtime)` latency
  accounting — `src/vitalsd.c`, `src/sensor_sim.c`.
- Publish/subscribe the QNX way: `devctl` subscription registration,
  a shared-memory ring buffer (`shm_open`/`mmap`), and per-reading
  notification pulses (`MsgSendPulse`) — `src/vitalsd.c`, `src/alarmd.c`.
- Real-time scheduling: the supervisor thread runs `SCHED_FIFO`
  (`sched_setscheduler`) and is driven by kernel timer pulses
  (`timer_create` + `SIGEV_PULSE`) — `src/alarmd.c`.
- Built with the QNX SDP 8.0 toolchain (`qcc -Vgcc_ntox86_64`), baked
  into a `mkqnximage` QEMU system image — `Makefile`, `vm/`.

## Build & run

Requirements: QNX SDP 8.0 (free QNX Everywhere non-commercial license),
host QEMU (x86_64).

```sh
source ~/qnx/qnx800/qnxsdp-env.sh   # SDP 8.0 environment
make                                # -> build/x86_64/{vitalsd,sensor_sim,alarmd}

# Bake the binaries into the QEMU image's data partition and rebuild:
cd vm && mkqnximage --build=all --noprompt && cd ..

# Boot the image headless (serial console on /tmp/vw-serial.sock):
tools/run-vm.sh
tools/serial.py --send "/data/vitalwatch/vitalsd &"
tools/serial.py --send "/data/vitalwatch/alarmd &"
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 8"
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 24 tachy"   # HR alarm fires
tools/serial.py --send "cat /dev/vitals"
```

Target: QNX 8.0.0, x86_64, QEMU (2 vCPU / 1 GB), serial console.

## Layout

- `include/vitals.h` — shared vitals data model / wire format /
  subscription interface
- `src/vitalsd.c` — `/dev/vitals` resource manager
- `src/sensor_sim.c` — sensor simulator (with alarm scenarios)
- `src/alarmd.c` — alarm supervisor (clinical rules, SCHED_FIFO,
  timer pulses, latency histogram)
- `vm/` — `mkqnximage` project (image definition + local snippets)
- `tools/` — host-side VM launcher + serial-console driver

## License

MIT — see `LICENSE`. This repository contains only VitalWatch source and
build files; the QNX SDP and QNX runtime are BlackBerry IP under the QNX
Development License and are **not** included.
