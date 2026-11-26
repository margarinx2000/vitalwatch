/*
 * sensor_sim - simulated patient-monitor sensor for VitalWatch.
 *
 * Usage: sensor_sim <ecg|spo2|nibp> [count] [scenario]
 *
 * Emits vital_reading_t records to /dev/vitals at a sensor-realistic
 * fixed rate (ECG 4 Hz, SpO2 1 Hz, NIBP every 5 s), each stamped with
 * ClockCycles() so the receiving resource manager can measure true
 * sensor->manager latency. Values follow a plausible resting-patient
 * model: slow sinusoidal drift plus small noise. Deterministic seed
 * per sensor type so demo runs are reproducible. A count of 0 runs
 * forever - that is how watchdogd runs its sensor producers.
 *
 * After every successful write the sensor bumps its watchdog
 * heartbeat slot, so the supervisor can tell a producing sensor from
 * a silent one.
 *
 * Scenarios drive the patient out of the clinical envelope so the
 * alarm supervisor can be exercised end to end:
 *   ecg  tachy  heart rate ramps 72 -> ~168 bpm (WARNING, then CRITICAL)
 *   ecg  brady  heart rate sinks 72 -> ~34 bpm  (WARNING, then CRITICAL)
 *   spo2 desat  SpO2 sinks 97.5 -> ~84 %        (WARNING, then CRITICAL)
 *   nibp hyper  pressure ramps to ~195/128      (WARNING, then CRITICAL)
 *
 * Fault-injection scenario (any sensor):
 *   hang  emit a few readings, then wedge the producer loop forever
 *         (process alive, no readings, no heartbeats) so watchdogd
 *         can be watched detecting the stall and restarting us. The
 *         fault is ONE-SHOT per boot: a marker in /dev/shmem makes
 *         the restarted instance - same binary, same arguments - run
 *         normally, modelling a transient wedge rather than a
 *         deterministic crash. For repeatable kill/stall faults use
 *         the fault_inject utility instead.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/neutrino.h>

#include "vitals.h"

static void sleep_period(double hz)
{
    struct timespec ts;
    double period = 1.0 / hz;
    ts.tv_sec = (time_t)period;
    ts.tv_nsec = (long)((period - (double)ts.tv_sec) * 1e9);
    nanosleep(&ts, NULL);
}

static int noise(int amp)
{
    return (rand() % (2 * amp + 1)) - amp;
}

enum scenario { SC_NONE, SC_TACHY, SC_BRADY, SC_DESAT, SC_HYPER, SC_HANG };

#define HANG_AFTER_READINGS 6 /* produce this many, then wedge */

