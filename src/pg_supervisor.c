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
 *   - execute operator fault-injection requests (unless --monitor-only)
 *
 * The supervisor never touches alarm logic; after initialization it remaps
 * /pg_state read-only so pg_core is the sole process with write access.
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
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "pg_common.h"
#include "pg_platform.h"

extern char **environ;

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

static pg_state_t       *S;   /* remapped PROT_READ after init */
static pg_sys_t         *Y;
static pg_ctl_t         *C;
static char              g_dir[PATH_MAX];
static char              g_port[16] = "8080";
#ifdef __QNXNTO__
static char              g_bind[64] = "0.0.0.0";
#else
static char              g_bind[64] = "127.0.0.1";
#endif
static int               g_monitor_only;
static int               g_force_sim;
static char              g_i2c_arg[128];
static char              g_addr_arg[32];

typedef struct { const char *bin; int prio; uint64_t next_try_ns; uint32_t fast_fails; } spec_t;
static spec_t SPEC[PG_P_COUNT] = {
    [PG_P_CORE]    = { "pg_core",    PG_PRIO_CORE,    0, 0 },
    [PG_P_SENSOR]  = { "pg_sensor",  PG_PRIO_SENSOR,  0, 0 },
    [PG_P_DISPLAY] = { "pg_display", PG_PRIO_DISPLAY, 0, 0 },
    [PG_P_STRESS]  = { "pg_stress",  PG_PRIO_STRESS,  0, 0 },
};

static void sys_begin(void) { atomic_fetch_add_explicit(&Y->seq, 1, memory_order_acq_rel); }
static void sys_end(void)   { atomic_fetch_add_explicit(&Y->seq, 1, memory_order_release); }

static void resolve_self_dir(const char *argv0)
{
    char self[PATH_MAX];
    self[0] = '\0';
#if defined(__APPLE__)
    uint32_t sz = (uint32_t)sizeof self;
    if (_NSGetExecutablePath(self, &sz) != 0) self[0] = '\0';
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    if (n > 0) self[n] = '\0';
#elif defined(__QNXNTO__)
    ssize_t n = readlink("/proc/self/exefile", self, sizeof self - 1);
    if (n > 0) self[n] = '\0';
#endif
    if (!self[0]) snprintf(self, sizeof self, "%s", argv0 ? argv0 : ".");
    if (!realpath(dirname(self), g_dir)) snprintf(g_dir, sizeof g_dir, ".");
}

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

    char *argv[8];
    int argc = 0;
    argv[argc++] = path;
    if (i == PG_P_DISPLAY) {
        argv[argc++] = "--port";
        argv[argc++] = g_port;
        argv[argc++] = "--bind";
        argv[argc++] = g_bind;
        if (g_monitor_only) argv[argc++] = "--monitor-only";
    } else if (i == PG_P_SENSOR) {
        if (g_force_sim) argv[argc++] = "--sim";
        if (g_i2c_arg[0]) argv[argc++] = g_i2c_arg;
        if (g_addr_arg[0]) argv[argc++] = g_addr_arg;
    }
    argv[argc] = NULL;

    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
#ifdef __QNXNTO__
    /* On QNX the child is born at its real-time priority: no window where
     * the alarm core runs at the supervisor's priority. */
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = SPEC[i].prio;
    if (posix_spawnattr_setschedpolicy(&at, SCHED_RR) != 0 ||
        posix_spawnattr_setschedparam(&at, &sp) != 0 ||
        posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSCHEDULER | POSIX_SPAWN_SETSCHEDPARAM) != 0) {
        fprintf(stderr, "[super] warning: failed to configure RT spawn attrs for %s\n", SPEC[i].bin);
        posix_spawnattr_destroy(&at);
        posix_spawnattr_init(&at);
    }
#endif
    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, &at, argv, environ);
#ifdef __QNXNTO__
    if (rc == EPERM) {
        static int warned_perm;
        if (!warned_perm) {
            fprintf(stderr, "[super] warning: insufficient privilege for RT spawn; falling back to default priority\n");
            warned_perm = 1;
        }
        posix_spawnattr_destroy(&at);
        posix_spawnattr_init(&at);
        rc = posix_spawn(&pid, path, NULL, &at, argv, environ);
    }
#endif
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
    uint64_t lived = now > p->started_ns ? now - p->started_ns : 0;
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

