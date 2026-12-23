/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6100 LVGL GUI
 *
 *  The receiver's demodulator for the boards without a base (the SBC port, hw_rtlsdr):
 *  the IQ of the SDR becomes the audio of the headphones and of the decoders, the same
 *  way the X6100's base does it there.
 *
 *  Two 1 ms packets feed each 2 ms audio block:
 *
 *      IQ 512 kHz --/2--> 256 kHz --/8--> 32 kHz --> per mode --> AGC --> PulseAudio
 *
 *  SSB/CW: NCO at the centre of the filter band (0 for CW), complex LPF over the band,
 *  the real part is the audio; AM: the LPF over the band, the envelope, a DC blocker
 *  for the carrier; NFM: the LPF over the deviation plus 1.5 kHz, the discriminator
 *  arg(x[n] conj(x[n-1])), a 3 kHz LPF. WFM: the same at IQ, before the decim: the FM
 *  broadcast's ±75 kHz deviation do not fit through 32 kHz, so the discriminator runs at
 *  256 kHz, a 50 us deemphasis, then the audio decimates in two stages to 32 kHz whose
 *  lowpass is the 15 kHz mono filter. The AGC
 *  holds the audio near -6 dBFS; the radio's AGC button sets the ramp's pace (fast, slow,
 *  auto) and Off freezes it — the front end then pins a manual gain. The audio goes
 *  through a ring buffer to a playing
 *  thread: audio_rx_play() for the headphones, dsp_put_audio_samples() for the decoders,
 *  the recorder and the screen recorder.
 */

#include <complex>
#include <cstdio>

#include <liquid/liquid.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "rx_demod.h"

extern "C" {
    #include "audio.h"
    #include "hw/hw.h"
    #include "params/params.h"
    #include "radio_types.h"

    #include <math.h>
    #include <stdlib.h>
    #include <string.h>
}

#include "dsp.h"

extern "C" {
    #include "board.h"
}

#define IQ_RATE     256000              /* internal rate, after the audio branch's /2 */
#ifdef BOARD_RTLSDR
static_assert(BOARD_SPAN_HZ == 2 * IQ_RATE);
#endif
#define IQ_DECIM    8                   /* the demodulator's decimation: 256 kHz -> 32 kHz */
#define AF_RATE     (IQ_RATE / IQ_DECIM)
#define IQ_BLK      512                 /* 2 ms at the internal rate */
#define AF_BLK      (IQ_BLK / IQ_DECIM) /* 64: what demod_block() takes at AF_RATE */
#define WFM_D1      4                   /* WFM audio: 256 -> 64 kHz */
#define WFM_D2      2                   /* WFM audio: 64 -> 32 kHz */
#define WFM_MID     (IQ_BLK / WFM_D1)   /* 128: between the two WFM audio decimators */
#define OUT_RATE    AF_RATE
static_assert(AF_RATE == AUDIO_RX_RATE);
#define FM_DEV_NFM  2500.0f             /* the deviation of NFM, Hz */
#define FM_DEV_WFM  75000.0f            /* the deviation of the FM broadcast, Hz */
#define FM_DE_T     50e-6f              /* the deemphasis time constant, s */
#define AF_BAND     3000.0f             /* the audio LPF of FM, Hz */
#define AGC_TARGET  0.25f               /* the mean square the AGC holds: -6 dBFS */
#define AGC_MAX     1000.0f
#define SQL_DB_LO   (-80.0f)            /* voice squelch: p_squelch 1 opens on this level, dBFS (the block's power) */
#define SQL_DB_HI   (-20.0f)            /* and 100 on this one: higher SQL only lets a stronger signal through */
#define SQL_HYST_DB 3.0f                /* open/close this far apart, so a fading carrier does not chatter the gate */
#define SQL_ATT     0.6f                /* the level detector's attack per 2 ms block: opens on the first syllable */
#define SQL_REL     0.004f              /* and its release (~0.5 s): the hang — SSB has no carrier, and a gate on the
                                         * bare block level chopped the speech at every pause between words */
#define SQL_STEP    0.15f               /* the gate's ramp per block: ~27 ms to cross, no click */
#define RING_N      (OUT_RATE / 2)      /* 0.5 s of audio between the demod and the play */
#define CHUNK_N     (OUT_RATE / 50)     /* 20 ms per write to pulse */
#define FADE_N      (OUT_RATE / 10)     /* 100 ms of soft start after a rebuild */

enum demod_kind {
    DEMOD_SSB,
    DEMOD_CW,
    DEMOD_AM,
    DEMOD_FM,
    DEMOD_WFM
};

/* The chain and its state. The demod runs under dsp_samples()'s mutex, on the radio's
 * thread; the ring's mutex belongs to the two: the demod writes, the play thread reads. */
static firdecim_crcf  decim;            /* IQ /8, kept across rebuilds */
static std::atomic<bool> reset_capture{true};
static firdecim_crcf rx_half;
static unsigned int half_fill;

