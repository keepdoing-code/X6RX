/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  OpenX6X00 - an RTL-SDR receiver behind hw.h: the stream is the dongle's IQ, 256 kS/s
 *  complex float32, 512 samples a packet - the same shape as the X6100's base sends, so
 *  radio.c, dsp.cpp and the apps read it as any radio's (cmake -DHW_BACKEND=rtlsdr,
 *  -DSBC_BUILD=ON on the SBC; the board's devices are src/board.h's BOARD_RTLSDR).
 *  The dongle itself runs at 2.56 MS/s - the RTL-SDR Blog V4's stable optimum - and a
 *  320-tap FIR decimates it by ten down to the stream's rate (see HW_RATE and reader_cb).
 *
 *  The radio's settings are registers here; the only thing that leaves is the center frequency
 *  (rtlsdr_set_center_freq when the active VFO turns) and the packets. Nothing transmits:
 *  hw_tx_keyed_by_gui() is false all the way, and the GUI's own receive-only refusal
 *  (cfg_tx_refusal, radio.c) is what the screen shows for the TX keys.
 *
 *  The spectrum is drawn the other way up as the GUI's stream is (a signal f above the dial
 *  sits at -f in it): the dongle's IQ is conjugated to match, so a USB signal lands above the
 *  dial and an LSB one below, as on the radio. RTLSDR_INVERT=0 leaves the IQ as it comes
 *  (some drivers, the rtl-sdr-blog one for the V4's HF upconverter included, mirror it
 *  themselves - check a known signal and turn the knob if the spectrum is the wrong way up).
 *
 *  Env knobs, for the bench and for a first look on a PC without the dongle:
 *      RTLSDR_INDEX   the dongle to open (0)
 *      RTLSDR_PPM     its frequency error, ppm (0)
 *      RTLSDR_GAIN    tuner gain in tenths of a dB, as rtlsdr_set_tuner_gain takes it;
 *                     unset or -1: auto. The GUI's RF gain (cfg_rfgain) rules now:
 *                     0 is the AGC's (see The AGC below), 1..BOARD_RFG_MAX walks the R828D's
 *                     own discrete gain table (the hardware's exact steps, the scale is its size);
 *                     RTLSDR_GAIN stands in only
 *                     while the register is still 0, before radio.c has written it
 *      RTLSDR_INVERT  1 (the default): conjugate the IQ, as above; 0: leave it
 *      RTLSDR_IQ      a recording to play instead of the dongle: 256 kS/s complex float32
 *                     (I and Q interleaved), centred on the dial and the stream's own way
 *                     up, as HOST_STUB_IQ's is - then the packets come from the file, round
 *                     and round, and no device is opened
 *
 *  Copyright (c) 2026 RF.Guru
 */

#define _GNU_SOURCE
#include "../hw.h"

#include <rtl-sdr.h>   /* librtlsdr's header, hyphenated in upstream and the rtl-sdr-blog fork */

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define SAMPLE_RATE     256000      /* the stream the GUI reads: 256 kS/s, +-128 kHz */
#define SAMPLES         512         /* per packet, as the X6100's fp32 packet (2 ms here) */
#define USB_TRANSFERS   12
#define READ_BLOCK      4096        /* bytes per read from the dongle, /4 buffers of it: 16384 B */
#define RING_SAMPLES    (READ_BLOCK * 16)   /* the ring between the reader and the packets: 0.26 s */
#define IQ_SAMPLES      1000000             /* RTLSDR_IQ's recording: ~3.9 s at 256 kS/s, 8 MB */

#define RETUNE_FLUSH_HZ 20000       /* a retune within this of the last flushed one keeps the
                                    * ring: a dial step mislabels its IQ by a few percent of the
                                    * span for a moment, while a flush empties it into silence -
                                    * and silence collapses the waterfall's colour scale */

/* The dongle's own rate: the RTL-SDR Blog V4 is stable at 2.56 MS/s (28.8 MHz / 11.25) and
 * the E4K resampler cannot go below ~225 kHz at its 28.8 MHz crystal, so a 256 kS/s stream
 * is a decimation by ten here: 2.56 MS/s is 5.12 MB/s over USB, fine on EHCI */
#define HW_RATE         2560000
#define DECIM           (HW_RATE / SAMPLE_RATE)          /* 10 */
#define FIR_N           320              /* 320 Hamming taps decimate 2.56 MS/s to 256 kS/s: cutoff
                                          * 114 kHz, the transition ~26 kHz leaves the passband flat
                                          * out to +-101 kHz and the stopband from ~127 kHz, so the
                                          * stream's +-100 kHz is clean and what folds back at the
                                          * band edge is out of band (a 192-tap filter here would put
                                          * the transition at 43 kHz). The dot-product loop stays
                                          * rolled - GCC's full unroll spilled registers and cost a
                                          * third of the time (measured on the board) */

static int32_t  reg_i[HW_PARAM_COUNT];
static float    reg_f[HW_PARAM_COUNT];
static bool     pins[HW_PIN_BB_RESET + 1];

static struct {
    int32_t      freq;
    radio_mode_t mode;
    radio_agc_t  agc;
    bool         att, pre;
} vfo[2] = { { 7062000, radio_mode_usb, radio_agc_auto, false, false },
             { 14074000, radio_mode_usb, radio_agc_auto, false, false } };

static rtlsdr_dev_t *dev;           /* the opened dongle, NULL until hw_control_init opens it */
static int32_t  center_hz;          /* what the stream is centred on: hw_pack_t.lo_freq */
static int32_t  flushed_center;     /* the centre the ring was last emptied on */
static atomic_int requested_hz;     /* latest active dial, retained until the hardware follows */
static uint64_t retry_ns;
static uint64_t tune_due_ns;
static int32_t tune_candidate;
static atomic_int     pending_gain;     /* a gain is asked for (a flag; frontend_apply reads the registers) */
static atomic_ullong  gain_asked_ns;    /* when the last ask came */
static uint64_t       gain_applied_ns;  /* when the tuner last took one */
static uint32_t dongle_index;
static int      ppm, gain;
static bool     invert;

#define GAIN_SETTLE_NS 300000000ULL   /* the knob has rested this long before the tuner takes it */

/* The R828D's own discrete gain steps, as rtlsdr_get_tuner_gains() lists them (tenths of a
 * dB, ascending), and how many there are. The RF gain walks these exact hardware steps, so
 * no gain is ever asked for that the tuner would have to round off */
static int gain_steps[256];
static int gain_step_n;

#define ATT_DB10 200                  /* the ATT's depth, tenths of a dB: -20 dB */
static atomic_int att_db10;           /* the ATT on the IQ now (the dongle's table has no step below 0 dB) */

/* The GUI's RF gain to one of the tuner's own gain steps: 0 leaves the gain to the AGC
 * (see below), 1..BOARD_RFG_MAX walks the table from its floor
 * to its ceiling. The scale is the table's own size (board.h), so RF gain N is step N -
 * one hardware step at a time, never one the tuner would have to round off. -1: no manual gain */
static int rfg_to_gain(int32_t rfg) {
    if (rfg <= 0 || gain_step_n <= 0)
        return -1;
    int i = rfg - 1;
    if (i >= gain_step_n)          /* a dongle with a shorter table stops at its ceiling */
        i = gain_step_n - 1;
    return gain_steps[i];
}

/* ---- The AGC ------------------------------------------------------------------------------- */
/* The dongle's own AGC (R828D, gain_mode 0) has a handful of states and slams between them:
 * the noise floor jumped by tens of dB from band to band, the waterfall changed colour with
 * the dial, and FAST and SLOW were the same front end. All three AGC modes now walk the
 * tuner's discrete gain steps (gain_mode 1) with a loop here, holding the ADC's level, and
 * differ only in pace: FAST bites, SLOW creeps, AUTO sits between. OFF, or an RF gain on
 * the knob (RFG > 0), pins the gain and leaves the loop idle. The audio ramp (rx_demod.cpp)
 * reads the same button and keeps its own, faster pace on top.
 *
 * The loop is an estimate, not a crawl: gain and level are both in dB, so the level the last
 * packet held says how far the front end is from the target, and the loop moves the gain by
 * that much in one write — down at once (overload bites), up at the mode's pace. A sample
 * near full scale holds the gain (the loop will not climb past a strong carrier; the cuts
 * themselves are the mean's). A band change (a big retune, an RF gain elsewhere) keeps the
 * gain the loop held and lets the level settle first: the new band's floor sits a few dB from
 * the old one's, so that gain is already close and the loop trims it in one estimate, while
 * the retune's own transient (the tuner relocks) is not read as a level. (It used to start at
 * the floor: the band began ~40 dB quiet and the loop jumped back in a single step, heard as a
 * sharp blast on every band change.) A band far stronger than the last is caught by the peak
 * guard and the loop's fast attack */
#define AGC_TARGET_DBFS (-18.0f)   /* the mean IQ power the loop holds */
#define AGC_DOWN_DB      5.0f      /* above the target by this: gain down (wide: the tuner's
                                    * own gain barely moves the level here, so a tight band
                                    * made the loop nibble step by step forever) */