static int kill_proc(int i, const char *why)
{
    pid_t pid = Y->procs[i].pid;
    if (pid > 0) {
        fprintf(stderr, "[super] SIGKILL %s pid %d (%s)\n", SPEC[i].bin, pid, why);
        kill(pid, SIGKILL);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--port") && a + 1 < argc) {
            char *end = NULL;
            long port = strtol(argv[++a], &end, 10);
            if (!end || *end != '\0' || port < 1 || port > 65535) {
                fprintf(stderr, "[super] invalid --port: %s (expected 1..65535)\n", argv[a]);
                return 2;
            }
            snprintf(g_port, sizeof g_port, "%ld", port);
        } else if (!strcmp(argv[a], "--bind") && a + 1 < argc) {
            snprintf(g_bind, sizeof g_bind, "%s", argv[++a]);
        } else if (!strcmp(argv[a], "--monitor-only")) {
            g_monitor_only = 1;
        } else if (!strcmp(argv[a], "--sim")) {
            g_force_sim = 1;
        } else if (!strncmp(argv[a], "--i2c=", 6)) {
            snprintf(g_i2c_arg, sizeof g_i2c_arg, "%s", argv[a]);
        } else if (!strncmp(argv[a], "--addr=", 7)) {
            snprintf(g_addr_arg, sizeof g_addr_arg, "%s", argv[a]);
        } else {
            fprintf(stderr, "usage: pg_supervisor [--port N] [--bind ADDR] [--monitor-only] "
                            "[--sim] [--i2c=PATH] [--addr=0x57]\n");
            return 2;
        }
    }

    resolve_self_dir(argv[0]);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int existing = pg_shm_live_supervisor();
    if (existing > 0) {
        fprintf(stderr, "[super] PulseGuard supervisor pid %d is already running for this instance "
                        "(set PG_INSTANCE=<name> to run another)\n", existing);
        return 1;
    }

    if (pg_set_prio(PG_PRIO_SUPERVISOR) != 0)
        fprintf(stderr, "[super] note: running without RT priority (host shim)\n");

    pg_state_t *S_init = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 1, 1);
    Y = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 1, 1);
    C = pg_shm_map(PG_SHM_CTL, sizeof(pg_ctl_t), 1, 1);
    if (!S_init || !Y || !C) { perror("[super] shm"); return 1; }

    S_init->magic = PG_MAGIC;
    S_init->hr = S_init->spo2 = -1.0f;
    pg_shm_unmap(S_init, sizeof(pg_state_t));
    /* Remap /pg_state read-only so pg_core is the sole process with write access. */
    S = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 0, 0);
    if (!S) { perror("[super] remap /pg_state RO"); return 1; }

    Y->magic = PG_MAGIC;
    Y->supervisor_pid = getpid();
    Y->boot_ns = pg_now_ns();
    Y->monitor_only = (uint8_t)g_monitor_only;
    snprintf(Y->platform, sizeof Y->platform, "%s", pg_platform_name());
    snprintf(Y->sched, sizeof Y->sched, "%s",
             pg_is_qnx() ? "SCHED_RR, QNX priorities 50/45/30/10" : "best-effort (no RT guarantees)");
    C->magic = PG_MAGIC;
    for (int i = 0; i < PG_P_COUNT; i++) {
        snprintf(Y->procs[i].name, sizeof Y->procs[i].name, "%s", SPEC[i].bin);
        Y->procs[i].prio = SPEC[i].prio;
        Y->procs[i].wanted = i != PG_P_STRESS;
    }

    fprintf(stderr, "[super] PulseGuard on %s - dashboard on %s:%s%s\n",
            pg_platform_name(), g_bind, g_port, g_monitor_only ? " (monitor-only)" : "");

    /* Core first so the sensor finds it, then sensor, then display. */
    if (spawn_child(PG_P_CORE) != 0) SPEC[PG_P_CORE].next_try_ns = pg_now_ns() + 1000000000ull;
    pg_sleep_until(pg_now_ns() + 50000000ull);
    if (spawn_child(PG_P_SENSOR) != 0) SPEC[PG_P_SENSOR].next_try_ns = pg_now_ns() + 1000000000ull;
    if (spawn_child(PG_P_DISPLAY) != 0) SPEC[PG_P_DISPLAY].next_try_ns = pg_now_ns() + 1000000000ull;

    uint32_t kill_seen = atomic_load(&C->kill_seq);
    uint64_t pending_hold[PG_P_COUNT] = { 0 };
    uint64_t core_grace_until = pg_now_ns() + 500000000ull;
    uint64_t stress_term_ns = 0;

    while (!g_stop) {
        pg_sleep_until(pg_now_ns() + 5000000ull);  /* 200 Hz supervision loop */
        uint64_t now = pg_now_ns();

        int status;
        pid_t pid;
        while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
            for (int i = 0; i < PG_P_COUNT; i++)
                if (Y->procs[i].pid == pid) {
                    on_exit_child(i, status);
                    if (pending_hold[i]) {
                        SPEC[i].next_try_ns = now + pending_hold[i];
                        pending_hold[i] = 0;
                    }
                    if (i == PG_P_CORE) core_grace_until = now + 500000000ull;
                    if (i == PG_P_STRESS) stress_term_ns = 0;
                }
        }

        /* operator fault injection (disabled in --monitor-only mode) */
        uint32_t ks = atomic_load(&C->kill_seq);
        if (ks != kill_seen) {
            kill_seen = ks;
            if (!g_monitor_only) {
                int target = -1;
                switch (atomic_load(&C->kill_target)) {
                case PG_KILL_DISPLAY: target = PG_P_DISPLAY; break;
                case PG_KILL_SENSOR:  target = PG_P_SENSOR; break;
                case PG_KILL_CORE:    target = PG_P_CORE; break;
                }
                if (target >= 0 && kill_proc(target, "operator fault drill")) {
                    uint64_t hold = atomic_load(&C->hold_ms);
                    if (hold > 30000) hold = 30000;
                    /* Safety invariant: never hold the alarm core down. */
                    pending_hold[target] = (target == PG_P_CORE) ? 0 : hold * 1000000ull;
                }
            }
        }

        /* stress generator on demand (disabled in --monitor-only mode) */
        uint8_t want_stress = (!g_monitor_only && atomic_load(&C->stress_on)) ? 1 : 0;
        if (Y->procs[PG_P_STRESS].wanted != want_stress) {
            sys_begin();
            Y->procs[PG_P_STRESS].wanted = want_stress;
            sys_end();
        }
        if (!want_stress && Y->procs[PG_P_STRESS].alive) {
            if (!stress_term_ns) {
                kill(Y->procs[PG_P_STRESS].pid, SIGTERM);
                stress_term_ns = now;
            } else if (now > stress_term_ns && now - stress_term_ns > 1000000000ull) {
                kill_proc(PG_P_STRESS, "stress stop timeout");
                stress_term_ns = now;
            }
        }

        /* core heartbeat watchdog (atomic acquire read) */
        uint64_t hb = atomic_load_explicit(&S->core_heartbeat_ns, memory_order_acquire);
        if (Y->procs[PG_P_CORE].alive && now > core_grace_until &&
            hb && now > hb && now - hb > 250000000ull) {
            kill_proc(PG_P_CORE, "heartbeat stalled");
            core_grace_until = now + 500000000ull;
        }

        for (int i = 0; i < PG_P_COUNT; i++) {
            if (!Y->procs[i].wanted || Y->procs[i].alive || now < SPEC[i].next_try_ns) continue;
            if (spawn_child(i) != 0) {
                SPEC[i].next_try_ns = now + 1000000000ull;
            } else {
                pending_hold[i] = 0;
                /* Grace period counts from the new core's spawn, not the old exit. */
                if (i == PG_P_CORE) core_grace_until = pg_now_ns() + 500000000ull;
            }
        }
    }

    fprintf(stderr, "[super] shutting down\n");
    for (int i = PG_P_COUNT - 1; i >= 0; i--)
        if (Y->procs[i].alive && Y->procs[i].pid > 0) kill(Y->procs[i].pid, SIGTERM);

    uint64_t deadline = pg_now_ns() + 500000000ull;
    while (pg_now_ns() < deadline) {
        int any = 0;
        int st;
        pid_t p;
        while ((p = waitpid(-1, &st, WNOHANG)) > 0) {
            for (int i = 0; i < PG_P_COUNT; i++)
                if (Y->procs[i].pid == p) { Y->procs[i].alive = 0; Y->procs[i].pid = 0; }
        }
        for (int i = 0; i < PG_P_COUNT; i++) if (Y->procs[i].alive) any = 1;
        if (!any) break;
        pg_sleep_until(pg_now_ns() + 10000000ull);
    }
    /* Escalate to SIGKILL for any child that failed to exit cleanly. */
    for (int i = PG_P_COUNT - 1; i >= 0; i--) {
        if (Y->procs[i].alive && Y->procs[i].pid > 0) {
            kill(Y->procs[i].pid, SIGKILL);
            waitpid(Y->procs[i].pid, NULL, 0);
            Y->procs[i].alive = 0;
            Y->procs[i].pid = 0;
        }
    }
    pg_shm_unlink_all();
    return 0;
}