static void reset_half() {
    half_fill = 0;
    firdecim_crcf_reset(rx_half);
}
static nco_crcf       nco;              /* SSB: the centre of the band */
static firfilt_cccf   cplx_lpf;         /* SSB/CW/AM/FM: the complex LPF at DC */
static firfilt_rrrf   af_lpf;           /* FM: the audio LPF */
static iirfilt_rrrf   am_dc;            /* AM: the carrier away */
static firfilt_cccf   wfm_ch;           /* WFM: the channel filter at IQ, +-100 kHz */
static firdecim_rrrf  wfm_d1;           /* WFM: the audio /4, 256 -> 64 kHz */
static firdecim_rrrf  wfm_d2;           /* WFM: the audio /2, 64 -> 32 kHz, the 15 kHz mono LPF */

static int            mode_seen = -1;   /* the (mode, from, to) the chain was built for */
static int32_t        from_seen, to_seen;
static demod_kind     kind;
static float          nfm_dev;
static float          agc_gain = 1.0f;
static bool           sql_open = true;  /* the voice squelch gate, HW_SQL: open (the level is above the threshold) */
static float          sql_env;          /* its level detector: fast attack, slow release (the hang) */
static float          sql_gain = 1.0f;  /* its ramped gain, over a few blocks (no click on open/close) */
static std::complex<float> fm_prev;     /* the discriminator's previous sample */
static float          fm_de_a;          /* the deemphasis pole: 1 - exp(-1/(rate*tau)) */
static std::complex<float> wfm_prev;    /* WFM: the discriminator's previous sample */
static float          wfm_de;           /* WFM: the deemphasis accumulator */
static int            fade_left;        /* the rebuild's soft start, in AF samples */

/* ---- NB, DNF, NR --------------------------------------------------------------------- */

/* The radio's NR/NB/DNF. On the X6100 they live in the base; here the demodulator follows
 * the same HW_* registers (radio.c pushes the cfg values into them, the apps' DSP-off goes
 * through radio_set_rx_dsp_off()), so the UI's switches, the levels and JS8's quieting work
 * as they do on the radio. All of it runs on the 32 kHz audio: the NB and the DNF before
 * the AGC (the AGC must not pump the noise the notch is about to remove), the NR after it */

/* The NB: an impulse's blanker. A one-pole mean of |x| tracks the noise, a sample over
 * the threshold's multiple of it is an impulse: the last good sample stands in for it
 * (hold), then the audio returns. The level 0..100 to the threshold's multiple (10 is
 * 5.6x, 100 is 20x), the width 0..100 to the hold's length (0.06..6.3 ms) */
static float nb_avg;                    /* the running mean of |x| */
static int   nb_hold;                   /* the samples left holding the last good one */
static float nb_hold_val;

/* The DNF: the RBJ biquad notch, the transposed direct form II. The centre 100..3000 Hz
 * and the width 10..100 Hz come from the registers (birdie.c's auto-notch writes the
 * centre). The coefficients rebuild on a change, the state drops */
static float  dnf_b0, dnf_b1, dnf_b2, dnf_a1, dnf_a2, dnf_z1, dnf_z2;
static bool   dnf_on;
static int32_t dnf_center_seen = -1, dnf_width_seen = -1;

/* The NR: SpeexDSP's preprocess, the frames of 20 ms = 640 samples of the 32 kHz audio,
 * ten demod blocks each — the audio gains a 20 ms delay while it is on. The input
 * accumulates a frame, the frame goes through speex_preprocess_run, the output FIFO
 * feeds the ring 64 at a time. Built without speexdsp (a PC), the registers only dim */
#ifdef HAVE_SPEEXDSP
#include <speex/speex_preprocess.h>
#define NR_FRAME (AF_RATE / 50)
static SpeexPreprocessState *nr_st;
static int16_t nr_s16[NR_FRAME];
static float   nr_in[NR_FRAME];
static float   nr_out[NR_FRAME];
static int     nr_in_n, nr_out_n;
static bool    nr_on;
static int     nr_level_seen = -1;
#endif

static void nb_reset(void) {
    nb_avg      = 0.0f;
    nb_hold     = 0;
    nb_hold_val = 0.0f;
}

static inline float nb_run(float x, int level, int width) {
    float thresh = 4.0f + 0.16f * (float)level;
    int   hold_n = 2 + 2 * width;
    float a      = fabsf(x);

    nb_avg += 0.02f * (a - nb_avg);
    if (nb_hold > 0) {
        nb_hold--;
        return nb_hold_val;
    }
    if (nb_avg > 1e-7f && a > thresh * nb_avg) {
        nb_hold = hold_n - 1;
        return nb_hold_val;
    }
    nb_hold_val = x;
    return x;
}

static void dnf_build(int32_t center, int32_t width) {
    float fc = (float)center;
    float fw = (float)width;
    float w0 = 2.0f * (float)M_PI * fc / AF_RATE;
    float cw = cosf(w0);
    float al = sinf(w0) * fw / (2.0f * (float)M_PI * fc);   /* Q = fc/fw */
    float ia = 1.0f / (1.0f + al);

    dnf_b0 = ia;
    dnf_b1 = -2.0f * cw * ia;
    dnf_b2 = ia;
    dnf_a1 = dnf_b1;
    dnf_a2 = (1.0f - al) * ia;
    dnf_z1 = dnf_z2 = 0.0f;
}

