/*
 * vwdash - the VitalWatch console dashboard.
 *
 * Usage: vwdash [--plain] [refresh_ms]     (default refresh 500 ms)
 *
 * A read-only observer of the running pipeline - it changes nothing
 * in the architecture, it only looks at what the components already
 * publish:
 *
 *   - the vitals ring (/dev/shmem/vitals_ring): vwdash drains it from
 *     its own cursor, exactly like alarmd, to show the latest value
 *     per sensor and to evaluate the same clinical rules alarmd uses
 *     (same thresholds, same two-reading confirmation - the band
 *     functions below mirror src/alarmd.c). Because every reading
 *     carries the sensor's ClockCycles() stamp, vwdash also keeps a
 *     live sensor->evaluation latency readout (n / last / mean /
 *     max) on the same basis as alarmd's histogram.
 *   - the watchdog heartbeat table (/dev/shmem/vitals_hb): per-slot
 *     beat count + last-beat age give component liveness against the
 *     same stall bounds watchdogd enforces.
 *   - the watchdog pidfiles (/dev/shmem/vw-<name>.pid): a component's
 *     pid changing under supervision means the watchdog restarted
 *     it, so vwdash counts pid transitions as observed restarts
 *     (since this dashboard started - it cannot see restarts that
 *     happened before it attached).
 *
 * Rendering: ANSI in-place redraw at 1-2 Hz on a terminal (no scroll
 * flood), or --plain frames for dumb terminals / log capture. Press
 * q to quit when running in the foreground of a terminal; otherwise
 * stop it with SIGTERM/SIGINT (slay vwdash). Keyboard control is
 * only enabled when vwdash owns the terminal's foreground process
 * group, so a backgrounded dashboard never steals console input
 * from the shell.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <inttypes.h>
#include <time.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/types.h>

#include "vitals.h"

#define CONFIRM_READINGS 2 /* mirrors alarmd */
#define STALE_AFTER_SEC 15 /* mirrors alarmd's stale-sensor threshold */
#define DRAIN_CADENCE_MS 10 /* ring drain cadence between frames */
#define HB_NCOMP 5

enum { BAND_OK = 0, BAND_WARN = 1, BAND_CRIT = 2 };
enum { P_HR = 0, P_SPO2, P_SYS, P_DIA, P_COUNT };

/* ------------------------- clinical rules ------------------------- */
/* Thresholds identical to src/alarmd.c - keep the two in sync.      */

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

typedef struct {
    const char *name;
    const char *unit;
    int level;     /* confirmed band */
    int pend_band; /* band of the current run of readings */
    int pend_count;
    int32_t last;  /* last raw value fed (x10 for HR/SpO2) */
    int have;      /* at least one value seen */
} param_t;

static param_t g_params[P_COUNT] = {
    { "HR", "bpm", 0, 0, 0, 0, 0 },
    { "SpO2", "%", 0, 0, 0, 0, 0 },
    { "NIBPsys", "mmHg", 0, 0, 0, 0, 0 },
    { "NIBPdia", "mmHg", 0, 0, 0, 0, 0 },
};

static void param_update(param_t *p, int band, int32_t raw)
{
    p->last = raw;
    p->have = 1;
    if (band == p->pend_band)
        p->pend_count++;
    else {
        p->pend_band = band;
        p->pend_count = 1;
    }
    if (p->pend_count >= CONFIRM_READINGS)
        p->level = band;
}

/* Short statement of the rule a value violates, e.g. "HR >150 bpm". */
static void param_rule(const param_t *p, char *buf, size_t n)
{
    int idx = (int)(p - g_params);

    if (!p->have || p->level == BAND_OK) {
        snprintf(buf, n, "in range");
        return;
    }
    switch (idx) {
    case P_HR:
        if (p->last > 1500)
            snprintf(buf, n, "HR >150 bpm");
        else if (p->last > 1200)
            snprintf(buf, n, "HR >120 bpm");
        else if (p->last < 400)
            snprintf(buf, n, "HR <40 bpm");
        else
            snprintf(buf, n, "HR <50 bpm");
        break;
    case P_SPO2:
        if (p->last < 880)
            snprintf(buf, n, "SpO2 <88 %%");
        else
            snprintf(buf, n, "SpO2 <94 %%");
        break;
    case P_SYS:
        if (p->last > 180)
            snprintf(buf, n, "sys >180 mmHg");
        else if (p->last > 140)
            snprintf(buf, n, "sys >140 mmHg");
        else if (p->last < 70)
            snprintf(buf, n, "sys <70 mmHg");
        else
            snprintf(buf, n, "sys <90 mmHg");
        break;
    default: /* P_DIA */
        if (p->last > 120)
            snprintf(buf, n, "dia >120 mmHg");
        else if (p->last > 90)
            snprintf(buf, n, "dia >90 mmHg");
        else if (p->last < 40)
            snprintf(buf, n, "dia <40 mmHg");
        else
            snprintf(buf, n, "dia <50 mmHg");
        break;
    }
}

