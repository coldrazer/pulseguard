/*
 * pg_core - the alarm engine. Highest-priority process in PulseGuard.
 * SPDX-License-Identifier: Apache-2.0
 *
 * One MsgReceive() loop handles two sources on one channel:
 *   - sample messages from pg_sensor (250 Hz, synchronous MsgSend)
 *   - a 100 Hz timer pulse (SIGEV_PULSE at PG_PRIO_CORE)
 *
 * On each sample: R-peak detection -> heart rate, SpO2 averaging, waveform
 * ring update. On each tick: sensor-loss and asystole watchdogs, alarm
 * evaluation with hysteresis, jitter accounting, heartbeat for the
 * supervisor.
 *
 * pg_core is the ONLY writer of /pg_state. The display maps it read-only,
 * so nothing the UI does (or crashes with) can corrupt alarm state. All
 * state lives in supervisor-owned shared memory, so if pg_core itself is
 * killed the restarted instance resumes with trends, events and counters
 * intact and announces the restart as an alarm.
 */
#define _GNU_SOURCE
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pg_common.h"
#include "pg_platform.h"

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

static pg_state_t *S;

/* ------------------------------------------------------------ thresholds */
typedef struct {
    uint32_t bit;
    uint8_t  prio;
    uint64_t persist_ns;     /* condition must hold this long (clinical filter) */
} alarm_def_t;

static const alarm_def_t DEFS[] = {
    { PG_ALM_ASYSTOLE,     PG_PRIO_HIGH, 0 },
    { PG_ALM_SPO2_CRIT,    PG_PRIO_HIGH, 1000000000ull },
    { PG_ALM_HR_HIGH,      PG_PRIO_MED,  2000000000ull },
    { PG_ALM_HR_LOW,       PG_PRIO_MED,  2000000000ull },
    { PG_ALM_SPO2_LOW,     PG_PRIO_MED,  2000000000ull },
    { PG_ALM_SENSOR_LOST,  PG_PRIO_MED,  0 },
    { PG_ALM_CORE_RESTART, PG_PRIO_LOW,  0 },
};
#define NDEFS (sizeof DEFS / sizeof DEFS[0])

typedef struct {
    uint64_t cond_since_ns;  /* 0 = condition not currently true */
    uint64_t cond_sample_ns; /* acquisition time of sample that first met it */
} alarm_rt_t;
static alarm_rt_t RT[NDEFS];

/* -------------------------------------------------------- beat detection */
static struct {
    float    prev, prev2;
    float    thresh;          /* adaptive: fraction of recent R amplitude */
    float    peak_env;
    uint64_t last_r_ns;
    uint64_t refractory_until;
    float    rr_ms[8];
    int      rr_n, rr_i;
} B;

static float spo2_avg = -1.0f;
static uint64_t spo2_last_ns;
static uint64_t last_sample_ns, last_sample_t_ns;
static int last_quality = 1;
static uint32_t last_seq;
static uint64_t restart_clear_ns;
static uint64_t trend_next_ns;

static float median_rr(void)
{
    float v[8];
    int n = B.rr_n < 8 ? B.rr_n : 8;
    memcpy(v, B.rr_ms, sizeof v);
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && v[j - 1] > v[j]; j--) { float t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
    return n ? v[n / 2] : 0.0f;
}

static void push_event(uint32_t bit, uint8_t prio, int raised, uint32_t lat_us)
{
    uint32_t n = S->event_count;
    pg_event_t *e = &S->events[n % PG_EVENTS];
    e->t_ns = pg_now_ns();
    e->alarm = bit;
    e->prio = prio;
    e->raised = (uint8_t)raised;
    e->latency_us = lat_us;
    S->event_count = n + 1;
    fprintf(stderr, "[core] %s %s (latency %u us)\n",
            raised ? "RAISE" : "clear", pg_alarm_name(bit), lat_us);
}

static void seq_begin(void) { atomic_fetch_add_explicit(&S->seq, 1, memory_order_acq_rel); }
static void seq_end(void)   { atomic_fetch_add_explicit(&S->seq, 1, memory_order_release); }