#define AGC_UP_DB        8.0f      /* below it by this: gain up (the wider side: no hunting) */
#define AGC_ALPHA        0.05f     /* the level's smoothing, ~40 ms at a 2 ms packet */
#define AGC_PEAK_MAX     0.90f     /* a sample over this in a packet: the ADC nears full scale */

#define AGC_ATTACK_NS 20000000ULL  /* the way down bites this fast, whatever the mode */
#define AGC_FAST_NS   80000000ULL  /* the way up waits the mode's own pace */
#define AGC_AUTO_NS  400000000ULL
#define AGC_SLOW_NS 1500000000ULL  /* SLOW creeps */
#define AGC_SETTLE_NS 250000000ULL /* after a restart or a step: the level settles this long
                                    * before the loop trusts it again — the step's own transient
                                    * (a low packet) does not read as a level and pull it back */

static atomic_int applied_gain_db10;   /* the gain the tuner took, tenths of a dB (the S-meter's) */
static int      agc_idx = -1;          /* the gain step the loop holds, -1: idle */
static float    agc_lvl_db = -120.0f;  /* the smoothed IQ power, dBFS */
static bool     agc_lvl_set;           /* the smoothing has its first value */
static uint64_t agc_start_ns;          /* the loop restarted here: no move until it plus the settle */
static uint64_t agc_step_ns;           /* when the loop last moved a step */

/* The gain is the AGC's (not the knob's or the env's) when the VFO is on any AGC mode and
 * RF gain is left at 0: only then does the loop in hw_flow_read() run */
static bool agc_software(void) {
    return vfo[reg_i[HW_VFO_CUR] & 1].agc != radio_agc_off &&
           reg_i[HW_RFG] <= 0 && gain <= 0;
}

static uint64_t agc_period_ns(void) {
    switch (vfo[reg_i[HW_VFO_CUR] & 1].agc) {
        case radio_agc_fast: return AGC_FAST_NS;
        case radio_agc_slow: return AGC_SLOW_NS;
        default:             return AGC_AUTO_NS;   /* AUTO: and any value out of range */
    }
}

/* The step the gain lands on when the level is moved by want_db tenths-consistent: the value
 * nearest gain_steps[idx] + want_db, so one estimate lands on the target instead of a crawl */
static int agc_index_near(int idx, float want_db) {
    int want10 = gain_steps[idx] + (int)lroundf(want_db * 10.0f);
    int best   = idx;

    for (int i = 0; i < gain_step_n; i++) {
        if (abs(gain_steps[i] - want10) < abs(gain_steps[best] - want10))
            best = i;
    }
    return best;
}

/* The gain the loop holds is kept, not slammed to the floor: the new band then starts at the
 * level we held (its own noise floor sits a few dB from the old band's), and the loop trims it
 * in one estimate. Reset to the floor it began ~40 dB quiet and jumped back in a single step —
 * heard as a sharp blast on every band change. A band that much stronger is caught by the peak
 * guard and the loop's fast attack, and the ring flush means the tuner's relock is not read as
 * a level. Nothing held yet (the loop idle until now): the table's middle */
static void agc_restart(void) {
    if (!agc_software() || gain_step_n <= 0 || !dev) {
        return;
    }
    if (agc_idx < 0 || agc_idx >= gain_step_n) {
        agc_idx = gain_step_n / 2;
    }
    agc_lvl_set = false;
    agc_step_ns = 0;
    rtlsdr_set_tuner_gain_mode(dev, 1);
    rtlsdr_set_tuner_gain(dev, gain_steps[agc_idx]);
    atomic_store(&applied_gain_db10, gain_steps[agc_idx]);
}

/* The front end from the radio's settings, applied whole. The RTL2832U's digital AGC is
 * always off: the S-meter and the waterfall must show the level the front end set, not a
 * renormalized one. OFF and an RF gain on the knob pin the gain — from the discrete table
 * at RF gain 1..BOARD_RFG_MAX, at the table's middle (~30 dB, the sensitivity's sweet spot)
 * when the AGC is off at RF gain 0 — and the bias tee follows the PRE. The AGC modes hand
 * the gain to the loop, which starts from that middle. Idempotent: every caller sets the
 * same state from the same registers */
