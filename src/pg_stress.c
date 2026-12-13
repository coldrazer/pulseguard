/*
 * pg_stress - CPU hog for the timing demo.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Spins one busy thread per CPU at a priority BELOW the alarm core (and
 * touches memory to churn caches). On QNX the core's jitter histogram should
 * not move when this is switched on; on a general-purpose host it typically
 * does - which is the point of the comparison.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pg_common.h"
#include "pg_platform.h"

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

static void *burn(void *arg)
{
    (void)arg;
    pg_set_prio(PG_PRIO_STRESS);
    size_t n = 8u << 20;
    unsigned char *raw = malloc(n);
    volatile unsigned char *buf = raw;
    volatile unsigned sink = 0;
    unsigned x = 1;
    while (!g_stop) {
        if (buf) {
            for (size_t i = 0; i < n && !g_stop; i += 64) {
                x = x * 1103515245u + 12345u;
                buf[i] = (unsigned char)x;
            }
        } else {
            for (int i = 0; i < 65536 && !g_stop; i++) x = x * 1103515245u + 12345u;
            sink = x;
        }
    }
    (void)sink;
    free(raw);
    return NULL;
}

int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    pg_sys_t *sys = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 0, 0);
    pid_t sup_pid = (sys && sys->magic == PG_MAGIC && sys->supervisor_pid > 1)
                    ? (pid_t)sys->supervisor_pid : getppid();

    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 16) ncpu = 16;
    pthread_t t[16];
    long created = 0;
    for (long i = 0; i < ncpu; i++) {
        if (pthread_create(&t[created], NULL, burn, NULL) == 0) created++;
    }
    fprintf(stderr, "[stress] %ld/%ld busy threads at prio %d\n", created, ncpu, PG_PRIO_STRESS);
    while (!g_stop && getppid() == sup_pid) pg_sleep_until(pg_now_ns() + 200000000ull);
    g_stop = 1;
    for (long i = 0; i < created; i++) pthread_join(t[i], NULL);
    if (sys) pg_shm_unmap(sys, sizeof(pg_sys_t));
    return 0;
}
