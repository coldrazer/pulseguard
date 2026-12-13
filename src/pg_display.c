/*
 * pg_display - the bedside dashboard. LOWEST-priority PulseGuard process.
 * SPDX-License-Identifier: Apache-2.0
 *
 * A tiny HTTP/1.1 server (no dependencies) that serves the embedded
 * dashboard and three JSON endpoints:
 *
 *   GET|HEAD  /api/state         vitals, alarms, timing evidence, process table
 *   GET|HEAD  /api/wave?from=N   waveform samples since ring index N
 *   POST      /api/ctl?...       operator console (requires X-PG-Ctl: 1)
 *
 * /pg_state and /pg_sys are mapped PROT_READ: this process physically cannot
 * write alarm state or process tables. If it crashes, hangs or is killed,
 * pg_core keeps evaluating and pg_supervisor restarts it; the restarted
 * display reads the event log that accumulated in shared memory while gone.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "pg_common.h"
#include "pg_platform.h"
#include "ui_html.h"   /* generated: pg_ui_html[], pg_ui_html_len */

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

static pg_state_t *S;  /* PROT_READ mapping enforced by kernel */
static pg_sys_t   *Y;  /* PROT_READ mapping enforced by kernel */
static pg_ctl_t   *C;
static int         g_monitor_only;

static inline uint64_t diff_ns(uint64_t a, uint64_t b) { return a > b ? a - b : 0; }

/* ------------------------------------------------------------ buffer */
typedef struct { char *p; size_t n, cap; int err; } buf_t;

__attribute__((format(printf, 2, 3)))
static void bput(buf_t *b, const char *fmt, ...)
{
    if (b->err) return;
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int r = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
        va_end(ap);
        if (r < 0) { b->err = 1; return; }
        if ((size_t)r < b->cap - b->n) { b->n += (size_t)r; return; }
        size_t nc = b->cap * 2 + (size_t)r + 64;
        char *np = realloc(b->p, nc);
        if (!np) { b->err = 1; return; }
        b->p = np;
        b->cap = nc;
    }
}

static void bput_json_str(buf_t *b, const char *s)
{
    bput(b, "\"");
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        if (*p == '"' || *p == '\\') bput(b, "\\%c", (char)*p);
        else if (*p >= 0x20 && *p < 0x7f) bput(b, "%c", (char)*p);
        else bput(b, "\\u%04x", (unsigned)*p);
    }
    bput(b, "\"");
}

static void fnum(buf_t *b, float v)
{
    if (!isfinite(v) || v < -1e6f || v > 1e6f) bput(b, "null");
    else bput(b, "%.4g", (double)v);
}

/* ------------------------------------------------------------ snapshots */
typedef struct {
    float hr, spo2;
    uint32_t active, scenario;
    uint8_t top, sensor_ok, quality;
    uint64_t last_sample_ns, hb;
} snap_t;

static void snapshot_state(snap_t *o)
{
    o->hr = -1.0f;
    o->spo2 = -1.0f;
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = atomic_load_explicit(&S->seq, memory_order_acquire);
        if (a & 1u) continue;
        o->hr = S->hr;
        o->spo2 = S->spo2;
        o->active = S->active;
        o->top = S->top_prio;
        o->sensor_ok = S->sensor_ok;
        o->quality = S->quality;
        o->scenario = S->scenario;
        o->last_sample_ns = S->last_sample_ns;
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&S->seq, memory_order_relaxed) == a) {
            o->hb = atomic_load_explicit(&S->core_heartbeat_ns, memory_order_acquire);
            return;
        }
    }
    o->hb = atomic_load_explicit(&S->core_heartbeat_ns, memory_order_acquire);
}

static void snapshot_procs(pg_proc_t out[PG_P_COUNT])
{
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t a = atomic_load_explicit(&Y->seq, memory_order_acquire);
        if (a & 1u) continue;
        memcpy(out, Y->procs, sizeof(pg_proc_t) * PG_P_COUNT);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&Y->seq, memory_order_relaxed) == a) return;
    }
    memcpy(out, Y->procs, sizeof(pg_proc_t) * PG_P_COUNT);
}