static inline float dnf_run(float x) {
    float y = dnf_b0 * x + dnf_z1;
    dnf_z1 = dnf_b1 * x - dnf_a1 * y + dnf_z2;
    dnf_z2 = dnf_b2 * x - dnf_a2 * y;
    return y;
}

#ifdef HAVE_SPEEXDSP
static void nr_reset(void) {
    nr_in_n  = 0;
    nr_out_n = 0;
}

/* 64 samples in; every tenth, a full frame goes through SpeexDSP and the output FIFO
 * refills. The return is what the ring may take now (0..AF_BLK) */
static int nr_step(const float *in, float *out) {
    for (int i = 0; i < AF_BLK; i++)
        nr_in[nr_in_n + i] = in[i];
    nr_in_n += AF_BLK;

    if (nr_in_n == NR_FRAME) {
        for (int i = 0; i < NR_FRAME; i++) {
            float v = nr_in[i] * 32767.0f;
            nr_s16[i] = (int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : lrintf(v)));
        }
        speex_preprocess_run(nr_st, nr_s16);
        for (int i = 0; i < NR_FRAME; i++)
            nr_out[i] = (float)nr_s16[i] / 32767.0f;
        nr_in_n  = 0;
        nr_out_n = NR_FRAME;
    }

    int n = (nr_out_n < AF_BLK) ? nr_out_n : AF_BLK;
    if (n > 0) {
        memcpy(out, nr_out, n * sizeof(float));
        memmove(nr_out, nr_out + n, (nr_out_n - n) * sizeof(float));
        nr_out_n -= n;
    }
    return n;
}
#endif

static int16_t        ring[RING_N];
static size_t         rd, wr, count;
static std::mutex     ring_mux;
static std::condition_variable ring_cv;

static bool           was_tx;
static std::atomic<bool> stop{false};
static std::thread  *player;

/* The complex LPF at DC: n taps, its band over the whole of the filter's half-width plus
 * a guard, within the limits a Kaiser filter can hold here. */
static float band_fc(int32_t bw) {
    float fc = ((float)bw / 2.0f + 400.0f) / AF_RATE;
    if (fc < 0.02f) fc = 0.02f;
    if (fc > 0.45f) fc = 0.45f;
    return fc;
}

/* (Re)build what depends on the mode and the filter band. The decimator stays:
 * their state is the signal's, not the mode's, and on a rebuild of the same shape their
 * contents go with a reset below. */
