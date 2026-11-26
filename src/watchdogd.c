/*
 * watchdogd - the VitalWatch pipeline supervisor.
 *
 * Usage: watchdogd [sensor ...]
 *   sensor = ecg|spo2|nibp, optionally with a scenario: ecg=tachy
 *   (default with no arguments: ecg spo2, no scenarios)
 *
 * watchdogd owns the whole pipeline: it creates the heartbeat table
 * (/dev/shmem/vitals_hb), spawns vitalsd, waits for /dev/vitals,
 * then spawns alarmd and one continuous sensor_sim per requested
 * sensor, and supervises all of them from a 500 ms tick:
 *
 *   DEAD    the child process disappeared (crash, kill, exit).
 *           Detected by waitpid within one tick.
 *   STALLED the child is alive but its heartbeat slot stopped
 *           advancing past a per-component bound (vitalsd 4 s,
 *           alarmd 5 s, sensors max(4 s, 3x their sample period)).
 *           The wedged process is SIGKILLed so the restart is real.
 *
 * Either way the component is restarted with its original arguments
 * and the detection + restart are logged with timestamps. A child
 * that keeps dying within 2 s of spawn backs off exponentially and
 * is given up on after 5 fast deaths, so a broken binary cannot
 * spin the supervisor. vitalsd is the pipeline root: when it is
 * restarted, alarmd and the sensors are restarted too, in
 * dependency order, so alarmd re-subscribes to the fresh manager
 * and the sensors re-open /dev/vitals.
 *
 * The supervisor itself runs SCHED_FIFO at WATCHDOG_PRIORITY - one
 * notch above alarmd - because the watcher must be able to preempt
 * the watched. On SIGTERM/SIGINT it stops all children, prints a
 * restart summary and exits.
 *
 * Fault injection for demos: `fault_inject kill|stall <name>`
 * (targets resolve through the pidfiles dropped here), or run a
 * sensor with the one-shot `hang` scenario (see sensor_sim.c).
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
#include <sched.h>
#include <spawn.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "vitals.h"

#define WATCHDOG_PRIORITY 51 /* SCHED_FIFO, one above alarmd's 50 */
#define TICK_MS 500
#define STATUS_EVERY_TICKS 30 /* one status line every ~15 s */
#define MAX_CHILDREN 8
#define MAX_FAST_DEATHS 5
#define FAST_DEATH_SEC 2.0

#define PATH_VITALSD "/data/vitalwatch/vitalsd"
#define PATH_ALARMD "/data/vitalwatch/alarmd"
#define PATH_SENSOR "/data/vitalwatch/sensor_sim"

typedef struct {
    char name[16];         /* "vitalsd", "alarmd", "ecg", ... */
    char pidname[16];      /* pidfile stem (same as name here) */
    const char *path;      /* binary path */
    char arg1[16];         /* sensor kind or "" */
    char arg2[16];         /* "0" (continuous) for sensors, else "" */
    char arg3[24];         /* scenario or "" */
    char *argv[6];         /* built at spawn time */
    int hb_slot;           /* heartbeat slot, -1 = none */
    double stale_bound_s;  /* heartbeat silence that means STALLED */
    int is_sensor;
    int is_root;           /* vitalsd: dependents restart with it */
    /* runtime state */
    pid_t pid;             /* -1 = not running */
    int disabled;          /* gave up after repeated fast deaths */
    uint64_t restarts;
    uint64_t last_beat;    /* last observed heartbeat count */
    double beat_seen_t;    /* monotonic time the beat last advanced */
    double spawn_t;        /* monotonic time of the latest spawn */
    int fast_deaths;
    double backoff_until;  /* do not respawn before this monotonic time */
} child_t;

static child_t g_children[MAX_CHILDREN];
static int g_nchildren;
static vital_hb_t *g_hb;
static double g_start_t; /* monotonic, for +elapsed log stamps */
static volatile sig_atomic_t g_stop;

