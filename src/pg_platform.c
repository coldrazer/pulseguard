/*
 * PulseGuard platform layer - see pg_platform.h
 * SPDX-License-Identifier: Apache-2.0
 */
#define _GNU_SOURCE
#include "pg_platform.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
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
static const char *pg_instance_tag(char *buf, size_t n)
{
    const char *env = getenv("PG_INSTANCE");
    if (!env || !*env) return NULL;
    size_t j = 0;
    for (size_t i = 0; env[i] && j + 1 < n; i++) {
        unsigned char c = (unsigned char)env[i];
        if (isalnum(c) || c == '_' || c == '-') buf[j++] = (char)c;
    }
    buf[j] = '\0';
    return j ? buf : NULL;
}

static void pg_scoped_shm_name(const char *base, char *out, size_t n)
{
    char tag[24];
    if (pg_instance_tag(tag, sizeof tag))
        snprintf(out, n, "%s_%s", base, tag);
    else
        snprintf(out, n, "%s", base);
}

void *pg_shm_map(const char *name, size_t size, int create, int writable)
{
    char scoped[64];
    pg_scoped_shm_name(name, scoped, sizeof scoped);

    int flags = writable ? O_RDWR : O_RDONLY;
    if (create) {
        shm_unlink(scoped);
        flags = O_RDWR | O_CREAT | O_EXCL;
    }
    int fd = shm_open(scoped, flags, 0600);
    if (fd < 0) return NULL;
    if (create && ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        shm_unlink(scoped);
        return NULL;
    }
    void *p = mmap(NULL, size, writable ? (PROT_READ | PROT_WRITE) : PROT_READ,
                   MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    if (create) memset(p, 0, size);
    return p;
}

void pg_shm_unmap(void *ptr, size_t size)
{
    if (ptr) munmap(ptr, size);
}

int pg_shm_live_supervisor(void)
{
    pg_sys_t *y = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 0, 0);
    if (!y) return 0;
    int pid = 0;
    if (y->magic == PG_MAGIC && y->supervisor_pid > 1 &&
        y->supervisor_pid != getpid() &&
        (kill((pid_t)y->supervisor_pid, 0) == 0 || errno == EPERM)) {
        pid = y->supervisor_pid;
    }
    munmap(y, sizeof(pg_sys_t));
    return pid;
}

void pg_shm_unlink_all(void)
{
    char scoped[64];
    pg_scoped_shm_name(PG_SHM_STATE, scoped, sizeof scoped); shm_unlink(scoped);
    pg_scoped_shm_name(PG_SHM_SYS,   scoped, sizeof scoped); shm_unlink(scoped);
    pg_scoped_shm_name(PG_SHM_CTL,   scoped, sizeof scoped); shm_unlink(scoped);
#ifndef __QNXNTO__
    char sock[96];
    char tag[24];
    unsigned long uid = (unsigned long)getuid();
    if (pg_instance_tag(tag, sizeof tag))
        snprintf(sock, sizeof sock, "/tmp/pulseguard_core_%lu_%s.sock", uid, tag);
    else
        snprintf(sock, sizeof sock, "/tmp/pulseguard_core_%lu.sock", uid);
    unlink(sock);
#endif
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
    int      has_timer;
    uint64_t period_ns;
    uint64_t next_tick_ns;
};

static void pg_scoped_core_name(char *out, size_t n)
{
    char tag[24];
    if (pg_instance_tag(tag, sizeof tag))
        snprintf(out, n, "%s_%s", PG_CORE_NAME, tag);
    else
        snprintf(out, n, "%s", PG_CORE_NAME);
}

pg_srv_t *pg_srv_open(uint64_t period_ns)
{
    pg_srv_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->coid = -1;
    s->period_ns = period_ns;

    char cname[64];
    pg_scoped_core_name(cname, sizeof cname);
    s->att = name_attach(NULL, cname, 0);
    if (!s->att) { perror("name_attach"); free(s); return NULL; }

    s->coid = ConnectAttach(0, 0, s->att->chid, _NTO_SIDE_CHANNEL, 0);
    if (s->coid == -1) { perror("ConnectAttach"); goto fail; }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, s->coid, PG_PRIO_CORE, PG_PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &s->timer) == -1) {
        perror("timer_create");
        goto fail;
    }
    s->has_timer = 1;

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
    if (s->has_timer) timer_delete(s->timer);
    if (s->coid != -1) ConnectDetach(s->coid);
    if (s->att) name_detach(s->att, 0);
    free(s);
    return NULL;
}