static void build(int mode, int32_t from, int32_t to) {
    int bw = to - from;
    if (bw < 0)
        bw = -bw;

    switch (mode) {
    case radio_mode_lsb:
    case radio_mode_lsb_dig:
    case radio_mode_usb:
    case radio_mode_usb_dig:
        kind = DEMOD_SSB;
        break;
    case radio_mode_cw:
    case radio_mode_cwr:
        kind = DEMOD_CW;
        break;
    case radio_mode_am:
    case radio_mode_sam:
        kind = DEMOD_AM;
        break;
    case radio_mode_wfm:
        kind = DEMOD_WFM;
        break;
    default:   /* nfm */
        kind = DEMOD_FM;
        break;
    }
    nfm_dev = FM_DEV_NFM;
    fm_de_a = 1.0f - expf(-1.0f / (IQ_RATE * FM_DE_T));

    if (nco) {
        nco_crcf_destroy(nco);
        nco = NULL;
    }
    if (cplx_lpf) {
        firfilt_cccf_destroy(cplx_lpf);
        cplx_lpf = NULL;
    }
    if (af_lpf) {
        firfilt_rrrf_destroy(af_lpf);
        af_lpf = NULL;
    }
    if (am_dc) {
        iirfilt_rrrf_destroy(am_dc);
        am_dc = NULL;
    }
    if (wfm_ch) {
        firfilt_cccf_destroy(wfm_ch);
        wfm_ch = NULL;
    }
    if (wfm_d1) {
        firdecim_rrrf_destroy(wfm_d1);
        wfm_d1 = NULL;
    }
    if (wfm_d2) {
        firdecim_rrrf_destroy(wfm_d2);
        wfm_d2 = NULL;
    }

    if (kind == DEMOD_SSB) {
        /* The centre of the band: the audio lands at 0 whatever the dial is */
        float f_center = (float)((int64_t)from + to) / 2.0f / AF_RATE;
        nco = nco_crcf_create(LIQUID_NCO);
        nco_crcf_set_frequency(nco, 2.0f * M_PI * f_center);
    }
    if (kind == DEMOD_SSB || kind == DEMOD_AM)
        cplx_lpf = firfilt_cccf_create_kaiser(64, band_fc(bw), 60.0f, 0.0f);
    else if (kind == DEMOD_CW) {
        /* CW keeps 0 at the dial: the tone stays a tone at its key frequency, the LPF
         * covers the band wherever it sits */
        int32_t span = labs(from) > labs(to) ? labs(from) : labs(to);
        float fc = ((float)span + 400.0f) / AF_RATE;
        if (fc < 0.02f) fc = 0.02f;
        if (fc > 0.45f) fc = 0.45f;
        cplx_lpf = firfilt_cccf_create_kaiser(64, fc, 60.0f, 0.0f);
    } else if (kind == DEMOD_FM)
        /* The channel over the deviation plus a 1.5 kHz guard, but no wider than the
         * filter's own half-width: a 12.5 kHz NFM setting (±6.25 kHz) really narrows the
         * audio path, not left at the wide default */
        cplx_lpf = firfilt_cccf_create_kaiser(64, fmaxf((bw / 2.0f + 1500.0f) / AF_RATE, (nfm_dev + 1500.0f) / AF_RATE), 60.0f, 0.0f);
    if (kind == DEMOD_AM)
        am_dc = iirfilt_rrrf_create_dc_blocker(M_PI * 20.0f / AF_RATE);
    if (kind == DEMOD_FM)
        af_lpf = firfilt_rrrf_create_kaiser(48, AF_BAND / AF_RATE, 60.0f, 0.0f);
    if (kind == DEMOD_WFM) {
        /* The channel at IQ over the band's half-width, but never under the ±75 kHz deviation
         * of the FM broadcast plus its ±15 kHz audio, so a narrow WFM setting cannot clip the
         * discriminator: 64 taps at 256 kHz put the Kaiser's 60 dB transition at ~14 kHz, flat
         * over ±93 kHz and down from ~107 kHz. The audio then decimates in two stages to 32 kHz:
         * /4 (256 -> 64 kHz) keeps the pilot and the stereo's L-R subcarrier (19, 23-53 kHz)
         * out of the alias band, /2 (64 -> 32 kHz) is the 15 kHz mono LPF (its Kaiser prototype
         * cuts at 16 kHz, flat to 15 kHz and 60 dB down from 17 kHz: pilot and subcarrier gone) */
        float wfm_fc = fmaxf(bw / 2.0f, FM_DEV_WFM + 25000.0f) / IQ_RATE;
        if (wfm_fc < 0.02f) wfm_fc = 0.02f;
        if (wfm_fc > 0.45f) wfm_fc = 0.45f;
        wfm_ch = firfilt_cccf_create_kaiser(64, wfm_fc, 60.0f, 0.0f);
        wfm_d1 = firdecim_rrrf_create_kaiser(WFM_D1, 8, 60.0f);
        firdecim_rrrf_set_scale(wfm_d1, 1.0f / WFM_D1);
        wfm_d2 = firdecim_rrrf_create_kaiser(WFM_D2, 32, 60.0f);
        firdecim_rrrf_set_scale(wfm_d2, 1.0f / WFM_D2);
    }

    mode_seen = mode;
    from_seen = from;
    to_seen   = to;
    /* The AGC's gain stays: the mode and the band changed, but the receiver and its noise
     * floor did not — the gain the AGC holds is of this station. Reset to 1.0 it would be
     * far too loud for a strong one and take seconds to come down (the burst and the
     * slow settling after the mode and band's switch); the fade masks the filters' start */
    fm_prev   = std::complex<float>(0.0f, 0.0f);
    wfm_prev  = std::complex<float>(0.0f, 0.0f);
    wfm_de    = 0.0f;
    nb_reset();
    dnf_z1 = dnf_z2 = 0.0f;
#ifdef HAVE_SPEEXDSP
    nr_reset();
#endif

    /* The dial turned or the mode changed: what the headphones hold is the old frequency's,
     * the dongle restarts and leaves a step in the IQ, and the filters start empty. The old
     * audio goes, the chain's state resets, and the new comes up softly over FADE_N, so the
     * step is not heard as a burst (the waterfall's overload line's cousin) */
    {
        std::lock_guard<std::mutex> lk(ring_mux);
        rd = wr = count = 0;
    }
    audio_rx_flush();
    reset_capture = true;
    reset_half();
    if (decim)
        firdecim_crcf_reset(decim);
    nb_reset();
    dnf_z1 = dnf_z2 = 0.0f;
#ifdef HAVE_SPEEXDSP
    nr_reset();
#endif
    fade_left = FADE_N;
}

/* The demodulated block: the audio of the AF_BLK samples at 32 kHz, through the AGC, then
 * into the ring for the play thread. */
