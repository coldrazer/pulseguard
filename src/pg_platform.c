/*
 * PulseGuard platform layer - see pg_platform.h
 * SPDX-License-Identifier: Apache-2.0
 */
#define _GNU_SOURCE
#include "pg_platform.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/siginfo.h>
#else
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#endif

/* ------------------------------------------------------------------ time */
uint64_t pg_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void pg_sleep_until(uint64_t abs_ns)
{
#if defined(__APPLE__)
    for (;;) {
        uint64_t now = pg_now_ns();
        if (now >= abs_ns) return;
        uint64_t d = abs_ns - now;
        struct timespec ts = { (time_t)(d / 1000000000ull), (long)(d % 1000000000ull) };
        nanosleep(&ts, NULL);
    }
#else
    struct timespec ts = { (time_t)(abs_ns / 1000000000ull), (long)(abs_ns % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) { }
#endif
}

int pg_set_prio(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
#if !defined(__QNXNTO__)
    /* Linux/macOS RR range differs; clamp into it. Usually needs root. */
    int lo = sched_get_priority_min(SCHED_RR), hi = sched_get_priority_max(SCHED_RR);
    if (prio > hi) prio = hi;
    if (prio < lo) prio = lo;
#endif
    sp.sched_priority = prio;
    return pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
}

int pg_is_qnx(void)
{
#ifdef __QNXNTO__
    return 1;
#else
    return 0;
#endif
}

const char *pg_platform_name(void)
{
#if defined(__QNXNTO__)
#  if defined(__aarch64__)
    return "QNX 8.0 / aarch64";
#  else
    return "QNX 8.0 / x86_64";
#  endif
#elif defined(__APPLE__)
    return "macOS host shim";
#else
    return "Linux host shim";
#endif
}

/* ------------------------------------------------------------------- shm */
void *pg_shm_map(const char *name, size_t size, int create, int writable)
{
    int flags = writable ? O_RDWR : O_RDONLY;
    if (create) {
        shm_unlink(name);
        flags = O_RDWR | O_CREAT | O_EXCL;
    }
    int fd = shm_open(name, flags, 0660);
    if (fd < 0) return NULL;
    if (create && ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        return NULL;
    }
    void *p = mmap(NULL, size, writable ? (PROT_READ | PROT_WRITE) : PROT_READ,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    if (create) memset(p, 0, size);
    return p;
}

void pg_shm_unlink_all(void)
{
    shm_unlink(PG_SHM_STATE);
    shm_unlink(PG_SHM_SYS);
    shm_unlink(PG_SHM_CTL);
}

/* ===================================================================== */
#ifdef __QNXNTO__
/*
 * Native QNX Neutrino IPC.
 *
 * pg_core registers "pulseguard_core" in the pathname space with
 * name_attach(). pg_sensor finds it with name_open() and delivers every
 * sample with a synchronous MsgSend(): the sensor is blocked until the core
 * has accepted the sample, so there is no unbounded queue between them and
 * the core inherits the sender's priority while handling it.
 *
 * The core's 100 Hz evaluation tick is a timer that delivers a pulse at
 * PG_PRIO_CORE to the same channel, so a single MsgReceive() loop handles
 * both sources deterministically.
 */
#define PG_MSG_SAMPLE   (_IO_MAX + 1)
#define PG_PULSE_TICK   (_PULSE_CODE_MINAVAIL + 1)

typedef struct {
    uint16_t    type;
    uint16_t    subtype;
    pg_sample_t smp;
} pg_msg_t;

typedef union {
    struct _pulse  pulse;
    uint16_t       type;
    pg_msg_t       sample;
} pg_rx_t;

struct pg_srv {
    name_attach_t *att;
    int      coid;
    timer_t  timer;
    uint64_t period_ns;
    uint64_t next_tick_ns;
};

pg_srv_t *pg_srv_open(uint64_t period_ns)
{
    pg_srv_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->period_ns = period_ns;

    s->att = name_attach(NULL, PG_CORE_NAME, 0);
    if (!s->att) { perror("name_attach"); free(s); return NULL; }

    s->coid = ConnectAttach(0, 0, s->att->chid, _NTO_SIDE_CHANNEL, 0);
    if (s->coid == -1) { perror("ConnectAttach"); goto fail; }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, s->coid, PG_PRIO_CORE, PG_PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &s->timer) == -1) {
        perror("timer_create");
        goto fail;
    }

    /* Absolute, phase-locked start so expected tick times are exact. */
    uint64_t first = pg_now_ns() + period_ns;
    struct itimerspec its;
    its.it_value.tv_sec  = (time_t)(first / 1000000000ull);
    its.it_value.tv_nsec = (long)(first % 1000000000ull);
    its.it_interval.tv_sec  = (time_t)(period_ns / 1000000000ull);
    its.it_interval.tv_nsec = (long)(period_ns % 1000000000ull);
    if (timer_settime(s->timer, TIMER_ABSTIME, &its, NULL) == -1) {
        perror("timer_settime");
        goto fail;
    }
    s->next_tick_ns = first;
    return s;

fail:
    name_detach(s->att, 0);
    free(s);
    return NULL;
}

