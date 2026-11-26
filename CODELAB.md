# Zero to a QNX resource manager under QEMU

*A hands-on codelab: install the QNX SDP 8.0 toolchain, build a bootable
QNX 8.0 image, boot it headless under QEMU on a Linux host, and write the
canonical QNX program — a **resource manager** — then grow it with the
idioms that make QNX worth using: native message passing, pulses,
`devctl`, shared-memory publish/subscribe, `SCHED_FIFO` priorities,
kernel timers, and watchdog supervision.*

The running example is **VitalWatch**, the project in this repository: a
patient-monitor pipeline in which simulated sensors (ECG, SpO₂, NIBP)
stream readings into a resource manager at `/dev/vitals`, an alarm
supervisor evaluates clinical rules against the stream, and a watchdog
keeps the whole pipeline alive. By the end of the core lesson (Steps
1–4) you will have the resource manager and a sensor client running on
QNX 8.0 under QEMU. Steps 5–8 are guided tours of the rest of the
system, with the real code and the real numbers it produced.

**Audience:** a competent C developer who has never used QNX. POSIX
knowledge transfers; the QNX-specific parts are explained as they
appear.

**Time:** ~1 hour for Steps 1–4 (plus ~10 minutes of SDP download/
install), ~30 minutes for the guided tours.

**You need:**

- A Linux x86_64 host (this project was built on Ubuntu 24.04) with a
  few GB of free disk — the SDP install is ~3.6 GB.
- A free **myQNX account** and the free **QNX Everywhere
  non-commercial license** for SDP 8.0 (Step 1). The license is
  personal to the account holder.
- Host **QEMU** (`qemu-system-x86_64`). No KVM is required — everything
  here was developed and measured under pure TCG emulation, so a
  modest VM or laptop works fine.
- This repository.

> **A note on numbers.** Every measurement quoted below is real output
> captured from this system (logs live in `vm/output/`). Because the
> host had no KVM, the guest ran under QEMU's TCG emulator; on real
> hardware or with KVM the latencies only get better. Treat the
> numbers as "even under emulation" evidence, not best-case marketing.

---

## The mental model (read this first)

QNX is a **microkernel**: the kernel itself does little more than
scheduling, interrupt handling, and **message passing**. Everything
else — filesystems, network stacks, device drivers — is an ordinary
process. Those server processes are called **resource managers**:
a resource manager registers a pathname (say, `/dev/vitals`) in the
process manager's namespace, and from then on, any process that calls
`open()`/`read()`/`write()`/`devctl()` on that path is really sending
messages to your process. The C library and the resource-manager
framework hide the messaging; your code sees familiar-looking I/O
callbacks.

Three consequences drive everything in this codelab:

1. **Your "driver" is just a program.** It can be started with `&`,
   killed with `slay`, debugged with a debugger, and restarted by a
   watchdog — no kernel modules, no reboot.
2. **Message passing is the IPC, and it is synchronous.** A client's
   `write()` blocks until the manager replies. That rendezvous is
   what makes end-to-end latency measurable and meaningful.
3. **Pulses are the escape hatch.** A pulse is a tiny, non-blocking,
   fixed-size notification (a code + a 32-bit value) delivered to a
   channel — QNX's equivalent of an interrupt you can send from
   userspace. Step 5 uses pulses to build a publish/subscribe stream
   on top of the manager.

---

## Step 1 — Get the SDP 8.0 toolchain and license running

### 1a. Account and license (human steps, ~15 minutes)

1. Create a free account at **myQNX** (qnx.com → myQNX login).
2. While logged in, complete the **QNX Everywhere license form** to
   request the *QNX Development License – Non-Commercial (QDL) for
   SDP 8.0*. It is free for individual, non-commercial use.
3. In the myQNX **License Manager**, **accept and deploy** the license.
   QNX says to allow up to an hour for it to appear in your profile.
   Nothing in the Software Center will install until this is done.

The license key itself lives in the Software Center's license store
on your machine. **Never print it, paste it into a script, or commit
it** — the commands below authenticate with your myQNX credentials
and refer to the key only by its state (`Activated`).

### 1b. Install the QNX Software Center (headless)

Download the QNX Software Center installer
(`qnx-setup-<version>-linux.run`, here 2.0.4) from QNX while logged
in with your myQNX account, and run it. It installs the GUI and the
command-line tool to `~/qnx/qnxsoftwarecenter/`; on a headless host
you only need the CLI, `qnxsoftwarecenter_clt`:

```sh
CLT=~/qnx/qnxsoftwarecenter/qnxsoftwarecenter_clt
```

### 1c. Sync the license, mirror, and install the SDP baseline