/* ---------------------------------------------------------- per sample */
static void on_sample(const pg_sample_t *s)
{
    uint64_t now = pg_now_ns();

    if (last_seq && s->seq > last_seq + 1) S->samples_gap += s->seq - last_seq - 1;
    last_seq = s->seq;
    S->samples_rx++;

    uint32_t lat = (uint32_t)((now - s->t_ns) / 1000);
    S->lat_last_us = lat;
    if (lat > S->lat_max_us) S->lat_max_us = lat;
    S->lat_sum_us += lat;
    S->lat_n++;

    /* waveform ring (single writer; publish with release) */
    uint64_t w = atomic_load_explicit(&S->write_idx, memory_order_relaxed);
    S->ecg[w & (PG_RING - 1)] = s->ecg_mv;
    S->pleth[w & (PG_RING - 1)] = s->pleth;
    atomic_store_explicit(&S->write_idx, w + 1, memory_order_release);

    /* R-peak: local max above adaptive threshold, 220 ms refractory */
    float x = s->ecg_mv;
    B.peak_env *= 0.9995f;
    if (B.prev > B.prev2 && B.prev >= x && B.prev > B.thresh && now >= B.refractory_until) {
        uint64_t t = s->t_ns - PG_SAMPLE_NS;
        if (B.prev > B.peak_env) B.peak_env = B.prev;
        if (B.last_r_ns) {
            float rr = (float)(t - B.last_r_ns) / 1e6f;
            if (rr > 250.0f && rr < 2500.0f) {
                B.rr_ms[B.rr_i] = rr;
                B.rr_i = (B.rr_i + 1) % 8;
                if (B.rr_n < 8) B.rr_n++;
            }
        }
        B.last_r_ns = t;
        B.refractory_until = now + 220000000ull;
    }
    B.thresh = B.peak_env > 0.3f ? 0.55f * B.peak_env : 0.45f;
    B.prev2 = B.prev;
    B.prev = x;

    if (s->spo2 >= 0) {
        spo2_avg = spo2_avg < 0 ? s->spo2 : spo2_avg + 0.02f * (s->spo2 - spo2_avg);
        spo2_last_ns = now;
    } else if (now - spo2_last_ns > 1500000000ull) {
        spo2_avg = -1.0f;
    }

    last_sample_ns = now;
    last_sample_t_ns = s->t_ns;
    S->scenario = s->scenario;
    last_quality = s->quality;
    if (!s->quality) { B.rr_n = 0; B.last_r_ns = 0; }  /* probe off / motion */
}

/* -------------------------------------------------------------- per tick */
static int cond_for(uint32_t bit, int active, float hr, float spo2, uint64_t now, int sensor_ok)
{
    switch (bit) {
    case PG_ALM_SENSOR_LOST: return !sensor_ok;
    case PG_ALM_ASYSTOLE:
        return sensor_ok && last_quality && B.last_r_ns && (now - B.last_r_ns) > PG_ASYSTOLE_NS;
    case PG_ALM_HR_HIGH:  return sensor_ok && hr > 0 && (active ? hr > 115 : hr > 120);
    case PG_ALM_HR_LOW:   return sensor_ok && hr > 0 && (active ? hr < 55 : hr < 50);
    case PG_ALM_SPO2_LOW: return sensor_ok && spo2 > 0 && (active ? spo2 < 92 : spo2 < 90);
    case PG_ALM_SPO2_CRIT:return sensor_ok && spo2 > 0 && (active ? spo2 < 87 : spo2 < 85);
    case PG_ALM_CORE_RESTART: return now < restart_clear_ns;
    }
    return 0;
}