int pg_srv_wait(pg_srv_t *s, pg_sample_t *out, uint64_t *tick_expected_ns)
{
    for (;;) {
        pg_rx_t msg;
        int rcvid = MsgReceive(s->att->chid, &msg, sizeof msg, NULL);
        if (rcvid == -1) {
            if (errno == EINTR) continue;
            return PG_EV_ERROR;
        }
        if (rcvid == 0) {                       /* pulse */
            switch (msg.pulse.code) {
            case PG_PULSE_TICK: {
                *tick_expected_ns = s->next_tick_ns;
                s->next_tick_ns += s->period_ns;
                /* If ticks were coalesced (timer overrun: QNX does not queue a
                 * second pulse while one is pending), resync the phase so the
                 * next expected tick is the next grid point after now. The
                 * old test (next + period <= now) left up to two periods of
                 * lag after one lost pulse, so every later tick was counted
                 * as ~1 period late (a deadline miss) until the core
                 * restarted. */
                uint64_t now = pg_now_ns();
                while (s->next_tick_ns <= now)
                    s->next_tick_ns += s->period_ns;
                return PG_EV_TICK;
            }
            case _PULSE_CODE_DISCONNECT:
                ConnectDetach(msg.pulse.scoid);
                continue;
            case _PULSE_CODE_UNBLOCK:
                continue;
            default:
                continue;
            }
        }
        /* name_open() sends an _IO_CONNECT; accept it. */
        if (msg.type == _IO_CONNECT) {
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type > _IO_BASE && msg.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);
            continue;
        }
        if (msg.type == PG_MSG_SAMPLE) {
            *out = msg.sample.smp;
            MsgReply(rcvid, EOK, NULL, 0);      /* unblock sensor at once */
            return PG_EV_SAMPLE;
        }
        MsgError(rcvid, ENOSYS);
    }
}

void pg_srv_close(pg_srv_t *s)
{
    if (!s) return;
    timer_delete(s->timer);
    ConnectDetach(s->coid);
    name_detach(s->att, 0);
    free(s);
}

struct pg_cli { int coid; };

pg_cli_t *pg_cli_open(void)
{
    int coid = name_open(PG_CORE_NAME, 0);
    if (coid == -1) return NULL;
    pg_cli_t *c = malloc(sizeof *c);
    if (!c) { name_close(coid); return NULL; }
    c->coid = coid;
    return c;
}

int pg_cli_send(pg_cli_t *c, const pg_sample_t *smp)
{
    pg_msg_t m;
    m.type = PG_MSG_SAMPLE;
    m.subtype = 0;
    m.smp = *smp;
    return MsgSend(c->coid, &m, sizeof m, NULL, 0) == -1 ? -1 : 0;
}

void pg_cli_close(pg_cli_t *c)
{
    if (!c) return;
    name_close(c->coid);
    free(c);
}

/* ===================================================================== */
#else  /* POSIX host shim */

struct pg_srv {
    int      fd;
    uint64_t period_ns;
    uint64_t next_tick_ns;
};

pg_srv_t *pg_srv_open(uint64_t period_ns)
{
    pg_srv_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s->fd < 0) { free(s); return NULL; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, PG_CORE_SOCK, sizeof a.sun_path - 1);
    unlink(PG_CORE_SOCK);
    if (bind(s->fd, (struct sockaddr *)&a, sizeof a) != 0) {
        perror("bind core socket");
        close(s->fd);
        free(s);
        return NULL;
    }
    s->period_ns = period_ns;
    s->next_tick_ns = pg_now_ns() + period_ns;
    return s;
}

int pg_srv_wait(pg_srv_t *s, pg_sample_t *out, uint64_t *tick_expected_ns)
{
    for (;;) {
        uint64_t now = pg_now_ns();
        if (now >= s->next_tick_ns) {
            *tick_expected_ns = s->next_tick_ns;
            s->next_tick_ns += s->period_ns;
            while (s->next_tick_ns + s->period_ns <= now)
                s->next_tick_ns += s->period_ns;
            return PG_EV_TICK;
        }
        uint64_t d = s->next_tick_ns - now;
        struct timeval tv = { (time_t)(d / 1000000000ull), (suseconds_t)((d % 1000000000ull) / 1000) };
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s->fd, &rf);
        int r = select(s->fd + 1, &rf, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue;
            return PG_EV_ERROR;
        }
        if (r > 0 && FD_ISSET(s->fd, &rf)) {
            ssize_t n = recv(s->fd, out, sizeof *out, 0);
            if (n == (ssize_t)sizeof *out) return PG_EV_SAMPLE;
        }
    }
}

void pg_srv_close(pg_srv_t *s)
{
    if (!s) return;
    close(s->fd);
    unlink(PG_CORE_SOCK);
    free(s);
}

struct pg_cli { int fd; struct sockaddr_un a; };

pg_cli_t *pg_cli_open(void)
{
    if (access(PG_CORE_SOCK, F_OK) != 0) return NULL;
    pg_cli_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (c->fd < 0) { free(c); return NULL; }
    c->a.sun_family = AF_UNIX;
    strncpy(c->a.sun_path, PG_CORE_SOCK, sizeof c->a.sun_path - 1);
    return c;
}

int pg_cli_send(pg_cli_t *c, const pg_sample_t *smp)
{
    ssize_t n = sendto(c->fd, smp, sizeof *smp, 0, (struct sockaddr *)&c->a, sizeof c->a);
    return n == (ssize_t)sizeof *smp ? 0 : -1;
}

void pg_cli_close(pg_cli_t *c)
{
    if (!c) return;
    close(c->fd);
    free(c);
}
#endif
