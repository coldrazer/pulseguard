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
} alarm_rt_t;
static alarm_rt_t RT[NDEFS];

/* -------------------------------------------------------- beat detection */
static struct {
    float    prev, prev2;
    float    thresh;          /* adaptive: fraction of recent R amplitude */
    float    peak_env;
    uint64_t last_r_ns;
    uint64_t no_beat_since_ns;/* start of uninterrupted good signal w/o beat */
    uint64_t refractory_until;
    float    rr_ms[8];
    int      rr_n, rr_i;
} B;

static float spo2_avg = -1.0f;
static uint64_t spo2_last_ns;
static uint64_t last_sample_ns, last_sample_t_ns;
static uint32_t last_scenario;
static uint32_t cur_active;
static int last_quality = 1;
static uint32_t last_seq;
static uint64_t core_start_ns;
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
    uint32_t n = atomic_load_explicit(&S->event_count, memory_order_relaxed);
    pg_event_t *e = &S->events[n % PG_EVENTS];
    e->t_ns = pg_now_ns();
    e->alarm = bit;
    e->prio = prio;
    e->raised = (uint8_t)raised;
    e->latency_us = lat_us;
    atomic_store_explicit(&S->event_count, n + 1, memory_order_release);
    fprintf(stderr, "[core] %s %s (latency %u us)\n",
            raised ? "RAISE" : "clear", pg_alarm_name(bit), lat_us);
}

static void seq_begin(void) { atomic_fetch_add_explicit(&S->seq, 1, memory_order_acq_rel); }
static void seq_end(void)   { atomic_fetch_add_explicit(&S->seq, 1, memory_order_release); }

/* ---------------------------------------------------------- per sample */
static void on_sample(const pg_sample_t *s)
{
    uint64_t now = pg_now_ns();

    if (last_seq && s->seq > last_seq + 1)
        atomic_fetch_add_explicit(&S->samples_gap, (uint64_t)(s->seq - last_seq - 1), memory_order_relaxed);
    last_seq = s->seq;
    atomic_fetch_add_explicit(&S->samples_rx, 1, memory_order_relaxed);

    uint32_t lat = now > s->t_ns ? (uint32_t)((now - s->t_ns) / 1000) : 0;
    atomic_store_explicit(&S->lat_last_us, lat, memory_order_relaxed);
    if (lat > atomic_load_explicit(&S->lat_max_us, memory_order_relaxed))
        atomic_store_explicit(&S->lat_max_us, lat, memory_order_relaxed);
    atomic_fetch_add_explicit(&S->lat_sum_us, (uint64_t)lat, memory_order_relaxed);
    atomic_fetch_add_explicit(&S->lat_n, 1, memory_order_relaxed);

    /* waveform ring (single writer; publish with release) */
    uint64_t w = atomic_load_explicit(&S->write_idx, memory_order_relaxed);
    S->ecg[w & (PG_RING - 1)] = s->ecg_mv;
    S->pleth[w & (PG_RING - 1)] = s->pleth;
    atomic_store_explicit(&S->write_idx, w + 1, memory_order_release);

    /* R-peak: local max above smooth adaptive floor, 220 ms refractory */
    uint64_t t = s->t_ns > PG_SAMPLE_NS ? s->t_ns - PG_SAMPLE_NS : s->t_ns;
    float x = s->ecg_mv;
    B.peak_env *= 0.9995f;
    float floor_th = (s->scenario & PG_REAL_BIT) ? 0.12f : 0.35f;
    B.thresh = 0.55f * B.peak_env;
    if (B.thresh < floor_th) B.thresh = floor_th;

    if (s->quality) {
        if (!B.no_beat_since_ns) B.no_beat_since_ns = t;
        if (B.prev > B.prev2 && B.prev >= x && B.prev > B.thresh && t >= B.refractory_until) {
            if (B.prev > B.peak_env) B.peak_env = B.prev;
            if (B.last_r_ns && t > B.last_r_ns) {
                float rr = (float)(t - B.last_r_ns) / 1e6f;
                if (rr > 250.0f && rr < 2500.0f) {
                    B.rr_ms[B.rr_i] = rr;
                    B.rr_i = (B.rr_i + 1) % 8;
                    if (B.rr_n < 8) B.rr_n++;
                }
            }
            B.last_r_ns = t;
            B.no_beat_since_ns = t;
            B.refractory_until = t + 220000000ull;
        }
    } else {
        B.rr_n = 0;
        B.last_r_ns = 0;
        B.no_beat_since_ns = 0;
    }
    B.prev2 = B.prev;
    B.prev = x;

    if (s->spo2 >= 0) {
        spo2_avg = spo2_avg < 0 ? s->spo2 : spo2_avg + 0.02f * (s->spo2 - spo2_avg);
        spo2_last_ns = now;
    } else if (spo2_last_ns && now > spo2_last_ns && now - spo2_last_ns > 1500000000ull) {
        spo2_avg = -1.0f;
    }

    last_sample_ns = now;
    last_sample_t_ns = s->t_ns;
    last_scenario = s->scenario;
    last_quality = s->quality;
}