static void api_state(buf_t *b)
{
    snap_t v;
    memset(&v, 0, sizeof v);
    snapshot_state(&v);
    pg_proc_t procs[PG_P_COUNT];
    snapshot_procs(procs);

    uint32_t core_pid   = atomic_load_explicit(&S->core_pid, memory_order_acquire);
    uint32_t core_boots = atomic_load_explicit(&S->core_boots, memory_order_acquire);
    uint64_t core_start = atomic_load_explicit(&S->core_start_ns, memory_order_acquire);
    uint64_t ticks      = atomic_load_explicit(&S->ticks, memory_order_relaxed);
    uint64_t misses     = atomic_load_explicit(&S->deadline_misses, memory_order_relaxed);
    uint32_t jit_last   = atomic_load_explicit(&S->jit_last_us, memory_order_relaxed);
    uint32_t jit_max    = atomic_load_explicit(&S->jit_max_us, memory_order_relaxed);
    uint32_t lat_last   = atomic_load_explicit(&S->lat_last_us, memory_order_relaxed);
    uint32_t lat_max    = atomic_load_explicit(&S->lat_max_us, memory_order_relaxed);
    uint64_t lat_sum    = atomic_load_explicit(&S->lat_sum_us, memory_order_relaxed);
    uint64_t lat_n      = atomic_load_explicit(&S->lat_n, memory_order_relaxed);
    uint32_t loss_det   = atomic_load_explicit(&S->loss_detect_us, memory_order_relaxed);
    uint64_t samples_rx = atomic_load_explicit(&S->samples_rx, memory_order_relaxed);
    uint64_t samples_gp = atomic_load_explicit(&S->samples_gap, memory_order_relaxed);

    uint64_t now = pg_now_ns();

    bput(b, "{\"now_ms\":%.1f,\"platform\":", (double)now / 1e6);
    bput_json_str(b, Y->platform);
    bput(b, ",\"qnx\":%s,\"sched\":", pg_is_qnx() ? "true" : "false");
    bput_json_str(b, Y->sched);
    bput(b, ",\"monitor_only\":%s,", (g_monitor_only || Y->monitor_only) ? "true" : "false");
    bput(b, "\"display_pid\":%d,\"boot_ms\":%.1f,", getpid(), (double)Y->boot_ns / 1e6);
    bput(b, "\"vitals\":{\"hr\":"); fnum(b, v.hr);
    bput(b, ",\"spo2\":"); fnum(b, v.spo2);
    bput(b, ",\"sensor_ok\":%s,\"quality\":%s,\"scenario\":\"%s\",\"real\":%s,\"age_ms\":%.1f},",
         v.sensor_ok ? "true" : "false", v.quality ? "true" : "false",
         pg_scenario_name(v.scenario & 0xFFu),
         (v.scenario & PG_REAL_BIT) ? "true" : "false",
         v.last_sample_ns ? (double)diff_ns(now, v.last_sample_ns) / 1e6 : -1.0);

    bput(b, "\"alarms\":{\"top\":%u,\"active\":[", v.top);
    int first = 1;
    for (uint32_t bit = 1; bit < (1u << PG_ALM_COUNT); bit <<= 1)
        if (v.active & bit) { bput(b, "%s\"%s\"", first ? "" : ",", pg_alarm_name(bit)); first = 0; }
    uint64_t sil = atomic_load(&C->silence_until_ns);
    bput(b, "],\"silenced_s\":%.1f},", sil > now ? (double)(sil - now) / 1e9 : 0.0);

    bput(b, "\"core\":{\"pid\":%u,\"boots\":%u,\"hb_age_ms\":%.2f,\"uptime_s\":%.1f,",
         core_pid, core_boots, v.hb ? (double)diff_ns(now, v.hb) / 1e6 : -1.0,
         core_start ? (double)diff_ns(now, core_start) / 1e9 : 0.0);
    bput(b, "\"ticks\":%llu,\"misses\":%llu,\"deadline_us\":%u,\"jit_last_us\":%u,\"jit_max_us\":%u,",
         (unsigned long long)ticks, (unsigned long long)misses, PG_DEADLINE_US, jit_last, jit_max);
    bput(b, "\"jit_hist\":[");
    for (int i = 0; i < 8; i++)
        bput(b, "%s%u", i ? "," : "", atomic_load_explicit(&S->jit_hist[i], memory_order_relaxed));
    bput(b, "],\"jit_recent\":[");
    uint32_t ji = atomic_load_explicit(&S->jit_idx, memory_order_acquire);
    uint32_t jn = ji < 120 ? ji : 120;
    for (uint32_t i = 0; i < jn; i++)
        bput(b, "%s%u", i ? "," : "",
             atomic_load_explicit(&S->jit_ring[(ji - jn + i) % PG_JIT_RING], memory_order_relaxed));
    bput(b, "],\"lat_last_us\":%u,\"lat_max_us\":%u,\"lat_avg_us\":%.1f,\"loss_detect_us\":%u,",
         lat_last, lat_max, lat_n ? (double)lat_sum / (double)lat_n : 0.0, loss_det);
    bput(b, "\"samples\":%llu,\"gaps\":%llu},",
         (unsigned long long)samples_rx, (unsigned long long)samples_gp);

    bput(b, "\"procs\":[");
    for (int i = 0; i < PG_P_COUNT; i++) {
        const pg_proc_t *p = &procs[i];
        bput(b, "%s{\"name\":", i ? "," : "");
        bput_json_str(b, p->name);
        bput(b, ",\"pid\":%d,\"prio\":%d,\"alive\":%s,\"wanted\":%s,\"restarts\":%u,\"up_s\":%.1f,\"hist_count\":%u,\"hist\":[",
             p->pid, p->prio, p->alive ? "true" : "false", p->wanted ? "true" : "false",
             p->restarts, p->alive && p->started_ns ? (double)diff_ns(now, p->started_ns) / 1e9 : 0.0,
             p->hist_count);
        uint32_t hc = p->hist_count, hn = hc < PG_PROC_HIST ? hc : PG_PROC_HIST;
        for (uint32_t k = 0; k < hn; k++) {
            const pg_trans_t *t = &p->hist[(hc - hn + k) % PG_PROC_HIST];
            bput(b, "%s[%.1f,%d]", k ? "," : "", (double)t->t_ns / 1e6, t->up);
        }
        bput(b, "]}");
    }
    bput(b, "],\"events\":[");
    uint32_t ec = atomic_load_explicit(&S->event_count, memory_order_acquire);
    uint32_t en = ec < PG_EVENTS ? ec : PG_EVENTS;
    for (uint32_t k = 0; k < en; k++) {
        const pg_event_t *e = &S->events[(ec - 1 - k) % PG_EVENTS];
        bput(b, "%s{\"t_ms\":%.1f,\"name\":\"%s\",\"prio\":%u,\"raised\":%s,\"lat_us\":%u}",
             k ? "," : "", (double)e->t_ns / 1e6, pg_alarm_name(e->alarm), e->prio,
             e->raised ? "true" : "false", e->latency_us);
    }
    uint32_t tc = atomic_load_explicit(&S->trend_count, memory_order_acquire);
    uint32_t tn = tc < 300 ? tc : 300;
    bput(b, "],\"trend\":{\"count\":%u,\"hr\":[", tc);
    for (uint32_t k = 0; k < tn; k++) { if (k) bput(b, ","); fnum(b, S->trend_hr[(tc - tn + k) % PG_TREND]); }
    bput(b, "],\"spo2\":[");
    for (uint32_t k = 0; k < tn; k++) { if (k) bput(b, ","); fnum(b, S->trend_spo2[(tc - tn + k) % PG_TREND]); }
    uint64_t armed = atomic_load(&C->armed_at_ns);
    bput(b, "]},\"stress\":%s,\"armed_in_s\":%.1f}",
         atomic_load(&C->stress_on) ? "true" : "false", armed > now ? (double)(armed - now) / 1e9 : 0.0);
}

