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
    volatile unsigned char *buf = malloc(n);
    unsigned x = 1;
    while (!g_stop) {
        for (size_t i = 0; buf && i < n && !g_stop; i += 64) { x = x * 1103515245u + 12345u; buf[i] = (unsigned char)x; }
    }
    free((void *)buf);
    return NULL;
}

int main(void)
{
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    if (ncpu > 16) ncpu = 16;
    pthread_t t[16];
    fprintf(stderr, "[stress] %ld busy threads at prio %d\n", ncpu, PG_PRIO_STRESS);
    for (long i = 0; i < ncpu; i++) pthread_create(&t[i], NULL, burn, NULL);
    pid_t parent = getppid();
    while (!g_stop && getppid() == parent) pg_sleep_until(pg_now_ns() + 200000000ull);
    g_stop = 1;
    for (long i = 0; i < ncpu; i++) pthread_join(t[i], NULL);
    return 0;
}
