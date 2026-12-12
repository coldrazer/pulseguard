/*
 * pg_display - the bedside dashboard. LOWEST-priority PulseGuard process.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A tiny HTTP/1.1 server (no dependencies) that serves the embedded
 * dashboard and three JSON endpoints:
 *
 *   GET  /api/state         vitals, alarms, timing evidence, process table
 *   GET  /api/wave?from=N   waveform samples since ring index N
 *   POST /api/ctl?...       operator console: scenario, fault drills, stress
 *
 * /pg_state is mapped PROT_READ: this process physically cannot write alarm
 * state. If it crashes, hangs or is killed, pg_core keeps evaluating and
 * pg_supervisor restarts it; the restarted display reads the event log that
 * accumulated in shared memory while it was gone.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "pg_common.h"
#include "pg_platform.h"
#include "ui_html.h"   /* generated: pg_ui_html[], pg_ui_html_len */

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

static const pg_state_t *S;  /* read-only mapping */
static const pg_sys_t   *Y;  /* read-only mapping */
static pg_ctl_t         *C;

/* ------------------------------------------------------------ buffer */
typedef struct { char *p; size_t n, cap; } buf_t;

static void bput(buf_t *b, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int r = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (r < 0) return;
        if ((size_t)r < b->cap - b->n) { b->n += (size_t)r; return; }
        size_t nc = b->cap * 2 + (size_t)r;
        char *np = realloc(b->p, nc);
        if (!np) return;
        b->p = np;
        b->cap = nc;
    }
}

static void fnum(buf_t *b, float v)
{
    if (v != v || v < -1e6f || v > 1e6f) bput(b, "null");
    else bput(b, "%.4g", (double)v);
}

/* ------------------------------------------------------------ snapshot */
typedef struct {
    float hr, spo2;
    uint32_t active, scenario;
    uint8_t top, sensor_ok;
    uint64_t last_sample_ns, hb;
} snap_t;

static void snapshot(snap_t *o)
{
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = atomic_load_explicit(&((pg_state_t *)S)->seq, memory_order_acquire);
        if (a & 1) continue;
        o->hr = S->hr; o->spo2 = S->spo2; o->active = S->active; o->top = S->top_prio;
        o->sensor_ok = S->sensor_ok; o->scenario = S->scenario;
        o->last_sample_ns = S->last_sample_ns; o->hb = S->core_heartbeat_ns;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&((pg_state_t *)S)->seq, memory_order_relaxed) == a) return;
    }
}