static double now_mono(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void log_line(const char *fmt, ...)
{
    char wall[32];
    struct timespec ts;
    struct tm tm;
    va_list ap;

    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    snprintf(wall, sizeof(wall), "%02d:%02d:%02d.%03d", tm.tm_hour,
             tm.tm_min, tm.tm_sec, (int)(ts.tv_nsec / 1000000L));

    printf("[watchdog] %s (+%7.2fs) ", wall, now_mono() - g_start_t);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

static void write_pidfile(const child_t *c)
{
    char path[64];
    char buf[16];
    int fd, n;

    snprintf(path, sizeof(path), VITALS_PIDFILE_FMT, c->pidname);
    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0666);
    if (fd == -1)
        return;
    n = snprintf(buf, sizeof(buf), "%d\n", (int)c->pid);
    if (write(fd, buf, (size_t)n) < 0) { /* best effort */ }
    close(fd);
}

static void clear_pidfile(const child_t *c)
{
    char path[64];

    snprintf(path, sizeof(path), VITALS_PIDFILE_FMT, c->pidname);
    unlink(path);
}

/* ------------------------- child lifecycle ------------------------ */

static int spawn_child(child_t *c)
{
    pid_t pid;
    int i = 0;

    c->argv[i++] = (char *)c->path;
    if (c->arg1[0])
        c->argv[i++] = c->arg1;
    if (c->arg2[0])
        c->argv[i++] = c->arg2;
    if (c->arg3[0])
        c->argv[i++] = c->arg3;
    c->argv[i] = NULL;

    if (posix_spawn(&pid, c->path, NULL, NULL, c->argv, environ) != 0) {
        log_line("ERROR: posix_spawn %s failed: %s", c->path,
                 strerror(errno));
        return -1;
    }
    c->pid = pid;
    c->spawn_t = now_mono();
    c->beat_seen_t = c->spawn_t;
    if (c->hb_slot >= 0)
        c->last_beat = g_hb->slots[c->hb_slot].beat_count;
    write_pidfile(c);
    return 0;
}

static void stop_child(child_t *c, int sig)
{
    if (c->pid <= 0)
        return;
    kill(c->pid, sig);
}

/* Reap a child known (or suspected) to be dead; returns 1 if reaped. */
static int reap_child(child_t *c, int blocking)
{
    int status;
    pid_t r;

    if (c->pid <= 0)
        return 0;
    r = waitpid(c->pid, &status, blocking ? 0 : WNOHANG);
    if (r != c->pid)
        return 0;
    c->pid = -1;
    clear_pidfile(c);
    return 1;
}

/* Terminate a child and wait for it (bounded), for dependency
 * restarts and shutdown. */
static void terminate_child(child_t *c)
{
    int tries;

    if (c->pid <= 0)
        return;
    stop_child(c, SIGTERM);
    for (tries = 0; tries < 20; tries++) {
        if (reap_child(c, 0))
            return;
        {
            struct timespec ts = { 0, 100 * 1000 * 1000L };
            nanosleep(&ts, NULL);
        }
    }
    stop_child(c, SIGKILL);
    reap_child(c, 1);
}

static void note_death_and_schedule(child_t *c, const char *how)
{
    double alive_for = now_mono() - c->spawn_t;
    double backoff = 0.0;

    if (alive_for < FAST_DEATH_SEC)
        c->fast_deaths++;
    else
        c->fast_deaths = 0;

    if (c->fast_deaths >= MAX_FAST_DEATHS) {
        c->disabled = 1;
        log_line("GIVING UP on %s after %d fast deaths (%s) - component "
                 "disabled",
                 c->name, c->fast_deaths, how);
        return;
    }
    if (c->fast_deaths > 0) {
        backoff = (double)(1 << (c->fast_deaths - 1));
        if (backoff > 8.0)
            backoff = 8.0;
    }
    c->backoff_until = now_mono() + backoff;
    if (backoff > 0.0)
        log_line("%s down (%s) - restart #% " PRIu64 " deferred %.0fs "
                 "(fast-death backoff)",
                 c->name, how, c->restarts + 1, backoff);
}

static void restart_child(child_t *c, const char *reason)
{
    double t0 = now_mono();

    if (spawn_child(c) == 0) {
        c->restarts++;
        log_line("RESTARTED %s -> pid %d (%s; restart #%" PRIu64 ", "
                 "%.2fs after detection)",
                 c->name, (int)c->pid, reason, c->restarts,
                 now_mono() - t0);
    }
}

/* ---------------------- dependency handling ----------------------- */

static child_t *find_child(const char *name)
{
    int i;

    for (i = 0; i < g_nchildren; i++)
        if (strcmp(g_children[i].name, name) == 0)
            return &g_children[i];
    return NULL;
}

static int wait_for_vitals(double timeout_s)
{
    double deadline = now_mono() + timeout_s;
    struct stat st;

    while (now_mono() < deadline) {
        if (stat("/dev/vitals", &st) == 0)
            return 1;
        {
            struct timespec ts = { 0, 100 * 1000 * 1000L };
            nanosleep(&ts, NULL);
        }
    }
    return 0;
}

/* vitalsd went down and is being restarted: everything that talks to
 * /dev/vitals must come back after it, in order. */
static void restart_dependents(void)
{
    child_t *alarm = find_child("alarmd");
    int i;

    for (i = 0; i < g_nchildren; i++) {
        child_t *c = &g_children[i];
        if (c->is_sensor && c->pid > 0) {
            log_line("stopping sensor %s (dependency restart)", c->name);
            terminate_child(c);
        }
    }
    if (alarm != NULL && alarm->pid > 0) {
        log_line("stopping alarmd (dependency restart)");
        terminate_child(alarm);
    }

    if (!wait_for_vitals(10.0)) {
        log_line("ERROR: /dev/vitals did not reappear after vitalsd "
                 "restart");
        return;
    }
    if (alarm != NULL && !alarm->disabled && alarm->pid <= 0) {
        alarm->fast_deaths = 0; /* planned restart, not a failure */
        alarm->backoff_until = 0;
        restart_child(alarm, "dependency: vitalsd restarted");
    }
    for (i = 0; i < g_nchildren; i++) {
        child_t *c = &g_children[i];
        if (c->is_sensor && !c->disabled && c->pid <= 0) {
            c->fast_deaths = 0;
            c->backoff_until = 0;
            restart_child(c, "dependency: vitalsd restarted");
        }
    }
}

/* --------------------------- supervision -------------------------- */

static void check_child(child_t *c)
{
    int status;

    if (c->disabled)
        return;

    if (c->pid <= 0) {
        /* Dependents stay down while the root is down - they can
         * only fail against a missing /dev/vitals, and
         * restart_dependents() brings them back with the root. */
        if (!c->is_root) {
            child_t *root = find_child("vitalsd");
            if (root != NULL && root->pid <= 0 && !root->disabled)
                return;
        }
        /* Awaiting (re)spawn - honour the backoff window. */
        if (now_mono() >= c->backoff_until) {
            if (spawn_child(c) == 0) {
                c->restarts++;
                log_line("RESTARTED %s -> pid %d (restart #%" PRIu64 ")",
                         c->name, (int)c->pid, c->restarts);
                if (c->is_root)
                    restart_dependents();
            } else {
                note_death_and_schedule(c, "spawn failed");
            }
        }
        return;
    }

    /* Death check: reap if it exited. */
    {
        pid_t r = waitpid(c->pid, &status, WNOHANG);
        if (r == c->pid) {
            char how[64];
            pid_t pid_was = c->pid;

            if (WIFSIGNALED(status))
                snprintf(how, sizeof(how), "killed by signal %d",
                         WTERMSIG(status));
            else if (WIFEXITED(status))
                snprintf(how, sizeof(how), "exit code %d",
                         WEXITSTATUS(status));
            else
                snprintf(how, sizeof(how), "state change");
            c->pid = -1;
            clear_pidfile(c);
            log_line("FAULT DETECTED: %s (pid %d) is DEAD - %s, after "
                     "%.1fs uptime",
                     c->name, (int)pid_was, how, now_mono() - c->spawn_t);
            note_death_and_schedule(c, how);
            return; /* respawn happens via the pid<=0 branch next tick */
        }
    }

    /* Stall check: heartbeat frozen past the bound. */
    if (c->hb_slot >= 0) {
        uint64_t beat = g_hb->slots[c->hb_slot].beat_count;
        double now = now_mono();

        if (beat != c->last_beat) {
            c->last_beat = beat;
            c->beat_seen_t = now;
        } else if (now - c->beat_seen_t > c->stale_bound_s &&
                   now - c->spawn_t > c->stale_bound_s) {
            pid_t pid_was = c->pid;

            log_line("FAULT DETECTED: %s (pid %d) is STALLED - "
                     "heartbeat frozen for %.1fs (bound %.1fs)",
                     c->name, (int)pid_was, now - c->beat_seen_t,
                     c->stale_bound_s);
            stop_child(c, SIGKILL);
            reap_child(c, 1);
            note_death_and_schedule(c, "stall (SIGKILLed by watchdog)");
            if (c->is_root) {
                if (now_mono() >= c->backoff_until &&
                    spawn_child(c) == 0) {
                    c->restarts++;
                    log_line("RESTARTED %s -> pid %d (restart #%" PRIu64
                             ")",
                             c->name, (int)c->pid, c->restarts);
                    restart_dependents();
                }
            }
        }
    }
}

static void status_line(void)
{
    int i;

    printf("[watchdog] (+%7.2fs) status:", now_mono() - g_start_t);
    for (i = 0; i < g_nchildren; i++) {
        child_t *c = &g_children[i];
        printf(" %s=%s(pid %d, restarts %" PRIu64 ")%s", c->name,
               c->disabled ? "DISABLED" : (c->pid > 0 ? "up" : "DOWN"),
               (int)c->pid, c->restarts, i + 1 < g_nchildren ? " |" : "");
    }
    putchar('\n');
    fflush(stdout);
}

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

/* ------------------------------ setup ----------------------------- */

static child_t *add_child(const char *name, const char *path,
                          const char *arg1, const char *arg2,
                          const char *arg3, int hb_slot,
                          double stale_bound_s, int is_sensor, int is_root)
{
    child_t *c = &g_children[g_nchildren++];

    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "%s", name);
    snprintf(c->pidname, sizeof(c->pidname), "%s", name);
    c->path = path;
    snprintf(c->arg1, sizeof(c->arg1), "%s", arg1 ? arg1 : "");
    snprintf(c->arg2, sizeof(c->arg2), "%s", arg2 ? arg2 : "");
    snprintf(c->arg3, sizeof(c->arg3), "%s", arg3 ? arg3 : "");
    c->hb_slot = hb_slot;
    c->stale_bound_s = stale_bound_s;
    c->is_sensor = is_sensor;
    c->is_root = is_root;
    c->pid = -1;
    return c;
}

