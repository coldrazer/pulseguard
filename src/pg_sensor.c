/*
 * pg_sensor - acquisition process.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Two acquisition front ends, selected at startup:
 *
 *   1. MAX30102 pulse oximeter over I2C (default when the bus is reachable).
 *      Linux:   i2c-dev (ioctl I2C_SLAVE), e.g. /dev/i2c-1 on a Raspberry Pi.
 *      QNX:     devctl(DCMD_I2C_SEND / DCMD_I2C_SENDRECV) against the I2C
 *               resource manager (e.g. /dev/i2c1), per the QNX I2C framework.
 *      The FIFO is polled at the 250 Hz loop; each new FIFO sample updates
 *      a small filter bank:
 *
 *        - DC removal (EMA, tau ~0.6 s) and short-term RMS on RED and IR
 *        - IR pulsatile waveform -> the "ECG" lane for the alarm core, whose
 *          existing peak detector turns it into heart rate
 *        - RED pulsatile waveform -> the PLETH lane
 *        - SpO2 by ratio-of-ratios: R = (ACred/DCred)/(ACir/DCir),
 *          SpO2 ~= 110 - 25*R, smoothed over ~3 s
 *        - a signal-quality gate (finger off / motion) that marks samples
 *          "no reading" instead of letting the core raise false alarms
 *
 *      The sensor marks real-hardware samples with scenario bit 0x100 so the
 *      dashboard relabels the traces (IR / RED PPG instead of ECG / PLETH).
 *
 *   2. The synthetic model (sum-of-Gaussians PQRST + pleth), used when no
 *      MAX30102 is found or when started with --sim. acquire() is the
 *      single function to keep when wiring some other front end.
 *
 * Clinical scenarios (tachycardia, desaturation, ...) are injectable only in
 * simulator mode; on real hardware only "dropout" (probe off) is honored.
 */
#define _GNU_SOURCE
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include "pg_common.h"
#include "pg_platform.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PG_I2C_ADDR_DEFAULT 0x57

static volatile sig_atomic_t g_stop;
static void on_term(int s) { (void)s; g_stop = 1; }

/* xorshift - deterministic, cheap, no libc rand() locking */
static uint32_t rng = 0x9E3779B9u;
static float frand(void)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return (float)(rng & 0xFFFFFF) / (float)0xFFFFFF;
}
static float nrand(void) { return (frand() + frand() + frand() - 1.5f) * 0.8f; }

/* ===================================================================== */
/*                        I2C transports                                 */
/* ===================================================================== */

#if defined(__linux__)
#include <sys/ioctl.h>
#include <linux/i2c-dev.h>

static int i2c_open_bus(const char *path, uint8_t addr)
{
    int fd = open(path, O_RDWR);
    if (fd < 0) return -1;
    if (ioctl(fd, I2C_SLAVE, addr) < 0) { close(fd); return -1; }
    return fd;
}

static int wr_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
    (void)addr;
    uint8_t b[2] = { reg, val };
    return write(fd, b, 2) == 2 ? 0 : -1;
}

static int rd_regs(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, int n)
{
    (void)addr;
    if (n <= 0) return -1;
    if (write(fd, &reg, 1) != 1) return -1;
    return read(fd, buf, (size_t)n) == n ? 0 : -1;
}

#elif defined(__QNXNTO__)
/*
 * QNX I2C resource manager, per the QNX I2C framework documentation:
 *   devctl(fd, DCMD_I2C_SEND,     i2c_send_t     + data, ...)
 *   devctl(fd, DCMD_I2C_SENDRECV, i2c_sendrecv_t + buffer, ...)
 * Register reads execute atomically as a single combined repeated-start
 * SENDRECV transaction with I2C_ADDRFMT_7BIT addressing.
 *
 * NOTE: header names/fields follow <hw/i2c.h> in SDP 8.0; if your BSP's
 * I2C resource manager differs (device name, address encoding), this is
 * the only place to touch.
 */
