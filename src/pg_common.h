/*
 * PulseGuard - fault-isolated bedside vital-signs monitor for QNX 8.0
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared contract between the PulseGuard processes.
 *
 *   pg_supervisor  creates all shared memory, spawns + restarts children
 *   pg_core        alarm engine; highest priority; sole writer of pg_state_t
 *   pg_sensor      acquisition (synthetic ECG/pleth/SpO2 at 250 Hz)
 *   pg_display     HTTP dashboard; lowest priority; maps core state READ-ONLY
 *   pg_stress      optional CPU load generator for the timing demo
 *
 * Shared memory segments (all created by the supervisor so they outlive any
 * single child crash):
 *   /pg_state  written only by pg_core     (display/supervisor map PROT_READ)
 *   /pg_sys    written only by supervisor  (process table, restart history)
 *   /pg_ctl    operator requests from the dashboard (scenario, kill, stress)
 *
 * Set PG_INSTANCE=<tag> in the environment to run an isolated instance with
 * suffixed shared memory / socket names.
 */
#ifndef PG_COMMON_H
#define PG_COMMON_H

#include <stdint.h>
#include <stdatomic.h>

#define PG_MAGIC            0x50475244u /* 'PGRD' */

#define PG_SAMPLE_HZ        250
#define PG_SAMPLE_NS        (1000000000ull / PG_SAMPLE_HZ)      /* 4 ms   */
#define PG_TICK_NS          10000000ull                         /* 10 ms  */
#define PG_SENSOR_TIMEOUT_NS 50000000ull                        /* 50 ms  */
#define PG_DEADLINE_US      2000u   /* a core tick later than this = miss */
#define PG_ASYSTOLE_NS      4000000000ull                       /* 4 s    */

#define PG_RING             8192u   /* power of two: ~32 s at 250 Hz      */
#define PG_TREND            600u    /* 10 min of 1 Hz trend               */
#define PG_JIT_RING         256u
#define PG_EVENTS           48u
#define PG_PROC_HIST        24u

#define PG_SHM_STATE        "/pg_state"
#define PG_SHM_SYS          "/pg_sys"
#define PG_SHM_CTL          "/pg_ctl"

#define PG_CORE_NAME        "pulseguard_core"           /* QNX name_attach */
#define PG_CORE_SOCK        "/tmp/pulseguard_core.sock" /* host shim       */

/* QNX priorities (1..255, higher wins). Unprivileged range is enough. */
#define PG_PRIO_CORE        50
#define PG_PRIO_SENSOR      45
#define PG_PRIO_SUPERVISOR  30
#define PG_PRIO_DISPLAY     10
#define PG_PRIO_STRESS      9

/* ---------------------------------------------------------------- sample */
typedef struct {
    uint32_t seq;        /* monotonically increasing per sensor boot      */
    uint32_t scenario;   /* scenario the sensor is currently simulating  */
    uint64_t t_ns;       /* CLOCK_MONOTONIC acquisition timestamp         */
    float    ecg_mv;     /* lead II, millivolts                           */
    float    pleth;      /* 0..1 plethysmograph                           */
    float    spo2;       /* oximeter-reported SpO2 %, <0 = no reading     */
    uint8_t  quality;    /* 1 = signal usable, 0 = probe off / poor       */
    uint8_t  _pad1[3];
    uint32_t sensor_pid;
} pg_sample_t;

#define PG_REAL_BIT 0x100u /* pg_sample_t.scenario bit: real MAX3010x hardware */

enum {
    PG_SCN_NORMAL = 0,
    PG_SCN_TACHY,
    PG_SCN_BRADY,
    PG_SCN_DESAT,
    PG_SCN_ASYSTOLE,
    PG_SCN_DROPOUT,
    PG_SCN_COUNT
};

/* ---------------------------------------------------------------- alarms */
enum { PG_PRIO_NONE = 0, PG_PRIO_LOW = 1, PG_PRIO_MED = 2, PG_PRIO_HIGH = 3 };

enum {
    PG_ALM_HR_HIGH      = 1u << 0,
    PG_ALM_HR_LOW       = 1u << 1,
    PG_ALM_ASYSTOLE     = 1u << 2,
    PG_ALM_SPO2_LOW     = 1u << 3,
    PG_ALM_SPO2_CRIT    = 1u << 4,
    PG_ALM_SENSOR_LOST  = 1u << 5,
    PG_ALM_CORE_RESTART = 1u << 6,
    PG_ALM_COUNT        = 7
};

typedef struct {
    uint64_t t_ns;
    uint32_t alarm;      /* single PG_ALM_* bit                          */
    uint8_t  prio;
    uint8_t  raised;     /* 1 = raised, 0 = cleared                      */
    uint16_t _pad;
    uint32_t latency_us; /* newest sample acquisition -> annunciation    */
} pg_event_t;