static void demod_block(liquid_float_complex *iq) {
    static liquid_float_complex af[AF_BLK];

    switch (kind) {
    case DEMOD_SSB: {
        liquid_float_complex mixed[AF_BLK];
        nco_crcf_mix_block_down(nco, iq, mixed, AF_BLK);
        firfilt_cccf_execute_block(cplx_lpf, mixed, AF_BLK, af);
        for (int i = 0; i < AF_BLK; i++)
            af[i] = liquid_float_complex(af[i].real(), 0.0f);
        break;
    }
    case DEMOD_CW: {
        /* No NCO: the band sits around the dial, the tone is the tone */
        firfilt_cccf_execute_block(cplx_lpf, iq, AF_BLK, af);
        for (int i = 0; i < AF_BLK; i++)
            af[i] = liquid_float_complex(af[i].real(), 0.0f);
        break;
    }
    case DEMOD_AM: {
        firfilt_cccf_execute_block(cplx_lpf, iq, AF_BLK, af);
        for (int i = 0; i < AF_BLK; i++) {
            float env = std::abs(af[i]);
            float v;
            iirfilt_rrrf_execute(am_dc, env, &v);
            af[i] = liquid_float_complex(v, 0.0f);
        }
        break;
    }
    case DEMOD_WFM:
        /* The FM is already done in rx_demod_feed() at IQ: the audio comes as it is */
        for (int i = 0; i < AF_BLK; i++)
            af[i] = iq[i];
        break;
    default: {   /* FM */
        firfilt_cccf_execute_block(cplx_lpf, iq, AF_BLK, af);
        static float fm_audio[AF_BLK];
        for (int i = 0; i < AF_BLK; i++) {
            /* The phase step by hand: the library's complex multiply and arg are a call
             * each per sample, at the full rate */
            float ar = af[i].real(), ai = af[i].imag();
            float re = ar * fm_prev.real() + ai * fm_prev.imag();
            float im = ai * fm_prev.real() - ar * fm_prev.imag();
            float ph = atan2f(im, re);
            fm_prev = af[i];
            fm_audio[i] = ph * AF_RATE / (2.0f * M_PI * nfm_dev);
        }
        if (af_lpf)
            firfilt_rrrf_execute_block(af_lpf, fm_audio, AF_BLK, fm_audio);
        for (int i = 0; i < AF_BLK; i++)
            af[i] = liquid_float_complex(fm_audio[i], 0.0f);
        break;
    }
    }

    /* The AGC: the mean square of the block, the gain it wants, attack fast, release slow.
     * The retune's gap comes in as silence: there the AGC holds its gain, and the first
     * real block after the gap starts at 1, so the noise is not rushed up to AGC_MAX and
     * not let down over seconds (the loud hiss then the quiet it was) */
    static int quiet_run;

    /* The radio's NB and DNF, before the AGC (see the block comment above the state) */
    int  nb_level = hw_get_i(HW_NB) ? hw_get_i(HW_NB_LEVEL) : 0;
    int  nb_width = hw_get_i(HW_NB_WIDTH);
    bool dnf_now  = hw_get_i(HW_DNF) != 0;
    int32_t dnf_c = hw_get_i(HW_DNF_CENTER), dnf_w = hw_get_i(HW_DNF_WIDTH);

    if (dnf_now && (dnf_c != dnf_center_seen || dnf_w != dnf_width_seen)) {
        dnf_build(dnf_c, dnf_w);
        dnf_center_seen = dnf_c;
        dnf_width_seen  = dnf_w;
    }
    if (dnf_on != dnf_now) {
        dnf_on    = dnf_now;
        dnf_z1 = dnf_z2 = 0.0f;
    }

    for (int i = 0; i < AF_BLK; i++) {
        float x = af[i].real();
        if (nb_level > 0)
            x = nb_run(x, nb_level, nb_width);
        if (dnf_on)
            x = dnf_run(x);
        af[i] = liquid_float_complex(x, 0.0f);
    }

    float p = 0.0f;
    for (int i = 0; i < AF_BLK; i++)
        p += af[i].real() * af[i].real();
    p /= (float)AF_BLK;

    if (p < 1e-6f) {
        quiet_run++;                    /* silence: the AGC waits */
    } else {
        if (quiet_run >= 20) {          /* 40 ms of silence: what comes is new */
            agc_gain  = 1.0f;
            fm_prev   = std::complex<float>(0.0f, 0.0f);
            wfm_prev  = std::complex<float>(0.0f, 0.0f);
            wfm_de    = 0.0f;
            quiet_run = 0;
        }
        float want = AGC_TARGET / (sqrtf(p) + 1e-8f);
        if (want > AGC_MAX)
            want = AGC_MAX;
        /* The ramp's pace follows the radio's AGC button: Fast bites quickly, Slow creeps,
         * and Auto keeps the original attack and release. A rebuild's gain far above what
         * the signal wants comes down at a medium pace in any mode. Off: the front end pins
         * the gain (hw_rtlsdr's frontend_apply) and the ramp is cleared to 1 — the audio
         * then rides the signal's own level, with no AGC gain left over from before */
        radio_agc_t amode = hw_agc_mode();
        if (amode == radio_agc_off) {
            agc_gain = 1.0f;
        } else {
            /* Attack (the gain coming down on a loud block) is the fast side, release
             * (the gain going up on a quiet block) creeps, as on a radio's AGC: the
             * noise floor is not pumped up between the words of SSB and CW */
            float k_up = (amode == radio_agc_fast) ? 0.10f  : (amode == radio_agc_slow) ? 0.0125f : 0.05f;
            float k_dn = (amode == radio_agc_fast) ? 0.30f  : (amode == radio_agc_slow) ? 0.04f : 0.15f;
            float k = (want > agc_gain) ? k_up
                    : (want * 4.0f < agc_gain ? k_dn : 0.005f);
            agc_gain += k * (want - agc_gain);
        }
    }

    for (int i = 0; i < AF_BLK; i++)
        af[i] = liquid_float_complex(af[i].real() * agc_gain, 0.0f);

    /* The voice squelch (HW_SQL): on the X6100 the base gated the audio; here the gate is the
     * demodulator's, on an envelope of the block's own power p (taken before the AGC, so the level
     * does not depend on the gain). p_squelch 0 is open; 1..100 maps to a threshold between
     * SQL_DB_LO and SQL_DB_HI, with SQL_HYST_DB of hysteresis so a fading carrier does not chatter
     * it. sql_gain ramps over a few blocks: a click on the open and the close otherwise */
    int sql = hw_get_i(HW_SQL);

    if (sql > 0) {
        sql_env += (p > sql_env ? SQL_ATT : SQL_REL) * (p - sql_env);

        float db  = 10.0f * log10f(sql_env + 1e-12f);
        float thr = SQL_DB_LO + (sql / 100.0f) * (SQL_DB_HI - SQL_DB_LO);

        if (!sql_open && db > thr + SQL_HYST_DB)     sql_open = true;
        else if (sql_open && db < thr - SQL_HYST_DB) sql_open = false;
    } else {
        sql_env  = 0.0f;
        sql_open = true;
    }
    {
        float gate = sql_open ? 1.0f : 0.0f;

        if (sql_gain < gate) {
            sql_gain += SQL_STEP;
            if (sql_gain > gate) sql_gain = gate;
        } else if (sql_gain > gate) {
            sql_gain -= SQL_STEP;
            if (sql_gain < gate) sql_gain = gate;
        }
    }

    static float af_real[AF_BLK];
    for (int i = 0; i < AF_BLK; i++)
        af_real[i] = af[i].real() * sql_gain;

    float *feed = af_real;
    unsigned int feed_n = AF_BLK;
#ifdef HAVE_SPEEXDSP
    bool nr_now = hw_get_i(HW_NR) && nr_st;
    if (nr_now != nr_on) {
        nr_on = nr_now;
        nr_reset();
    }
    if (nr_now) {
        int level = hw_get_i(HW_NR_LEVEL);
        if (level != nr_level_seen) {
            int db = -level;
            speex_preprocess_ctl(nr_st, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &db);
            nr_level_seen = level;
        }
        static float nr_blk[AF_BLK];
        feed_n = nr_step(af_real, nr_blk);
        feed   = nr_blk;
    }
#endif
    if (!feed_n)
        return;

    /* The ring: the newest 0.5 s, the oldest dropped when it overflows */
    std::lock_guard<std::mutex> lk(ring_mux);
    for (unsigned int i = 0; i < feed_n; i++) {
        float v = feed[i] * 32767.0f;
        if (fade_left > 0) {          /* the rebuild's soft start: from silence up to full over FADE_N */
            v *= (float)(FADE_N - fade_left) / (float)FADE_N;
            fade_left--;
        }
        int16_t s = (int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : lrintf(v)));
        ring[wr] = s;
        wr = (wr + 1) % RING_N;
        if (++count > RING_N) {
            /* Full: the oldest goes, the play thread is behind */
            rd = (rd + 1) % RING_N;
            count--;
        }
    }
    ring_cv.notify_one();
}

