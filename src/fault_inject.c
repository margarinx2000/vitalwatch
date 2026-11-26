/*
 * fault_inject - deliberate fault injection for VitalWatch demos.
 *
 * Usage: fault_inject <kill|stall|resume> <target>
 *   target = vitalsd | alarmd | ecg | spo2 | nibp | <pid>
 *
 * Named targets are resolved through the pidfiles watchdogd drops
 * (/dev/shmem/vw-<name>.pid), so the tool always hits the currently
 * supervised instance, even after restarts changed its pid.
 *
 *   kill    SIGKILL - the process is gone; the watchdog must notice
 *           the death and restart the component.
 *   stall   SIGSTOP - the process stays alive but frozen: no work,
 *           no heartbeats. The watchdog must notice the heartbeat
 *           stall, SIGKILL the wedge and restart the component.
 *   resume  SIGCONT - undo a stall by hand (the watchdog normally
 *           beats you to it).
 *
 * In-band alternative for producers: `sensor_sim <kind> 0 hang`
 * wedges its own loop after a few readings (one-shot per boot).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include "vitals.h"

static int pid_from_file(const char *name)
{
    char path[64];
    char buf[32];
    FILE *f;
    long pid;

    snprintf(path, sizeof(path), VITALS_PIDFILE_FMT, name);
    f = fopen(path, "r");
    if (f == NULL)
        return -1;
    if (fgets(buf, sizeof(buf), f) == NULL) {
        fclose(f);
        return -1;
    }
    fclose(f);
    pid = atol(buf);
    return pid > 0 ? (int)pid : -1;
}

int main(int argc, char **argv)
{
    const char *action;
    const char *target;
    const char *signame;
    int sig;
    int pid;
    struct timespec ts;
    struct tm tm;
    char wall[32];

    if (argc != 3) {
        fprintf(stderr,
                "usage: fault_inject <kill|stall|resume> "
                "<vitalsd|alarmd|ecg|spo2|nibp|pid>\n");
        return EXIT_FAILURE;
    }
    action = argv[1];
    target = argv[2];

    if (strcmp(action, "kill") == 0) {
        sig = SIGKILL;
        signame = "SIGKILL";
    } else if (strcmp(action, "stall") == 0) {
        sig = SIGSTOP;
        signame = "SIGSTOP";
    } else if (strcmp(action, "resume") == 0) {
        sig = SIGCONT;
        signame = "SIGCONT";
    } else {
        fprintf(stderr, "unknown action '%s' (kill|stall|resume)\n",
                action);
        return EXIT_FAILURE;
    }

    pid = pid_from_file(target);
    if (pid == -1) {
        char *end = NULL;
        long v = strtol(target, &end, 10);
        if (end != target && *end == '\0' && v > 0)
            pid = (int)v;
    }
    if (pid == -1) {
        fprintf(stderr,
                "fault_inject: cannot resolve target '%s' (no pidfile "
                "- is watchdogd running?)\n",
                target);
        return EXIT_FAILURE;
    }

    if (kill(pid, sig) == -1) {
        fprintf(stderr, "fault_inject: kill(%d, %s): %s\n", pid, signame,
                strerror(errno));
        return EXIT_FAILURE;
    }

    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    snprintf(wall, sizeof(wall), "%02d:%02d:%02d.%03d", tm.tm_hour,
             tm.tm_min, tm.tm_sec, (int)(ts.tv_nsec / 1000000L));
    printf("[fault_inject] %s FAULT INJECTED: %s -> %s (pid %d)\n", wall,
           signame, target, pid);
    fflush(stdout);
    return EXIT_SUCCESS;
}