int pg_srv_wait(pg_srv_t *s, pg_sample_t *out, uint64_t *tick_expected_ns)
{
    for (;;) {
        pg_rx_t msg;
        struct _msg_info info;
        int rcvid = MsgReceive(s->att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1) {
            if (errno == EINTR) return PG_EV_INTR;
            return PG_EV_ERROR;
        }
        if (rcvid == 0) {                       /* pulse */
            switch (msg.pulse.code) {
            case PG_PULSE_TICK: {
                *tick_expected_ns = s->next_tick_ns;
                s->next_tick_ns += s->period_ns;
                /* If ticks were coalesced (timer overrun: QNX does not queue a
                 * second pulse while one is pending), resync in O(1) so the
                 * next expected tick is always the next grid point after now. */
                uint64_t now = pg_now_ns();
                if (s->next_tick_ns <= now) {
                    uint64_t skip = (now - s->next_tick_ns) / s->period_ns + 1;
                    s->next_tick_ns += skip * s->period_ns;
                }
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
        /* Validate minimum header length before inspecting msg.type. */
        if (info.msglen < (int32_t)sizeof(uint16_t)) {
            MsgError(rcvid, EMSGSIZE);
            continue;
        }
        /* name_open() sends an _IO_CONNECT; accept it. */
        if (msg.type == _IO_CONNECT) {
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type >= _IO_BASE && msg.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);
            continue;
        }
        if (msg.type == PG_MSG_SAMPLE) {
            if (info.msglen != (int32_t)sizeof(pg_msg_t)) {
                MsgError(rcvid, EMSGSIZE);
                continue;
            }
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
    if (s->has_timer) timer_delete(s->timer);
    if (s->coid != -1) ConnectDetach(s->coid);
    if (s->att) name_detach(s->att, 0);
    free(s);
}

struct pg_cli { int coid; };

pg_cli_t *pg_cli_open(void)
{
    char cname[64];
    pg_scoped_core_name(cname, sizeof cname);
    int coid = name_open(cname, 0);
    if (coid == -1) return NULL;
    pg_cli_t *c = malloc(sizeof *c);
    if (!c) { name_close(coid); return NULL; }
    c->coid = coid;
    return c;
}

int pg_cli_send(pg_cli_t *c, const pg_sample_t *smp)
{
    pg_msg_t m;
    memset(&m, 0, sizeof m);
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
    char     sock_path[96];
    uint64_t period_ns;
    uint64_t next_tick_ns;
};

static void pg_scoped_sock_path(char *out, size_t n)
{
    char tag[24];
    unsigned long uid = (unsigned long)getuid();
    if (pg_instance_tag(tag, sizeof tag))
        snprintf(out, n, "/tmp/pulseguard_core_%lu_%s.sock", uid, tag);
    else
        snprintf(out, n, "/tmp/pulseguard_core_%lu.sock", uid);
}

pg_srv_t *pg_srv_open(uint64_t period_ns)
{
    pg_srv_t *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s->fd < 0 || s->fd >= FD_SETSIZE) {
        if (s->fd >= 0) close(s->fd);
        free(s);
        return NULL;
    }
    pg_scoped_sock_path(s->sock_path, sizeof s->sock_path);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", s->sock_path);
    unlink(s->sock_path);
    mode_t old_um = umask(0077);
    int brc = bind(s->fd, (struct sockaddr *)&a, sizeof a);
    umask(old_um);
    if (brc != 0) {
        perror("bind core socket");
        close(s->fd);
        free(s);
        return NULL;
    }
    chmod(s->sock_path, 0600);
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
            if (s->next_tick_ns <= now) {
                uint64_t skip = (now - s->next_tick_ns) / s->period_ns + 1;
                s->next_tick_ns += skip * s->period_ns;
            }
            return PG_EV_TICK;
        }
        uint64_t d = s->next_tick_ns - now;
        struct timespec ts = { (time_t)(d / 1000000000ull), (long)(d % 1000000000ull) };
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s->fd, &rf);
        int r = pselect(s->fd + 1, &rf, NULL, NULL, &ts, NULL);
        if (r < 0) {
            if (errno == EINTR) return PG_EV_INTR;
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
    unlink(s->sock_path);
    free(s);
}

struct pg_cli { int fd; struct sockaddr_un a; };

pg_cli_t *pg_cli_open(void)
{
    char path[96];
    pg_scoped_sock_path(path, sizeof path);
    if (access(path, F_OK) != 0) return NULL;
    pg_cli_t *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (c->fd < 0) { free(c); return NULL; }
    c->a.sun_family = AF_UNIX;
    snprintf(c->a.sun_path, sizeof c->a.sun_path, "%s", path);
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
