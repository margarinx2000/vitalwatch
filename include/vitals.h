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

#endif /* VITALS_H */