static void frontend_apply(void) {
    if (!dev) {
        return;
    }
    radio_agc_t agc = vfo[reg_i[HW_VFO_CUR] & 1].agc;

    if (!agc_software()) {
        int g = rfg_to_gain(reg_i[HW_RFG]);
        if (g < 0 && agc == radio_agc_off && gain_step_n > 0)
            g = gain_steps[gain_step_n / 2];       /* off at rest: the middle of the table */
        if (g < 0)
            g = gain;                               /* the env's RTLSDR_GAIN stands in */
        if (g >= 0) {
            rtlsdr_set_tuner_gain_mode(dev, 1);
            rtlsdr_set_tuner_gain(dev, g);
            atomic_store(&applied_gain_db10, g);
        }
        agc_idx = -1;                               /* the loop is idle: it starts afresh */
    } else if (gain_step_n > 0) {
        if (agc_idx < 0 || agc_idx >= gain_step_n) {
            agc_idx      = gain_step_n / 2;
            agc_lvl_set  = false;           /* the loop takes the level afresh */
            agc_step_ns  = 0;
        }
        rtlsdr_set_tuner_gain_mode(dev, 1);
        rtlsdr_set_tuner_gain(dev, gain_steps[agc_idx]);
        atomic_store(&applied_gain_db10, gain_steps[agc_idx]);
    }
    rtlsdr_set_bias_tee(dev, vfo[reg_i[HW_VFO_CUR] & 1].pre ? 1 : 0);
    rtlsdr_set_agc_mode(dev, 0);
}

/* The AGC mode the active VFO is on, for rx_demod.cpp's audio ramp: off freezes it, fast
 * and slow set its pace (the front end's loop reads the same mode above) */
radio_agc_t hw_agc_mode(void) {
    return vfo[reg_i[HW_VFO_CUR] & 1].agc;
}

/* How far the tuner's gain now stands above the table's middle, tenths of a dB: the gain the
 * S-meter's offset was calibrated at (dsp.cpp takes it off, so the meter reads the band and
 * not the front end — an AGC's steps and the RF gain knob do not move the needle) */
int32_t hw_rf_gain_db10(void) {
    if (gain_step_n <= 0) {
        return 0;
    }
    return atomic_load(&applied_gain_db10) - gain_steps[gain_step_n / 2];
}

/* When the next packet is due, as hw_stub.c keeps it (hw_start, hw_flow_read) */
static uint64_t next_pack_ns;

/* Skip queued USB buffers after a band change, before publishing any more IQ. */
static unsigned discard_blocks;    /* protected by ring_lock */
static atomic_bool stop_reader;

/* ---- The clock and the ring between the reader and the packets ------------------------------ */

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static float _Complex ring[RING_SAMPLES];
static size_t          ring_head, ring_count;
static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_ullong   last_rx_ns;  /* when the last sample came: a wedged dongle stops sending */

static bool ring_push(const float _Complex *s, size_t n) {
    pthread_mutex_lock(&ring_lock);
    if (discard_blocks) {
        discard_blocks--;
        pthread_mutex_unlock(&ring_lock);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        ring[(ring_head + ring_count) % RING_SAMPLES] = s[i];
        if (ring_count == RING_SAMPLES) {
            ring_head = (ring_head + 1) % RING_SAMPLES;   /* full: the oldest goes, a live receiver */
        } else {
            ring_count++;
        }
    }
    pthread_mutex_unlock(&ring_lock);
    atomic_store(&last_rx_ns, now_ns());
    return true;
}

static size_t ring_pull(float _Complex *dst, size_t want) {
    pthread_mutex_lock(&ring_lock);
    size_t n = ring_count < want ? 0 : want;
    for (size_t i = 0; i < n; i++) {
        dst[i] = ring[(ring_head + i) % RING_SAMPLES];
    }
    ring_head = (ring_head + n) % RING_SAMPLES;
    ring_count -= n;
    pthread_mutex_unlock(&ring_lock);
    return n;
}

/* A retune empties the ring: it holds up to 0.26 s of the old centre's IQ, and the packets
 * label samples with the centre they are read at — kept, they were shown at the wrong
 * frequency (the spectrum shifted crooked away from the dial) until the ring filled afresh */
static void ring_flush(void) {
    pthread_mutex_lock(&ring_lock);
    ring_head  = 0;
    ring_count = 0;
    discard_blocks = USB_TRANSFERS + 1; /* pending USB transfers and the callback in progress */
    pthread_mutex_unlock(&ring_lock);
}

/* ---- The dongle ----------------------------------------------------------------------------- */

/* The decimator: 2.56 MS/s from the dongle down to the stream's 256 kS/s. A windowed-sinc
 * lowpass, cutoff 114 kHz (half the output rate less the Hamming transition's share), Hamming
 * window, 320 taps — the transition is ~26 kHz wide, so the passband holds flat out to +-101 kHz
 * and the stopband starts from ~127 kHz: the stream's +-100 kHz is clean and what folds back at
 * the band edge is out of band.
 * The block is unpacked into floats in front of a prefix of the previous block's last FIR_N-1
 * samples, so every output is one contiguous dot product starting at its own sample index:
 * no history ring, no divides, no per-sample bookkeeping. The loop stays rolled into four FMA
 * chains — a full unroll spilled registers and cost a third of the time.
 * The phase carries across callbacks — a 16384-byte block is 8192 IQ samples, not a whole
 * number of decimated ones */
#define BLOCK_IN (READ_BLOCK * 2)        /* IQ samples a full callback carries: 8192 */
#define PREFIX   (FIR_N - 1)             /* the history kept from one block to the next */
static float  taps[FIR_N];
static float  in_i[PREFIX + BLOCK_IN], in_q[PREFIX + BLOCK_IN];   /* history + the block */
static int    phase;     /* input samples since the last output */
static bool   coef_ready;

static void decim_init(void) {
    if (coef_ready) {
        return;
    }
    coef_ready = true;
    /* Cutoff 114 kHz: 14 kHz under the output Nyquist, about the 320-tap Hamming transition's half */
    const double fc = ((float)(SAMPLE_RATE / 2 - 14000)) / HW_RATE;
    double sum = 0.0;
    for (int i = 0; i < FIR_N; i++) {
        const double x = i - (FIR_N - 1) / 2.0;
        const double s = (x == 0.0) ? 2.0 * fc
                                    : sin(M_PI * x * 2.0 * fc) / (M_PI * x);
        const double w = 0.54 - 0.46 * cos(2.0 * M_PI * i / (FIR_N - 1));
        taps[i] = (float)(s * w);
        sum += s * w;
    }
    for (int i = 0; i < FIR_N; i++) {
        taps[i] /= (float)sum;                  /* passband gain 1 */
    }
}