/* --------------------------- pipeline state ----------------------- */

typedef struct {
    vital_reading_t latest;
    uint64_t recv_cycles; /* ClockCycles() when drained here */
    uint64_t count;       /* readings drained by this dashboard */
    int have;
} sensor_view_t;

static sensor_view_t g_sensors[4]; /* indexed by vital_sensor_t 1..3 */

static uint64_t g_lat_n, g_lat_sum, g_lat_max, g_lat_last;

static void fmt_x10(char *buf, size_t n, int32_t v)
{
    snprintf(buf, n, "%d.%d", v / 10, abs(v % 10));
}

static void process_reading(const vital_reading_t *r, int live)
{
    uint64_t now = ClockCycles();
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    if (r->sensor >= VSENSOR_ECG && r->sensor <= VSENSOR_NIBP) {
        sensor_view_t *sv = &g_sensors[r->sensor];

        sv->latest = *r;
        sv->recv_cycles = now;
        sv->count++;
        sv->have = 1;
    }

    /* Latency is only meaningful for readings drained as they are
     * published; the initial backlog replay would report the age of
     * old samples, not pipeline latency. */
    if (live && cps && now >= r->t_cycles) {
        uint64_t us = (now - r->t_cycles) * 1000000u / cps;

        g_lat_n++;
        g_lat_sum += us;
        g_lat_last = us;
        if (us > g_lat_max)
            g_lat_max = us;
    }

    if (r->hr_bpm_x10 != VITALS_NA)
        param_update(&g_params[P_HR], band_hr(r->hr_bpm_x10),
                     r->hr_bpm_x10);
    if (r->spo2_x10 != VITALS_NA)
        param_update(&g_params[P_SPO2], band_spo2(r->spo2_x10),
                     r->spo2_x10);
    if (r->nibp_sys_mmhg != VITALS_NA) {
        param_update(&g_params[P_SYS], band_sys(r->nibp_sys_mmhg),
                     r->nibp_sys_mmhg);
        param_update(&g_params[P_DIA], band_dia(r->nibp_dia_mmhg),
                     r->nibp_dia_mmhg);
    }
}

/* ------------------------- component liveness --------------------- */

typedef struct {
    const char *name;    /* pidfile stem / display name */
    int hb_slot;
    double stale_bound_s; /* watchdogd's bound for this component */
    int pid;              /* last pid seen in the pidfile, 0 = none */
    uint64_t restarts;    /* pid transitions observed by this dashboard */
} comp_t;

static comp_t g_comps[HB_NCOMP] = {
    { "vitalsd", HB_VITALSD, 4.0, 0, 0 },
    { "alarmd", HB_ALARMD, 5.0, 0, 0 },
    { "ecg", HB_SENSOR_ECG, 4.0, 0, 0 },
    { "spo2", HB_SENSOR_ECG + 1, 5.0, 0, 0 },
    { "nibp", HB_SENSOR_ECG + 2, 15.0, 0, 0 },
};

static void poll_pidfiles(void)
{
    int i;

    for (i = 0; i < HB_NCOMP; i++) {
        char path[64];
        char buf[32];
        int fd, pid = 0;
        ssize_t r;

        snprintf(path, sizeof(path), VITALS_PIDFILE_FMT, g_comps[i].name);
        fd = open(path, O_RDONLY);
        if (fd == -1)
            continue; /* no pidfile right now: keep the last known pid */
        r = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (r > 0) {
            buf[r] = '\0';
            pid = atoi(buf);
        }
        if (pid > 0) {
            if (g_comps[i].pid > 0 && pid != g_comps[i].pid)
                g_comps[i].restarts++;
            g_comps[i].pid = pid;
        }
    }
}

/* ----------------------------- rendering -------------------------- */

static int g_plain;
static char g_frame[16384];
static size_t g_len;

