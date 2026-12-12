/*
 * pg_supervisor - owns shared memory, spawns and restarts PulseGuard.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Responsibilities
 *   - create /pg_state, /pg_sys, /pg_ctl so they outlive any child
 *   - posix_spawn core, sensor, display (and stress on demand) with their
 *     scheduling priorities set in the spawn attributes
 *   - reap exits (waitpid) and restart with bounded backoff
 *   - watchdog: if pg_core's heartbeat stalls > 250 ms, SIGKILL + restart
 *   - execute operator fault-injection requests (SIGKILL a chosen process)
 *
 * The supervisor never touches alarm logic; a crash anywhere else costs at
 * most one restart of that component.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "pg_common.h"
#include "pg_platform.h"

extern char **environ;

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

static pg_state_t *S;
static pg_sys_t   *Y;
static pg_ctl_t   *C;
static char        g_dir[PATH_MAX];
static char        g_port[16] = "8080";

typedef struct { const char *bin; int prio; uint64_t next_try_ns; uint32_t fast_fails; } spec_t;
static spec_t SPEC[PG_P_COUNT] = {
    [PG_P_CORE]    = { "pg_core",    PG_PRIO_CORE,    0, 0 },
    [PG_P_SENSOR]  = { "pg_sensor",  PG_PRIO_SENSOR,  0, 0 },
    [PG_P_DISPLAY] = { "pg_display", PG_PRIO_DISPLAY, 0, 0 },
    [PG_P_STRESS]  = { "pg_stress",  PG_PRIO_STRESS,  0, 0 },
};

static void sys_begin(void) { atomic_fetch_add_explicit(&Y->seq, 1, memory_order_acq_rel); }
static void sys_end(void)   { atomic_fetch_add_explicit(&Y->seq, 1, memory_order_release); }

static void hist(pg_proc_t *p, int up, int status)
{
    pg_trans_t *t = &p->hist[p->hist_count % PG_PROC_HIST];
    t->t_ns = pg_now_ns();
    t->up = up;
    t->status = status;
    p->hist_count++;
}

static int spawn_child(int i)
{
    pg_proc_t *p = &Y->procs[i];
    char path[PATH_MAX + 32];
    snprintf(path, sizeof path, "%s/%s", g_dir, SPEC[i].bin);

    char *argv[4] = { path, NULL, NULL, NULL };
    if (i == PG_P_DISPLAY) { argv[1] = "--port"; argv[2] = g_port; }

    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
#ifdef __QNXNTO__
    /* On QNX the child is born at its real-time priority: no window where
     * the alarm core runs at the supervisor's priority. */
    struct sched_param sp = { .sched_priority = SPEC[i].prio };
    posix_spawnattr_setschedpolicy(&at, SCHED_RR);
    posix_spawnattr_setschedparam(&at, &sp);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM);
#endif
    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, &at, argv, environ);
    posix_spawnattr_destroy(&at);
    if (rc != 0) {
        fprintf(stderr, "[super] spawn %s failed: %s\n", path, strerror(rc));
        return -1;
    }
    sys_begin();
    if (p->started_ns) p->restarts++;
    p->pid = pid;
    p->alive = 1;
    p->started_ns = pg_now_ns();
    hist(p, 1, 0);
    sys_end();
    fprintf(stderr, "[super] started %-10s pid %d (prio %d)%s\n", SPEC[i].bin, pid,
            SPEC[i].prio, p->restarts ? " [restart]" : "");
    return 0;
}

static void on_exit_child(int i, int status)
{
    pg_proc_t *p = &Y->procs[i];
    uint64_t now = pg_now_ns();
    uint64_t lived = now - p->started_ns;
    sys_begin();
    p->alive = 0;
    p->pid = 0;
    p->last_status = status;
    hist(p, 0, status);
    sys_end();
    if (WIFSIGNALED(status))
        fprintf(stderr, "[super] %s died (signal %d)\n", SPEC[i].bin, WTERMSIG(status));
    else
        fprintf(stderr, "[super] %s exited (%d)\n", SPEC[i].bin, WEXITSTATUS(status));

    /* Bounded backoff: immediate restart, slowing only on crash loops. */
    SPEC[i].fast_fails = lived < 2000000000ull ? SPEC[i].fast_fails + 1 : 0;
    uint64_t back = SPEC[i].fast_fails > 3 ? 1000000000ull : (i == PG_P_DISPLAY ? 600000000ull : 0);
    SPEC[i].next_try_ns = now + back;
}

static void kill_proc(int i, const char *why)
{
    pid_t pid = Y->procs[i].pid;
    if (pid > 0) {
        fprintf(stderr, "[super] SIGKILL %s pid %d (%s)\n", SPEC[i].bin, pid, why);
        kill(pid, SIGKILL);
    }
}