```sh
# Pull your license keys from myQNX and confirm the SDP 8.0 key is live:
$CLT -syncLicenseKeys -myqnx.user you@example.com -myqnx.password '…'
$CLT -listLicenseKeys        # the SDP 8.0 key must show "Activated"

# Download the qnx800 baseline into the local repository cache:
$CLT -mirrorBaseline qnx800 -myqnx.user you@example.com -myqnx.password '…'

# Install it (this took ~10 minutes and ~3.6 GB here):
$CLT -installBaseline qnx800 \
     -destination ~/qnx/qnx800 -profile com.qnx.qnx800_1 \
     -myqnx.user you@example.com -myqnx.password '…'
```

> ⚠️ **Pitfall — always install with an explicit `-destination` and
> `-profile`.** An early attempt here ran an install command without
> them; the tool cheerfully logged `Removing installation folder
> /home/hatch/qnx/qnx800 with profile id null` and deleted the
> existing SDP tree before failing. The explicit form above (the same
> one used for every later package install) is the safe one.

Optionally, add the prebuilt QEMU quick-start image (Route A in
Step 2) the same way — note the explicit destination/profile again,
plus `-unmanaged`:

```sh
$CLT -installPackage com.qnx.qnx800.quickstart.qemu \
     -destination ~/qnx/qnx800 -profile com.qnx.qnx800_1 -unmanaged \
     -myqnx.user you@example.com -myqnx.password '…'
```

### 1d. Enter the SDP environment and verify the toolchain

```sh
source ~/qnx/qnx800/qnxsdp-env.sh
which qcc ntox86_64-gcc mkqnximage
qcc -V          # lists the target variants; we use gcc_ntox86_64
```

Every build/boot command in this codelab assumes this environment is
sourced. If a command suddenly can't find `qcc` or `mkqnximage`, that
is the first thing to check.

**Checkpoint:** `qcc`, the x86_64 cross-compiler driver, and
`mkqnximage`, the image builder, are on your `PATH`, and
`-listLicenseKeys` shows your SDP 8.0 license **Activated**.

---

## Step 2 — Build a bootable QNX 8.0 image and boot it headless

There are two official ways to get a QNX system running under QEMU:

- **Route A — QSTI (Quick Start Target Image):** install the
  `com.qnx.qnx800.quickstart.qemu` package (Step 1c), run its
  `unpack_qemu_image.sh`, and boot a ready-made desktop system.
  Fastest first boot; a fixed system you don't control.
- **Route B — generated image (`mkqnximage`):** describe the system
  (architecture, CPU/RAM, hostname, extra files) in a small project
  and let `mkqnximage` assemble an IFS (image filesystem) + disk
  image with *your* binaries baked in. This is the SDP Quick Start's
  own development loop, and the one this project uses — the rebuild
  cycle is "edit C → `make` → `mkqnximage --build` → reboot guest".

### 2a. The image project (`vm/`)

The generated project lives in `vm/`. The parts that matter:

- `vm/local/options` — the system description. Ours selects
  `OPT_TYPE='qemu'`, `OPT_ARCH='x86_64'`, `OPT_CPU='2'`,
  `OPT_RAM='1G'`, `OPT_HOSTNAME='vitalwatch'`. (The `mkqnximage`
  defaults are 8 CPUs / 4 GB — dial them down to what your host can
  actually give an emulator.)
- `vm/local/snippets/data_files.custom` — files added to the data
  partition. This is how the VitalWatch binaries get into the image:

  ```make
  # VitalWatch binaries -> /data/vitalwatch/ on the target
  [uid=0 gid=0 dperms=755 type=dir] vitalwatch
  [uid=0 gid=0 perms=755] vitalwatch/vitalsd=/home/hatch/workspace/qnx-hackathon/vitalwatch/build/x86_64/vitalsd
  [uid=0 gid=0 perms=755] vitalwatch/sensor_sim=/home/hatch/workspace/qnx-hackathon/vitalwatch/build/x86_64/sensor_sim
  # …alarmd, watchdogd, fault_inject, vwdash follow the same pattern
  ```

  (Adjust the host paths to wherever you cloned the repo.)

### 2b. Build the image

From the repository root, with the SDP environment sourced and the
binaries built (Step 3d shows the `make`):

```sh
cd vm && mkqnximage --build=all --noprompt && cd ..
```

This produces `vm/output/ifs.bin` (the boot image) and
`vm/output/disk-qemu` (the disk image).

### 2c. Boot it — headless, serial console, user networking

`mkqnximage --run` tries to set up **bridge networking**
(`virbr0`/`br0`), which a container/VM host often can't provide. The
robust alternative is to launch QEMU directly with **user networking
(slirp)** and the serial console on a Unix socket. That is exactly
what `tools/run-vm.sh` does:

```sh
tools/run-vm.sh
```

The essential QEMU invocation inside it:

```sh
qemu-system-x86_64 \
  -m 1G -smp 2 -cpu max \
  -kernel output/ifs.bin \
  -drive file=output/disk-qemu,if=ide,format=raw \
  -netdev user,id=net0,hostfwd=tcp::22222-:22 \
  -device virtio-net-pci,netdev=net0,mac=52:54:00:d5:45:e8,romfile= \
  -display none \
  -serial unix:/tmp/vw-serial.sock,server,nowait \
  -monitor unix:/tmp/vw-mon.sock,server,nowait
```

Worth knowing: `-kernel` boots the IFS directly (no BIOS boot of the
disk), SSH is forwarded to host port 22222 if you want it, and the
guest's console is the socket `/tmp/vw-serial.sock` — no window, no
VNC, everything scriptable.

> ⚠️ **Pitfall — pin your QEMU in one launcher script.** On this
> host, the root filesystem did not persist `apt` installs across
> sessions: `/usr/bin/qemu-system-x86_64` literally vanished between
> one working session and the next. QEMU 8.2.2 now lives extracted
> from the package cache in `~/qnx/qemu-host/`, and `run-vm.sh` sets
> `LD_LIBRARY_PATH`, `QEMU_MODULE_DIR` and the `-L` firmware paths to
> match. Whatever your host's quirk is, the lesson generalises:
> one script that knows where QEMU and its firmware live, used every
> time.

### 2d. Drive the console and prove the boot

`tools/serial.py` connects to the socket, optionally sends a command
(followed by CR), and prints whatever the guest answers:

```sh
tools/serial.py --send "uname -a"
tools/serial.py --send "pidin info | head -8"
```

Real output from this system (`vm/output/boot.log`):

```text
QNX vitalwatch 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64
---
CPU:X86_64 Release:8.0.0  FreeMem:869MB/1023MB BootTime:Nov 26 08:44:01 UTC 2026
Processes: 18, Threads: 110
Processor1: 686 AMD 686 F6M6S3 1495MHz FPU
Processor2: 686 AMD 686 F6M6S3 1495MHz FPU
```

You get a root shell on the serial console (auto-login). `pidin` is
QNX's process/thread inspector — `pidin info` shows release, free
memory and CPUs, exactly the boot proof above.

**Checkpoint:** a QNX 8.0.0 x86_64 system, hostname `vitalwatch`,
answers on the serial console. Everything from here is guest-side
development with a host-side cross-compiler.

---

## Step 3 — The resource manager: `/dev/vitals`

This is the core lesson. We will build `vitalsd`
(`src/vitalsd.c`): a resource manager that owns the pathname
`/dev/vitals`. Sensor processes `write()` fixed-size reading records
to it; the manager keeps the latest reading per sensor, counts
readings, measures how long each reading was in flight, and serves a
text snapshot to anyone who `read()`s the device — so `cat
/dev/vitals` becomes a free status page.

### 3a. Define the wire format first

In QNX, the "protocol" between a client and a resource manager is
just the bytes in the messages. VitalWatch's whole system speaks one
record type, defined in `include/vitals.h`:

```c
#define VITALS_MAGIC 0x56574154u /* "VWAT" */
#define VITALS_NA (-1)

typedef enum {
    VSENSOR_ECG = 1,  /* heart rate from ECG lead */
    VSENSOR_SPO2 = 2, /* pulse oximetry: SpO2 + pulse rate */
    VSENSOR_NIBP = 3  /* non-invasive blood pressure cuff */
} vital_sensor_t;

typedef struct {
    uint32_t magic;        /* VITALS_MAGIC */
    uint32_t sensor;       /* vital_sensor_t */
    uint32_t seq;          /* per-sensor sequence number, wraps */
    uint64_t t_cycles;     /* ClockCycles() at sample time (sender) */
    int32_t hr_bpm_x10;    /* heart rate, bpm * 10, or VITALS_NA */
    int32_t spo2_x10;      /* SpO2, percent * 10, or VITALS_NA */
    int32_t nibp_sys_mmhg; /* systolic mmHg, or VITALS_NA */
    int32_t nibp_dia_mmhg; /* diastolic mmHg, or VITALS_NA */
} vital_reading_t;
```

Three design choices to notice:

- **Fixed-point values** (`hr_bpm_x10` is bpm × 10). The format stays
  exact and printable on a bare console — no floating point needed
  anywhere in the pipeline.
- **`VITALS_NA` for "not measured".** An ECG lead doesn't measure
  SpO₂; rather than three record types, one record carries `-1` in
  the fields a sensor doesn't own.
- **`t_cycles`, stamped by the sender.** `ClockCycles()` reads the
  CPU's cycle counter. Because the sender stamps the record *before*
  the `write()`, the manager can compute true sensor→manager latency
  on every single reading (Step 4c). Instrumentation is in the
  protocol, not bolted on.

### 3b. Register the pathname