static void api_wave(buf_t *b, uint64_t from)
{
    uint64_t w = atomic_load_explicit(&S->write_idx, memory_order_acquire);
    if (from > w || w - from > 1250) from = w > 1250 ? w - 1250 : 0;   /* max 5 s */
    bput(b, "{\"to\":%llu,\"hz\":%d,\"ecg\":[", (unsigned long long)w, PG_SAMPLE_HZ);
    for (uint64_t i = from; i < w; i++) {
        float val = S->ecg[i & (PG_RING - 1)];
        bput(b, "%s%.3f", i == from ? "" : ",", isfinite(val) ? (double)val : 0.0);
    }
    bput(b, "],\"pleth\":[");
    for (uint64_t i = from; i < w; i++) {
        float val = S->pleth[i & (PG_RING - 1)];
        bput(b, "%s%.3f", i == from ? "" : ",", isfinite(val) ? (double)val : 0.0);
    }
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

static int parse_u64_strict(const char *s, uint64_t *out)
{
    if (!s || !*s || !isdigit((unsigned char)s[0])) return -1;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno == ERANGE || !end || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

/* Returns HTTP status code: 200 ok, 400 bad request, 403 forbidden. */
static int api_ctl(const char *q)
{
    char v[32];
    if (qparam(q, "silence", v, sizeof v)) {
        if ((v[0] != '0' && v[0] != '1') || v[1] != '\0') return 400;
        atomic_store(&C->silence_until_ns, v[0] == '1' ? pg_now_ns() + 120000000000ull : 0);
        return 200;
    }
    if (g_monitor_only || Y->monitor_only) return 403;

    if (qparam(q, "scenario", v, sizeof v)) {
        for (uint32_t s = 0; s < PG_SCN_COUNT; s++)
            if (!strcmp(v, pg_scenario_name(s))) {
                atomic_store(&C->armed_at_ns, 0);
                atomic_store(&C->scenario, s);
                return 200;
            }
        return 400;
    }
    if (qparam(q, "kill", v, sizeof v)) {
        uint32_t t = !strcmp(v, "display") ? PG_KILL_DISPLAY :
                     !strcmp(v, "sensor")  ? PG_KILL_SENSOR :
                     !strcmp(v, "core")    ? PG_KILL_CORE : PG_KILL_NONE;
        if (t == PG_KILL_NONE) return 400;

        int has_inject = 0;
        uint32_t inject_scn = PG_SCN_NORMAL;
        if (qparam(q, "inject", v, sizeof v)) {
            int found = 0;
            for (uint32_t s = 0; s < PG_SCN_COUNT; s++) {
                if (!strcmp(v, pg_scenario_name(s))) { inject_scn = s; found = 1; break; }
            }
            if (!found) return 400;
            has_inject = 1;
        }
        uint64_t hold = 0;
        if (qparam(q, "hold", v, sizeof v)) {
            if (parse_u64_strict(v, &hold) != 0) return 400;
        }
        if (hold > 30000) hold = 30000;
        /* Never permit holding the alarm core down. */
        if (t == PG_KILL_CORE) hold = 0;

        if (has_inject) {
            atomic_store(&C->armed_scenario, inject_scn);
            atomic_store(&C->armed_at_ns, pg_now_ns() + 300000000ull);
        }
        atomic_store(&C->hold_ms, hold);
        atomic_store(&C->kill_target, t);
        atomic_fetch_add(&C->kill_seq, 1);
        return 200;
    }
    if (qparam(q, "stress", v, sizeof v)) {
        if ((v[0] != '0' && v[0] != '1') || v[1] != '\0') return 400;
        atomic_store(&C->stress_on, v[0] == '1');
        return 200;
    }
    if (qparam(q, "crash", v, sizeof v)) {
        if (v[0] != '1' || v[1] != '\0') return 400;
        /* Simulate a UI bug via deterministic SIGSEGV (contained to display). */
        atomic_store(&C->hold_ms, 0);
        fprintf(stderr, "[display] simulated UI fault: SIGSEGV\n");
        raise(SIGSEGV);
        return 200;
    }
    return 400;
}

/* --------------------------------------------------------------- http */
static int find_header(const char *req, const char *name, char *out, size_t n)
{
    size_t nl = strlen(name);
    const char *p = strstr(req, "\r\n");
    if (!p) return 0;
    p += 2;
    while (*p && !(p[0] == '\r' && p[1] == '\n')) {
        const char *eol = strstr(p, "\r\n");
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            const char *end = p + len;
            while (v < end && (*v == ' ' || *v == '\t')) v++;
            while (end > v && (end[-1] == ' ' || end[-1] == '\t')) end--;
            size_t vl = (size_t)(end - v);
            if (vl >= n) vl = n - 1;
            memcpy(out, v, vl);
            out[vl] = '\0';
            return 1;
        }
        if (!eol) break;
        p = eol + 2;
    }
    return 0;
}

/* Enforce same-origin + custom header X-PG-Ctl: 1 to block browser CSRF. */
static int check_ctl_csrf(const char *req)
{
    char ctl_hdr[16];
    if (!find_header(req, "X-PG-Ctl", ctl_hdr, sizeof ctl_hdr) || strcmp(ctl_hdr, "1") != 0)
        return 0;

    char sfs[32];
    if (find_header(req, "Sec-Fetch-Site", sfs, sizeof sfs)) {
        if (strcasecmp(sfs, "same-origin") != 0 && strcasecmp(sfs, "none") != 0)
            return 0;
    }

    char origin[128], host[128];
    if (find_header(req, "Origin", origin, sizeof origin)) {
        if (!find_header(req, "Host", host, sizeof host)) return 0;
        const char *oh = NULL;
        if (!strncasecmp(origin, "http://", 7)) oh = origin + 7;
        else if (!strncasecmp(origin, "https://", 8)) oh = origin + 8;
        else return 0;
        if (strcasecmp(oh, host) != 0) return 0;
    }
    return 1;
}

static void send_all(int fd, const void *p, size_t n)
{
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w < 0) { if (errno == EINTR) continue; return; }
        if (w == 0) return;
        c += w;
        n -= (size_t)w;
    }
}

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 431: return "Request Header Fields Too Large";
    default:  return "Internal Server Error";
    }
}