#include <devctl.h>
#include <hw/i2c.h>

static int i2c_open_bus(const char *path, uint8_t addr)
{
    (void)addr;
    return open(path, O_RDWR);
}

static int wr_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
    struct { i2c_send_t h; uint8_t b[2]; } m;
    memset(&m, 0, sizeof m);
    m.h.slave.addr = addr;
    m.h.slave.fmt = I2C_ADDRFMT_7BIT;
    m.h.len = 2;
    m.h.stop = 1;
    m.b[0] = reg;
    m.b[1] = val;
    return devctl(fd, DCMD_I2C_SEND, &m, sizeof m.h + 2, NULL) == EOK ? 0 : -1;
}

static int rd_regs(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, int n)
{
    if (n <= 0 || n > 32) return -1;
    struct { i2c_sendrecv_t h; uint8_t buf[32]; } sr;
    memset(&sr, 0, sizeof sr);
    sr.h.slave.addr = addr;
    sr.h.slave.fmt = I2C_ADDRFMT_7BIT;
    sr.h.send_len = 1;
    sr.h.recv_len = (uint32_t)n;
    sr.h.stop = 1;
    sr.buf[0] = reg;
    size_t pay = (size_t)n;
    if (devctl(fd, DCMD_I2C_SENDRECV, &sr, sizeof sr.h + pay, NULL) != EOK) return -1;
    memcpy(buf, sr.buf, pay);
    return 0;
}

#else  /* macOS: no user-space I2C; simulator only */

static int i2c_open_bus(const char *path, uint8_t addr)
{
    (void)path; (void)addr;
    return -1;
}
static int wr_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{ (void)fd; (void)addr; (void)reg; (void)val; return -1; }
static int rd_regs(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, int n)
{ (void)fd; (void)addr; (void)reg; (void)buf; (void)n; return -1; }

#endif

/* ===================================================================== */
/*                        MAX30102 front end                             */
/* ===================================================================== */

#define MAX_REG_MODE      0x09
#define MAX_REG_SPO2CONF  0x0A
#define MAX_REG_LEDP1     0x0C
#define MAX_REG_LEDP2     0x0D
#define MAX_REG_PARTID    0xFF
#define MAX_FIFO_PTR      0x04      /* read 3 bytes: wr, ovf, rd */
#define MAX_FIFO_DATA     0x07

#define MAX_FS            262143.0  /* 18-bit full scale */

/* register values: no sample averaging, rollover on,
 * ADC 4096 nA (01), 200 Hz (010), 411 us pulse width / 18-bit (11) = 0x2B */
#define MAX_FIFOCONF_VAL  0x10
#define MAX_SPO2CONF_VAL  0x2B
#define MAX_LED_AMP       0x1F      /* ~6.2 mA per LED; raise if signal is weak */
#define MAX_MODE_SPO2     0x03

static int max30102_init(int fd, uint8_t addr, uint8_t *part_id)
{
    if (wr_reg(fd, addr, MAX_REG_MODE, 0x40) != 0) return -1;   /* reset */
    pg_sleep_until(pg_now_ns() + 100000000ull);

    uint8_t mode = 0xFF;
    for (int i = 0; i < 50; i++) {
        if (rd_regs(fd, addr, MAX_REG_MODE, &mode, 1) != 0) return -1;
        if (mode == 0) break;
        pg_sleep_until(pg_now_ns() + 10000000ull);
    }
    if (mode != 0) return -1;

    /* MAX30101 / MAX30102 / MAX30105 all report part id 0x15. */
    if (rd_regs(fd, addr, MAX_REG_PARTID, part_id, 1) != 0) return -1;
    if (*part_id != 0x15) return -1;

    if (wr_reg(fd, addr, 0x08, MAX_FIFOCONF_VAL) != 0) return -1;
    if (wr_reg(fd, addr, MAX_REG_SPO2CONF, MAX_SPO2CONF_VAL) != 0) return -1;
    if (wr_reg(fd, addr, MAX_REG_LEDP1, MAX_LED_AMP) != 0) return -1;
    if (wr_reg(fd, addr, MAX_REG_LEDP2, MAX_LED_AMP) != 0) return -1;
    if (wr_reg(fd, addr, MAX_REG_MODE, MAX_MODE_SPO2) != 0) return -1;
    if (wr_reg(fd, addr, 0x04, 0) != 0 || wr_reg(fd, addr, 0x05, 0) != 0 ||
        wr_reg(fd, addr, 0x06, 0) != 0) return -1;

    pg_sleep_until(pg_now_ns() + 300000000ull);   /* LED + optics warm-up */
    return 0;
}

