/*
 * alarmd - the VitalWatch alarm supervisor.
 *
 * Subscribes to the vitals stream published by vitalsd: it registers
 * with a devctl on /dev/vitals, vitalsd mirrors every reading into a
 * shared-memory ring and pulses this process's channel per reading,
 * and alarmd drains the ring from its own cursor. No polling, no
 * per-reading message traffic - and because each reading carries the
 * sensor's ClockCycles() stamp, alarmd measures true sensor->alarm
 * latency on every sample and keeps a running histogram of it.
 *
 * Clinical rules (adult resting patient, IEC 60601-1-8 style limits)
 * are evaluated per parameter with a two-reading confirmation: a
 * parameter must violate on CONFIRM_READINGS consecutive readings
 * before its alarm state changes, so a single noisy sample can
 * neither raise nor clear an alarm.
 *
 *   parameter   WARNING          CRITICAL
 *   HR          <50 or >120      <40 or >150 bpm
 *   SpO2        <94              <88 %
 *   NIBP sys    <90 or >140      <70 or >180 mmHg
 *   NIBP dia    <50 or >90       <40 or >120 mmHg
 *
 * The supervisor thread runs SCHED_FIFO at ALARMD_PRIORITY so alarm
 * evaluation preempts the rest of the pipeline; a periodic timer
 * pulse drives the stale-sensor check (a sensor that goes silent is
 * itself an alarm-worthy event) and the latency-histogram printout.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <inttypes.h>
#include <sched.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <devctl.h>

#include "vitals.h"

#define ALARMD_PRIORITY 50 /* SCHED_FIFO priority of the supervisor */
#define PULSE_CODE_READING 1 /* vitalsd: new reading(s) in the ring */
#define PULSE_CODE_TIMER 2 /* own periodic timer */
#define TIMER_PERIOD_SEC 5
#define CONFIRM_READINGS 2 /* consecutive readings to change state */
#define STALE_AFTER_SEC 15
#define MAX_SENSORS 8

enum { BAND_OK = 0, BAND_WARN = 1, BAND_CRIT = 2 };
enum { P_HR = 0, P_SPO2, P_SYS, P_DIA, P_COUNT };

typedef struct {
    const char *name;
    const char *unit;
    int level;     /* current alarmed band (BAND_*) */
    int pend_band; /* band of the current run of readings */
    int pend_count; /* run length of pend_band */
    uint64_t raised; /* times this parameter entered WARN or CRIT */
} param_state_t;

static param_state_t g_params[P_COUNT] = {
    { "HR", "bpm", 0, 0, 0, 0 },
    { "SpO2", "%", 0, 0, 0, 0 },
    { "NIBPsys", "mmHg", 0, 0, 0, 0 },
    { "NIBPdia", "mmHg", 0, 0, 0, 0 },
};

/* ------------------------- latency histogram ---------------------- */

#define HIST_BUCKETS 8
static const uint64_t g_hist_bounds[HIST_BUCKETS - 1] = {
    100, 250, 500, 1000, 2000, 5000, 10000 /* microseconds */
};
static uint64_t g_hist[HIST_BUCKETS];
static uint64_t g_lat_count;
static uint64_t g_lat_sum;
static uint64_t g_lat_min;
static uint64_t g_lat_max;

static void hist_add(uint64_t us)
{
    int i;

    for (i = 0; i < HIST_BUCKETS - 1; i++) {
        if (us < g_hist_bounds[i])
            break;
    }
    g_hist[i]++;
    g_lat_count++;
    g_lat_sum += us;
    if (g_lat_count == 1 || us < g_lat_min)
        g_lat_min = us;
    if (us > g_lat_max)
        g_lat_max = us;
}

static void hist_print(void)
{
    uint64_t peak = 1;
    int i;

    if (g_lat_count == 0)
        return;
    for (i = 0; i < HIST_BUCKETS; i++)
        if (g_hist[i] > peak)
            peak = g_hist[i];

    printf("[alarmd] sensor->alarm latency: n=%" PRIu64 " min=%" PRIu64
           "us mean=%" PRIu64 "us max=%" PRIu64 "us\n",
           g_lat_count, g_lat_min, g_lat_sum / g_lat_count, g_lat_max);
    for (i = 0; i < HIST_BUCKETS; i++) {
        char lo[16], label[24];
        int bar, j;

        if (i == 0)
            snprintf(lo, sizeof(lo), "0");
        else
            snprintf(lo, sizeof(lo), "%" PRIu64, g_hist_bounds[i - 1]);
        if (i < HIST_BUCKETS - 1)
            snprintf(label, sizeof(label), "%s-%" PRIu64 "us", lo,
                     g_hist_bounds[i]);
        else
            snprintf(label, sizeof(label), ">=%sus", lo);

        bar = (int)(g_hist[i] * 40 / peak);
        printf("[alarmd]   %-12s %6" PRIu64 " ", label, g_hist[i]);
        for (j = 0; j < bar; j++)
            putchar('#');
        putchar('\n');
    }
    fflush(stdout);
}