static void on_tick(uint64_t expected_ns)
{
    uint64_t now = pg_now_ns();
    uint32_t jit = now > expected_ns ? (uint32_t)((now - expected_ns) / 1000) : 0;

    S->ticks++;
    S->jit_last_us = jit;
    if (jit > S->jit_max_us) S->jit_max_us = jit;
    if (jit > PG_DEADLINE_US) S->deadline_misses++;
    static const uint32_t edges[7] = { 10, 25, 50, 100, 250, 500, 1000 };
    int b = 7;
    for (int i = 0; i < 7; i++) if (jit < edges[i]) { b = i; break; }
    S->jit_hist[b]++;
    S->jit_ring[S->jit_idx % PG_JIT_RING] = jit;
    S->jit_idx++;

    /* Before the first sample, allow a 1 s acquisition grace period and
     * measure loss from core start, so boot does not cause a false alarm. */
    uint64_t ref = last_sample_ns ? last_sample_ns : S->core_start_ns + 1000000000ull - PG_SENSOR_TIMEOUT_NS;
    int sensor_ok = now < ref || (now - ref) < PG_SENSOR_TIMEOUT_NS;
    int have_data = last_sample_ns != 0;

    float hr = -1.0f;
    if (sensor_ok && B.rr_n >= 3) {
        float m = median_rr();
        if (m > 0) hr = 60000.0f / m;
        if (sensor_ok && last_quality && B.last_r_ns && now - B.last_r_ns > PG_ASYSTOLE_NS) hr = 0.0f;
    }
    float spo2 = sensor_ok ? spo2_avg : -1.0f;

    uint32_t active = S->active;
    for (size_t i = 0; i < NDEFS; i++) {
        uint32_t bit = DEFS[i].bit;
        int is_on = (active & bit) != 0;
        int c = cond_for(bit, is_on, hr, spo2, now, sensor_ok);
        if (c) {
            if (!RT[i].cond_since_ns) { RT[i].cond_since_ns = now; RT[i].cond_sample_ns = last_sample_t_ns; }
            if (!is_on && now - RT[i].cond_since_ns >= DEFS[i].persist_ns) {
                uint32_t lat;
                if (bit == PG_ALM_SENSOR_LOST) {
                    lat = (uint32_t)((now - ref) / 1000);
                    S->loss_detect_us = lat;
                } else if (bit == PG_ALM_CORE_RESTART) {
                    lat = (uint32_t)((now - S->core_start_ns) / 1000);
                } else {
                    /* evaluation latency: newest sample acquisition -> annunciation */
                    lat = (uint32_t)((now - last_sample_t_ns) / 1000);
                }
                active |= bit;
                push_event(bit, DEFS[i].prio, 1, lat);
            }
        } else {
            RT[i].cond_since_ns = 0;
            if (is_on) { active &= ~bit; push_event(bit, DEFS[i].prio, 0, 0); }
        }
    }
    /* Sensor loss masks physiological alarms that cannot be evaluated. */
    if (active & PG_ALM_SENSOR_LOST) {
        for (uint32_t m = PG_ALM_HR_HIGH; m <= PG_ALM_SPO2_CRIT; m <<= 1)
            if (active & m) { active &= ~m; push_event(m, PG_PRIO_MED, 0, 0); }
        B.rr_n = 0; B.last_r_ns = 0;
    }

    uint8_t top = PG_PRIO_NONE;
    for (size_t i = 0; i < NDEFS; i++)
        if ((active & DEFS[i].bit) && DEFS[i].prio > top) top = DEFS[i].prio;

    seq_begin();
    S->hr = hr;
    S->spo2 = spo2;
    S->active = active;
    S->top_prio = top;
    S->sensor_ok = (uint8_t)(sensor_ok && have_data);
    S->last_sample_ns = last_sample_ns;
    S->core_heartbeat_ns = now;
    seq_end();

    if (now >= trend_next_ns) {
        uint32_t n = S->trend_count;
        S->trend_hr[n % PG_TREND] = hr;
        S->trend_spo2[n % PG_TREND] = spo2;
        S->trend_count = n + 1;
        trend_next_ns = now + 1000000000ull;
    }
}

int main(void)
{
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    if (pg_set_prio(PG_PRIO_CORE) != 0)
        fprintf(stderr, "[core] note: running without RT priority\n");

    S = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 0, 1);
    if (!S || S->magic != PG_MAGIC) {
        fprintf(stderr, "[core] /pg_state missing - start via pg_supervisor\n");
        return 1;
    }

    uint64_t now = pg_now_ns();
    S->core_pid = (uint32_t)getpid();
    S->core_start_ns = now;
    S->core_boots++;
    /* Alarms are re-derived from live data; drop stale latches but keep the
     * event log, trends and timing evidence that live in shared memory. */
    S->active = 0;
    if (S->core_boots > 1) restart_clear_ns = now + 10000000000ull;
    trend_next_ns = now;

    pg_srv_t *srv = pg_srv_open(PG_TICK_NS);
    if (!srv) return 1;
    fprintf(stderr, "[core] pid %d boot #%u on %s\n", getpid(), S->core_boots, pg_platform_name());

    pg_sample_t smp;
    uint64_t expected;
    pid_t parent = getppid();
    while (!g_stop) {
        int ev = pg_srv_wait(srv, &smp, &expected);
        if (ev == PG_EV_SAMPLE) on_sample(&smp);
        else if (ev == PG_EV_TICK) { on_tick(expected); if ((S->ticks & 63) == 0 && getppid() != parent) break; }
        else if (ev == PG_EV_ERROR) break;
    }
    pg_srv_close(srv);
    return 0;
}