int main(int argc, char **argv)
{
    const char *kind;
    const char *scenario = NULL;
    enum scenario sc = SC_NONE;
    uint32_t sensor;
    double hz;
    long count = 20;
    long i;
    int fd;
    uint32_t seq = 0;

    if (argc < 2) {
        fprintf(stderr,
                "usage: sensor_sim <ecg|spo2|nibp> [count] [scenario]\n");
        return EXIT_FAILURE;
    }
    kind = argv[1];
    if (argc >= 3)
        count = atol(argv[2]);
    if (argc >= 4)
        scenario = argv[3];

    if (strcmp(kind, "ecg") == 0) {
        sensor = VSENSOR_ECG;
        hz = 4.0;
    } else if (strcmp(kind, "spo2") == 0) {
        sensor = VSENSOR_SPO2;
        hz = 1.0;
    } else if (strcmp(kind, "nibp") == 0) {
        sensor = VSENSOR_NIBP;
        hz = 0.2;
    } else {
        fprintf(stderr, "unknown sensor '%s'\n", kind);
        return EXIT_FAILURE;
    }

    if (scenario != NULL) {
        if (strcmp(scenario, "tachy") == 0 && sensor == VSENSOR_ECG)
            sc = SC_TACHY;
        else if (strcmp(scenario, "brady") == 0 && sensor == VSENSOR_ECG)
            sc = SC_BRADY;
        else if (strcmp(scenario, "desat") == 0 && sensor == VSENSOR_SPO2)
            sc = SC_DESAT;
        else if (strcmp(scenario, "hyper") == 0 && sensor == VSENSOR_NIBP)
            sc = SC_HYPER;
        else if (strcmp(scenario, "hang") == 0)
            sc = SC_HANG;
        else {
            fprintf(stderr,
                    "scenario '%s' not valid for %s "
                    "(ecg: tachy|brady, spo2: desat, nibp: hyper, "
                    "any: hang)\n",
                    scenario, kind);
            return EXIT_FAILURE;
        }
    }

    /* The hang fault fires once per boot: if our marker is already in
     * /dev/shmem, a previous instance hung and was restarted - run
     * clean this time. */
    if (sc == SC_HANG) {
        char marker[64];
        int mfd;

        snprintf(marker, sizeof(marker), "/vw-hang-%s.done", kind);
        mfd = shm_open(marker, O_CREAT | O_EXCL | O_RDWR, 0666);
        if (mfd == -1) {
            printf("[sensor_sim] %s: hang already fired this boot - "
                   "running normally\n",
                   kind);
            sc = SC_NONE;
        } else {
            close(mfd);
        }
    }

    srand(1234u + sensor);

    fd = open("/dev/vitals", O_WRONLY);
    if (fd < 0) {
        perror("open /dev/vitals (is vitalsd running?)");
        return EXIT_FAILURE;
    }

    {
        vital_hb_t *hb = vital_hb_attach(8);
        int hb_slot = vital_hb_sensor_slot(sensor);

        if (count == 0)
            printf("[sensor_sim] %s -> /dev/vitals, continuous at "
                   "%.1f Hz%s%s\n",
                   kind, hz, scenario ? ", scenario=" : "",
                   scenario ? scenario : "");
        else
            printf("[sensor_sim] %s -> /dev/vitals, %ld readings at "
                   "%.1f Hz%s%s\n",
                   kind, count, hz, scenario ? ", scenario=" : "",
                   scenario ? scenario : "");
        fflush(stdout);

        for (i = 0; count == 0 || i < count; i++) {
            vital_reading_t rec;
            double t = (double)i / hz;

            memset(&rec, 0, sizeof(rec));
            rec.magic = VITALS_MAGIC;
            rec.sensor = sensor;
            rec.seq = seq++;
            rec.hr_bpm_x10 = VITALS_NA;
            rec.spo2_x10 = VITALS_NA;
            rec.nibp_sys_mmhg = VITALS_NA;
            rec.nibp_dia_mmhg = VITALS_NA;

            switch (sensor) {
            case VSENSOR_ECG:
                if (sc == SC_TACHY) {
                    long ramp = i * 70;
                    if (ramp > 960)
                        ramp = 960;
                    rec.hr_bpm_x10 = (int)(720 + ramp + noise(15));
                } else if (sc == SC_BRADY) {
                    long ramp = i * 60;
                    if (ramp > 380)
                        ramp = 380;
                    rec.hr_bpm_x10 = (int)(720 - ramp + noise(10));
                } else {
                    rec.hr_bpm_x10 = (int)(720 + 60 * sin(t / 7.0) + noise(15));
                }
                break;
            case VSENSOR_SPO2:
                if (sc == SC_DESAT) {
                    long ramp = i * 11;
                    if (ramp > 135)
                        ramp = 135;
                    rec.spo2_x10 = (int)(975 - ramp + noise(2));
                } else {
                    rec.spo2_x10 = 975 + (int)(8 * sin(t / 11.0)) + noise(3);
                }
                rec.hr_bpm_x10 = (int)(715 + 50 * sin(t / 7.0) + noise(12));
                break;
            case VSENSOR_NIBP:
                if (sc == SC_HYPER) {
                    long ramp_sys = i * 9;
                    long ramp_dia = i * 6;
                    if (ramp_sys > 77)
                        ramp_sys = 77;
                    if (ramp_dia > 50)
                        ramp_dia = 50;
                    rec.nibp_sys_mmhg = (int)(118 + ramp_sys + noise(2));
                    rec.nibp_dia_mmhg = (int)(78 + ramp_dia + noise(2));
                } else {
                    rec.nibp_sys_mmhg = 118 + (int)(6 * sin(t / 60.0)) + noise(3);
                    rec.nibp_dia_mmhg = 78 + (int)(4 * sin(t / 60.0)) + noise(2);
                }
                break;
            }
            rec.t_cycles = ClockCycles();

            if (write(fd, &rec, sizeof(rec)) != sizeof(rec)) {
                perror("write /dev/vitals");
                close(fd);
                return EXIT_FAILURE;
            }
            vital_hb_beat(hb, hb_slot);

            if (sc == SC_HANG && i + 1 >= HANG_AFTER_READINGS) {
                printf("[sensor_sim] %s !! FAULT INJECTED: producer "
                       "loop wedged after %ld readings - alive but "
                       "silent !!\n",
                       kind, i + 1);
                fflush(stdout);
                for (;;)
                    pause(); /* no writes, no heartbeats, forever */
            }

            if (count == 0 || i + 1 < count)
                sleep_period(hz);
        }

        close(fd);
        printf("[sensor_sim] %s done (%ld readings)\n", kind, count);
        return EXIT_SUCCESS;
    }
}