/* ---------------------------------------------------------- /pg_state */
typedef struct {
    uint32_t magic;
    _Atomic uint32_t core_pid;
    _Atomic uint64_t core_start_ns;
    _Atomic uint64_t core_heartbeat_ns;    /* updated every tick: watchdog */
    _Atomic uint32_t core_boots;

    /* Vitals snapshot, protected by seqlock (odd = write in progress). */
    _Atomic uint32_t seq;
    float    hr;                   /* <0 = not yet derived                */
    float    spo2;                 /* <0 = no reading                     */
    uint32_t active;               /* PG_ALM_* bitmask                    */
    uint8_t  top_prio;
    uint8_t  sensor_ok;
    uint8_t  quality;              /* 1 = usable signal, 0 = probe off    */
    uint8_t  _pad0;
    uint32_t scenario;             /* as reported by sensor               */
    uint64_t last_sample_ns;

    /* Timing evidence (atomic counters for lock-free reads) */
    _Atomic uint64_t ticks;
    _Atomic uint64_t deadline_misses;
    _Atomic uint32_t jit_max_us;
    _Atomic uint32_t jit_last_us;
    _Atomic uint32_t jit_hist[8];  /* <10,<25,<50,<100,<250,<500,<2k,>=2k us */
    _Atomic uint32_t jit_ring[PG_JIT_RING];
    _Atomic uint32_t jit_idx;
    _Atomic uint32_t lat_last_us;          /* sample acquisition -> core   */
    _Atomic uint32_t lat_max_us;
    _Atomic uint64_t lat_sum_us;
    _Atomic uint64_t lat_n;
    _Atomic uint32_t loss_detect_us;       /* last sensor-loss latency     */
    _Atomic uint64_t samples_rx;
    _Atomic uint64_t samples_gap;          /* missing sensor seq numbers   */

    pg_event_t events[PG_EVENTS];
    _Atomic uint32_t event_count;          /* total ever; release/acquire  */

    _Atomic uint32_t trend_count;
    float    trend_hr[PG_TREND];
    float    trend_spo2[PG_TREND];

    /* Waveform ring: written per sample, published via write_idx (release). */
    _Atomic uint64_t write_idx;
    float    ecg[PG_RING];
    float    pleth[PG_RING];
} pg_state_t;

/* ------------------------------------------------------------ /pg_sys */
enum { PG_P_CORE = 0, PG_P_SENSOR, PG_P_DISPLAY, PG_P_STRESS, PG_P_COUNT };

typedef struct { uint64_t t_ns; int32_t up; int32_t status; } pg_trans_t;

typedef struct {
    char     name[16];
    int32_t  pid;
    int32_t  prio;
    uint32_t restarts;
    uint8_t  alive;
    uint8_t  wanted;               /* supervisor should keep it running   */
    uint16_t _pad;
    uint64_t started_ns;
    int32_t  last_status;          /* raw wait status of last exit        */
    uint32_t hist_count;
    pg_trans_t hist[PG_PROC_HIST];
} pg_proc_t;

typedef struct {
    uint32_t magic;
    int32_t  supervisor_pid;
    uint64_t boot_ns;
    char     platform[48];
    char     sched[48];
    uint8_t  monitor_only;
    uint8_t  _pad_sys[3];
    _Atomic uint32_t seq;
    pg_proc_t procs[PG_P_COUNT];
} pg_sys_t;

/* ------------------------------------------------------------ /pg_ctl */
enum { PG_KILL_NONE = 0, PG_KILL_DISPLAY, PG_KILL_SENSOR, PG_KILL_CORE };

typedef struct {
    uint32_t magic;
    _Atomic uint32_t scenario;
    _Atomic uint32_t kill_seq;     /* bump to request a kill              */
    _Atomic uint32_t kill_target;
    _Atomic uint32_t stress_on;
    _Atomic uint64_t silence_until_ns;
    /* Chaos drill: the sensor switches to armed_scenario at armed_at_ns,
     * so a clinical event can be injected while the display is down. */
    _Atomic uint32_t armed_scenario;
    _Atomic uint64_t armed_at_ns;
    /* Fault drills hold the killed process down this long before the
     * supervisor restarts it (simulates a hung / slow-rebooting component). */
    _Atomic uint64_t hold_ms;
} pg_ctl_t;

/* -------------------------------------------------------------- helpers */
static inline const char *pg_alarm_name(uint32_t bit)
{
    switch (bit) {
    case PG_ALM_HR_HIGH:      return "TACHYCARDIA";
    case PG_ALM_HR_LOW:       return "BRADYCARDIA";
    case PG_ALM_ASYSTOLE:     return "ASYSTOLE";
    case PG_ALM_SPO2_LOW:     return "SpO2 LOW";
    case PG_ALM_SPO2_CRIT:    return "SpO2 CRITICAL";
    case PG_ALM_SENSOR_LOST:  return "SENSOR SIGNAL LOST";
    case PG_ALM_CORE_RESTART: return "ALARM CORE RESTARTED";
    default:                  return "UNKNOWN";
    }
}

static inline const char *pg_scenario_name(uint32_t s)
{
    static const char *n[PG_SCN_COUNT] = {
        "normal", "tachycardia", "bradycardia", "desaturation", "asystole", "dropout"
    };
    return s < PG_SCN_COUNT ? n[s] : "unknown";
}

#endif /* PG_COMMON_H */
