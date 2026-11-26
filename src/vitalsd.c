/*
 * vitalsd - the VitalWatch vitals resource manager.
 *
 * Publishes /dev/vitals. Sensor processes write() vital_reading_t
 * records to it (native QNX message passing via the resource-manager
 * framework); the manager keeps the latest reading per sensor, counts
 * readings, measures sensor->manager latency from the sender's
 * ClockCycles() stamp, and echoes every accepted reading to its
 * console so the pipeline is visible end to end.
 *
 * Reading /dev/vitals (e.g. `cat /dev/vitals`) returns a text snapshot
 * of the latest state - handy for demos.
 *
 * Every accepted reading is also mirrored into a shared-memory ring
 * buffer (/dev/shmem/vitals_ring). Consumers such as the alarm
 * supervisor register with a devctl (VITALS_DCMD_SUBSCRIBE) and get a
 * pulse on their own channel per reading, then drain the ring at
 * their own pace - the supervisor half of the pipeline needs no
 * polling and no per-reading message traffic.
 *
 * Single-threaded dispatch loop: no locking needed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/mman.h>

#include "vitals.h"

#define MAX_SENSORS 8
#define MAX_SUBSCRIBERS 4

typedef struct {
    int coid; /* ConnectAttach() id to the subscriber's channel, -1 = free */
    int32_t pulse_code;
    int32_t pulse_priority;
} subscriber_t;

static vital_ring_t *g_ring; /* NULL if the shm ring could not be created */
static subscriber_t g_subs[MAX_SUBSCRIBERS];

/* Watchdog heartbeat: a dedicated thread bumps our slot once a second
 * so watchdogd can tell a live manager from a dead or frozen one (a
 * SIGSTOP freezes this thread too, which is exactly what the watchdog
 * needs to see). Best-effort: no table, no thread, no supervision. */
static void *hb_thread(void *arg)
{
    vital_hb_t *hb = (vital_hb_t *)arg;

    for (;;) {
        struct timespec ts = { 1, 0 };
        vital_hb_beat(hb, HB_VITALSD);
        nanosleep(&ts, NULL);
    }
    return NULL;
}

typedef struct {
    int present;
    vital_reading_t latest;
    uint64_t count;
    uint64_t last_latency_us;
    uint64_t max_latency_us;
} sensor_state_t;

static sensor_state_t g_sensors[MAX_SENSORS];
static uint64_t g_total;
static char g_snapshot[2048];
static int g_snapshot_len;

static void handle_reading(const vital_reading_t *rec)
{
    uint64_t now = ClockCycles();
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    sensor_state_t *st;

    if (rec->magic != VITALS_MAGIC || rec->sensor >= MAX_SENSORS)
        return;

    st = &g_sensors[rec->sensor];
    st->present = 1;
    st->latest = *rec;
    st->count++;
    g_total++;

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

    if (cps && now >= rec->t_cycles) {
        st->last_latency_us = (now - rec->t_cycles) * 1000000u / cps;
        if (st->last_latency_us > st->max_latency_us)
            st->max_latency_us = st->last_latency_us;
    }

    printf("[vitalsd] %-4s seq=%-6" PRIu32 " hr=", vital_sensor_name(rec->sensor),
           rec->seq);
    if (rec->hr_bpm_x10 != VITALS_NA)
        printf("%d.%d", rec->hr_bpm_x10 / 10, abs(rec->hr_bpm_x10 % 10));
    else
        printf("--");
    printf(" spo2=");
    if (rec->spo2_x10 != VITALS_NA)
        printf("%d.%d", rec->spo2_x10 / 10, abs(rec->spo2_x10 % 10));
    else
        printf("--");
    printf(" nibp=");
    if (rec->nibp_sys_mmhg != VITALS_NA)
        printf("%d/%d", rec->nibp_sys_mmhg, rec->nibp_dia_mmhg);
    else
        printf("--/--");
    printf(" lat=%" PRIu64 "us total=%" PRIu64 "\n", st->last_latency_us,
           g_total);
    fflush(stdout);
}

static void build_snapshot(void)
{
    int len = 0;
    int i;

    len += snprintf(g_snapshot + len, sizeof(g_snapshot) - len,
                    "VitalWatch /dev/vitals snapshot (total readings: %" PRIu64
                    ")\n",
                    g_total);
    for (i = 0; i < MAX_SENSORS; i++) {
        const sensor_state_t *st = &g_sensors[i];
        const vital_reading_t *r = &st->latest;
        if (!st->present)
            continue;
        len += snprintf(g_snapshot + len, sizeof(g_snapshot) - len,
                        "%-4s count=%-8" PRIu64 " last_seq=%-6" PRIu32
                        " hr_x10=%d spo2_x10=%d nibp=%d/%d lat_us=%" PRIu64
                        " max_lat_us=%" PRIu64 "\n",
                        vital_sensor_name(i), st->count, r->seq, r->hr_bpm_x10,
                        r->spo2_x10, r->nibp_sys_mmhg, r->nibp_dia_mmhg,
                        st->last_latency_us, st->max_latency_us);
        if (len >= (int)sizeof(g_snapshot))
            break;
    }
    g_snapshot_len = len;
}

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