/* ------------------------- clinical rules ------------------------- */

static int band_hr(int32_t hr_x10)
{
    if (hr_x10 < 400 || hr_x10 > 1500)
        return BAND_CRIT;
    if (hr_x10 < 500 || hr_x10 > 1200)
        return BAND_WARN;
    return BAND_OK;
}

static int band_spo2(int32_t spo2_x10)
{
    if (spo2_x10 < 880)
        return BAND_CRIT;
    if (spo2_x10 < 940)
        return BAND_WARN;
    return BAND_OK;
}

static int band_sys(int32_t mmhg)
{
    if (mmhg < 70 || mmhg > 180)
        return BAND_CRIT;
    if (mmhg < 90 || mmhg > 140)
        return BAND_WARN;
    return BAND_OK;
}

static int band_dia(int32_t mmhg)
{
    if (mmhg < 40 || mmhg > 120)
        return BAND_CRIT;
    if (mmhg < 50 || mmhg > 90)
        return BAND_WARN;
    return BAND_OK;
}

static void param_update(param_state_t *p, int band, const char *valstr,
                         const char *limstr, const vital_reading_t *rec,
                         uint64_t lat_us)
{
    if (band == p->pend_band)
        p->pend_count++;
    else {
        p->pend_band = band;
        p->pend_count = 1;
    }

    if (p->pend_count < CONFIRM_READINGS || band == p->level)
        return;

    if (band > p->level) {
        p->raised++;
        printf("[alarmd] *** ALARM %s: %s=%s %s (%s) sensor=%s seq=%" PRIu32
               " lat=%" PRIu64 "us ***\n",
               band == BAND_CRIT ? "CRITICAL" : "WARNING", p->name, valstr,
               p->unit, limstr, vital_sensor_name(rec->sensor), rec->seq,
               lat_us);
    } else if (band == BAND_OK) {
        printf("[alarmd] --- alarm cleared: %s back in range (%s=%s %s) "
               "sensor=%s seq=%" PRIu32 " ---\n",
               p->name, p->name, valstr, p->unit,
               vital_sensor_name(rec->sensor), rec->seq);
    } else {
        printf("[alarmd] --- alarm de-escalated: %s CRITICAL -> WARNING "
               "(%s=%s %s, %s) sensor=%s seq=%" PRIu32 " ---\n",
               p->name, p->name, valstr, p->unit, limstr,
               vital_sensor_name(rec->sensor), rec->seq);
    }
    p->level = band;
    fflush(stdout);
}

static void fmt_x10(char *buf, size_t n, int32_t v)
{
    snprintf(buf, n, "%d.%d", v / 10, abs(v % 10));
}

static void feed_hr(const vital_reading_t *r, uint64_t lat_us)
{
    char val[16], lim[32];

    fmt_x10(val, sizeof(val), r->hr_bpm_x10);
    if (r->hr_bpm_x10 > 1500)
        snprintf(lim, sizeof(lim), "limit >150 bpm");
    else if (r->hr_bpm_x10 > 1200)
        snprintf(lim, sizeof(lim), "limit >120 bpm");
    else if (r->hr_bpm_x10 < 400)
        snprintf(lim, sizeof(lim), "limit <40 bpm");
    else if (r->hr_bpm_x10 < 500)
        snprintf(lim, sizeof(lim), "limit <50 bpm");
    else
        snprintf(lim, sizeof(lim), "in range 50-120 bpm");
    param_update(&g_params[P_HR], band_hr(r->hr_bpm_x10), val, lim, r, lat_us);
}

static void feed_spo2(const vital_reading_t *r, uint64_t lat_us)
{
    char val[16], lim[32];

    fmt_x10(val, sizeof(val), r->spo2_x10);
    if (r->spo2_x10 < 880)
        snprintf(lim, sizeof(lim), "limit <88%%");
    else if (r->spo2_x10 < 940)
        snprintf(lim, sizeof(lim), "limit <94%%");
    else
        snprintf(lim, sizeof(lim), "in range >=94%%");
    param_update(&g_params[P_SPO2], band_spo2(r->spo2_x10), val, lim, r,
                 lat_us);
}