static void api_state(buf_t *b)
{
    snap_t v;
    memset(&v, 0, sizeof v);
    snapshot(&v);
    uint64_t now = pg_now_ns();

    bput(b, "{\"now_ms\":%.1f,\"platform\":\"%s\",\"qnx\":%s,\"sched\":\"%s\",",
         now / 1e6, Y->platform, pg_is_qnx() ? "true" : "false", Y->sched);
    bput(b, "\"display_pid\":%d,\"boot_ms\":%.1f,", getpid(), Y->boot_ns / 1e6);
    bput(b, "\"vitals\":{\"hr\":"); fnum(b, v.hr);
    bput(b, ",\"spo2\":"); fnum(b, v.spo2);
    bput(b, ",\"sensor_ok\":%s,\"scenario\":\"%s\",\"real\":%s,\"age_ms\":%.1f},",
         v.sensor_ok ? "true" : "false", pg_scenario_name(v.scenario & 0xFFu),
         (v.scenario & PG_REAL_BIT) ? "true" : "false",
         v.last_sample_ns ? (now - v.last_sample_ns) / 1e6 : -1.0);

    bput(b, "\"alarms\":{\"top\":%u,\"active\":[", v.top);
    int first = 1;
    for (uint32_t bit = 1; bit < (1u << PG_ALM_COUNT); bit <<= 1)
        if (v.active & bit) { bput(b, "%s\"%s\"", first ? "" : ",", pg_alarm_name(bit)); first = 0; }
    uint64_t sil = atomic_load(&C->silence_until_ns);
    bput(b, "],\"silenced_s\":%.1f},", sil > now ? (sil - now) / 1e9 : 0.0);

    bput(b, "\"core\":{\"pid\":%u,\"boots\":%u,\"hb_age_ms\":%.2f,\"uptime_s\":%.1f,",
         S->core_pid, S->core_boots, v.hb ? (now - v.hb) / 1e6 : -1.0,
         S->core_start_ns ? (now - S->core_start_ns) / 1e9 : 0.0);
    bput(b, "\"ticks\":%llu,\"misses\":%llu,\"deadline_us\":%u,\"jit_last_us\":%u,\"jit_max_us\":%u,",
         (unsigned long long)S->ticks, (unsigned long long)S->deadline_misses, PG_DEADLINE_US,
         S->jit_last_us, S->jit_max_us);
    bput(b, "\"jit_hist\":[");
    for (int i = 0; i < 8; i++) bput(b, "%s%u", i ? "," : "", S->jit_hist[i]);
    bput(b, "],\"jit_recent\":[");
    uint32_t ji = S->jit_idx, jn = ji < 120 ? ji : 120;
    for (uint32_t i = 0; i < jn; i++) bput(b, "%s%u", i ? "," : "", S->jit_ring[(ji - jn + i) % PG_JIT_RING]);
    bput(b, "],\"lat_last_us\":%u,\"lat_max_us\":%u,\"lat_avg_us\":%.1f,\"loss_detect_us\":%u,",
         S->lat_last_us, S->lat_max_us, S->lat_n ? S->lat_sum_us / (double)S->lat_n : 0.0, S->loss_detect_us);
    bput(b, "\"samples\":%llu,\"gaps\":%llu},",
         (unsigned long long)S->samples_rx, (unsigned long long)S->samples_gap);

    bput(b, "\"procs\":[");
    for (int i = 0; i < PG_P_COUNT; i++) {
        const pg_proc_t *p = &Y->procs[i];
        bput(b, "%s{\"name\":\"%s\",\"pid\":%d,\"prio\":%d,\"alive\":%s,\"wanted\":%s,\"restarts\":%u,\"up_s\":%.1f,\"hist\":[",
             i ? "," : "", p->name, p->pid, p->prio, p->alive ? "true" : "false",
             p->wanted ? "true" : "false", p->restarts,
             p->alive && p->started_ns ? (now - p->started_ns) / 1e9 : 0.0);
        uint32_t hc = p->hist_count, hn = hc < PG_PROC_HIST ? hc : PG_PROC_HIST;
        for (uint32_t k = 0; k < hn; k++) {
            const pg_trans_t *t = &p->hist[(hc - hn + k) % PG_PROC_HIST];
            bput(b, "%s[%.1f,%d]", k ? "," : "", t->t_ns / 1e6, t->up);
        }
        bput(b, "]}");
    }
    bput(b, "],\"events\":[");
    uint32_t ec = S->event_count, en = ec < PG_EVENTS ? ec : PG_EVENTS;
    for (uint32_t k = 0; k < en; k++) {
        const pg_event_t *e = &S->events[(ec - 1 - k) % PG_EVENTS];
        bput(b, "%s{\"t_ms\":%.1f,\"name\":\"%s\",\"prio\":%u,\"raised\":%s,\"lat_us\":%u}",
             k ? "," : "", e->t_ns / 1e6, pg_alarm_name(e->alarm), e->prio,
             e->raised ? "true" : "false", e->latency_us);
    }
    bput(b, "],\"trend\":{\"count\":%u,\"hr\":[", S->trend_count);
    uint32_t tc = S->trend_count, tn = tc < 300 ? tc : 300;
    for (uint32_t k = 0; k < tn; k++) { if (k) bput(b, ","); fnum(b, S->trend_hr[(tc - tn + k) % PG_TREND]); }
    bput(b, "],\"spo2\":[");
    for (uint32_t k = 0; k < tn; k++) { if (k) bput(b, ","); fnum(b, S->trend_spo2[(tc - tn + k) % PG_TREND]); }
    uint64_t armed = atomic_load(&C->armed_at_ns);
    bput(b, "]},\"stress\":%s,\"armed_in_s\":%.1f}",
         atomic_load(&C->stress_on) ? "true" : "false", armed > now ? (armed - now) / 1e9 : 0.0);
}

static void api_wave(buf_t *b, uint64_t from)
{
    uint64_t w = atomic_load_explicit(&((pg_state_t *)S)->write_idx, memory_order_acquire);
    if (from > w || w - from > 1250) from = w > 1250 ? w - 1250 : 0;   /* max 5 s */
    bput(b, "{\"to\":%llu,\"hz\":%d,\"ecg\":[", (unsigned long long)w, PG_SAMPLE_HZ);
    for (uint64_t i = from; i < w; i++) bput(b, "%s%.3f", i == from ? "" : ",", (double)S->ecg[i & (PG_RING - 1)]);
    bput(b, "],\"pleth\":[");
    for (uint64_t i = from; i < w; i++) bput(b, "%s%.3f", i == from ? "" : ",", (double)S->pleth[i & (PG_RING - 1)]);
    bput(b, "]}");
}