typedef struct { double dc, s2; int inited; } dcam_t;

static void dcam_update(dcam_t *f, double x, double a)
{
    if (!f->inited) { f->dc = x; f->s2 = 0.0; f->inited = 1; return; }
    f->dc += (x - f->dc) * a;
    double ac = x - f->dc;
    f->s2 += (ac * ac - f->s2) * a;
}

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

typedef struct {
    dcam_t ir, red;
    double r_smooth;      /* smoothed ratio-of-ratios              */
    int    r_inited;
    uint64_t bad_since_ns;/* 0 = quality currently good            */
    uint64_t boot_ns;
    uint32_t fifo_ovf;
    float  ecg_mv, pleth, spo2;
    int    quality;
} maxproc_t;

static void max_process(maxproc_t *P, uint32_t red, uint32_t ir)
{
    const double dt = 1.0 / 200.0;      /* device configured at 200 Hz */
    double xir = (double)ir, xrd = (double)red;

    dcam_update(&P->ir, xir, 1.0 - exp(-dt / 0.6));
    dcam_update(&P->red, xrd, 1.0 - exp(-dt / 0.6));

    double ac_ir = xir - P->ir.dc, ac_rd = xrd - P->red.dc;
    double rms_ir = sqrt(P->ir.s2 > 0 ? P->ir.s2 : 0.0);
    double rms_rd = sqrt(P->red.s2 > 0 ? P->red.s2 : 0.0);

    /* IR drives the alarm core's peak detector (heart rate). */
    double p_ir = P->ir.dc > 1.0 ? ac_ir / P->ir.dc : 0.0;
    P->ecg_mv = (float)clampd(p_ir * 40.0, -0.4, 2.5);
    P->pleth = (float)clampd(0.55 + (P->red.dc > 1.0 ? ac_rd / P->red.dc : 0.0) * 35.0, 0.02, 1.05);

    /* Quality gate: probe off reads near zero; motion inflates AC. */
    int good = P->ir.dc > 15000.0 && P->red.dc > 1000.0 &&
               rms_ir > 20.0 && rms_ir / P->ir.dc < 0.20;
    if (good && P->red.dc > 1.0 && P->ir.dc > 1.0) {
        double r = (rms_rd / P->red.dc) / (rms_ir / P->ir.dc);
        if (!P->r_inited) { P->r_smooth = r; P->r_inited = 1; }
        else P->r_smooth += (r - P->r_smooth) * (1.0 - exp(-dt / 3.0));
        P->bad_since_ns = 0;
    } else if (!P->bad_since_ns) {
        P->bad_since_ns = pg_now_ns();
    }
    P->quality = good ? 1 : 0;

    if (good && P->boot_ns && pg_now_ns() - P->boot_ns > 3000000000ull) {
        double spo2 = clampd(110.0 - 25.0 * P->r_smooth, 70.0, 100.0);
        P->spo2 = (float)spo2;
    } else if (!good && P->bad_since_ns &&
               pg_now_ns() - P->bad_since_ns > 1500000000ull) {
        P->spo2 = -1.0f;                /* no reading: probe off / bad signal */
    }
}

