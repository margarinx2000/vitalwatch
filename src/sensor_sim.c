/*
 * sensor_sim - simulated patient-monitor sensor for VitalWatch.
 *
 * Usage: sensor_sim <ecg|spo2|nibp> [count]
 *
 * Emits vital_reading_t records to /dev/vitals at a sensor-realistic
 * fixed rate (ECG 4 Hz, SpO2 1 Hz, NIBP every 5 s), each stamped with
 * ClockCycles() so the receiving resource manager can measure true
 * sensor->manager latency. Values follow a plausible resting-patient
 * model: slow sinusoidal drift plus small noise. Deterministic seed
 * per sensor type so demo runs are reproducible.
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

int main(int argc, char **argv)
{
    const char *kind;
    uint32_t sensor;
    double hz;
    long count = 20;
    long i;
    int fd;
    uint32_t seq = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: sensor_sim <ecg|spo2|nibp> [count]\n");
        return EXIT_FAILURE;
    }
    kind = argv[1];
    if (argc >= 3)
        count = atol(argv[2]);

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

    srand(1234u + sensor);

    fd = open("/dev/vitals", O_WRONLY);
    if (fd < 0) {
        perror("open /dev/vitals (is vitalsd running?)");
        return EXIT_FAILURE;
    }

    printf("[sensor_sim] %s -> /dev/vitals, %ld readings at %.1f Hz\n", kind,
           count, hz);
    fflush(stdout);

    for (i = 0; i < count; i++) {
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
            rec.hr_bpm_x10 = (int)(720 + 60 * sin(t / 7.0) + noise(15));
            break;
        case VSENSOR_SPO2:
            rec.spo2_x10 = 975 + (int)(8 * sin(t / 11.0)) + noise(3);
            rec.hr_bpm_x10 = (int)(715 + 50 * sin(t / 7.0) + noise(12));
            break;
        case VSENSOR_NIBP:
            rec.nibp_sys_mmhg = 118 + (int)(6 * sin(t / 60.0)) + noise(3);
            rec.nibp_dia_mmhg = 78 + (int)(4 * sin(t / 60.0)) + noise(2);
            break;
        }
        rec.t_cycles = ClockCycles();

        if (write(fd, &rec, sizeof(rec)) != sizeof(rec)) {
            perror("write /dev/vitals");
            close(fd);
            return EXIT_FAILURE;
        }
        if (i + 1 < count)
            sleep_period(hz);
    }

    close(fd);
    printf("[sensor_sim] %s done (%ld readings)\n", kind, count);
    return EXIT_SUCCESS;
}