/* -------------------------------------------------------------- per tick */
static int cond_for(uint32_t bit, int active, float hr, float spo2,
                    uint64_t now, int sensor_ok, int asystole_cond)
{
    switch (bit) {
    case PG_ALM_SENSOR_LOST: return !sensor_ok;
    case PG_ALM_ASYSTOLE:    return asystole_cond;
    case PG_ALM_HR_HIGH:     return sensor_ok && hr > 0 && (active ? hr > 115 : hr > 120);
    case PG_ALM_HR_LOW:      return sensor_ok && hr > 0 && (active ? hr < 55 : hr < 50);
    case PG_ALM_SPO2_LOW:    return sensor_ok && spo2 > 0 && (active ? spo2 < 92 : spo2 < 90);
    case PG_ALM_SPO2_CRIT:   return sensor_ok && spo2 > 0 && (active ? spo2 < 87 : spo2 < 85);
    case PG_ALM_CORE_RESTART:return now < restart_clear_ns;
    }
    return 0;
}

static void on_tick(uint64_t expected_ns)
{
    uint64_t now = pg_now_ns();
    uint32_t jit = now > expected_ns ? (uint32_t)((now - expected_ns) / 1000) : 0;

    atomic_fetch_add_explicit(&S->ticks, 1, memory_order_relaxed);
    atomic_store_explicit(&S->jit_last_us, jit, memory_order_relaxed);
    if (jit > atomic_load_explicit(&S->jit_max_us, memory_order_relaxed))
        atomic_store_explicit(&S->jit_max_us, jit, memory_order_relaxed);
    if (jit >= PG_DEADLINE_US)
        atomic_fetch_add_explicit(&S->deadline_misses, 1, memory_order_relaxed);
    static const uint32_t edges[7] = { 10, 25, 50, 100, 250, 500, PG_DEADLINE_US };
    int b = 7;
    for (int i = 0; i < 7; i++) if (jit < edges[i]) { b = i; break; }
    atomic_fetch_add_explicit(&S->jit_hist[b], 1, memory_order_relaxed);
    uint32_t jidx = atomic_load_explicit(&S->jit_idx, memory_order_relaxed);
    atomic_store_explicit(&S->jit_ring[jidx % PG_JIT_RING], jit, memory_order_relaxed);
    atomic_store_explicit(&S->jit_idx, jidx + 1, memory_order_release);

    /* Before the first sample, allow a 1 s acquisition grace period and
     * measure loss from core start, so boot does not cause a false alarm. */
    uint64_t ref = last_sample_ns ? last_sample_ns : core_start_ns + 1000000000ull - PG_SENSOR_TIMEOUT_NS;
    int sensor_ok = now < ref || (now - ref) < PG_SENSOR_TIMEOUT_NS;
    int have_data = last_sample_ns != 0;

    /* Asystole also triggers when good samples arrive with no beat for >4 s
     * even if no prior beat was observed (e.g. after core restart or dropout). */
    uint64_t beat_ref = B.last_r_ns ? B.last_r_ns : B.no_beat_since_ns;
    int asystole_cond = sensor_ok && have_data && last_quality && beat_ref &&
                        now > beat_ref && (now - beat_ref) > PG_ASYSTOLE_NS;

    float hr = -1.0f;
    if (asystole_cond) {
        hr = 0.0f;
    } else if (sensor_ok && last_quality && B.rr_n >= 3) {
        float m = median_rr();
        if (m > 0.0f) hr = 60000.0f / m;
    }
    float spo2 = sensor_ok ? spo2_avg : -1.0f;

    uint32_t active = cur_active;
    for (size_t i = 0; i < NDEFS; i++) {
        uint32_t bit = DEFS[i].bit;
        int is_on = (active & bit) != 0;
        int c = cond_for(bit, is_on, hr, spo2, now, sensor_ok, asystole_cond);
        if (c) {
            if (!RT[i].cond_since_ns) RT[i].cond_since_ns = now;
            if (!is_on && now >= RT[i].cond_since_ns &&
                now - RT[i].cond_since_ns >= DEFS[i].persist_ns) {
                uint32_t lat;
                if (bit == PG_ALM_SENSOR_LOST) {
                    lat = now > ref ? (uint32_t)((now - ref) / 1000) : 0;
                    atomic_store_explicit(&S->loss_detect_us, lat, memory_order_relaxed);
                } else if (bit == PG_ALM_CORE_RESTART) {
                    lat = now > core_start_ns ? (uint32_t)((now - core_start_ns) / 1000) : 0;
                } else {
                    /* evaluation latency: newest sample acquisition -> annunciation */
                    lat = (last_sample_t_ns && now > last_sample_t_ns)
                          ? (uint32_t)((now - last_sample_t_ns) / 1000) : 0;
                }
                active |= bit;
                push_event(bit, DEFS[i].prio, 1, lat);
            }
        } else {
            RT[i].cond_since_ns = 0;
            if (is_on) { active &= ~bit; push_event(bit, DEFS[i].prio, 0, 0); }
        }
    }
    /* On sensor loss, clear beat-detector history; physiological alarms were
     * already cleared above with their true priorities because sensor_ok==0. */
    if (active & PG_ALM_SENSOR_LOST) {
        B.rr_n = 0;
        B.last_r_ns = 0;
        B.no_beat_since_ns = 0;
    }
    cur_active = active;

    uint8_t top = PG_PRIO_NONE;
    for (size_t i = 0; i < NDEFS; i++)
        if ((active & DEFS[i].bit) && DEFS[i].prio > top) top = DEFS[i].prio;

    seq_begin();
    S->hr = hr;
    S->spo2 = spo2;
    S->active = active;
    S->top_prio = top;
    S->sensor_ok = (uint8_t)(sensor_ok && have_data);
    S->quality = (uint8_t)(sensor_ok && have_data && last_quality);
    S->scenario = last_scenario;
    S->last_sample_ns = last_sample_ns;
    seq_end();
    atomic_store_explicit(&S->core_heartbeat_ns, now, memory_order_release);

    if (now >= trend_next_ns) {
        uint32_t n = atomic_load_explicit(&S->trend_count, memory_order_relaxed);
        S->trend_hr[n % PG_TREND] = hr;
        S->trend_spo2[n % PG_TREND] = spo2;
        atomic_store_explicit(&S->trend_count, n + 1, memory_order_release);
        trend_next_ns = now + 1000000000ull;
    }
}