static void reply(int fd, int code, const char *type, const void *body, size_t n, int head_only)
{
    char h[512];
    int hl = snprintf(h, sizeof h,
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Cache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; connect-src 'self'\r\n"
        "Connection: close\r\n\r\n",
        code, status_text(code), type, n);
    if (hl <= 0 || (size_t)hl >= sizeof h) return;
    send_all(fd, h, (size_t)hl);
    if (!head_only && n) send_all(fd, body, n);
}

/* Read HTTP request headers across split TCP segments with bounded timeouts:
 * 150 ms for the first byte (minimizes idle preconnect stalls), 500 ms total. */
static ssize_t recv_http_request(int fd, char *buf, size_t cap, int *too_large)
{
    size_t got = 0;
    uint64_t start = pg_now_ns();
    uint64_t first_deadline = start + 150000000ull;
    uint64_t total_deadline = start + 500000000ull;
    *too_large = 0;
    while (got + 1 < cap) {
        uint64_t now = pg_now_ns();
        uint64_t lim = got == 0 ? first_deadline : total_deadline;
        if (now >= lim) break;
        int rem_ms = (int)((lim - now) / 1000000ull);
        if (rem_ms < 1) rem_ms = 1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem_ms);
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (pr == 0) break;
        ssize_t n = recv(fd, buf + got, cap - 1 - got, 0);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) break;
        got += (size_t)n;
        buf[got] = '\0';
        if (strstr(buf, "\r\n\r\n") != NULL) return (ssize_t)got;
    }
    if (got + 1 >= cap && strstr(buf, "\r\n\r\n") == NULL) *too_large = 1;
    return (ssize_t)got;
}