/* The decimator's history is of the old centre too: a retune forgets it, so no sample of
 * the frequency left filters into the one that came */
static void decim_reset(void) {
    memset(in_i, 0, PREFIX * sizeof(float));
    memset(in_q, 0, PREFIX * sizeof(float));
    phase = 0;
}

/* The decimator's amplitude response, for the display (the waterfall and the spectrum trace).
 * The FIR is flat to about +-101 kHz and falls through its transition band (decim_init), so the
 * picture's outer ~20% reads low: its edges look less sensitive than its middle. The display
 * shows a bin's power, |FFT|^2, and the decimated stream is the input through this FIR, so a bin
 * reads |H(f)|^2 of what the antenna carried: -20*log10|H(f)|^2 = -40*log10|H(f)| dB is what a
 * power-in-dB display would need. Measured on the board, though, the floor's falloff is only
 * HALF that: -20*log10|H(f)| (about -3 dB at +-112 kHz, -15 dB at +-120 kHz, the scale being
 * nonlinear in colour but the edge of the picture reads at the amplitude, not the power, of the
 * roll-off), so hw_antialias_gain_db() returns the smaller figure - what a flat noise floor
 * needs to read flat to the edges again. The correction is capped at AA_MAX_DB: beyond it the
 * bin is the folded noise of the stopband anyway, and a big boost there would lift an out-of-band
 * carrier's leakage (the Wi-Fi and FM at the band edges) into the picture.
 * Display only: the demodulator works at the centre, where the filter is flat (rx_demod.cpp) */
#define AA_STEPS    256
#define AA_MAX_DB   40.0f               /* |H| = 0.01: past the transition, in the stopband */
static float aa_db[AA_STEPS + 1];
static bool  aa_ready;

static void aa_init(void) {
    decim_init();               /* the taps, if the dongle has not been opened yet */

    if (aa_ready) {
        return;
    }
    aa_ready = true;

    for (int k = 0; k <= AA_STEPS; k++) {
        const double f  = (double)k / AA_STEPS * (SAMPLE_RATE / 2.0);   /* Hz from the centre */
        double       re = 0.0, im = 0.0;

        for (int i = 0; i < FIR_N; i++) {
            const double ph = -2.0 * M_PI * f * i / HW_RATE;

            re += taps[i] * cos(ph);
            im += taps[i] * sin(ph);
        }
        double h  = sqrt(re * re + im * im);
        double db = -20.0 * log10(h);

        if (db > AA_MAX_DB) {
            db = AA_MAX_DB;
        }
        aa_db[k] = (float)db;
    }
}

float hw_antialias_gain_db(int32_t hz) {
    aa_init();

    if (hz < 0) {
        hz = -hz;
    }
    const double x = (double)hz / (SAMPLE_RATE / 2.0) * AA_STEPS;
    int          i = (int)x;
    float        t = (float)(x - i);

    if (i >= AA_STEPS) {
        i = AA_STEPS - 1;
        t = 1.0f;
    }
    return aa_db[i] + (aa_db[i + 1] - aa_db[i]) * t;
}

#if defined(__ARM_NEON)
/* The horizontal sum of a 4-wide float vector, for the decimator's dot products:
 * vpadd chains, no stores to memory, both halves of the result come out at once */
static inline float vsumq4(float32x4_t a) {
    float32x2_t lo = vget_low_f32(a), hi = vget_high_f32(a);
    float32x2_t p  = vpadd_f32(lo, hi);   /* [a0+a1, a2+a3] */
    float32x2_t q  = vpadd_f32(p, p);     /* the sum of all four, twice */
    return vgetq_lane_f32(vcombine_f32(q, q), 0);
}

/* Eight interleaved unsigned bytes (four IQ pairs) to four I and four Q floats in -1..1:
 * one 16-byte load, widen to u16 and u32, convert, scale and offset, then deinterleave */
static inline void unpack8(const unsigned char *p, float *di, float *dq) {
    uint8x16_t b   = vld1q_u8(p);
    uint16x8_t l16 = vmovl_u8(vget_low_u8(b));
    uint16x8_t h16 = vmovl_u8(vget_high_u8(b));
    float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(l16)));
    float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(l16)));
    float32x4_t f2 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(h16)));
    float32x4_t f3 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(h16)));
    const float32x4_t off = vdupq_n_f32(-127.5f);
    const float32x4_t sc  = vdupq_n_f32(1.0f / 128.0f);
    f0 = vmulq_f32(vaddq_f32(f0, off), sc);
    f1 = vmulq_f32(vaddq_f32(f1, off), sc);
    f2 = vmulq_f32(vaddq_f32(f2, off), sc);
    f3 = vmulq_f32(vaddq_f32(f3, off), sc);
    float32x4x2_t r01 = vuzpq_f32(f0, f1);   /* [I0..I3], [Q0..Q3] */
    float32x4x2_t r23 = vuzpq_f32(f2, f3);   /* [I4..I7], [Q4..Q7] */
    vst1q_f32(di,     r01.val[0]);
    vst1q_f32(di + 4, r23.val[0]);
    vst1q_f32(dq,     r01.val[1]);
    vst1q_f32(dq + 4, r23.val[1]);
}
#endif

/* The reader's callback: the 8-bit IQ of a block at HW_RATE, scaled to +/-1, decimated by
 * DECIM down to the stream's rate and turned the stream's way up. length is bytes; the cap
 * covers either reading of rtlsdr_read_async's buf_size (bytes or samples), so no sample is
 * ever dropped whichever way librtlsdr counts it */
