/*
 * VitalWatch - shared vitals data model and wire format.
 *
 * A vital_reading_t is the single message unit of the whole system:
 * sensor processes produce readings, the /dev/vitals resource manager
 * consumes them (native QNX message passing under the write()), and the
 * alarm supervisor (later milestone) subscribes to the same stream.
 *
 * Fields a sensor does not measure are set to VITALS_NA (-1).
 * Values are fixed-point where noted so the format stays exact and
 * printable without floating point on the target console.
 */
#ifndef VITALS_H
#define VITALS_H

#include <stdint.h>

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

/* Human-readable sensor name, for console output. */
static inline const char *vital_sensor_name(uint32_t sensor)
{
    switch (sensor) {
    case VSENSOR_ECG:  return "ECG";
    case VSENSOR_SPO2: return "SpO2";
    case VSENSOR_NIBP: return "NIBP";
    default:           return "???";
    }
}

/* ------------------------------------------------------------------ */
/* Alarm-supervisor subscription interface.                            */
/*                                                                     */
/* vitalsd mirrors every accepted reading into a shared-memory ring    */
/* buffer (vital_ring_t in VITALS_RING_NAME) and, for each registered  */
/* subscriber, delivers a pulse to the subscriber's channel.           */
/* Subscribers drain the ring from their own read cursor: zero-copy,   */
/* no per-reading message traffic, and the sender's t_cycles stamp     */
/* survives end to end so the supervisor measures true                 */
/* sensor->alarm latency. Registration is a devctl() on /dev/vitals.  */
/* ------------------------------------------------------------------ */

#include <sys/dcmd_misc.h>
#include <devctl.h>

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

#endif /* VITALS_H */