static void handle(int fd)
{
    char req[16384];
    int too_large = 0;
    ssize_t n = recv_http_request(fd, req, sizeof req, &too_large);
    if (n <= 0) return;
    if (too_large) {
        reply(fd, 431, "text/plain", "headers too large", 17, 0);
        return;
    }

    char method[16] = "", path[512] = "";
    if (sscanf(req, "%15s %511s", method, path) != 2) {
        reply(fd, 400, "text/plain", "bad request", 11, 0);
        return;
    }
    char *q = strchr(path, '?');
    if (q) *q++ = 0;

    int is_get  = !strcmp(method, "GET");
    int is_head = !strcmp(method, "HEAD");
    int is_post = !strcmp(method, "POST");

    buf_t b = { malloc(65536), 0, 65536, 0 };
    if (!b.p) {
        reply(fd, 500, "text/plain", "oom", 3, is_head);
        return;
    }

    if (!strcmp(path, "/") || !strcmp(path, "/index.html")) {
        if (!is_get && !is_head) reply(fd, 405, "text/plain", "method not allowed", 18, 0);
        else reply(fd, 200, "text/html; charset=utf-8", pg_ui_html, pg_ui_html_len, is_head);
    } else if (!strcmp(path, "/api/state")) {
        if (!is_get && !is_head) {
            reply(fd, 405, "text/plain", "method not allowed", 18, 0);
        } else {
            api_state(&b);
            if (b.err) reply(fd, 500, "application/json", "{\"ok\":false}", 12, is_head);
            else reply(fd, 200, "application/json", b.p, b.n, is_head);
        }
    } else if (!strcmp(path, "/api/wave")) {
        if (!is_get && !is_head) {
            reply(fd, 405, "text/plain", "method not allowed", 18, 0);
        } else {
            char v[24];
            uint64_t from = 0;
            if (qparam(q, "from", v, sizeof v)) (void)parse_u64_strict(v, &from);
            api_wave(&b, from);
            if (b.err) reply(fd, 500, "application/json", "{\"ok\":false}", 12, is_head);
            else reply(fd, 200, "application/json", b.p, b.n, is_head);
        }
    } else if (!strcmp(path, "/api/ctl")) {
        if (!is_post) {
            reply(fd, 405, "application/json", "{\"ok\":false}", 12, is_head);
        } else if (!check_ctl_csrf(req)) {
            reply(fd, 403, "application/json", "{\"ok\":false,\"error\":\"csrf\"}", 27, 0);
        } else {
            int code = api_ctl(q ? q : "");
            bput(&b, "{\"ok\":%s}", code == 200 ? "true" : "false");
            reply(fd, code, "application/json", b.p, b.n, 0);
        }
    } else if (!strcmp(path, "/favicon.ico")) {
        reply(fd, 204, "image/x-icon", "", 0, 1);
    } else {
        reply(fd, 404, "text/plain", "not found", 9, is_head);
    }
    free(b.p);
}