static void feed_sys(const vital_reading_t *r, uint64_t lat_us)
{
    char val[16], lim[32];

    snprintf(val, sizeof(val), "%d", r->nibp_sys_mmhg);
    if (r->nibp_sys_mmhg > 180)
        snprintf(lim, sizeof(lim), "limit >180 mmHg");
    else if (r->nibp_sys_mmhg > 140)
        snprintf(lim, sizeof(lim), "limit >140 mmHg");
    else if (r->nibp_sys_mmhg < 70)
        snprintf(lim, sizeof(lim), "limit <70 mmHg");
    else if (r->nibp_sys_mmhg < 90)
        snprintf(lim, sizeof(lim), "limit <90 mmHg");
    else
        snprintf(lim, sizeof(lim), "in range 90-140 mmHg");
    param_update(&g_params[P_SYS], band_sys(r->nibp_sys_mmhg), val, lim, r,
                 lat_us);
}

static void feed_dia(const vital_reading_t *r, uint64_t lat_us)
{
    char val[16], lim[32];

    snprintf(val, sizeof(val), "%d", r->nibp_dia_mmhg);
    if (r->nibp_dia_mmhg > 120)
        snprintf(lim, sizeof(lim), "limit >120 mmHg");
    else if (r->nibp_dia_mmhg > 90)
        snprintf(lim, sizeof(lim), "limit >90 mmHg");
    else if (r->nibp_dia_mmhg < 40)
        snprintf(lim, sizeof(lim), "limit <40 mmHg");
    else if (r->nibp_dia_mmhg < 50)
        snprintf(lim, sizeof(lim), "limit <50 mmHg");
    else
        snprintf(lim, sizeof(lim), "in range 50-90 mmHg");
    param_update(&g_params[P_DIA], band_dia(r->nibp_dia_mmhg), val, lim, r,
                 lat_us);
}

/* ------------------------- supervisor core ------------------------ */

static uint64_t g_last_seen[MAX_SENSORS]; /* ClockCycles() of last reading */
static int g_seen[MAX_SENSORS];
static int g_stale_flagged[MAX_SENSORS];
static uint64_t g_readings; /* readings evaluated by this supervisor */
static vital_hb_t *g_hb;    /* watchdog heartbeat table, NULL if none */

static void process_reading(const vital_reading_t *r)
{
    uint64_t now = ClockCycles();
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint64_t lat_us = 0;

    vital_hb_beat(g_hb, HB_ALARMD); /* alive and evaluating */

    if (cps && now >= r->t_cycles)
        lat_us = (now - r->t_cycles) * 1000000u / cps;
    hist_add(lat_us);
    g_readings++;

    if (r->sensor < MAX_SENSORS) {
        g_last_seen[r->sensor] = now;
        g_seen[r->sensor] = 1;
        g_stale_flagged[r->sensor] = 0;
    }

    if (r->hr_bpm_x10 != VITALS_NA)
        feed_hr(r, lat_us);
    if (r->spo2_x10 != VITALS_NA)
        feed_spo2(r, lat_us);
    if (r->nibp_sys_mmhg != VITALS_NA) {
        feed_sys(r, lat_us);
        feed_dia(r, lat_us);
    }
}

static void stale_check(void)
{
    uint64_t now = ClockCycles();
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    int s;

    if (!cps)
        return;
    for (s = 0; s < MAX_SENSORS; s++) {
        uint64_t silent_s;

        if (!g_seen[s] || g_stale_flagged[s])
            continue;
        silent_s = (now - g_last_seen[s]) / cps;
        if (silent_s > STALE_AFTER_SEC) {
            printf("[alarmd] !! SENSOR STALE: %s silent for %" PRIu64
                   "s (no readings) !!\n",
                   vital_sensor_name(s), silent_s);
            fflush(stdout);
            g_stale_flagged[s] = 1;
        }
    }
}

static volatile sig_atomic_t g_stop;

static void on_signal(int signo)
{
    (void)signo;
    g_stop = 1;
}