/* Returns 0 on success; fills the latest processed outputs. */
static int max_drain(int fd, uint8_t addr, maxproc_t *P)
{
    uint8_t p3[3];
    if (rd_regs(fd, addr, MAX_FIFO_PTR, p3, 3) != 0) return -1;
    int avail = ((int)p3[0] - (int)p3[2]) & 0x1F;
    if (p3[1]) {
        P->fifo_ovf += p3[1];
        if (avail == 0) avail = 32;     /* full FIFO: wr==rd with overflow */
    }
    if (avail > 8) avail = 8;           /* bound per-tick work */
    for (int i = 0; i < avail; i++) {
        uint8_t d[6];
        if (rd_regs(fd, addr, MAX_FIFO_DATA, d, 6) != 0) return -1;
        uint32_t red = ((uint32_t)d[0] << 16 | (uint32_t)d[1] << 8 | d[2]) & 0x3FFFF;
        uint32_t ir  = ((uint32_t)d[3] << 16 | (uint32_t)d[4] << 8 | d[5]) & 0x3FFFF;
        max_process(P, red, ir);
    }
    return 0;
}

/* ===================================================================== */
/*                        Simulator front end                            */
/* ===================================================================== */

typedef struct {
    double phase;          /* 0..1 position within current beat          */
    double rr_s;           /* current beat length                        */
    double t;              /* seconds since start                        */
    float  spo2;           /* oximeter value with slow dynamics          */
    float  hr_target;
    float  spo2_target;
} model_t;

/* One Gaussian wave of the PQRST complex: amplitude, centre, width (phase units) */
static const float W[5][3] = {
    {  0.12f, 0.18f, 0.025f },  /* P */
    { -0.10f, 0.285f, 0.009f }, /* Q */
    {  1.15f, 0.30f, 0.011f },  /* R */
    { -0.22f, 0.318f, 0.010f }, /* S */
    {  0.28f, 0.52f, 0.045f },  /* T */
};

static void targets(uint32_t scn, model_t *m)
{
    switch (scn) {
    case PG_SCN_TACHY:    m->hr_target = 148; m->spo2_target = 96; break;
    case PG_SCN_BRADY:    m->hr_target = 36;  m->spo2_target = 95; break;
    case PG_SCN_DESAT:    m->hr_target = 96;  m->spo2_target = 81; break;
    case PG_SCN_ASYSTOLE: m->hr_target = 0;   m->spo2_target = -1; break;
    default:              m->hr_target = 72;  m->spo2_target = 98; break;
    }
}

static void acquire(model_t *m, uint32_t scn, double dt, pg_sample_t *s)
{
    targets(scn, m);
    m->t += dt;

    float ecg = 0.0f, pleth = 0.0f;
    if (scn != PG_SCN_ASYSTOLE) {
        m->phase += dt / m->rr_s;
        if (m->phase >= 1.0) {
            m->phase -= 1.0;
            double rr = 60.0 / m->hr_target;
            rr *= 1.0 + 0.035 * sin(2 * M_PI * m->t / 4.2) + 0.02 * nrand(); /* RSA + HRV */
            m->rr_s = rr;
        }
        float ph = (float)m->phase;
        float scale = (float)(0.85 / (m->rr_s < 0.85 ? 0.85 : m->rr_s));
        for (int i = 0; i < 5; i++) {
            float c = W[i][1], w = W[i][2];
            if (i == 4) { c = 0.30f + (W[4][1] - 0.30f) * (float)(m->rr_s / 0.85); w *= (float)(m->rr_s / 0.85); }
            float d = (ph - c) * (i == 4 ? 1.0f : scale);
            ecg += W[i][0] * expf(-(d * d) / (2 * w * w));
        }
        float pp = ph - 0.42f;
        if (pp < 0) pp += 1.0f;
        pleth = 0.85f * expf(-powf((pp - 0.16f) / 0.09f, 2)) +
                0.30f * expf(-powf((pp - 0.42f) / 0.10f, 2));
        pleth = 0.08f + pleth;
    }
    ecg += 0.04f * (float)sin(2 * M_PI * m->t / 7.0);   /* baseline wander */
    ecg += 0.012f * nrand();                             /* muscle noise    */
    pleth += 0.006f * nrand();

    if (m->spo2_target < 0) {
        m->spo2 = -1.0f;
    } else if (m->spo2 < 0) {
        m->spo2 = m->spo2_target;       /* resume cleanly from no-reading sentinel */
    } else {
        float d = m->spo2_target - m->spo2;
        float step = (float)((scn == PG_SCN_DESAT ? 7.0 : 3.0) * dt);
        m->spo2 += d > step ? step : (d < -step ? -step : d);
    }

    s->ecg_mv = ecg;
    s->pleth = pleth;
    s->spo2 = m->spo2 < 0 ? -1.0f : m->spo2 + 0.15f * nrand();
    s->quality = 1;
}