int main(int argc, char **argv)
{
    int port = 8080;
#ifdef __QNXNTO__
    const char *bind_ip = "0.0.0.0";
#else
    const char *bind_ip = "127.0.0.1";
#endif
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--port") && a + 1 < argc) {
            char *end = NULL;
            long p = strtol(argv[++a], &end, 10);
            if (!end || *end != '\0' || p < 1 || p > 65535) {
                fprintf(stderr, "[display] invalid --port: %s\n", argv[a]);
                return 2;
            }
            port = (int)p;
        } else if (!strcmp(argv[a], "--bind") && a + 1 < argc) {
            bind_ip = argv[++a];
        } else if (!strcmp(argv[a], "--monitor-only")) {
            g_monitor_only = 1;
        }
    }

    /* No SA_RESTART: SIGTERM must interrupt accept() so we actually exit. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    pg_set_prio(PG_PRIO_DISPLAY);

    S = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 0, 0);   /* PROT_READ */
    Y = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 0, 0);       /* PROT_READ */
    C = pg_shm_map(PG_SHM_CTL, sizeof(pg_ctl_t), 0, 1);
    if (!S || !Y || !C) { perror("[display] map shm"); return 1; }
    pid_t sup_pid = (Y->magic == PG_MAGIC && Y->supervisor_pid > 1)
                    ? (pid_t)Y->supervisor_pid : getppid();

    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) { perror("[display] socket"); return 1; }
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, bind_ip, &a.sin_addr) != 1) {
        fprintf(stderr, "[display] invalid --bind address: %s\n", bind_ip);
        close(ls);
        return 2;
    }
    if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 16) != 0) {
        perror("[display] bind/listen");
        close(ls);
        return 1;
    }
    fprintf(stderr, "[display] pid %d serving http://%s:%d\n", getpid(), bind_ip, port);

    while (!g_stop) {
        /* Wake every 500 ms: exit if the supervisor is gone (no orphans). */
        struct pollfd pfd = { .fd = ls, .events = POLLIN };
        int r = poll(&pfd, 1, 500);
        if (getppid() != sup_pid) break;
        if (r <= 0) continue;
        int fd = accept(ls, NULL, NULL);
        if (fd < 0) { if (errno == EINTR) continue; break; }
        struct timeval rtv = { 0, 500000 };
        struct timeval stv = { 1, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof rtv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof stv);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        handle(fd);
        close(fd);
    }
    close(ls);
    return 0;
}