static void sleep_ms(long ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

int main(int argc, char **argv)
{
    struct sched_param sp;
    struct sigaction sa;
    int fd = -1;
    int ring_fd = -1;
    vital_ring_t *ring = NULL;
    int chid, coid;
    vital_subscribe_t sub;
    struct sigevent ev;
    timer_t timerid;
    struct itimerspec its;
    uint64_t cursor;
    int tries;

    (void)argc;
    (void)argv;

    /* Deadline-aware supervision: run FIFO above the data pipeline. */
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = ALARMD_PRIORITY;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) == -1)
        perror("[alarmd] sched_setscheduler SCHED_FIFO");
    printf("[alarmd] VitalWatch alarm supervisor (pid %d, SCHED_FIFO "
           "prio %d)\n",
           getpid(), ALARMD_PRIORITY);
    fflush(stdout);

    /* vitalsd may still be starting; wait briefly for /dev/vitals. */
    for (tries = 0; tries < 20 && fd == -1; tries++) {
        fd = open("/dev/vitals", O_RDWR);
        if (fd == -1)
            sleep_ms(500);
    }
    if (fd == -1) {
        fprintf(stderr, "[alarmd] cannot open /dev/vitals: %s\n",
                strerror(errno));
        return EXIT_FAILURE;
    }

    for (tries = 0; tries < 20 && ring == NULL; tries++) {
        if (ring_fd == -1)
            ring_fd = shm_open(VITALS_RING_NAME, O_RDWR, 0);
        if (ring_fd != -1) {
            void *p = mmap(NULL, sizeof(vital_ring_t), PROT_READ,
                           MAP_SHARED, ring_fd, 0);
            if (p != MAP_FAILED)
                ring = (vital_ring_t *)p;
        }
        if (ring == NULL)
            sleep_ms(500);
    }
    if (ring == NULL) {
        fprintf(stderr, "[alarmd] cannot map the vitals ring: %s\n",
                strerror(errno));
        return EXIT_FAILURE;
    }

    chid = ChannelCreate(0);
    if (chid == -1) {
        perror("[alarmd] ChannelCreate");
        return EXIT_FAILURE;
    }
    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        perror("[alarmd] ConnectAttach");
        return EXIT_FAILURE;
    }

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
    printf("[alarmd] subscribed to /dev/vitals stream (ring + pulse "
           "notification)\n");

    /* Periodic timer pulse: stale-sensor check + histogram printout. */
    SIGEV_PULSE_INIT(&ev, coid, ALARMD_PRIORITY, PULSE_CODE_TIMER, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &timerid) == -1) {
        perror("[alarmd] timer_create");
        return EXIT_FAILURE;
    }
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = TIMER_PERIOD_SEC;
    its.it_interval.tv_sec = TIMER_PERIOD_SEC;
    if (timer_settime(timerid, 0, &its, NULL) == -1) {
        perror("[alarmd] timer_settime");
        return EXIT_FAILURE;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    g_hb = vital_hb_attach(8);
    if (g_hb != NULL)
        printf("[alarmd] watchdog heartbeat on (slot %d)\n", HB_ALARMD);

    cursor = ring->write_seq; /* skip anything published before we came up */
    printf("[alarmd] supervisor live - rules: HR 40-150 (warn 50-120) "
           "bpm, SpO2 >=88 (warn <94) %%, NIBP sys 70-180 (warn 90-140), "
           "dia 40-120 (warn 50-90) mmHg; confirm=%d readings\n",
           CONFIRM_READINGS);
    fflush(stdout);

    while (!g_stop) {
        struct _pulse pulse;
        int rcvid = MsgReceive(chid, &pulse, sizeof(pulse), NULL);

        if (rcvid == -1) {
            if (errno == EINTR)
                continue; /* loop head re-checks g_stop */
            perror("[alarmd] MsgReceive");
            break;
        }
        if (rcvid != 0)
            continue; /* no client messages are expected on this channel */

        if (pulse.code == PULSE_CODE_READING) {
            while (cursor < ring->write_seq) {
                vital_reading_t rec =
                    ring->entries[cursor & (VITALS_RING_LEN - 1u)];
                cursor++;
                if (rec.magic == VITALS_MAGIC)
                    process_reading(&rec);
            }
        } else if (pulse.code == PULSE_CODE_TIMER) {
            vital_hb_beat(g_hb, HB_ALARMD); /* alive even when idle */
            stale_check();
            hist_print();
        }
    }

    printf("[alarmd] supervisor stopping - %" PRIu64 " readings evaluated, "
           "alarms raised: HR=%" PRIu64 " SpO2=%" PRIu64 " NIBPsys=%" PRIu64
           " NIBPdia=%" PRIu64 "\n",
           g_readings, g_params[P_HR].raised, g_params[P_SPO2].raised,
           g_params[P_SYS].raised, g_params[P_DIA].raised);
    hist_print();
    return EXIT_SUCCESS;
}