static void reader_cb(unsigned char *buf, uint32_t length, void *ctx) {
    if (atomic_load(&stop_reader)) {
        rtlsdr_cancel_async(dev);
        return;
    }
    static float _Complex out[BLOCK_IN / DECIM + 1];   /* the block, decimated */
    static unsigned char lbuf[READ_BLOCK * 4];   /* the block copied out of the dongle's own buffer */
    size_t n_in  = length / 2;         /* IQ samples the block carried */
    size_t n_out = 0;
    size_t i;

    if (n_in > BLOCK_IN) {
        n_in = BLOCK_IN;
    }
    /* The zero-copy buffers librtlsdr DMA-writes read back about twenty times slower
     * than ordinary process memory on this SoC, so the block is copied out once and
     * everything below works on the local copy */
    memcpy(lbuf, buf, n_in * 2);
    float *ri = &in_i[PREFIX], *rq = &in_q[PREFIX];
    i = 0;
#if defined(__ARM_NEON)
    for (; i + 8 <= n_in; i += 8) {
        unpack8(&lbuf[2 * i], &ri[i], &rq[i]);
    }
#endif
    for (; i < n_in; i++) {
        ri[i] = ((float)lbuf[2 * i]     - 127.5f) * (1.0f / 128.0f);
        rq[i] = ((float)lbuf[2 * i + 1] - 127.5f) * (1.0f / 128.0f);
    }
    for (i = 0; i < n_in; i++) {
        if (++phase < DECIM) {
            continue;
        }
        phase = 0;
        /* One output sample: the taps against the newest FIR_N samples of the stream, which
         * end at new sample i. The window starts at index i of the buffer (prefix included),
         * is contiguous and never wraps. The NEON build walks it 8 taps at a time with two
         * chains for the real part and two for the imaginary one, the taps loaded once for
         * both. The loop stays rolled: GCC's full unroll spilled registers and cost a third
         * of the time. The scalar build keeps four FMA chains: one chain of 80 dependent
         * FMAs is latency-bound on the A7's VFP, the chains interleave */
        const float *pi = &in_i[i];
        const float *pq = &in_q[i];
#if defined(__ARM_NEON)
        float32x4_t sr0 = vdupq_n_f32(0.0f), sr1 = vdupq_n_f32(0.0f);
        float32x4_t si0 = vdupq_n_f32(0.0f), si1 = vdupq_n_f32(0.0f);
#pragma GCC unroll 1
        for (int k = 0; k < FIR_N; k += 8) {
            float32x4_t t0 = vld1q_f32(&taps[k]);
            float32x4_t t1 = vld1q_f32(&taps[k + 4]);
            float32x4_t x0 = vld1q_f32(&pi[k]);
            float32x4_t x1 = vld1q_f32(&pi[k + 4]);
            float32x4_t y0 = vld1q_f32(&pq[k]);
            float32x4_t y1 = vld1q_f32(&pq[k + 4]);
            sr0 = vmlaq_f32(sr0, t0, x0);
            sr1 = vmlaq_f32(sr1, t1, x1);
            si0 = vmlaq_f32(si0, t0, y0);
            si1 = vmlaq_f32(si1, t1, y1);
        }
        const float re_s = vsumq4(vaddq_f32(sr0, sr1));
        const float im_s = vsumq4(vaddq_f32(si0, si1));
#else
        float ar0 = 0.0f, ar1 = 0.0f, ar2 = 0.0f, ar3 = 0.0f;
        float ai0 = 0.0f, ai1 = 0.0f, ai2 = 0.0f, ai3 = 0.0f;
#pragma GCC unroll 1
        for (int k = 0; k < FIR_N; k += 4) {
            ar0 += taps[k]     * pi[k];
            ar1 += taps[k + 1] * pi[k + 1];
            ar2 += taps[k + 2] * pi[k + 2];
            ar3 += taps[k + 3] * pi[k + 3];
            ai0 += taps[k]     * pq[k];
            ai1 += taps[k + 1] * pq[k + 1];
            ai2 += taps[k + 2] * pq[k + 2];
            ai3 += taps[k + 3] * pq[k + 3];
        }
        const float re_s = (ar0 + ar1) + (ar2 + ar3);
        const float im_s = (ai0 + ai1) + (ai2 + ai3);
#endif
        out[n_out++] = invert ? CMPLXF(re_s, -im_s) : CMPLXF(re_s, im_s);
    }
    /* Keep the block's last FIR_N-1 samples as the next block's prefix: the tail of the
     * [prefix | block] run starts at index n_in */
    memmove(in_i, in_i + n_in, PREFIX * sizeof(float));
    memmove(in_q, in_q + n_in, PREFIX * sizeof(float));
    if (n_out && !ring_push(out, n_out)) {
        decim_reset();  /* only the USB thread touches the FIR while streaming */
    }
}

static bool device_open(void) {
    if (dev) {
        return true;
    }
    rtlsdr_dev_t *d = NULL;
    int          r  = rtlsdr_open(&d, dongle_index);

    if (r != 0) {
        fprintf(stderr, "hw_rtlsdr: cannot open RTL-SDR #%u: %s\n", dongle_index, strerror(errno));
        return false;
    }
    decim_init();
    /* The dongle's rate, not the stream's: 2.56 MS/s is the V4's stable optimum and
     * reader_cb decimates by ten to the stream's 256 kS/s */
    r = rtlsdr_set_sample_rate(d, HW_RATE);
    if (r != 0) {
        fprintf(stderr, "hw_rtlsdr: cannot set sample rate %d: %d\n", HW_RATE, r);
        rtlsdr_close(d);
        return false;
    }
    /* Clear the bulk endpoint's HALT: after a wedged controller a dongle can come back with
     * 0x81 stalled — every read then fails with PIPE and no sample ever arrives (seen on the
     * M2 Zero after an EHCI recovery). Toggling USB_EPA_CTL unsticks it; harmless otherwise */
    rtlsdr_reset_buffer(d);
    rtlsdr_set_freq_correction(d, ppm);
    rtlsdr_set_direct_sampling(d, 0);
    /* The tuner's own gain steps, before any gain is asked: rfg_to_gain() walks them */
    int n = rtlsdr_get_tuner_gains(d, gain_steps);
    gain_step_n = (n > 0 && n <= (int)(sizeof gain_steps / sizeof gain_steps[0])) ? n : 0;
    /* Until frontend_apply() sets the gain: the table's middle, what the S-meter counts 0 at */
    atomic_store(&applied_gain_db10, gain_step_n > 0 ? gain_steps[gain_step_n / 2] : 0);
    int32_t target = atomic_load(&requested_hz);
    r = rtlsdr_set_center_freq(d, (uint32_t)target);
    if (r != 0) {
        fprintf(stderr, "hw_rtlsdr: cannot tune to %d Hz: %d\n", target, r);
        rtlsdr_close(d);
        return false;
    }
    center_hz = flushed_center = target;
    retry_ns = 0;
    ring_flush();
    dev = d;
    frontend_apply();               /* the gain, the AGC and the bias tee the registers ask for */
    atomic_store(&last_rx_ns, now_ns());    /* the 2 s of device_stalled() start from the open */
    fprintf(stderr, "hw_rtlsdr: RTL-SDR #%u open, %d kHz centred on %d Hz\n",
            dongle_index, SAMPLE_RATE / 1000, center_hz);
    return true;
}

/* ---- Init ------------------------------------------------------------------------------------ */

/* A recording to play instead of the dongle (RTLSDR_IQ): read whole at the first packet, the
 * stream's own way up, so the packets need no turning. NULL: none */
static float _Complex *iq_rec;
static size_t          iq_len, iq_pos;