/* The play thread: a chunk of the ring at a time, its volume, the headphones, the
 * decoders. Only active capture consumers need the legacy 44.1 kHz stream. */
static void player_loop() {
    static int16_t chunk[CHUNK_N];
    constexpr int capture_n = AUDIO_CAPTURE_RATE / 50;
    static float in[CHUNK_N], out[capture_n];
    static int16_t pcm[capture_n];
    auto capture = rresamp_rrrf_create_default(capture_n, CHUNK_N);
    rresamp_rrrf_set_scale(capture, 1.0f);

    std::unique_lock<std::mutex> lk(ring_mux);
    while (!stop.load()) {
        ring_cv.wait(lk, [] { return count >= CHUNK_N || stop.load(); });
        if (stop.load())
            break;
        for (size_t i = 0; i < CHUNK_N; i++) {
            chunk[i] = ring[rd];
            rd = (rd + 1) % RING_N;
            count--;
        }
        lk.unlock();

        /* The settings' Play gain and the radio's own volume knob (VOL+/−, cfg_volume through
         * radio_vol_refresh() into hw_rtlsdr's HW_RXVOL register): the board has no codec
         * level, so both go here, in software. The knob is not linear: the steps at the bottom
         * of the range are the fine ones, so the volume grows as the cube of the knob's share,
         * u^3: 2/55 is −86 dB under the AGC's level, 10/55 −45, 30/55 −16, the top 0 */
        float u = (float)hw_get_i(HW_RXVOL) / (float)BOARD_VOL_MAX;
        float g = powf(10.0f, params.play_gain_db_f.x / 20.0f) * u * u * u;
        for (size_t i = 0; i < CHUNK_N; i++) {
            float v = chunk[i] * g;
            chunk[i] = (int16_t)(v > 32767.0f ? 32767 : (v < -32768.0f ? -32768 : lrintf(v)));
        }

        audio_rx_play(chunk, CHUNK_N);
        if (dsp_rx_audio_wanted()) {
            if (reset_capture.exchange(false))
                rresamp_rrrf_reset(capture);
            for (size_t i = 0; i < CHUNK_N; ++i)
                in[i] = chunk[i];
            rresamp_rrrf_execute(capture, in, out);
            for (int i = 0; i < capture_n; ++i)
                pcm[i] = (int16_t)lrintf(fmaxf(-32768.f, fminf(32767.f, out[i])));
            dsp_put_audio_samples(capture_n, pcm);
        } else {
            reset_capture = true;
        }

        lk.lock();
    }
    rresamp_rrrf_destroy(capture);
}