static int io_read(resmgr_context_t *ctp, io_read_t *msg, iofunc_ocb_t *ocb)
{
    int status;
    int nleft;
    int n;

    status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;

    if (ocb->offset == 0)
        build_snapshot();

    nleft = g_snapshot_len - (int)ocb->offset;
    if (nleft <= 0) {
        _IO_SET_READ_NBYTES(ctp, 0);
        return _RESMGR_NPARTS(0);
    }

    n = nleft < (int)msg->i.nbytes ? nleft : (int)msg->i.nbytes;
    SETIOV(ctp->iov, g_snapshot + ocb->offset, n);
    ocb->offset += n;
    _IO_SET_READ_NBYTES(ctp, n);
    return _RESMGR_NPARTS(1);
}

static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg,
                     iofunc_ocb_t *ocb)
{
    int status;
    vital_subscribe_t sub;
    int i, slot;

    if ((status = iofunc_devctl_default(ctp, msg, ocb)) != _RESMGR_DEFAULT)
        return status;

    if (msg->i.dcmd != VITALS_DCMD_SUBSCRIBE)
        return _RESMGR_ERRNO(ENOSYS);

    if (resmgr_msgread(ctp, &sub, sizeof(sub), sizeof(msg->i)) !=
        (int)sizeof(sub))
        return _RESMGR_ERRNO(EINVAL);

    slot = -1;
    for (i = 0; i < MAX_SUBSCRIBERS; i++) {
        if (g_subs[i].coid == -1) {
            slot = i;
            break;
        }
    }
    if (slot == -1)
        return _RESMGR_ERRNO(ENOSPC);

    g_subs[slot].coid =
        ConnectAttach(0, sub.pid, sub.chid, _NTO_SIDE_CHANNEL, 0);
    if (g_subs[slot].coid == -1)
        return _RESMGR_ERRNO(errno);
    g_subs[slot].pulse_code = sub.pulse_code;
    g_subs[slot].pulse_priority = sub.pulse_priority;

    printf("[vitalsd] subscriber #%d registered (pid %d, pulse code %d)\n",
           slot, (int)sub.pid, (int)sub.pulse_code);
    fflush(stdout);

    msg->o.ret_val = 0;
    return _RESMGR_NPARTS(0);
}

int main(int argc, char **argv)
{
    dispatch_t *dpp;
    resmgr_attr_t resmgr_attr;
    dispatch_context_t *ctp;
    resmgr_connect_funcs_t connect_funcs;
    resmgr_io_funcs_t io_funcs;
    iofunc_attr_t attr;

    (void)argc;
    (void)argv;

    {
        int i;
        int ring_fd;

        for (i = 0; i < MAX_SUBSCRIBERS; i++)
            g_subs[i].coid = -1;

        ring_fd = shm_open(VITALS_RING_NAME, O_CREAT | O_RDWR, 0666);
        if (ring_fd != -1) {
            if (ftruncate(ring_fd, sizeof(vital_ring_t)) == 0) {
                void *p = mmap(NULL, sizeof(vital_ring_t),
                               PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, 0);
                if (p != MAP_FAILED)
                    g_ring = (vital_ring_t *)p;
            }
            close(ring_fd);
        }
        if (g_ring != NULL) {
            g_ring->write_seq = 0;
            printf("[vitalsd] vitals ring up at /dev/shmem%s (%u entries)\n",
                   VITALS_RING_NAME, VITALS_RING_LEN);
        } else {
            printf("[vitalsd] WARNING: no vitals ring (%s) - subscribers "
                   "disabled\n",
                   strerror(errno));
        }
        fflush(stdout);
    }

    {
        vital_hb_t *hb = vital_hb_attach(8);
        if (hb != NULL) {
            pthread_t tid;
            if (pthread_create(&tid, NULL, hb_thread, hb) == 0)
                printf("[vitalsd] watchdog heartbeat on (slot %d)\n",
                       HB_VITALSD);
            else
                printf("[vitalsd] WARNING: heartbeat thread failed\n");
            fflush(stdout);
        }
    }

    if ((dpp = dispatch_create()) == NULL) {
        perror("dispatch_create");
        return EXIT_FAILURE;
    }

    memset(&resmgr_attr, 0, sizeof(resmgr_attr));
    resmgr_attr.nparts_max = 1;
    resmgr_attr.msg_max_size = 2048;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.write = io_write;
    io_funcs.read = io_read;
    io_funcs.devctl = io_devctl;

    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    if (resmgr_attach(dpp, &resmgr_attr, "/dev/vitals", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach /dev/vitals");
        return EXIT_FAILURE;
    }

    printf("[vitalsd] /dev/vitals resource manager up (pid %d)\n", getpid());
    fflush(stdout);

    ctp = dispatch_context_alloc(dpp);
    for (;;) {
        if ((ctp = dispatch_block(ctp)) == NULL) {
            perror("dispatch_block");
            return EXIT_FAILURE;
        }
        dispatch_handler(ctp);
    }
}