/* ===================================================================== */

int main(int argc, char **argv)
{
    int force_sim = 0;
    const char *bus = NULL;
    long addr = PG_I2C_ADDR_DEFAULT;
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--sim")) force_sim = 1;
        else if (!strncmp(argv[a], "--i2c=", 6)) bus = argv[a] + 6;
        else if (!strncmp(argv[a], "--addr=", 7)) {
            char *end = NULL;
            addr = strtol(argv[a] + 7, &end, 0);
            if (!end || *end != '\0' || addr < 0x08 || addr > 0x77) {
                fprintf(stderr, "[sensor] invalid I2C 7-bit address: %s\n", argv[a] + 7);
                return 2;
            }
        }
        else { fprintf(stderr, "usage: pg_sensor [--sim] [--i2c=/dev/i2c-1] [--addr=0x57]\n"); return 2; }
    }
#if defined(__linux__)
    if (!bus) bus = getenv("PG_I2C_BUS");
    if (!bus) bus = "/dev/i2c-1";
#elif defined(__QNXNTO__)
    if (!bus) bus = getenv("PG_I2C_BUS");
    if (!bus) bus = "/dev/i2c1";
#else
    if (!bus) bus = "(none on this platform)";
#endif

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (pg_set_prio(PG_PRIO_SENSOR) != 0)
        fprintf(stderr, "[sensor] note: running without RT priority\n");

    pg_ctl_t *ctl = pg_shm_map(PG_SHM_CTL, sizeof(pg_ctl_t), 0, 1);
    if (!ctl) { perror("[sensor] map /pg_ctl"); return 1; }
    pg_sys_t *sys = pg_shm_map(PG_SHM_SYS, sizeof(pg_sys_t), 0, 0);
    pid_t sup_pid = (sys && sys->magic == PG_MAGIC && sys->supervisor_pid > 1)
                    ? (pid_t)sys->supervisor_pid : getppid();

    /* Try real hardware first, fall back to the simulator. */
    int fd = -1, real = 0;
    uint8_t part = 0;
    if (!force_sim) {
        fd = i2c_open_bus(bus, (uint8_t)addr);
        if (fd >= 0) {
            if (max30102_init(fd, (uint8_t)addr, &part) == 0) real = 1;
            else { close(fd); fd = -1; }
        }
    }
    if (real)
        fprintf(stderr, "[sensor] MAX3010x (part 0x%02x) on %s addr 0x%02lx - REAL acquisition\n",
                part, bus, addr);
    else
        fprintf(stderr, "[sensor] no MAX30102 on %s%s - running SIMULATOR (%s)\n", bus,
                force_sim ? " (--sim)" : "", pg_platform_name());

    rng ^= (uint32_t)getpid() * 2654435761u;
    model_t m = { .phase = 0.0, .rr_s = 60.0 / 72.0, .spo2 = 98.0f };
    maxproc_t P;
    memset(&P, 0, sizeof P);
    P.spo2 = -1.0f;          /* no reading until the quality gate warms up */

    pg_sample_t s;
    memset(&s, 0, sizeof s);
    s.sensor_pid = (uint32_t)getpid();

    pg_cli_t *cli = NULL;
    uint64_t next = pg_now_ns();
    uint32_t seq = 0, loop_ticks = 0;
    const double dt = 1.0 / PG_SAMPLE_HZ;
    uint32_t last_scn_real = 0xFFFFFFFFu;
    uint64_t i2c_retry_ns = 0;

    fprintf(stderr, "[sensor] pid %d acquiring at %d Hz\n", getpid(), PG_SAMPLE_HZ);

    while (!g_stop) {
        next += PG_SAMPLE_NS;
        pg_sleep_until(next);
        uint64_t now_loop = pg_now_ns();
        if (now_loop > next + 4 * PG_SAMPLE_NS) next = now_loop; /* avoid burst */
        if ((++loop_ticks & 255) == 0 && getppid() != sup_pid) break;  /* supervisor gone */

        /* armed scenario (fault drill) */
        uint64_t at = atomic_load(&ctl->armed_at_ns);
        if (at && now_loop >= at) {
            atomic_store(&ctl->scenario, atomic_load(&ctl->armed_scenario));
            atomic_store(&ctl->armed_at_ns, 0);
        }
        uint32_t scn = atomic_load(&ctl->scenario);

        /* Real sensor: honor only DROPOUT (probe off); the other scenarios
         * are synthetic physiology and are ignored, with a note. */
        uint32_t base = scn & 0xFFu;
        if (real) {
            if (base != last_scn_real && base != PG_SCN_NORMAL && base != PG_SCN_DROPOUT) {
                fprintf(stderr, "[sensor] scenario '%s' needs the simulator - ignored on real hardware\n",
                        pg_scenario_name(base));
                last_scn_real = base;
            }
            if (base == PG_SCN_DROPOUT)
                continue;                    /* probe off: emit nothing */
            if (fd < 0) {
                /* Hardware faulted: stay silent (so core raises SENSOR SIGNAL
                 * LOST) and periodically retry re-initializing the sensor. */
                if (now_loop >= i2c_retry_ns) {
                    i2c_retry_ns = now_loop + 1000000000ull;
                    int nfd = i2c_open_bus(bus, (uint8_t)addr);
                    if (nfd >= 0 && max30102_init(nfd, (uint8_t)addr, &part) == 0) {
                        fd = nfd;
                        memset(&P, 0, sizeof P);
                        P.spo2 = -1.0f;
                        fprintf(stderr, "[sensor] MAX3010x re-initialized on %s\n", bus);
                    } else if (nfd >= 0) {
                        close(nfd);
                    }
                }
                continue;
            }
            if (max_drain(fd, (uint8_t)addr, &P) != 0) {
                fprintf(stderr, "[sensor] I2C bus error - stopping output until sensor recovers\n");
                close(fd);
                fd = -1;
                i2c_retry_ns = now_loop + 1000000000ull;
                continue;
            }
            if (!P.boot_ns) P.boot_ns = now_loop;
            s.ecg_mv = P.ecg_mv;
            s.pleth = P.pleth;
            s.spo2 = P.spo2;
            s.quality = (uint8_t)P.quality;
            s.scenario = scn | PG_REAL_BIT;
        } else {
            last_scn_real = 0xFFFFFFFFu;
            if (scn == PG_SCN_DROPOUT)       /* probe off the finger: silence */
                continue;
            acquire(&m, scn, dt, &s);
            s.scenario = scn;
        }
        s.seq = ++seq;
        s.t_ns = pg_now_ns();

        if (!cli) {
            cli = pg_cli_open();
            if (!cli) continue;              /* core not up yet; drop sample */
        }
        if (pg_cli_send(cli, &s) != 0) {     /* core died: reconnect later   */
            pg_cli_close(cli);
            cli = NULL;
        }
    }
    pg_cli_close(cli);
    if (fd >= 0) close(fd);
    if (sys) pg_shm_unmap(sys, sizeof(pg_sys_t));
    return 0;
}