int main(int argc, char **argv)
{
    struct sched_param sp;
    struct sigaction sa;
    int hb_fd;
    int i;
    int tick = 0;

    g_start_t = now_mono();

    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = WATCHDOG_PRIORITY;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) == -1)
        perror("[watchdog] sched_setscheduler SCHED_FIFO");

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* Heartbeat table: we create it, children attach to it. */
    hb_fd = shm_open(VITALS_HB_NAME, O_CREAT | O_RDWR, 0666);
    if (hb_fd == -1) {
        fprintf(stderr, "[watchdog] shm_open %s: %s\n", VITALS_HB_NAME,
                strerror(errno));
        return EXIT_FAILURE;
    }
    if (ftruncate(hb_fd, sizeof(vital_hb_t)) == -1) {
        fprintf(stderr, "[watchdog] ftruncate heartbeat table: %s\n",
                strerror(errno));
        return EXIT_FAILURE;
    }
    {
        void *p = mmap(NULL, sizeof(vital_hb_t), PROT_READ | PROT_WRITE,
                       MAP_SHARED, hb_fd, 0);
        if (p == MAP_FAILED) {
            fprintf(stderr, "[watchdog] mmap heartbeat table: %s\n",
                    strerror(errno));
            return EXIT_FAILURE;
        }
        g_hb = (vital_hb_t *)p;
    }
    close(hb_fd);
    memset(g_hb, 0, sizeof(*g_hb));

    /* Build the supervision set. */
    add_child("vitalsd", PATH_VITALSD, NULL, NULL, NULL, HB_VITALSD, 4.0,
              0, 1);
    add_child("alarmd", PATH_ALARMD, NULL, NULL, NULL, HB_ALARMD, 5.0, 0,
              0);
    if (argc < 2) {
        add_child("ecg", PATH_SENSOR, "ecg", "0", NULL,
                  vital_hb_sensor_slot(VSENSOR_ECG), 4.0, 1, 0);
        add_child("spo2", PATH_SENSOR, "spo2", "0", NULL,
                  vital_hb_sensor_slot(VSENSOR_SPO2), 5.0, 1, 0);
    } else {
        for (i = 1; i < argc; i++) {
            char kind[16];
            const char *scenario = NULL;
            char *eq = strchr(argv[i], '=');
            uint32_t sensor;
            double period_s, bound_s;

            snprintf(kind, sizeof(kind), "%s", argv[i]);
            if (eq != NULL) {
                kind[eq - argv[i]] = '\0';
                scenario = eq + 1;
            }
            if (strcmp(kind, "ecg") == 0) {
                sensor = VSENSOR_ECG;
                period_s = 0.25;
            } else if (strcmp(kind, "spo2") == 0) {
                sensor = VSENSOR_SPO2;
                period_s = 1.0;
            } else if (strcmp(kind, "nibp") == 0) {
                sensor = VSENSOR_NIBP;
                period_s = 5.0;
            } else {
                fprintf(stderr, "[watchdog] unknown sensor '%s'\n", kind);
                return EXIT_FAILURE;
            }
            bound_s = 3.0 * period_s;
            if (bound_s < 4.0)
                bound_s = 4.0;
            add_child(kind, PATH_SENSOR, kind, "0", scenario,
                      vital_hb_sensor_slot(sensor), bound_s, 1, 0);
        }
    }

    log_line("VitalWatch watchdog up (pid %d, SCHED_FIFO prio %d) - "
             "supervising %d components, tick %d ms",
             getpid(), WATCHDOG_PRIORITY, g_nchildren, TICK_MS);

    /* Bring the pipeline up in dependency order. */
    {
        child_t *root = find_child("vitalsd");
        child_t *alarm = find_child("alarmd");

        if (spawn_child(root) == 0)
            log_line("started vitalsd -> pid %d", (int)root->pid);
        if (!wait_for_vitals(10.0))
            log_line("ERROR: /dev/vitals did not appear - continuing, "
                     "supervision will retry");
        if (spawn_child(alarm) == 0)
            log_line("started alarmd -> pid %d", (int)alarm->pid);
        for (i = 0; i < g_nchildren; i++) {
            child_t *c = &g_children[i];
            if (c->is_sensor && spawn_child(c) == 0)
                log_line("started sensor %s -> pid %d", c->name,
                         (int)c->pid);
        }
    }
    log_line("pipeline up - fault-inject with: fault_inject kill|stall "
             "<vitalsd|alarmd|ecg|spo2|nibp>");

    while (!g_stop) {
        sleep_ms(TICK_MS);
        if (g_stop)
            break;
        for (i = 0; i < g_nchildren; i++)
            check_child(&g_children[i]);
        if (++tick % STATUS_EVERY_TICKS == 0)
            status_line();
    }

    log_line("watchdog stopping - shutting the pipeline down");
    for (i = g_nchildren - 1; i >= 0; i--)
        terminate_child(&g_children[i]);
    printf("[watchdog] summary:");
    for (i = 0; i < g_nchildren; i++)
        printf(" %s restarts=%" PRIu64 "%s", g_children[i].name,
               g_children[i].restarts,
               g_children[i].disabled ? " (DISABLED)" : "");
    printf(" - total supervised runtime %.1fs\n", now_mono() - g_start_t);
    fflush(stdout);
    return EXIT_SUCCESS;
}
