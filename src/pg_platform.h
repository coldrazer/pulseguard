/*
 * PulseGuard platform layer.
 * SPDX-License-Identifier: Apache-2.0
 *
 * On QNX (__QNXNTO__) this is a thin wrapper over native Neutrino IPC:
 *   name_attach / name_open, MsgReceive / MsgSend / MsgReply, timer pulses
 *   (SIGEV_PULSE) and SCHED_RR priorities.
 *
 * On Linux/macOS a POSIX shim (Unix datagram socket + select deadline loop)
 * provides the same API so the dashboard and logic can be developed on a
 * laptop. The shim is a dev convenience only: it has none of QNX's
 * scheduling guarantees, and the dashboard says so.
 */
#ifndef PG_PLATFORM_H
#define PG_PLATFORM_H

#include <stddef.h>
#include <stdint.h>
#include "pg_common.h"

uint64_t pg_now_ns(void);
void     pg_sleep_until(uint64_t abs_ns);

/* Set calling thread to SCHED_RR at prio. Returns 0 on success. */
int  pg_set_prio(int prio);
const char *pg_platform_name(void);
int  pg_is_qnx(void);

/* Shared memory. create=1: supervisor (O_CREAT|O_EXCL + ftruncate, mode 0600). */
void *pg_shm_map(const char *name, size_t size, int create, int writable);
void  pg_shm_unmap(void *ptr, size_t size);
void  pg_shm_unlink_all(void);
/* Returns PID of an already-running supervisor for this instance, or 0 if none. */
int   pg_shm_live_supervisor(void);

/* ----------------------------------------------------------- core IPC */
typedef struct pg_srv pg_srv_t;

enum { PG_EV_ERROR = -1, PG_EV_TICK = 0, PG_EV_SAMPLE = 1, PG_EV_OTHER = 2, PG_EV_INTR = 3 };

/* Create the core server endpoint + periodic tick source (period_ns). */
pg_srv_t *pg_srv_open(uint64_t period_ns);
/* Block until the next sample message or tick. On PG_EV_TICK, *tick_expected_ns
 * receives the scheduled time of the tick (for jitter accounting). */
int  pg_srv_wait(pg_srv_t *s, pg_sample_t *out, uint64_t *tick_expected_ns);
void pg_srv_close(pg_srv_t *s);

typedef struct pg_cli pg_cli_t;
pg_cli_t *pg_cli_open(void);           /* NULL if core not reachable     */
int  pg_cli_send(pg_cli_t *c, const pg_sample_t *smp); /* 0 ok, -1 lost  */
void pg_cli_close(pg_cli_t *c);

#endif