static void put(const char *fmt, ...)
{
    va_list ap;
    int w;

    if (g_len >= sizeof(g_frame) - 256)
        return;
    va_start(ap, fmt);
    w = vsnprintf(g_frame + g_len, sizeof(g_frame) - g_len, fmt, ap);
    va_end(ap);
    if (w > 0)
        g_len += (size_t)w;
}

static const char *band_name(int band)
{
    return band == BAND_CRIT ? "CRITICAL" : band == BAND_WARN ? "WARNING"
                                                              : "OK";
}

/* Wrap a state word in its ANSI colour (ANSI mode only). */
static void put_state(const char *word, int band)
{
    if (g_plain) {
        put("%s", word);
        return;
    }
    if (band == BAND_CRIT)
        put("\033[1;31m%s\033[0m", word);
    else if (band == BAND_WARN)
        put("\033[33m%s\033[0m", word);
    else
        put("\033[32m%s\033[0m", word);
}

/* Print a state word (coloured in ANSI mode) padded to a fixed
 * total width of 9 columns so the columns after it stay aligned. */
static void put_state9(const char *word, int band)
{
    put_state(word, band);
    put("%*s", (int)(9 - strlen(word)), "");
}

static double cycles_to_sec(uint64_t cycles)
{
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;

    if (!cps)
        return 0.0;
    return (double)cycles / (double)cps;
}

static void render(double uptime_s, vital_hb_t *hb)
{
    uint64_t now = ClockCycles();
    struct timespec ts;
    struct tm tm;
    char wall[16];
    int overall = BAND_OK;
    int i;

    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    snprintf(wall, sizeof(wall), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min,
             tm.tm_sec);

    for (i = 0; i < P_COUNT; i++)
        if (g_params[i].level > overall)
            overall = g_params[i].level;

    g_len = 0;
    put("VitalWatch console dashboard          %s   up %02d:%02d:%02d\n",
        wall, (int)(uptime_s / 3600), (int)(uptime_s / 60) % 60,
        (int)uptime_s % 60);
    put("==================================================================\n");
    put(" PATIENT VITALS (latest per sensor, vitals ring)\n");
    for (i = VSENSOR_ECG; i <= VSENSOR_NIBP; i++) {
        sensor_view_t *sv = &g_sensors[i];
        char age[24];

        if (!sv->have) {
            put("  %-5s  -- no readings yet --\n", vital_sensor_name(i));
            continue;
        }
        if (sv->recv_cycles && now >= sv->recv_cycles)
            snprintf(age, sizeof(age), "%.1fs ago",
                     cycles_to_sec(now - sv->recv_cycles));
        else
            snprintf(age, sizeof(age), "-");
        if (i == VSENSOR_ECG) {
            char hr[16];

            fmt_x10(hr, sizeof(hr), sv->latest.hr_bpm_x10);
            put("  %-5s  HR %6s bpm              seq %-6" PRIu32
                "  %-9s  n=%" PRIu64 "\n",
                "ECG", hr, sv->latest.seq, age, sv->count);
        } else if (i == VSENSOR_SPO2) {
            char spo2[16], hr[16];

            fmt_x10(spo2, sizeof(spo2), sv->latest.spo2_x10);
            fmt_x10(hr, sizeof(hr), sv->latest.hr_bpm_x10);
            put("  %-5s  SpO2 %5s %%  pulse %6s bpm  seq %-6" PRIu32
                "  %-9s  n=%" PRIu64 "\n",
                "SpO2", spo2, hr, sv->latest.seq, age, sv->count);
        } else {
            put("  %-5s  %3d/%-3d mmHg             seq %-6" PRIu32
                "  %-9s  n=%" PRIu64 "\n",
                "NIBP", sv->latest.nibp_sys_mmhg,
                sv->latest.nibp_dia_mmhg, sv->latest.seq, age, sv->count);
        }
        if (sv->recv_cycles && now >= sv->recv_cycles &&
            cycles_to_sec(now - sv->recv_cycles) > STALE_AFTER_SEC)
            put("         ** SENSOR STALE: no readings for %.0fs **\n",
                cycles_to_sec(now - sv->recv_cycles));
    }
    put("\n");
    put(" ALARM STATE: ");
    put_state(band_name(overall), overall);
    if (overall != BAND_OK) {
        /* Name the rule driving the overall state. */
        for (i = 0; i < P_COUNT; i++) {
            if (g_params[i].level == overall) {
                char rule[32];

                param_rule(&g_params[i], rule, sizeof(rule));
                put("   (%s)", rule);
                break;
            }
        }
    }
    put("\n");
    for (i = 0; i < P_COUNT; i++) {
        param_t *p = &g_params[i];
        char val[16], rule[32];

        if (!p->have) {
            put("  %-8s  --        --\n", p->name);
            continue;
        }
        if (i == P_HR || i == P_SPO2)
            fmt_x10(val, sizeof(val), p->last);
        else
            snprintf(val, sizeof(val), "%d", (int)p->last);
        param_rule(p, rule, sizeof(rule));
        put("  %-8s  ", p->name);
        put_state9(band_name(p->level), p->level);
        put("%6s %-4s  %s\n", val, p->unit, rule);
    }
    put("\n");
    if (g_lat_n > 0)
        put(" SENSOR->EVAL LATENCY (live ring drain, sensor ClockCycles "
            "basis)\n  n=%" PRIu64 "  last=%" PRIu64 "us  mean=%" PRIu64
            "us  max=%" PRIu64 "us\n",
            g_lat_n, g_lat_last, g_lat_sum / g_lat_n, g_lat_max);
    else
        put(" SENSOR->EVAL LATENCY: no live readings drained yet\n");
    put("\n");
    put(" PIPELINE (watchdog heartbeat table");
    if (hb == NULL)
        put(" - NOT PRESENT, no watchdog running)\n");
    else
        put(")\n");
    put("  %-9s %-9s %-8s %-10s %-11s %s\n", "component", "state", "pid",
        "beats", "last beat", "restarts*");
    for (i = 0; i < HB_NCOMP; i++) {
        comp_t *c = &g_comps[i];
        char pid[16], beats[16], lastbeat[24];
        const char *state;
        int band;

        if (c->pid > 0)
            snprintf(pid, sizeof(pid), "%d", c->pid);
        else
            snprintf(pid, sizeof(pid), "-");
        if (hb == NULL) {
            put("  %-9s %-9s %-8s %-10s %-11s %" PRIu64 "\n", c->name,
                "?", pid, "-", "-", c->restarts);
            continue;
        }
        {
            vital_hb_slot_t s = hb->slots[c->hb_slot];
            double age_s;

            if (s.beat_count == 0) {
                state = "NODATA";
                band = BAND_WARN;
                snprintf(beats, sizeof(beats), "0");
                snprintf(lastbeat, sizeof(lastbeat), "-");
            } else {
                age_s = (now >= s.beat_cycles)
                            ? cycles_to_sec(now - s.beat_cycles)
                            : 0.0;
                if (age_s <= c->stale_bound_s) {
                    state = "UP";
                    band = BAND_OK;
                } else {
                    state = "STALE";
                    band = BAND_WARN;
                }
                snprintf(beats, sizeof(beats), "%" PRIu64, s.beat_count);
                snprintf(lastbeat, sizeof(lastbeat), "%.1fs ago", age_s);
            }
        }
        put("  %-9s ", c->name);
        put_state9(state, band);
        put("%-8s %-10s %-11s %" PRIu64 "\n", pid, beats, lastbeat,
            c->restarts);
    }
    put("  * restarts counted from pid changes since this dashboard "
        "started\n");
    put("==================================================================\n");
}