The skeleton of every resource manager is the same four moves:
create a dispatch handle, fill in the I/O function table (the
`iofunc_*` layer provides POSIX-correct defaults for everything),
attach your path, then block-and-dispatch forever. From
`src/vitalsd.c:main()`:

```c
    if ((dpp = dispatch_create()) == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    memset(&resmgr_attr, 0, sizeof(resmgr_attr));
    resmgr_attr.nparts_max = 1;
    resmgr_attr.msg_max_size = 2048;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.write = io_write;     /* sensor readings arrive here   */
    io_funcs.read = io_read;       /* text snapshot served here     */
    io_funcs.devctl = io_devctl;   /* subscription control (Step 5) */

    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    if (resmgr_attach(dpp, &resmgr_attr, "/dev/vitals", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach /dev/vitals");
        return EXIT_FAILURE;
    }

    printf("[vitalsd] /dev/vitals resource manager up (pid %d)\n", getpid());

    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
```

That is the entire "driver registration". `resmgr_attach()` puts
`/dev/vitals` in the namespace; `S_IFCHR | 0666` makes it a
character device anyone may open. `vitalsd` is single-threaded, so
its state needs no locks — the dispatch loop serialises everything.

### 3c. Handle writes: messages wearing a `write()` costume

When a client calls `write(fd, &rec, sizeof(rec))`, the C library
packages the bytes into a message and the framework calls
`io_write()`. The handler verifies the message with the `iofunc_*`
helper, then pulls each record out of the message buffer with
`resmgr_msgread()`:

```c
static int io_write(resmgr_context_t *ctp, io_write_t *msg,
                    iofunc_ocb_t *ocb)
{
    int status;
    int nbytes;
    int off;

    status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;

    if (msg->i.xtype != _IO_XTYPE_NONE)
        return _RESMGR_ERRNO(EINVAL);

    nbytes = msg->i.nbytes;
    off = sizeof(msg->i);
    while (nbytes >= (int)sizeof(vital_reading_t)) {
        vital_reading_t rec;
        if (resmgr_msgread(ctp, &rec, sizeof(rec), off) != sizeof(rec))
            break;
        handle_reading(&rec);
        off += sizeof(rec);
        nbytes -= sizeof(rec);
    }

    _IO_SET_WRITE_NBYTES(ctp, msg->i.nbytes);
    return _RESMGR_NPARTS(0);
}
```

`handle_reading()` validates the magic, updates the per-sensor state,
and echoes the reading to the manager's console (you'll see that
output in Step 4). Note what did *not* happen: no ioctl-style
backdoor, no shared file — the client's `write()` **was** a
`MsgSend` to this process, and the reply that unblocks the client is
generated by returning from this callback.

### 3d. Build it

The `Makefile` cross-builds every component with `qcc` for the
x86_64 QNX target (`-Vgcc_ntox86_64`):

```sh
source ~/qnx/qnx800/qnxsdp-env.sh
make        # -> build/x86_64/{vitalsd,sensor_sim,alarmd,watchdogd,fault_inject,vwdash}
```

Then bake and boot as in Step 2b/2c:

```sh
cd vm && mkqnximage --build=all --noprompt && cd ..
tools/run-vm.sh
```

### 3e. Run it

```sh
tools/serial.py --send "/data/vitalwatch/vitalsd &"
```

```text
[vitalsd] vitals ring up at /dev/shmem/vitals_ring (256 entries)
[vitalsd] /dev/vitals resource manager up (pid 618498)
```

(The ring line is Step 5's machinery announcing itself; ignore it
for now.) `/dev/vitals` exists. There is just nothing talking to it
yet.

**Checkpoint:** you have written, built, baked, booted and started a
real QNX resource manager. Everything so far is ~150 lines of
framework-facing code — the `iofunc_*` defaults did the rest.

---

## Step 4 — A client: `sensor_sim`, and reading the snapshot

### 4a. The client is embarrassingly ordinary

`src/sensor_sim.c` simulates a patient sensor. Its whole interface
with the system is POSIX:

```c
    fd = open("/dev/vitals", O_WRONLY);
    if (fd < 0) {
        perror("open /dev/vitals (is vitalsd running?)");
        return EXIT_FAILURE;
    }
    /* …fill in a vital_reading_t rec… */
    rec.t_cycles = ClockCycles();

    if (write(fd, &rec, sizeof(rec)) != sizeof(rec)) {
        perror("write /dev/vitals");
        /* … */
    }
```

No QNX-specific client API at all: `open`, `write`, `close`. The
QNX-ness is on the server side and in `ClockCycles()`. Each sensor
kind emits at a realistic rate — ECG 4 Hz, SpO₂ 1 Hz, NIBP every
5 s — with values from a small resting-patient model (slow sinusoidal
drift plus noise, deterministic seed, so demo runs are
reproducible).

