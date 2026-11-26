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
 * of the latest state - handy for demos and for the alarm supervisor
 * milestone to poll while it is being built.
 *
 * Single-threaded dispatch loop: no locking needed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <inttypes.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "vitals.h"

#define MAX_SENSORS 8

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