int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    if (pg_set_prio(PG_PRIO_CORE) != 0)
        fprintf(stderr, "[core] note: running without RT priority\n");

    S = pg_shm_map(PG_SHM_STATE, sizeof(pg_state_t), 0, 1);
    if (!S || S->magic != PG_MAGIC) {
        fprintf(stderr, "[core] /pg_state missing - start via pg_supervisor\n");
        return 1;
    }
    pg_sys_t *Y = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 0, 0);
    pid_t sup_pid = (Y && Y->magic == PG_MAGIC && Y->supervisor_pid > 1)
                    ? (pid_t)Y->supervisor_pid : getppid();

    /* Recover seqlock parity if a prior pg_core was SIGKILLed mid-write. */
    uint32_t cur_seq = atomic_load_explicit(&S->seq, memory_order_relaxed);
    if (cur_seq & 1u)
        atomic_store_explicit(&S->seq, cur_seq + 1u, memory_order_release);

    uint64_t now = pg_now_ns();
    core_start_ns = now;
    atomic_store_explicit(&S->core_pid, (uint32_t)getpid(), memory_order_release);
    atomic_store_explicit(&S->core_start_ns, now, memory_order_release);
    uint32_t boots = atomic_fetch_add_explicit(&S->core_boots, 1, memory_order_acq_rel) + 1;

    /* Alarms are re-derived from live data; drop stale latches inside the
     * seqlock while preserving event log, trends and timing evidence in shm. */
    cur_active = 0;
    seq_begin();
    S->hr = -1.0f;
    S->spo2 = -1.0f;
    S->active = 0;
    S->top_prio = PG_PRIO_NONE;
    S->sensor_ok = 0;
    S->quality = 0;
    seq_end();
    atomic_store_explicit(&S->core_heartbeat_ns, now, memory_order_release);

    if (boots > 1) restart_clear_ns = now + 10000000000ull;
    trend_next_ns = now;

    pg_srv_t *srv = pg_srv_open(PG_TICK_NS);
    if (!srv) return 1;
    fprintf(stderr, "[core] pid %d boot #%u on %s\n", getpid(), boots, pg_platform_name());

    pg_sample_t smp;
    uint64_t expected;
    while (!g_stop) {
        int ev = pg_srv_wait(srv, &smp, &expected);
        if (ev == PG_EV_SAMPLE) on_sample(&smp);
        else if (ev == PG_EV_TICK) {
            on_tick(expected);
            if ((atomic_load_explicit(&S->ticks, memory_order_relaxed) & 63) == 0 &&
                getppid() != sup_pid)
                break;
        } else if (ev == PG_EV_INTR) {
            continue;
        } else if (ev == PG_EV_ERROR) {
            break;
        }
    }
    pg_srv_close(srv);
    if (Y) pg_shm_unmap(Y, sizeof(pg_sys_t));
    return 0;
}