### 4b. Run a sensor, watch the manager

```sh
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 8"
```

Real output (`vm/output/pipeline.log`):

```text
[sensor_sim] ecg -> /dev/vitals, 8 readings at 4.0 Hz
[vitalsd] ECG  seq=0      hr=73.4 spo2=-- nibp=--/-- lat=1048us total=1
[vitalsd] ECG  seq=1      hr=72.2 spo2=-- nibp=--/-- lat=383us total=2
[vitalsd] ECG  seq=2      hr=71.6 spo2=-- nibp=--/-- lat=239us total=3
[vitalsd] ECG  seq=3      hr=71.3 spo2=-- nibp=--/-- lat=204us total=4
[vitalsd] ECG  seq=4      hr=73.1 spo2=-- nibp=--/-- lat=234us total=5
[vitalsd] ECG  seq=5      hr=71.6 spo2=-- nibp=--/-- lat=229us total=6
[vitalsd] ECG  seq=6      hr=73.6 spo2=-- nibp=--/-- lat=244us total=7
[vitalsd] ECG  seq=7      hr=72.2 spo2=-- nibp=--/-- lat=368us total=8
[sensor_sim] ecg done (8 readings)
```

Eight readings, heart rate ≈ 71–74 bpm, each one acknowledged by the
manager. The pipeline is alive.

### 4c. Latency, measured — not assumed

Look at the `lat=` field: 204–1048 µs. That is the time from the
sensor stamping `t_cycles` (just before `write()`) to the manager
processing the record — computed inside `handle_reading()`:

```c
    uint64_t now = ClockCycles();
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    /* … */
    if (cps && now >= rec->t_cycles) {
        st->last_latency_us = (now - rec->t_cycles) * 1000000u / cps;
        if (st->last_latency_us > st->max_latency_us)
            st->max_latency_us = st->last_latency_us;
    }
```

`SYSPAGE_ENTRY(qtime)->cycles_per_sec` is how QNX code converts
cycle counts to wall time (the syspage is the kernel-published
read-only data page every process can read). Under TCG emulation the
first reading pays cache/warm-up costs (~1 ms); steady state is
~200–400 µs. This one design decision — *stamp at the source* —
turns every later component's latency claims into arithmetic instead
of opinion.

### 4d. Read the snapshot

`io_read()` in `vitalsd.c` builds a text snapshot of the latest
state whenever a reader starts at offset 0, so the most ordinary
Unix command becomes the status page:

```sh
tools/serial.py --send "cat /dev/vitals"
```

```text
VitalWatch /dev/vitals snapshot (total readings: 11)
ECG  count=8        last_seq=7      hr_x10=722 spo2_x10=-1 nibp=-1/-1 lat_us=368 max_lat_us=1048
SpO2 count=3        last_seq=2      hr_x10=736 spo2_x10=978 nibp=-1/-1 lat_us=255 max_lat_us=275
```

Per-sensor counts, last sequence numbers, latest values, and the
last/max latency per sensor — served by the same process that owns
the write path, through the same pathname.

**Checkpoint — end of the core lesson.** You have: a licensed SDP
8.0 toolchain, a self-built QNX 8.0 QEMU image, a resource manager
owning `/dev/vitals`, a client producing readings over native
message passing, per-reading latency accounting, and a `cat`-able
state snapshot. The remaining steps grow this into a supervised,
alarm-raising pipeline — each is a self-contained "next step" you
can stop after.

---

## Step 5 — Going further: publish/subscribe with devctl, a shared-memory ring, and pulses

A second consumer changes the design problem. The alarm supervisor
(`src/alarmd.c`) needs *every* reading, as it happens. It could poll
`cat /dev/vitals` — losing readings between polls and learning
nothing about latency — or `vitalsd` could `MsgSend` every reading
to every consumer, coupling the manager's write path to its slowest
subscriber. QNX offers a cleaner idiom, and it is the one VitalWatch
uses:

1. The manager **mirrors every reading into a shared-memory ring
   buffer**.
2. A consumer **registers for notification** with a `devctl()` on
   `/dev/vitals`, handing the manager a channel to pulse.
3. Per reading, the manager stores the record, advances the ring's
   sequence counter, and **pulses** each subscriber. Subscribers
   wake, drain the ring from their own cursor, and go back to sleep.
   No polling, no per-reading message traffic — and the sensor's
   `t_cycles` stamp survives end to end.

### 5a. The interface (include/vitals.h)

```c
#define VITALS_RING_NAME "/vitals_ring"
#define VITALS_RING_LEN 256u /* power of two */

typedef struct {
    volatile uint64_t write_seq; /* total readings published so far */
    vital_reading_t entries[VITALS_RING_LEN];
} vital_ring_t;

typedef struct {
    int32_t pid;            /* subscriber process id */
    int32_t chid;           /* subscriber channel id */
    int32_t pulse_code;     /* pulse code delivered on each new reading */
    int32_t pulse_priority; /* priority of the notification pulse */
} vital_subscribe_t;

/* devctl() command on /dev/vitals: register for new-reading pulses. */
#define VITALS_DCMD_SUBSCRIBE __DIOT(_DCMD_MISC, 0x56, vital_subscribe_t)
```