static const char *qparam(const char *q, const char *key, char *out, size_t n)
{
    size_t kl = strlen(key);
    for (const char *p = q; p && *p;) {
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t i = 0;
            while (*p && *p != '&' && *p != ' ' && i + 1 < n) out[i++] = *p++;
            out[i] = 0;
            return out;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return NULL;
}

static int api_ctl(const char *q)
{
    char v[32];
    if (qparam(q, "scenario", v, sizeof v)) {
        for (uint32_t s = 0; s < PG_SCN_COUNT; s++)
            if (!strcmp(v, pg_scenario_name(s))) { atomic_store(&C->armed_at_ns, 0); atomic_store(&C->scenario, s); return 0; }
        return -1;
    }
    if (qparam(q, "kill", v, sizeof v)) {
        uint32_t t = !strcmp(v, "display") ? PG_KILL_DISPLAY : !strcmp(v, "sensor") ? PG_KILL_SENSOR :
                     !strcmp(v, "core") ? PG_KILL_CORE : PG_KILL_NONE;
        if (t == PG_KILL_NONE) return -1;
        /* Drill: optionally arm a clinical event to begin while the target is down. */
        if (qparam(q, "inject", v, sizeof v)) {
            for (uint32_t s = 0; s < PG_SCN_COUNT; s++)
                if (!strcmp(v, pg_scenario_name(s))) {
                    atomic_store(&C->armed_scenario, s);
                    atomic_store(&C->armed_at_ns, pg_now_ns() + 300000000ull);
                }
        }
        uint64_t hold = 0;
        if (qparam(q, "hold", v, sizeof v)) hold = strtoull(v, NULL, 10);
        if (hold > 30000) hold = 30000;
        atomic_store(&C->hold_ms, hold);
        atomic_store(&C->kill_target, t);
        atomic_fetch_add(&C->kill_seq, 1);
        return 0;
    }
    if (qparam(q, "stress", v, sizeof v)) { atomic_store(&C->stress_on, v[0] == '1'); return 0; }
    if (qparam(q, "silence", v, sizeof v)) {
        atomic_store(&C->silence_until_ns, v[0] == '1' ? pg_now_ns() + 120000000000ull : 0);
        return 0;
    }
    if (qparam(q, "crash", v, sizeof v)) {
        /* Simulate a UI bug: dereference NULL. Proves a display fault is contained. */
        atomic_store(&C->hold_ms, 0);
        fprintf(stderr, "[display] simulated UI fault: NULL dereference\n");
        volatile int *p = NULL;
        *p = 42;
    }
    return -1;
}

/* --------------------------------------------------------------- http */
static void send_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w <= 0) { if (errno == EINTR) continue; return; }
        c += w;
        n -= (size_t)w;
    }
}

static void reply(int fd, int code, const char *type, const void *body, size_t n)
{
    char h[256];
    int hl = snprintf(h, sizeof h,
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
        code, code == 200 ? "OK" : code == 404 ? "Not Found" : "Bad Request", type, n);
    send_all(fd, h, (size_t)hl);
    send_all(fd, body, n);
}

static void handle(int fd)
{
    char req[2048];
    ssize_t n = recv(fd, req, sizeof req - 1, 0);
    if (n <= 0) return;
    req[n] = 0;

    char method[8] = "", path[512] = "";
    if (sscanf(req, "%7s %511s", method, path) != 2) return;
    char *q = strchr(path, '?');
    if (q) *q++ = 0;

    buf_t b = { malloc(65536), 0, 65536 };
    if (!b.p) return;

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        reply(fd, 200, "text/html; charset=utf-8", pg_ui_html, pg_ui_html_len);
    } else if (!strcmp(path, "/api/state")) {
        api_state(&b);
        reply(fd, 200, "application/json", b.p, b.n);
    } else if (!strcmp(path, "/api/wave")) {
        char v[24];
        uint64_t from = qparam(q, "from", v, sizeof v) ? strtoull(v, NULL, 10) : 0;
        api_wave(&b, from);
        reply(fd, 200, "application/json", b.p, b.n);
    } else if (!strcmp(path, "/api/ctl") && !strcmp(method, "POST")) {
        int ok = api_ctl(q ? q : "") == 0;
        bput(&b, "{\"ok\":%s}", ok ? "true" : "false");
        reply(fd, ok ? 200 : 400, "application/json", b.p, b.n);
    } else {
        reply(fd, 404, "text/plain", "not found", 9);
    }
    free(b.p);
}

int main(int argc, char **argv)
{
    int port = 8080;
    for (int a = 1; a < argc; a++)
        if (!strcmp(argv[a], "--port") && a + 1 < argc) port = atoi(argv[++a]);

    /* No SA_RESTART: SIGTERM must interrupt accept() so we actually exit. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    pg_set_prio(PG_PRIO_DISPLAY);
    pid_t parent = getppid();

    S = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 0, 0);   /* PROT_READ */
    Y = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 0, 0);       /* PROT_READ */
    C = pg_shm_map(PG_SHM_CTL, sizeof(pg_ctl_t), 0, 1);
    if (!S || !Y || !C) { perror("[display] map shm"); return 1; }

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 16) != 0) {
        perror("[display] bind/listen");
        return 1;
    }
    fprintf(stderr, "[display] pid %d serving http://0.0.0.0:%d\n", getpid(), port);

    while (!g_stop) {
        /* Wake every 500 ms: exit if the supervisor is gone (no orphans). */
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(ls, &rf);
        struct timeval wt = { 0, 500000 };
        int r = select(ls + 1, &rf, NULL, NULL, &wt);
        if (getppid() != parent) break;
        if (r <= 0) continue;
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        struct timeval tv = { 1, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        handle(fd);
        close(fd);
    }
    close(ls);
    return 0;
}