/* The transition TX to RX: what the headphones still hold goes, the chain starts clean */
static void on_tx_end() {
    std::lock_guard<std::mutex> lk(ring_mux);
    rd = wr = count = 0;
    audio_rx_flush();
    reset_capture = true;
    reset_half();
    agc_gain = 1.0f;
    fm_prev  = std::complex<float>(0.0f, 0.0f);
    wfm_prev = std::complex<float>(0.0f, 0.0f);
    wfm_de   = 0.0f;
    nb_reset();
    dnf_z1 = dnf_z2 = 0.0f;
#ifdef HAVE_SPEEXDSP
    nr_reset();
#endif
    if (decim)
        firdecim_crcf_reset(decim);
    if (cplx_lpf)
        firfilt_cccf_reset(cplx_lpf);
    if (af_lpf)
        firfilt_rrrf_reset(af_lpf);
    if (am_dc)
        iirfilt_rrrf_reset(am_dc);
    if (wfm_ch)
        firfilt_cccf_reset(wfm_ch);
    if (wfm_d1)
        firdecim_rrrf_reset(wfm_d1);
    if (wfm_d2)
        firdecim_rrrf_reset(wfm_d2);
    if (nco)
        nco_crcf_set_phase(nco, 0.0f);
}

void rx_demod_init(void) {
    /* Keep WFM's discriminator, AGC and NR at their existing rates. */
    rx_half = firdecim_crcf_create_kaiser(2, 8, 60.0f);
    firdecim_crcf_set_scale(rx_half, 0.5f);
    half_fill = 0;
    /* 129 taps (delay 8 symbols) at /8 keep the Kaiser's passband flat to ~12 kHz, -6 dB at
     * the 16 kHz cutoff and 60 dB down from ~20 kHz: the +-6.4 kHz of a non-WFM channel filter
     * is well inside, and the 512 inputs give 64 outputs at 32 kHz */
    decim  = firdecim_crcf_create_kaiser(IQ_DECIM, 8, 60.0f);
    firdecim_crcf_set_scale(decim, 1.0f / IQ_DECIM);   /* passband gain 1 */

#ifdef HAVE_SPEEXDSP
    nr_st = speex_preprocess_state_init(NR_FRAME, AF_RATE);
    int denoise = 1;
    speex_preprocess_ctl(nr_st, SPEEX_PREPROCESS_SET_DENOISE, &denoise);
#endif

    was_tx = false;
    player = new std::thread(player_loop);
}

/* The dial turned to another frequency: hw flushed its ring of the old centre's IQ, but what
 * the demodulator holds is the old frequency's — the AGC's gain, the discriminator's phase,
 * the filters' state. The old audio goes, the chain starts clean, the new comes up softly
 * over FADE_N, so a retune is not heard as a burst and the noise does not settle over
 * seconds. It runs under dsp_samples()'s mutex, on the radio's thread, before the feed */
void rx_demod_retune(void) {
    {
        std::lock_guard<std::mutex> lk(ring_mux);
        rd = wr = count = 0;
    }
    audio_rx_flush();
    reset_capture = true;
    reset_half();
    /* The AGC's gain stays, as on a mode or band change in build(): the receiver and its noise
     * floor did not move, only the dial did, so the gain that held the old frequency holds this
     * one too and the fade covers the rest. Slamming it to 1.0 (the reset's old way) started
     * every retune at unity, tens of dB off the level the AGC wanted, and the loop then pulled
     * it back step by step — heard as a sharp blast on moving a band, and as a pump on every
     * fine tuning step of the dial */
    fm_prev   = std::complex<float>(0.0f, 0.0f);
    wfm_prev  = std::complex<float>(0.0f, 0.0f);
    wfm_de    = 0.0f;
    nb_reset();
    dnf_z1 = dnf_z2 = 0.0f;
#ifdef HAVE_SPEEXDSP
    nr_reset();
#endif
    if (decim)
        firdecim_crcf_reset(decim);
    if (cplx_lpf)
        firfilt_cccf_reset(cplx_lpf);
    if (af_lpf)
        firfilt_rrrf_reset(af_lpf);
    if (am_dc)
        iirfilt_rrrf_reset(am_dc);
    if (wfm_ch)
        firfilt_cccf_reset(wfm_ch);
    if (wfm_d1)
        firdecim_rrrf_reset(wfm_d1);
    if (wfm_d2)
        firdecim_rrrf_reset(wfm_d2);
    if (nco)
        nco_crcf_set_phase(nco, 0.0f);
    fade_left = FADE_N;
}

static const float fast_atan_c[9] = {
    1.7627471740e+00f, -1.0589292455e-01f, 1.1135842061e-02f,
    -1.3811950118e-03f, 1.8574302456e-04f, -2.6215520599e-05f,
    3.8231051003e-06f, -5.8322200082e-07f, 1.7297755736e-07f
};