static void iq_load(void) {
    static bool tried;
    const char *e = getenv("RTLSDR_IQ");
    FILE       *f;

    if (tried || !e) {
        return;
    }
    tried = true;
    if (!(f = fopen(e, "rb"))) {
        fprintf(stderr, "RTLSDR_IQ: %s: cannot open\n", e);
        return;
    }
    if (!(iq_rec = malloc(IQ_SAMPLES * sizeof(*iq_rec)))) {     /* ~3.9 s at 256 kS/s: enough to see and to demodulate */
        fprintf(stderr, "RTLSDR_IQ: %s: out of memory\n", e);
        fclose(f);
        return;
    }
    iq_len = fread(iq_rec, sizeof(*iq_rec), IQ_SAMPLES, f);
    fclose(f);
    if (!iq_len) {
        free(iq_rec);
        iq_rec = NULL;
        fprintf(stderr, "RTLSDR_IQ: %s: nothing read\n", e);
    } else {
        fprintf(stderr, "hw_rtlsdr: playing %s (%zu samples), no dongle\n", e, iq_len);
    }
}

bool hw_init(void) {
    const char *e;

    e = getenv("RTLSDR_INDEX");
    dongle_index = e ? (uint32_t)strtoul(e, NULL, 10) : 0;

    e = getenv("RTLSDR_PPM");
    ppm = e ? atoi(e) : 0;

    e = getenv("RTLSDR_GAIN");
    gain = e ? atoi(e) : -1;

    e = getenv("RTLSDR_INVERT");
    invert = !e || atoi(e) != 0;

    center_hz = vfo[reg_i[HW_VFO_CUR] & 1].freq;
    atomic_store(&requested_hz, center_hz);
    flushed_center = center_hz;
    iq_load();
    return true;    /* radio_init goes on to hw_control_init, which opens the dongle and retries */
}

bool hw_control_init(void) {
    if (iq_rec) {
        return true;    /* the recording stands in for the dongle */
    }
    return device_open();
}

void hw_bb_reset(void) {
}

/* ---- The reader thread ------------------------------------------------------------------------
 *
 *  rtlsdr_read_async() blocks: it runs libusb's event loop and the reader's callback on the
 *  calling thread until rtlsdr_cancel_async(). radio_start() calls hw_start() on the GUI's
 *  main thread and must go on to build the screens and run the GUI loop, so the reader gets
 *  a thread of its own */
static pthread_t reader_tid;
static bool      reader_up;    /* the reader thread runs: it stops before the device closes */

static void *reader_thread(void *arg) {
    (void)arg;
    rtlsdr_read_async(dev, reader_cb, NULL, USB_TRANSFERS, READ_BLOCK * 4);
    return NULL;
}

static void reader_start(void) {
    if (reader_up) return;
    atomic_store(&stop_reader, false);
    if (pthread_create(&reader_tid, NULL, reader_thread, NULL) != 0) {
        fprintf(stderr, "hw_rtlsdr: cannot start the reader thread\n");
        return;
    }
    reader_up = true;
}

static void reader_stop(void) {
    if (!reader_up) return;
    atomic_store(&stop_reader, true);
    rtlsdr_cancel_async(dev);
    reader_up = false;
    pthread_join(reader_tid, NULL);  /* read_async is out of its loop before the close */
}

void hw_start(void) {
    next_pack_ns   = 0;
    if (dev) {
        reader_start();
    }
}

radio_base_ver_t hw_base_ver(void) {
    return (radio_base_ver_t){0, 0, 0, 0};
}

const char *hw_base_ver_str(void) {
    return "rtl-sdr";
}

/* The GUI computes the spectrum and the S-meter from the IQ itself: no PSD, no zoom, no base.
 * SAM and WFM the IQ demodes here too (rx_demod), so the AM key's cycle AM-SAM-NFM-WFM is honest.
 * HW_CAP_IF_SHIFT is ours: the shift is not the base's but dsp.cpp's (the demod passband moves with
 * it, rx_demod_feed()), so the knob may set it — radio_controls.cpp refuses without the bit */
uint32_t hw_caps(void) {
    return HW_CAP_SAM_WFM | HW_CAP_IF_SHIFT;
}

/* ---- Settings -------------------------------------------------------------------------------- */

/* The X6100 keeps these in a register of their own and compares before the write; so does the
 * backend, to give radio.c the same "changed" answers (hw_stub.c's list). HW_RXVOL joins them:
 * there is no codec level here, but radio_vol_refresh() writes it on every VOL step and at
 * start-up, and rx_demod.cpp reads it back for the headphones' software volume */
static bool has_register(hw_param_t p) {
    switch (p) {
        case HW_TX_I_OFFSET: case HW_TX_Q_OFFSET: case HW_RIT: case HW_XIT: case HW_AGC_TIME:
        case HW_FILTER1_LOW: case HW_FILTER1_HIGH: case HW_FILTER2_LOW: case HW_FILTER2_HIGH:
        case HW_ATU_NETWORK: case HW_RXVOL: case HW_RFG:
        /* The voice squelch: the X6100's base gates the audio on it; here rx_demod.cpp reads it
         * back (HW_SQL) and does the gating itself, as it does for NR/NB/DNF below */
        case HW_SQL:
        /* NR/NB/DNF: kept the same way and read back by the demodulator (rx_demod.cpp),
         * which does the work the X6100's base did — the UI's switches and the apps'
         * radio_set_rx_dsp_off() go through these registers unchanged */
        case HW_DNF: case HW_DNF_CENTER: case HW_DNF_WIDTH: case HW_DNF_AUTO:
        case HW_NB: case HW_NB_LEVEL: case HW_NB_WIDTH:
        case HW_NR: case HW_NR_LEVEL:
            return true;
        default:
            return false;
    }
}

int32_t hw_get_i(hw_param_t p) {
    return (p < HW_PARAM_COUNT && has_register(p)) ? reg_i[p] : 0;
}

bool hw_set_i(hw_param_t p, int32_t v) {
    if (p >= HW_PARAM_COUNT) {
        fprintf(stderr, "hw_rtlsdr: hw_set_i(%d) is not a setting\n", p);
        return false;
    }
    if (has_register(p) && reg_i[p] == v) {
        return false;
    }
    reg_i[p] = v;
    /* The RF gain waits for the knob to rest, then goes to the dongle from the radio thread
     * between packets: a burst of steps would otherwise send a control transfer per step,
     * each slowing the stream and setting the tuner off again — the hiss between the steps */
    if (p == HW_RFG) {
        atomic_store(&pending_gain, 1);
        atomic_store(&gain_asked_ns, now_ns());
    }
    if (p == HW_VFO_CUR) {
        /* The dongle follows the VFO in use: switching A/B with the two dials apart has to move
         * it too, not only its gain. At start-up radio_init() restores VFO A (a retune is
         * queued), then VFO B — not the current one yet, so that tune was dropped — and only
         * then sets the VFO in use here: without this the stream stayed on A and the waterfall
         * placed its rows 101 kHz off the centre the GUI showed (black on one side until a
         * step of the dial flushed it) */
        int32_t f = vfo[v & 1].freq;
        atomic_store(&requested_hz, f);
        atomic_store(&pending_gain, 1);
    }
    return true;
}