`devctl` commands are defined with the `_DCMD_*` macros; `_DCMD_MISC`
is the miscellaneous device class, and `__DIOT` declares a
data-transferring input command. The ring is a plain `shm_open`/
`mmap` object named `/vitals_ring` (it appears as
`/dev/shmem/vitals_ring`); 256 entries, indexed by
`seq & (VITALS_RING_LEN - 1)`.

### 5b. Manager side: publish, then pulse

In `vitalsd.c`'s `handle_reading()`:

```c
    /* Publish to the shared ring, then pulse subscribers. The entry is
     * fully stored before write_seq advances, so a subscriber that
     * wakes on the pulse always sees a complete reading. */
    if (g_ring != NULL) {
        uint64_t seq = g_ring->write_seq;
        int i;

        g_ring->entries[seq & (VITALS_RING_LEN - 1u)] = *rec;
        __sync_synchronize();
        g_ring->write_seq = seq + 1;

        for (i = 0; i < MAX_SUBSCRIBERS; i++) {
            if (g_subs[i].coid == -1)
                continue;
            if (MsgSendPulse(g_subs[i].coid, g_subs[i].pulse_priority,
                             g_subs[i].pulse_code, (int)rec->sensor) == -1)
                g_subs[i].coid = -1; /* subscriber went away */
        }
    }
```

The ordering is the lesson: **store the entry, memory-barrier, then
advance `write_seq`, then pulse.** A subscriber that wakes on the
pulse can trust every entry below `write_seq` to be complete. A
failed `MsgSendPulse` means the subscriber died; its slot is freed
inline — no separate reaper needed.

Registration is the `io_devctl()` handler from Step 3b: it reads a
`vital_subscribe_t` out of the message with `resmgr_msgread()`,
`ConnectAttach()`es to the subscriber's channel, and remembers the
pulse code/priority it asked for.

### 5c. Subscriber side: register, then drain on pulse

From `alarmd.c:main()` — create a channel, attach a connection to
yourself, and hand both to the manager:

```c
    chid = ChannelCreate(0);
    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    memset(&sub, 0, sizeof(sub));
    sub.pid = getpid();
    sub.chid = chid;
    sub.pulse_code = PULSE_CODE_READING;
    sub.pulse_priority = ALARMD_PRIORITY;
    if (devctl(fd, VITALS_DCMD_SUBSCRIBE, &sub, sizeof(sub), NULL) != EOK) {
        fprintf(stderr, "[alarmd] devctl VITALS_DCMD_SUBSCRIBE: %s\n",
                strerror(errno));
        return EXIT_FAILURE;
    }
```

The main loop then blocks in `MsgReceive()` on that channel. A
reading pulse means "drain the ring from where you stopped":

```c
        if (pulse.code == PULSE_CODE_READING) {
            while (cursor < ring->write_seq) {
                vital_reading_t rec =
                    ring->entries[cursor & (VITALS_RING_LEN - 1u)];
                cursor++;
                if (rec.magic == VITALS_MAGIC)
                    process_reading(&rec);
            }
        }
```

If the consumer is slow, pulses coalesce — but no readings are
lost, because the *ring*, not the pulse count, is the source of
truth. The pulse is just a doorbell.

### 5d. What it buys, in numbers

With `alarmd` subscribed, drive the patient out of the envelope and
watch the supervisor react (`vm/output/alarm.log`):

```sh
tools/serial.py --send "/data/vitalwatch/alarmd &"
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 24 tachy"
```

```text
[alarmd] *** ALARM WARNING: HR=135.6 bpm (limit >120 bpm) sensor=ECG seq=9 lat=369us ***
[alarmd] *** ALARM CRITICAL: HR=162.6 bpm (limit >150 bpm) sensor=ECG seq=13 lat=381us ***
```

Across the full verified run (60 readings evaluated, ECG + SpO₂,
including a desaturation scenario), the sensor→alarm latency —
sensor's `ClockCycles()` stamp to alarm evaluation — was
**mean 348 µs, max 1112 µs**, under TCG emulation. The pulse-driven
design is why: the supervisor wakes on the reading, not on a timer.

---

## Step 6 — Going further: real-time scheduling and kernel timers

An alarm path is only as good as its worst-case scheduling delay.
`alarmd` therefore promotes itself above the data pipeline:

```c
    /* Deadline-aware supervision: run FIFO above the data pipeline. */
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = ALARMD_PRIORITY;   /* 50 */
    if (sched_setscheduler(0, SCHED_FIFO, &sp) == -1)
        perror("[alarmd] sched_setscheduler SCHED_FIFO");
```

`SCHED_FIFO` at priority 50 means: when a reading pulse arrives,
`alarmd` preempts anything running at a lower priority — including
the sensors and the manager. (The watchdog in Step 7 runs at 51:
the watcher must be able to preempt the watched.)

Periodic work uses the same channel as the reading pulses, via a
kernel timer that delivers a pulse instead of a signal:

```c
    SIGEV_PULSE_INIT(&ev, coid, ALARMD_PRIORITY, PULSE_CODE_TIMER, 0);
    timer_create(CLOCK_MONOTONIC, &ev, &timerid);
    its.it_value.tv_sec = TIMER_PERIOD_SEC;    /* 5 */
    its.it_interval.tv_sec = TIMER_PERIOD_SEC;
    timer_settime(timerid, 0, &its, NULL);
```

One `MsgReceive()` loop now multiplexes two event sources by pulse
code — readings (code 1) and the 5-second timer (code 2). The timer
tick drives two housekeeping jobs:

- **Stale-sensor check.** A sensor that goes silent is itself an
  alarm-worthy event. If a seen sensor produces nothing for 15 s:

  ```text
  [alarmd] !! SENSOR STALE: SpO2 silent for 18s (no readings) !!
  ```

- **Latency histogram printout** — the running distribution behind
  Step 5d's mean/max, buckets from 100 µs to ≥10 ms.

One more clinical touch worth stealing: **two-reading
confirmation.** A parameter must violate its band on 2 consecutive
readings before the alarm state changes, so a single noisy sample
can neither raise nor clear an alarm. The bands themselves are
IEC 60601-1-8-style limits for a resting adult:

| parameter | WARNING | CRITICAL |
|---|---|---|
| HR | <50 or >120 bpm | <40 or >150 bpm |
| SpO₂ | <94 % | <88 % |
| NIBP sys | <90 or >140 mmHg | <70 or >180 mmHg |
| NIBP dia | <50 or >90 mmHg | <40 or >120 mmHg |

Try the full lifecycle — WARNING → CRITICAL → cleared on recovery:

```sh
tools/serial.py --send "/data/vitalwatch/sensor_sim spo2 14 desat"
tools/serial.py --send "/data/vitalwatch/sensor_sim ecg 8"   # HR returns to range, alarm clears
```

---

## Step 7 — Going further: watchdog supervision and fault injection

A pipeline that raises alarms must itself be supervised. `watchdogd`
(`src/watchdogd.c`) owns the whole pipeline: it creates a
**heartbeat table** in shared memory, spawns `vitalsd` → `alarmd` →
continuous sensor producers, and checks every component on a
500 ms tick.

Every component heartbeats while healthy — `vitalsd` from a 1 s
thread, `alarmd` per evaluated reading and per timer pulse,
`sensor_sim` after every written reading — by bumping its slot in
the table (`include/vitals.h`):

```c
static inline void vital_hb_beat(vital_hb_t *hb, int slot)
{
    if (hb == NULL || slot < 0 || slot >= HB_NSLOTS)
        return;
    hb->slots[slot].beat_cycles = ClockCycles();
    __sync_synchronize();
    hb->slots[slot].beat_count++;
}
```

Heartbeats are strictly best-effort: a component that can't attach
the table (no watchdog running) works exactly as before, just
unsupervised. The watchdog's rules:

- **DEAD** — the process disappeared (`waitpid` reaps it within one
  tick) → restart with its original arguments.
- **STALLED** — the process lives but its heartbeat froze past its
  bound (vitalsd 4 s, alarmd 5 s, sensors max(4 s, 3× period)) →
  SIGKILL, then restart. (A `SIGSTOP` freezes the heartbeat thread
  too — which is precisely what makes stalls detectable this way.)
- **Cascades** — `vitalsd` is the root: when it restarts, `alarmd`
  and the sensors restart after it, in dependency order, so the
  supervisor re-subscribes to the fresh manager.
- **Backoff** — a child that keeps dying within 2 s of spawn backs
  off exponentially and is given up on after 5 fast deaths, so a
  broken binary can't spin the supervisor.

The demo tool is `fault_inject`, which resolves supervised
components by name through the watchdog's pidfiles
(`/dev/shmem/vw-<name>.pid`):

```sh
tools/serial.py --send "/data/vitalwatch/watchdogd &"
tools/serial.py --send "/data/vitalwatch/fault_inject kill alarmd"
tools/serial.py --send "/data/vitalwatch/fault_inject stall ecg"
tools/serial.py --send "/data/vitalwatch/fault_inject kill vitalsd"
tools/serial.py --send "slay watchdogd"   # clean pipeline shutdown
```