int main(int argc, char **argv)
{
    for (int a = 1; a < argc; a++)
        if (!strcmp(argv[a], "--port") && a + 1 < argc) snprintf(g_port, sizeof g_port, "%s", argv[++a]);

    char self[PATH_MAX];
    snprintf(self, sizeof self, "%s", argv[0]);
    if (!realpath(dirname(self), g_dir)) snprintf(g_dir, sizeof g_dir, ".");

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (pg_set_prio(PG_PRIO_SUPERVISOR) != 0)
        fprintf(stderr, "[super] note: running without RT priority (host shim)\n");

    S = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 1, 1);
    Y = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 1, 1);
    C = pg_shm_map(PG_SHM_CTL, sizeof(pg_ctl_t), 1, 1);
    if (!S || !Y || !C) { perror("[super] shm"); return 1; }

    S->magic = PG_MAGIC;
    S->hr = S->spo2 = -1.0f;
    Y->magic = PG_MAGIC;
    Y->supervisor_pid = getpid();
    Y->boot_ns = pg_now_ns();
    snprintf(Y->platform, sizeof Y->platform, "%s", pg_platform_name());
    snprintf(Y->sched, sizeof Y->sched, "%s",
             pg_is_qnx() ? "SCHED_RR, QNX priorities 50/45/30/10" : "best-effort (no RT guarantees)");
    C->magic = PG_MAGIC;
    for (int i = 0; i < PG_P_COUNT; i++) {
        snprintf(Y->procs[i].name, sizeof Y->procs[i].name, "%s", SPEC[i].bin);
        Y->procs[i].prio = SPEC[i].prio;
        Y->procs[i].wanted = i != PG_P_STRESS;
    }

    fprintf(stderr, "[super] PulseGuard on %s - dashboard on port %s\n", pg_platform_name(), g_port);

    /* Core first so the sensor finds it, then sensor, then display. */
    spawn_child(PG_P_CORE);
    pg_sleep_until(pg_now_ns() + 50000000ull);
    spawn_child(PG_P_SENSOR);
    spawn_child(PG_P_DISPLAY);

    uint32_t kill_seen = atomic_load(&C->kill_seq);
    uint64_t pending_hold[PG_P_COUNT] = { 0 };
    uint64_t core_grace_until = pg_now_ns() + 500000000ull;

    while (!g_stop) {
        pg_sleep_until(pg_now_ns() + 5000000ull);  /* 200 Hz supervision loop */
        uint64_t now = pg_now_ns();

        int status;
        pid_t pid;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
            for (int i = 0; i < PG_P_COUNT; i++)
                if (Y->procs[i].pid == pid) {
                    on_exit_child(i, status);
                    if (pending_hold[i]) { SPEC[i].next_try_ns = now + pending_hold[i]; pending_hold[i] = 0; }
                    if (i == PG_P_CORE) core_grace_until = now + 500000000ull;
                }
        }

        /* operator fault injection */
        uint32_t ks = atomic_load(&C->kill_seq);
        if (ks != kill_seen) {
            kill_seen = ks;
            int target = -1;
            switch (atomic_load(&C->kill_target)) {
            case PG_KILL_DISPLAY: target = PG_P_DISPLAY; break;
            case PG_KILL_SENSOR:  target = PG_P_SENSOR; break;
            case PG_KILL_CORE:    target = PG_P_CORE; break;
            }
            if (target >= 0) {
                kill_proc(target, "operator fault drill");
                pending_hold[target] = atomic_load(&C->hold_ms) * 1000000ull;
            }
        }

        /* stress generator on demand */
        Y->procs[PG_P_STRESS].wanted = atomic_load(&C->stress_on) ? 1 : 0;
        if (!Y->procs[PG_P_STRESS].wanted && Y->procs[PG_P_STRESS].alive)
            kill(Y->procs[PG_P_STRESS].pid, SIGTERM);

        /* core heartbeat watchdog */
        /* Snapshot the heartbeat once. pg_core runs at higher priority on
         * another CPU and may tick after `now` was sampled, so hb can be
         * newer than now; unsigned now - hb would then wrap and look like a
         * huge stall (false SIGKILL of a healthy core). */
        uint64_t hb = S->core_heartbeat_ns;
        if (Y->procs[PG_P_CORE].alive && now > core_grace_until &&
            hb && now > hb && now - hb > 250000000ull) {
            kill_proc(PG_P_CORE, "heartbeat stalled");
            core_grace_until = now + 500000000ull;
        }

        for (int i = 0; i < PG_P_COUNT; i++) {
            if (!Y->procs[i].wanted || Y->procs[i].alive || now < SPEC[i].next_try_ns) continue;
            if (spawn_child(i) != 0) SPEC[i].next_try_ns = now + 1000000000ull;
            /* Grace period counts from the new core's spawn, not from the old
             * core's exit: after a backoff/hold longer than the grace, the
             * dead core's stale heartbeat would otherwise get the fresh core
             * killed before its first tick (restart loop). */
            else if (i == PG_P_CORE) core_grace_until = pg_now_ns() + 500000000ull;
        }
    }

    fprintf(stderr, "[super] shutting down\n");
    for (int i = PG_P_COUNT - 1; i >= 0; i--)
        if (Y->procs[i].alive) kill(Y->procs[i].pid, SIGTERM);
    pg_sleep_until(pg_now_ns() + 300000000ull);
    while (waitpid(-1, NULL, WNOHANG) > 0) { }
    pg_shm_unlink_all();
    return 0;
}