/* ------------------------------ main ------------------------------ */

static volatile sig_atomic_t g_stop;
static vital_ring_t *g_ring;
static uint64_t g_cursor;
static int g_interactive; /* we own the terminal foreground: watch for q */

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

/* Drain every ring entry published since the last drain. */
static void drain_ring(int live)
{
    while (g_cursor < g_ring->write_seq) {
        vital_reading_t rec =
            g_ring->entries[g_cursor & (VITALS_RING_LEN - 1u)];

        g_cursor++;
        if (rec.magic == VITALS_MAGIC)
            process_reading(&rec, live);
    }
}

/* One drain-cadence wait step; in interactive mode also watches the
 * keyboard for q. */
static void wait_step(long step_ms)
{
    fd_set rfds;
    struct timeval tv;
    ssize_t r, k;
    char buf[32];

    if (!g_interactive) {
        sleep_ms(step_ms);
        return;
    }
    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);
    tv.tv_sec = step_ms / 1000;
    tv.tv_usec = (step_ms % 1000) * 1000;
    if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) <= 0)
        return; /* timeout or error: nothing to read */
    r = read(STDIN_FILENO, buf, sizeof(buf));
    if (r <= 0) { /* stdin closed: stop polling it */
        g_interactive = 0;
        return;
    }
    for (k = 0; k < r; k++)
        if (buf[k] == 'q' || buf[k] == 'Q')
            g_stop = 1;
}