Measured on target (`vm/output/watchdog.log`, 160.9 s supervised
run, times are injection → detection → back to service):

| fault | detected | restarted |
|---|---|---|
| `alarmd` SIGKILL | 0.33 s | 0.85 s (incl. re-subscribe) |
| `vitalsd` SIGKILL | 0.10 s | ~1.3 s (root + all dependents, in order) |
| ECG SIGSTOP stall | 4.2 s | 4.7 s |
| SpO₂ in-band `hang` | at the 4.0 s bound | restarted clean |

And the recovered pipeline immediately proved it was really back:
it went on to raise NIBP WARNING → CRITICAL alarms with
sensor→alarm latency ~200–315 µs. Final tally for the run:
vitalsd ×1, alarmd ×2, ecg ×2, spo2 ×2 restarts.

---

## Step 8 — Going further: observability (dashboard, charts, session console)

Three smaller tools round out the developer loop; each exists
because a real session needed it.

- **`vwdash`** (`src/vwdash.c`) — a console dashboard that is just
  another *read-only* consumer: it drains the vitals ring from its
  own cursor (re-evaluating the same clinical rules), reads the
  heartbeat table for component liveness, and counts restarts from
  pidfile pid changes. ANSI in-place redraw, or `--plain` frames
  for log capture. It changes nothing it observes — proof the
  pub/sub design admits new consumers for free.

  ```sh
  tools/serial.py --send "/data/vitalwatch/vwdash"
  ```

- **`tools/latency_chart.py`** — a stdlib-only host script that
  parses the on-target logs (`alarm.log`, `watchdog.log`) into a
  text report plus an SVG chart of the latency histogram and the
  fault→recovery pairings, ready for a write-up:

  ```sh
  tools/latency_chart.py     # -> vm/output/latency-chart.svg
  ```

- **`tools/console.py`** — a duplex session console: a reader
  thread logs *everything* the guest prints, while commands are fed
  by appending lines to a command file:

  ```sh
  tools/console.py --log vm/output/session.log --cmdfile /tmp/vw-cmd &
  echo '/data/vitalwatch/watchdogd ecg=tachy spo2 nibp &' >> /tmp/vw-cmd
  ```

> ⚠️ **Pitfall — the one-shot serial driver never goes quiet.**
> `tools/serial.py` extends its read window whenever output arrives
> (by design, so slow boots aren't truncated). With continuous
> producers running, output *always* arrives — a `serial.py` call
> never idles out and commands/logging interleave badly. That is
> why `console.py` exists: for long supervised sessions, use the
> duplex console; keep `serial.py` for short question/answer
> exchanges like this codelab's steps.

---

## Pitfalls recap

| Pitfall | What happens | The fix |
|---|---|---|
| Install without `-destination`/`-profile` | QSC removes the existing install folder (`profile id null`) and fails | Always the explicit form (Step 1c) |
| `mkqnximage --run` networking | Wants bridge devices (`virbr0`/`br0`) your host may not have | Launch QEMU directly: user networking + serial socket (Step 2c) |
| Host QEMU "disappears" | Non-persistent host filesystems can drop package installs between sessions | Pin QEMU + firmware paths in one launcher script (Step 2c) |
| License key hygiene | The key value shows up in tool output/logs | Keep it in the license store only; never echo, script, or commit it (Step 1a) |
| `serial.py` in long sessions | Read loop extends on activity; never idles out under continuous output | Use `tools/console.py` duplex sessions (Step 8) |
| Dashboard-style polling | A consumer that polls on a slow cadence measures its own cadence, not the pipeline | Drain event-driven (pulses) or on a fast cadence; compare `vm/output/dashboard-run1.log` (1 s drain: mean ≈388 ms) vs the 10 ms cadence (mean ≈5.7 ms) vs alarmd's pulse-driven ~0.35 ms |

## Where to go next

- **The code, in reading order:** `include/vitals.h` (the whole
  protocol in one header) → `src/vitalsd.c` → `src/sensor_sim.c` →
  `src/alarmd.c` → `src/watchdogd.c` → `src/vwdash.c`,
  `src/fault_inject.c`.
- **Port it off QEMU:** the same `mkqnximage` flow targets real
  boards; nothing in VitalWatch depends on QEMU specifics — the
  guest could be a Raspberry Pi-class target or an automotive
  board, and only the image options change.
- **Harden it:** authentication on `/dev/vitals` (resource-manager
  pathname permissions are the start, not the end), a second
  supervisor for alarm-path redundancy, and persistent alarm
  logging are the natural next milestones — see the README roadmap.

## License

VitalWatch — including this codelab — is MIT-licensed (see
`LICENSE`). The QNX SDP and the QNX runtime are BlackBerry IP under
the QNX Development License and are **not** included in this
repository; install your own SDP (Step 1) to follow along.