bool hw_set_f(hw_param_t p, float v) {
    if (p >= HW_PARAM_COUNT) {
        fprintf(stderr, "hw_rtlsdr: hw_set_f(%d) is not a setting\n", p);
        return false;
    }
    reg_f[p] = v;
    return true;
}

/* The dial: the dongle's center frequency follows the VFO in use, and the packets say so
 * (lo_freq), or the waterfall places its rows at the wrong frequency (dsp.cpp) */
bool hw_vfo_set_freq(radio_vfo_t v, int32_t hz) {
    if (vfo[v].freq == hz) {
        return false;
    }
    vfo[v].freq = hz;
    if (v == (radio_vfo_t)(reg_i[HW_VFO_CUR] & 1)) {
        /* The tune goes to the dongle from the radio thread, not here: the dial turns in a
         * burst of steps, and a retune is a USB transaction that flushes the ring and the
         * decimator's history — done per step it stalled the dial and left the spectrum
         * crooked between steps. The radio thread applies it between packets, so a burst
         * retunes once and the stream stays whole */
        atomic_store(&requested_hz, hz);
    }
    return true;
}

bool hw_vfo_set_mode(radio_vfo_t v, radio_mode_t mode) {
    if (vfo[v].mode == mode) {
        return false;
    }
    vfo[v].mode = mode;    /* the demodulator (phase 2) reads it from here */
    return true;
}

void hw_vfo_set_agc(radio_vfo_t v, radio_agc_t agc) {
    bool cur = (v == (radio_vfo_t)(reg_i[HW_VFO_CUR] & 1));
    vfo[v].agc = agc;
    if (cur) {
        atomic_store(&pending_gain, 1);
    }
}

void hw_vfo_set_att(radio_vfo_t v, bool on) {
    vfo[v].att = on;
    /* The dongle's gain table has no step below 0 dB, so the ATT's -20 dB comes off the IQ
     * in hw_flow_read(): digital, after the ADC. The audio AGC still holds its level; the
     * S-meter and the waterfall show the attenuated signal */
    if (v == (radio_vfo_t)(reg_i[HW_VFO_CUR] & 1)) {
        atomic_store(&att_db10, on ? ATT_DB10 : 0);
    }
}

void hw_vfo_set_pre(radio_vfo_t v, bool on) {
    bool cur = (v == (radio_vfo_t)(reg_i[HW_VFO_CUR] & 1));
    vfo[v].pre = on;
    if (cur) {
        atomic_store(&pending_gain, 1);
    }
}

void hw_poweroff(void) {
    fprintf(stderr, "hw_rtlsdr: power off\n");
    if (dev) {
        reader_stop();
        rtlsdr_close(dev);
        dev = NULL;
    }
    free(iq_rec);
    iq_rec = NULL;
}

bool hw_resend_all(void) {
    return true;
}

/* Nothing transmits: the SBC receives */
bool hw_tx_keyed_by_gui(void) {
    return false;
}

bool hw_settings_held(void) {
    return false;
}

void hw_send_held(void) {
}

void hw_pin_set(hw_pin_t pin, bool on) {
    if (pin <= HW_PIN_BB_RESET) {
        pins[pin] = on;
    }
}

/* ---- The packet stream ------------------------------------------------------------------------ */

/* A dongle that stopped sending (unplugged, wedged): the packets stop, radio.c says the base is
 * gone and calls hw_flow_restart, which opens it again */
static bool device_stalled(void) {
    if (iq_rec) {
        return false;
    }
    /* No sample for 2 s - or none ever, the dongle gone or never opened: the packets stop and
     * radio.c says the base is gone, then hw_flow_restart opens it again */
    return now_ns() - atomic_load(&last_rx_ns) > 2000000000ULL;
}