int main(int argc, char **argv)
{
    long refresh_ms = 500;
    int ring_fd = -1;
    vital_ring_t *ring = NULL;
    vital_hb_t *hb = NULL;
    int synced = 0;
    int tries, i;
    struct termios saved_tio;
    int have_saved_tio = 0;
    int first_frame = 1;
    uint64_t frames = 0;
    struct timespec start_ts;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--plain") == 0)
            g_plain = 1;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("usage: vwdash [--plain] [refresh_ms]\n");
            return EXIT_SUCCESS;
        } else {
            long v = atol(argv[i]);

            if (v >= 100 && v <= 10000)
                refresh_ms = v;
            else {
                fprintf(stderr, "vwdash: bad argument '%s'\n", argv[i]);
                return EXIT_FAILURE;
            }
        }
    }

    {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
    }

    /* Attach the vitals ring (vitalsd may still be starting). */
    for (tries = 0; tries < 20 && ring == NULL; tries++) {
        if (ring_fd == -1)
            ring_fd = shm_open(VITALS_RING_NAME, O_RDONLY, 0);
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
        fprintf(stderr, "[vwdash] cannot map the vitals ring: %s "
                        "(is vitalsd running?)\n",
                strerror(errno));
        return EXIT_FAILURE;
    }

    hb = vital_hb_attach(4); /* NULL is fine: no watchdog, liveness off */

    /* Keyboard control only when we own the terminal foreground, so
     * a backgrounded dashboard never eats the shell's input. */
    if (isatty(STDIN_FILENO) && tcgetpgrp(STDIN_FILENO) == getpgrp()) {
        struct termios tio;

        g_interactive = 1;
        if (tcgetattr(STDIN_FILENO, &saved_tio) == 0) {
            have_saved_tio = 1;
            tio = saved_tio;
            tio.c_lflag &= ~(ICANON | ECHO);
            tio.c_cc[VMIN] = 0;
            tio.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &tio);
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &start_ts);

    /* Start from the oldest retained reading so the first frame is
     * already populated; backlog is replayed with live=0 so it does
     * not pollute the latency stats. */
    g_ring = ring;
    {
        uint64_t ws = ring->write_seq;

        g_cursor = (ws > VITALS_RING_LEN) ? ws - VITALS_RING_LEN : 0;
    }

    if (!g_plain)
        printf("\033[?25l"); /* hide cursor while redrawing in place */

    while (!g_stop) {
        struct timespec now_ts;
        double uptime_s;
        long waited;

        drain_ring(synced);
        synced = 1;

        if (hb == NULL)
            hb = vital_hb_attach(1);
        poll_pidfiles();

        clock_gettime(CLOCK_MONOTONIC, &now_ts);
        uptime_s = (double)(now_ts.tv_sec - start_ts.tv_sec) +
                   (double)(now_ts.tv_nsec - start_ts.tv_nsec) / 1e9;
        render(uptime_s, hb);

        if (g_plain) {
            fputs(g_frame, stdout);
            putchar('\n');
        } else {
            if (first_frame)
                fputs("\033[2J", stdout);
            fputs("\033[H", stdout);
            fputs(g_frame, stdout);
            fputs("\033[J", stdout); /* clear any longer previous frame */
        }
        fflush(stdout);
        first_frame = 0;
        frames++;

        /* Between frames, keep draining the ring on a ~10 ms cadence
         * so the latency readout measures pipeline delay rather than
         * the frame period; alarmd, woken by pulses, sees the same
         * stream within microseconds. */
        for (waited = 0; waited < refresh_ms && !g_stop;) {
            long step = refresh_ms - waited;

            if (step > DRAIN_CADENCE_MS)
                step = DRAIN_CADENCE_MS;
            wait_step(step);
            waited += step;
            drain_ring(1);
        }
    }

    if (have_saved_tio)
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
    if (!g_plain)
        printf("\033[?25h\n"); /* cursor back */
    printf("[vwdash] dashboard stopping - %" PRIu64 " frames, %" PRIu64
           " readings drained, latency n=%" PRIu64 "\n",
           frames,
           g_sensors[VSENSOR_ECG].count + g_sensors[VSENSOR_SPO2].count +
               g_sensors[VSENSOR_NIBP].count,
           g_lat_n);
    fflush(stdout);
    return EXIT_SUCCESS;
}