static inline float fast_atan2f(float y, float x)
{
    float ax = fabsf(x), ay = fabsf(y);
    float mx = fmaxf(ax, ay), mn = fminf(ax, ay);
    if (mx == 0.0f)
        return 0.0f;
    float r = mn / mx;
    float t = 2.0f * r * r - 1.0f;
    float b1 = 0.0f, b2 = 0.0f;
    for (int k = 7; k >= 1; k--) {
        float b0 = 2.0f * t * b1 - b2 + fast_atan_c[k];
        b2 = b1;
        b1 = b0;
    }
    float s = t * b1 - b2 + 0.5f * fast_atan_c[0];
    float a = r * s;
    float q = (ay > ax) ? ((float)(M_PI * 0.5) - a) : a;
    float p = (x < 0.0f) ? ((float)M_PI - q) : q;
    return (y < 0.0f) ? -p : p;
}

void rx_demod_feed(liquid_float_complex *iq, uint16_t n, int32_t filter_from, int32_t filter_to, int mode, bool tx) {
    if (tx) {
        if (!was_tx) {
            /* TX began: the audio in flight is the receiver's, not the transmitter's */
            std::lock_guard<std::mutex> lk(ring_mux);
            rd = wr = count = 0;
            ring_cv.notify_all();
            audio_rx_flush();
            reset_capture = true;
        }
        was_tx = true;
        return;
    }
    if (was_tx)
        on_tx_end();
    was_tx = false;

    if (mode != mode_seen || filter_from != from_seen || filter_to != to_seen) {
        build(mode, filter_from, filter_to);
    }

    static liquid_float_complex narrow[IQ_BLK];
    if (n != IQ_BLK)
        return;
    firdecim_crcf_execute_block(rx_half, iq, n / 2, narrow + half_fill);
    half_fill += n / 2;
    if (half_fill < IQ_BLK)
        return;
    half_fill = 0;
    iq = narrow;

    /* WFM demodulates at IQ, before the decim: the FM broadcast's ±75 kHz deviation does
     * not fit through the 32 kHz pipe, so the discriminator and its filters run at 256 kHz
     * and only the audio decimates to 32 kHz */
    if (kind == DEMOD_WFM) {
        static liquid_float_complex wq[IQ_BLK];
        static liquid_float_complex wa[AF_BLK];
        static float fm_wide[IQ_BLK];
        static float wm[WFM_MID];
        static float wd[AF_BLK];
        firfilt_cccf_execute_block(wfm_ch, iq, n, wq);
        for (int i = 0; i < (int)n; i++) {
            /* as in demod_block's FM: the product and its phase by hand, per sample at IQ */
            float ar = wq[i].real(), ai = wq[i].imag();
            float re = ar * wfm_prev.real() + ai * wfm_prev.imag();
            float im = ai * wfm_prev.real() - ar * wfm_prev.imag();
            float ph = fast_atan2f(im, re);
            wfm_prev = wq[i];
            float x  = ph * IQ_RATE / (2.0f * M_PI * FM_DEV_WFM);
            wfm_de += fm_de_a * (x - wfm_de);
            fm_wide[i] = wfm_de;
        }
        firdecim_rrrf_execute_block(wfm_d1, fm_wide, n / WFM_D1, wm);
        firdecim_rrrf_execute_block(wfm_d2, wm, n / (WFM_D1 * WFM_D2), wd);
        for (int i = 0; i < AF_BLK; i++)
            wa[i] = liquid_float_complex(wd[i], 0.0f);
        demod_block(wa);
        return;
    }

    /* The decim eats IQ_DECIM inputs for one output: 512 in, 64 at 32 kHz */
    static liquid_float_complex af_iq[AF_BLK];
    firdecim_crcf_execute_block(decim, iq, n / IQ_DECIM, af_iq);
    demod_block(af_iq);
}

void rx_demod_destroy(void) {
    stop.store(true);
    ring_cv.notify_all();
    if (player) {
        player->join();
        delete player;
        player = NULL;
    }
    if (rx_half) { firdecim_crcf_destroy(rx_half); rx_half = NULL; }
    if (decim)  { firdecim_crcf_destroy(decim);  decim  = NULL; }
    if (nco)      { nco_crcf_destroy(nco);      nco      = NULL; }
    if (cplx_lpf) { firfilt_cccf_destroy(cplx_lpf); cplx_lpf = NULL; }
    if (af_lpf)   { firfilt_rrrf_destroy(af_lpf);   af_lpf   = NULL; }
    if (am_dc)    { iirfilt_rrrf_destroy(am_dc);    am_dc    = NULL; }
    if (wfm_ch)   { firfilt_cccf_destroy(wfm_ch);   wfm_ch   = NULL; }
    if (wfm_d1)   { firdecim_rrrf_destroy(wfm_d1);  wfm_d1   = NULL; }
    if (wfm_d2)   { firdecim_rrrf_destroy(wfm_d2);  wfm_d2   = NULL; }
#ifdef HAVE_SPEEXDSP
    if (nr_st)    { speex_preprocess_state_destroy(nr_st); nr_st = NULL; }
#endif
}