bool hw_flow_read(hw_pack_t *p) {
    uint64_t now = now_ns();
    const uint64_t period = (uint64_t)SAMPLES * 1000000000ULL / SAMPLE_RATE;   /* 2 ms */

    /* The retune the dial asked for since the packet before: now, between packets, on this
     * thread — the dongle, the ring and the decimator change here, and the packets say so */
    int32_t want = atomic_load(&requested_hz);
    if (want != tune_candidate) {
        tune_candidate = want;
        tune_due_ns = now + 80000000ULL;
    }
    if (dev && (want != center_hz || retry_ns)) {
        if (now < retry_ns || (now < tune_due_ns && llabs((int64_t)want - center_hz) > RETUNE_FLUSH_HZ)) {
            /* Do not spin the radio thread while the tuner is retrying. */
            usleep(5000);
            return false;
        }
        /* Drain USB on a jump or after a failed transfer. Keep the handle
         * open: no close/reopen race with a new request. */
        bool jump = retry_ns || llabs((int64_t)want - flushed_center) > RETUNE_FLUSH_HZ;
        if (jump) {
            reader_stop();
            want = atomic_load(&requested_hz);
            if (retry_ns)
                rtlsdr_set_center_freq(dev, (uint32_t)center_hz);
        }
        int direct = rtlsdr_get_direct_sampling(dev);
        int rc = rtlsdr_set_center_freq(dev, (uint32_t)want);
        if (rc != 0) {
            fprintf(stderr, "hw_rtlsdr: tune to %d Hz failed: %d\n", want, rc);
            retry_ns = now_ns() + 50000000ULL;
            return false;
        }
        if (direct > 0 && rtlsdr_get_direct_sampling(dev) == 0) {
            rtlsdr_set_tuner_gain_mode(dev, 1);
            rtlsdr_set_tuner_gain(dev, atomic_load(&applied_gain_db10));
        }
        center_hz = want;
        /* A small step keeps the stream whole: the ring's old-centre IQ is mislabelled by
         * only the step, for a moment. A jump across the dial (another band, a click) empties
         * it, so no sample of the frequency left shows at the wrong one */
        if (jump) {
            if (rtlsdr_reset_buffer(dev) != 0) {
                retry_ns = now_ns() + 50000000ULL;
                return false;
            }
            fprintf(stderr, "hw_rtlsdr: tuned %d -> %d Hz\n", flushed_center, want);
            ring_flush();
            flushed_center   = want;
            /* Another band: the loop restarts its level (the ring was flushed, so the tuner's
             * relock must not read as one) but keeps the gain it held — the new band's floor
             * is close to the old one's and the loop trims it in one estimate. Starting at the
             * floor instead left the band ~40 dB quiet for a moment, then the loop jumped back
             * in one step: the blast on every band change */
            agc_restart();
            atomic_store(&last_rx_ns, now_ns());
            reader_start();
        }
        retry_ns = 0;
    }

    /* The RF gain the knob asked for, once it has rested: the latest ask only, and never
     * sooner than the last one took — the tuner settles between gains, and the stream stays whole */
    int pg = atomic_load(&pending_gain);
    if (pg && dev && now - gain_applied_ns > 100000000ULL &&
        now - atomic_load(&gain_asked_ns) > GAIN_SETTLE_NS) {
        frontend_apply();
        atomic_store(&pending_gain, 0);
        gain_applied_ns = now;
    }

    if (next_pack_ns == 0) {
        next_pack_ns = now;
    }
    if (now < next_pack_ns) {
#ifdef BOARD_RTLSDR
        /* The packet is 2 ms of IQ (512 samples at 256 kS/s): radio.c's 2 ms sleep after a
         * packet would put every next one behind. Wait the rest of the period here instead
         * (capped, so the radio thread still wakes for its timers and the watchdog) */
        uint64_t wait = next_pack_ns - now;
        if (wait > 1000000ULL) {
            wait = 1000000ULL;
        }
        struct timespec ts = { (time_t)(wait / 1000000000ULL), (long)(wait % 1000000000ULL) };
        nanosleep(&ts, NULL);
#endif
        return false;
    }
    next_pack_ns += period;
    if ((int64_t)(now - next_pack_ns) > (int64_t)(50 * period)) {   /* far behind (a debugger stop): afresh */
        next_pack_ns = now;
    }

    static float _Complex buf[SAMPLES];
    size_t got = 0;

    if (iq_rec) {
        for (int i = 0; i < SAMPLES; i++) {
            buf[i] = iq_rec[iq_pos];
            iq_pos = (iq_pos + 1) % iq_len;
        }
    } else {
        if (device_stalled()) {
            return false;
        }
        got = ring_pull(buf, SAMPLES);
        if (!got) {
            next_pack_ns = now + 500000ULL;
            return false;
        }
    }

    /* The AGC's level, measured on the packet before the ATT scales it: the ADC's own level
     * is what the tuner's gain must hold. The mean moves the gain to the target in one write
     * (the estimate); a sample near full scale holds the gain — a strong carrier over a quiet
     * band must not have the loop climb past it. The cuts themselves are the mean's, whose fast
     * attack takes a real overload down before the peak could be read as one */
    if (!iq_rec && got && agc_idx >= 0 && agc_software()) {
        double s = 0.0;
        float  peak = 0.0f;
        for (size_t i = 0; i < got; i++) {
            float re = crealf(buf[i]), im = cimagf(buf[i]);
            float m  = fabsf(re) > fabsf(im) ? fabsf(re) : fabsf(im);
            s += (double)re * re + (double)im * im;
            if (m > peak) {
                peak = m;
            }
        }
        float db      = 10.0f * log10f((float)(s / got) + 1e-20f);
        float peak_db = 20.0f * log10f(peak + 1e-20f);

        if (!agc_lvl_set) {
            agc_lvl_db   = db;              /* the first packet after the loop started */
            agc_lvl_set  = true;
            agc_start_ns = now;
            agc_step_ns  = 0;
        } else {
            agc_lvl_db += (db - agc_lvl_db) * AGC_ALPHA;
        }

        /* The retune's own transient (the tuner relocks, the ring was flushed) reads high for
         * a moment: the level settles this long before the loop trusts it and moves */
        if (now - agc_start_ns >= AGC_SETTLE_NS) {
            /* How much gain the level asks to move: + more, - less. The front end is linear in
             * dB, so one estimate lands on the target. A sample over the guard holds the gain:
             * the climb is stopped, the estimate never asks the loop up on such a packet */
            float want = AGC_TARGET_DBFS - agc_lvl_db;
            float over = peak_db - 20.0f * log10f(AGC_PEAK_MAX);  /* +: the sample over the guard */
            if (over > 0.0f && want > 0.0f) {
                want = 0.0f;
            }

            bool down = want < -AGC_DOWN_DB;
            bool up   = want > AGC_UP_DB;

            if ((down || up) && agc_software()) {    /* the button may have gone manual meanwhile */
                uint64_t period = down ? AGC_ATTACK_NS : agc_period_ns();

                if (now - agc_step_ns >= period) {
                    /* One estimate lands on the target, both ways: the front end is linear in
                     * dB. Down bites at once, up waits the mode's pace; the deadband keeps it
                     * from hunting once it is there */
                    int idx = agc_index_near(agc_idx, want);

                    if (idx < 0)            idx = 0;
                    if (idx >= gain_step_n) idx = gain_step_n - 1;
                    if (idx != agc_idx) {
                        agc_idx = idx;
                        rtlsdr_set_tuner_gain_mode(dev, 1);
                        rtlsdr_set_tuner_gain(dev, gain_steps[agc_idx]);
                        atomic_store(&applied_gain_db10, gain_steps[agc_idx]);
                        agc_start_ns = now;   /* the step's own transient must settle before the
                                               * loop reads the level again — else it sees the low
                                               * packet the write left and pulls the gain straight back */
                    }
                    agc_step_ns = now;
                }
            }
        }
    }

    /* The ATT: -20 dB off the IQ that was filled (the zeroed tail stays zero), digital and
     * after the ADC — the dongle's gain table has no step below 0 dB */
    int db10 = atomic_load(&att_db10);
    if (db10 > 0) {
        size_t n = iq_rec ? SAMPLES : got;
        float  k = powf(10.0f, -(float)db10 / 200.0f);
        for (size_t i = 0; i < n; i++) {
            buf[i] *= k;
        }
    }

    memset(p, 0, sizeof(*p));
    p->samples   = buf;
    p->n_samples = SAMPLES;
    p->tx        = false;
    p->lo_freq   = (uint32_t)center_hz;
    /* No battery, no tuner, no warnings: the SBC runs on a supply. bat_missing keeps the GUI's
     * battery bar and the low-battery power-off off (radio.c's bat_watch) */
    p->bat_missing = true;
    p->vext_flag   = true;
    return true;
}

void hw_flow_restart(void) {
    /* radio.c's 300 ms packet timeout can expire during a series of
     * frequency changes or even inside device_open(). Only stale USB
     * input warrants closing a live receiver. */
    if (dev && !device_stalled()) return;
    next_pack_ns   = 0;
    if (iq_rec) {
        return;
    }
    if (dev) {
        reader_stop();
        rtlsdr_close(dev);
        dev = NULL;
    }
    if (device_open()) {
        reader_start();
        fprintf(stderr, "hw_rtlsdr: the stream is open again\n");
    }
}
