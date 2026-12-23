/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6100 LVGL GUI
 *
 *  Copyright (c) 2026 Giovanni Ricciardi IU1WXY, own code of the IU1WXY firmware
 */

/* What the GUI does with the samples of the base board: the panorama (spectrum and
 * waterfall) from the IQ stream, or from the spectrum a base computes itself (the X6200),
 * the S-meter, the automatic waterfall colours, and the audio for the decoders.
 * Demodulation, filters, AGC and the speaker are on the base. */

#include "dsp.h"
#include "dsp_math.h"
#include "cat.h"

#include "cfg/settings_manager.h"

#include "cw.h"
#include "cw_own_tone.h"
#include "util.h"
#ifdef BOARD_RTLSDR
#include "rx_demod.h"
#endif

#include <algorithm>
#include <atomic>
#include <vector>
#include <cstdio>

#include "dialog_msg_voice.h"
#include "dialog_freedv.h"
#include "voice_net.h"
#include "freedv_tx.h"

extern "C" {
    #include "audio.h"
    #include "hw/hw.h"
    #include "meter.h"
    #include "radio.h"
    #include "recorder.h"
    #include "screen_rec.h"
    #include "rtty.h"
    #include "spectrum.h"
    #include "theme.h"
    #include "waterfall.h"

    #include <math.h>
    #include <pthread.h>
    #include <stdlib.h>
}

#define SPAN_HZ         BOARD_SPAN_HZ   /* IQ span at zoom 1: the board's (board.h) */
/* A retune within this of the last one keeps the dongle's ring whole (hw_rtlsdr.c, the same
 * 20 kHz): the IQ runs on unbroken, so the demod's filters and phase and the FFT averages still
 * hold and must NOT be thrown away per step. Resetting them on every step of the dial (the old
 * way, whatever the size of the step) dropped the buffered audio and restarted the FFT mean under
 * the picture — heard as the sound cutting out on fast tuning and seen as a flick of the waterfall */
#define RETUNE_FLUSH_HZ 20000
#define LEVEL_DB        (-34.0f)    /* display level of a bin reading 1.0 */
/* S-meter level of full-scale power: the same reading as the previous code, so the
 * per-band calibrations stay valid */
#ifdef BOARD_RTLSDR
/* The dongle's noise floor reads high on this scale (S7 on 40 m where a radio hears S3-S4):
 * the scale is pressed 10 dB, the station that read just over S9 reads about S8, the noise S5.
 * Settings' S-meter cal trims it further, per band, on this board and the other */
#define SMETER_DB       (LEVEL_DB + 20.103f)
#else
#define SMETER_DB       (LEVEL_DB + 30.103f)
#endif
#define FRAME_MS        (1000 / 15)
#define OEM_SETTLE      4           /* OEM base: frames to drop after a tune */
#define TURNING_MS      500         /* a tune within this of the one before: the dial is turning (#51) */
#define FLOOR_PCT       0.25f       /* noise floor: percentile of the bin groups */
#define FLOOR_GROUP     8
#define COLOUR_BELOW    5.0f        /* waterfall black this far under the noise */
#define COLOUR_RANGE    48.0f

/* Averaged power spectrum of a sliding IQ window: every push of samples runs one FFT of
 * the last nfft samples (they overlap when the pushes are shorter), the powers add up
 * until take() hands out their mean. The FFT runs at most PAN_FFT_MS apart however many
 * pushes arrive: the screen and the S-meter read the panorama at frame rates (15..30/s),
 * and the averages between frames do not need every push's window */
#define PAN_FFT_MS  30
class Panorama {
    size_t             nfft;
    windowcf           hist;
    std::vector<float> win;
    cfloat            *t, *f;
    fftplan            plan;
    std::vector<float> acc;
    /* The S-meter's own average: it reads it at its own rate (15/s), whatever the waterfall's
     * line rate is, so a slow setting no longer slows it down and a fast one no longer jitters it */
    std::vector<float> sm_acc;
    size_t             sm_n = 0;
    size_t             filled = 0;
    size_t             count  = 0;
    uint64_t           last   = 0;
    uint32_t           ms     = PAN_FFT_MS;

  public:
    explicit Panorama(size_t n) : nfft(n), win(n), acc(n, 0.0f), sm_acc(n, 0.0f) {
        hist = windowcf_create(n);
        t    = (cfloat *)calloc(n, sizeof(cfloat));
        f    = (cfloat *)calloc(n, sizeof(cfloat));
        plan = fft_create_plan(n, t, f, LIQUID_FFT_FORWARD, 0);
        dsp_window_bh4(win.data(), n);
    }

    /* The least time between two FFTs: the waterfall's follows its line rate, or a line would
     * come of no new FFT (two frames in a row with nothing to take: a missing line in the picture) */
    void set_fft_ms(uint32_t m) {
        ms = m;
    }

    void reset() {
        windowcf_reset(hist);
        filled = 0;
        count = 0;
        last = 0;
        std::fill(acc.begin(), acc.end(), 0.0f);
        std::fill(sm_acc.begin(), sm_acc.end(), 0.0f);
        sm_n = 0;
    }

    bool ready() const {
        return count > 0;
    }

    void push(cfloat *x, size_t n, bool sample_clock = false) {
        windowcf_write(hist, x, n);
        filled += n;
        if (filled < nfft)
            return;
        if (sample_clock) {
            /* Four RTL packets are 4 ms at every zoom. Keep the overlap at
             * higher zoom so the line rate is independent of USB jitter. */
            filled = nfft - 4 * n;
        } else {
            uint64_t now = get_time();
            if (now - last < ms)
                return;
            last = now;
            filled = nfft;
        }

        cfloat *r;

        windowcf_read(hist, &r);
        for (size_t i = 0; i < nfft; i++) {
            float w = win[i];
            t[i] = cfloat(r[i].real() * w, r[i].imag() * w);   /* by hand: no complex call per bin */
        }
        fft_execute(plan);
        for (size_t i = 0; i < nfft; i++) {
            float p = std::norm(f[i]);
            acc[i]    += p;
            sm_acc[i] += p;
        }
        count++;
        sm_n++;
    }

    /* Mean power per bin, DC in the middle; starts a new average */
    void take(float *out) {
        float k = 1.0f / count;

        for (size_t i = 0; i < nfft; i++)
            out[i] = std::max(acc[(i + nfft / 2) % nfft] * k, 1e-20f);
        std::fill(acc.begin(), acc.end(), 0.0f);
        count = 0;
    }

    /* The S-meter's mean since its last read; the read starts a new average. False when no FFT
     * came since (its window is shorter than the FFT interval, say while tuning) */
    bool sm_take(float *out) {
        if (!sm_n)
            return false;

        float k = 1.0f / sm_n;

        for (size_t i = 0; i < nfft; i++)
            out[i] = std::max(sm_acc[(i + nfft / 2) % nfft] * k, 1e-20f);
        std::fill(sm_acc.begin(), sm_acc.end(), 0.0f);
        sm_n = 0;
        return true;
    }
};

/* A spectrum the base computed (hw_pack_t.psd): the packets between two screen frames are
 * averaged in power, then laid onto the display's bins. Nothing to transform */
class PsdFrames {
    std::vector<float> acc;
    size_t             count = 0;

  public:
    explicit PsdFrames(size_t n) : acc(n, 0.0f) {}

    void reset() {
        std::fill(acc.begin(), acc.end(), 0.0f);
        count = 0;
    }

    bool ready() const {
        return count > 0;
    }

    void push(const float *db, size_t n) {
        if (acc.size() != n)
            acc.assign(n, 0.0f);
        for (size_t i = 0; i < n; i++)
            acc[i] += dsp_db_to_pow(db[i]);
        count++;
    }

    /* Mean level per bin in dB: the middle part (frac of the n bins, 1 for all) stretched over
     * out[m], linear between two bins; starts a new average */
    void take(float *out, size_t m, float frac) {
        size_t n     = acc.size();
        float  k     = 1.0f / count;
        float  width = (n - 1) * std::clamp(frac, 0.0f, 1.0f);
        float  start = (n - 1 - width) * 0.5f;

        for (size_t j = 0; j < m; j++) {
            float  x = start + width * j / (m - 1);
            size_t i = (size_t)x;
            float  f = x - i;
            float  p = i + 1 < n ? acc[i] * (1.0f - f) + acc[i + 1] * f : acc[i];

            out[j] = dsp_pow_to_db(std::max(p * k, 1e-20f));
        }
        reset();
    }
};

static pthread_mutex_t mux = PTHREAD_MUTEX_INITIALIZER;
static bool            ready;

static radio_base_ver_t base_ver;
static uint32_t         caps;           /* radio_caps(): what the base does itself */
static bool             base_decim;     /* the base decimates the IQ for the zoom */
static bool             base_dc_block;  /* the base removes DC from the IQ */
static iirfilt_cccf     dc_block;

static uint8_t       zoom = 1;
static float         zoom_db;           /* narrower bins hold less noise: lift them back */
static std::atomic<float> gain_trim_lin; /* Fine gain, as a linear factor on the IQ */
static firdecim_crcf decim_rx, decim_tx; /* old bases: zoom decimation done here */
static cfloat        iq[RADIO_SAMPLES * 2];     /* bf16 packets carry twice as many */
static cfloat        iq_dec[RADIO_SAMPLES * 2];
static Panorama *sp_rx, *sp_tx, *wf_rx, *wf_tx;
static PsdFrames *psd_sp_rx, *psd_sp_tx, *psd_wf_rx, *psd_wf_tx;   /* HW_CAP_PSD bases */

static float    sp_psd[SPECTRUM_NFFT];
static float    sp_shown[SPECTRUM_NFFT];
static uint64_t sp_time;
static uint32_t sp_freq;

static float    wf_lin[WATERFALL_NFFT];
static float    wf_db[WATERFALL_NFFT];
/* The S-meter's own mean of the FFTs in progress, read every FRAME_MS whatever the waterfall's line
 * rate is (a 5 lines/s setting kept the needle at 5 readings a second before) */
static float    sm_lin[WATERFALL_NFFT];
static uint64_t sm_time;

/* dsp_spectrum_snapshot: the last RX spectrum, copied out under its own lock */
static float           snap_db[WATERFALL_NFFT];
static uint32_t        snap_center, snap_width, snap_seq;
static pthread_mutex_t snap_mux = PTHREAD_MUTEX_INITIALIZER;
static uint64_t wf_time;

static uint32_t cur_freq;
static uint8_t  settle;                 /* frames still to drop after a tune */
static std::atomic<bool> tune_break{false}; /* VFO moved: drop the PSD average in progress */
static bool              snap_spectrum;     /* next spectrum trace replaces, rather than eases */
static uint8_t  after_tx;               /* frames to skip for the colours after TX */

static DspFloorTrack     floor_track;
static uint64_t          floor_time;
static std::atomic<bool> floor_reset{true};

static int32_t      filter_from = 0;
static int32_t      filter_to   = 3000;
static radio_mode_t cur_mode;
#ifdef BOARD_X6200
static std::atomic<float> own_tone_gain{1.0f};  /* cw_own_tone_gain() at the KEY Volume, for the audio thread */
#endif

/* FT8 and other dialogs switch the panorama off to save CPU */
static std::atomic<bool> waterfall_enabled{true};
static std::atomic<bool> spectrum_enabled{true};
/* Spectrum off the screen: its FFT is not run (the walkie bandscope always needs it) */
static std::atomic<bool> spectrum_shown{true};

static firdecim_rrrf audio_decim;
static iirfilt_rrrf  audio_dc;
static float        *audio;

static void set_zoom(uint8_t z);

static uint8_t settle_frames() {
    return base_ver.rev < 8 ? OEM_SETTLE : 0;
}

/* Span of the waterfall FFT in Hz */
static int32_t wf_span();

/* "Line, zoom" (Settings > Display): with it on the picture follows the spectrum's zoom and is
 * made from the narrowed IQ (feed()); with it off the picture keeps the whole span at any zoom.
 * An OEM base (HW_CAP_ZOOM) narrows its own stream, so its waterfall is at the zoom either way */
static bool waterfall_zoomed(void) {
    return base_decim || (params.waterfall_zoom.x && zoom > 1);
}

/* Span of the waterfall FFT in Hz, as the stream feed() pushes it */
static int32_t wf_span() {
    return waterfall_zoomed() ? SPAN_HZ / zoom : SPAN_HZ;
}

/* Amber Trey shows its spectrum strip whatever Settings say */
static bool spectrum_on() {
    return (spectrum_shown || theme_amber) && spectrum_enabled.load(std::memory_order_relaxed);
}

/* * Panorama * */

static void feed(cfloat *x, uint16_t n, firdecim_crcf decim, Panorama *sp, Panorama *wf) {
    float trim = gain_trim_lin.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n; i++) {
        /* the base sends Q, I; the trim (Fine gain: spectrum, waterfall, S-meter and audio
         * together) by hand, so no std::complex call per sample */
        float re = x[i].real();
        float im = x[i].imag();
        if (trim != 1.f) {
            re *= trim;
            im *= trim;
        }
        iq[i] = cfloat(im, re);
    }

    if (!base_dc_block)
        iirfilt_cccf_execute_block(dc_block, iq, n, iq);

    /* The zoom, done here: the IQ is decimated by firdecim (an OEM base decimates its own, and
     * sends the narrowed stream — decim is NULL then). Both the spectrum and, with "Line, zoom"
     * on, the waterfall are made from the narrowed stream: narrower bins, real detail — not the
     * same bins of the whole span spread over fewer Hz, which was a stretch, not a zoom */
    bool  sp_on  = sp && spectrum_on();
    bool  wf_dec = wf && waterfall_zoomed();
#ifdef BOARD_RTLSDR
    constexpr bool sample_clock = true;
#else
    constexpr bool sample_clock = false;
#endif

    if (decim && (sp_on || wf_dec)) {
        size_t m = n / zoom;

        firdecim_crcf_execute_block(decim, iq, m, iq_dec);
        if (sp_on)
            sp->push(iq_dec, m);
        if (wf_dec)
            wf->push(iq_dec, m, sample_clock);
        if (wf && !wf_dec)
            wf->push(iq, n, sample_clock);        /* the picture keeps the whole span: the raw IQ */
    } else {
        if (sp_on)
            sp->push(iq, n);
        if (wf)
            wf->push(iq, n, sample_clock);        /* also when hidden: the S-meter reads it */
    }
}

/* The smoothed trace on the same frequencies, its centre moved up by hz */
static void spectrum_move(int64_t hz) {
    int32_t shift = hz * zoom * SPECTRUM_NFFT / SPAN_HZ;
    int32_t n     = SPECTRUM_NFFT;

    if (shift >= n || shift <= -n) {
        std::fill(sp_shown, sp_shown + n, (float)S_MIN);
    } else if (shift > 0) {
        std::copy(sp_shown + shift, sp_shown + n, sp_shown);
        std::fill(sp_shown + n - shift, sp_shown + n, (float)S_MIN);
    } else if (shift < 0) {
        std::copy_backward(sp_shown, sp_shown + n + shift, sp_shown + n);
        std::fill(sp_shown, sp_shown - shift, (float)S_MIN);
    }
}

/* Keep the smoothed trace on the same frequencies when the centre moves */
static void spectrum_follow(uint32_t freq) {
    if (freq == sp_freq)
        return;

    spectrum_move((int64_t)freq - sp_freq);
    sp_freq = freq;
}

/* The same when the base goes into TX or out of it: Xiegu's X6100 base from 1.1.9 on sends its TX frames as if
 * unzoomed, placed the key tone over the zoom from the dial in CW and CW-R, its receive frames a key tone from it, and
 * says nothing of it in the data (cfg_mode_tx_lo_offset). Not moved, the carrier fading out of the trace after a
 * transmission would be drawn off the line, and the stations fading out as TX begins off theirs (#191). With an IF shift such a
 * base is tuned that far from the dial, its receive spectrum centred there, its TX one on the dial: the trace moves by
 * that too. A base that sends its frequency (freq) is followed by it (spectrum_follow()) */
static void spectrum_follow_tx(bool tx, uint32_t freq) {
    static bool was_tx;

    if (tx == was_tx)
        return;

    int64_t hz = cfg_sm.cp_mode_tx_lo_offset.get() - cfg_sm.cp_mode_lo_offset.get();

    if (!freq)
        hz += cfg_sm.p_band_if_shift.get();

    if (hz)
        spectrum_move(tx ? hz : -hz);
    was_tx = tx;
}

static void spectrum_frame(Panorama *sp, uint64_t now, bool tx, uint32_t freq, uint8_t fft_dec) {
    if (now - sp_time <= FRAME_MS || !sp->ready())
        return;

    sp->take(sp_psd);
    spectrum_follow(freq);
    spectrum_follow_tx(tx, freq);

    /* Quick to rise, slow to fall: a carrier shows at once, the noise trace stays calm
     * and a weak steady carrier stands out of it */
    for (size_t i = 0; i < SPECTRUM_NFFT; i++) {
        float v = dsp_pow_to_db(sp_psd[i]) + LEVEL_DB + zoom_db;
#ifdef BOARD_RTLSDR
        /* F18: the anti-alias FIR rolls the span's edges off (see flatten_waterfall); added to
         * the fresh value here, not to sp_shown, or the smoothing would feed it back and grow it */
        v += hw_antialias_gain_db((int32_t)(((int)i - SPECTRUM_NFFT / 2) * (float)(SPAN_HZ / zoom) / SPECTRUM_NFFT));
#endif
        sp_shown[i] += (v - sp_shown[i]) * (v > sp_shown[i] ? 0.6f : 0.2f);
    }
    spectrum_data(sp_shown, SPECTRUM_NFFT, tx, freq, fft_dec);
    sp_time = now;
}

/* Waterfall lines/s, ten steps: 5, 7.5, 10, 12.5, 15, 20, 25, 30, 40 and 62 a second. A line is
 * the mean of the FFTs since the last one, so a slow setting is quieter as well as slower */
static uint8_t wf_frame_ms() {
    static const uint8_t frame_ms[] = {200, 133, 100, 80, 66, 50, 40, 33, 25, 16};

    return frame_ms[std::clamp(cfg_sm.p_waterfall_speed.get(), 1, 10) - 1];
}

static bool waterfall_frame(Panorama *wf, uint64_t now) {
    /* An FFT at least twice as often as the lines: a line taken with no new FFT since the last
     * one has nothing to show and is missed, which left gaps in the picture at high speeds (at
     * 30 lines a second the line and the FFT ran at the same interval, and one line in two went) */
    uint32_t period = wf_frame_ms();

    /* An FFT on every push, not one or two a line: the line is the mean of the FFTs since the
     * last one, and a line taken from two sparse FFTs only samples the IQ at a couple of
     * instants. This front end carries a ~100 Hz ripple (the mains, plain on this board: the
     * raw packet power dips ~5 dB ten times a second), so a sparse line reads whatever the
     * ripple happened to be at that instant — the horizontal light/dark "zebra". Tiling the
     * whole interval with FFTs makes the line the interval's mean and the ripple averages out
     * (measured on a recording: line-to-line spread 2.5 dB -> 0.25 dB) */
    wf->set_fft_ms(4);
    if (now - wf_time <= period || settle || !wf->ready())
        return false;

    wf->take(wf_lin);
    for (size_t i = 0; i < WATERFALL_NFFT; i++)
        wf_db[i] = dsp_pow_to_db(wf_lin[i]) + LEVEL_DB + zoom_db;
    wf_time = now;
    return true;
}

/* * S-meter and colours * */

static void s_meter(const float *lin) {
    if (dialog_msg_voice_get_state() == MSG_VOICE_RECORD)
        return;

    float bin_hz = (float)wf_span() / WATERFALL_NFFT;
    float p      = dsp_band_power(lin, WATERFALL_NFFT, bin_hz, filter_from, filter_to);

    /* The front end's gain comes off: the S-meter reads the antenna, not the AGC's steps or the
     * RF gain knob (0 on a radio whose base gain never moves). Its offset was measured at the
     * tuner table's middle, where hw_rf_gain_db10() counts 0 */
    meter_update(10.0f * log10f(p) + SMETER_DB - hw_rf_gain_db10() / 10.0f,
                 params.spectrum_beta.x * 0.01f);
}

static void auto_levels(uint64_t now) {
    if (after_tx) {
        after_tx--;
        return;
    }
    if (floor_reset.exchange(false))
        floor_track.reset();

    float dt  = std::min((now - floor_time) / 1000.0f, 0.5f);
    float bin = dsp_noise_floor(wf_lin, WATERFALL_NFFT, FLOOR_GROUP, FLOOR_PCT);
    float est = 10.0f * log10f(std::max(bin, 1e-20f));

    /* A retune can empty the ring: for a moment the bins are silence (-200 dB). That is a
     * gap in the stream, not the band going quiet - the floor holds its last value, so the
     * colour scale does not collapse and the waterfall does not come back saturated white */
    if (est < -150.0f && !std::isnan(floor_track.db))
        est = floor_track.db;

    float db  = floor_track.update(est, dt);

    floor_time = now;

    /* The S-meter greys out what is under the noise in the receive filter */
    float bin_hz = (float)wf_span() / WATERFALL_NFFT;

    meter_set_noise(db + 10.0f * log10f(dsp_band_bins(bin_hz, filter_from, filter_to) / WATERFALL_NFFT)
                    + SMETER_DB - hw_rf_gain_db10() / 10.0f);

    /* The colours are the noise floor's own, and nothing else's: the floor sits COLOUR_BELOW
     * up the scale on every band, mode and gain, the signals rise from it. The scale used to
     * be clamped to S8 (-79 dBm, the S-meter's numbers, which the colours do not use): a band
     * whose floor reads above that - 20 m in the day with the dongle's AGC on, its gain up -
     * had its whole picture in the top colours, yellow and white, while a quiet one (6 m, 2 m)
     * kept the floor at the bottom, blue. The same band's CW and SSB rows, a mode's zoom apart,
     * met at a step. No clamp now: the same picture everywhere, whatever the front end does,
     * and the auto-level offset is the brightness trim */
    float min = db + LEVEL_DB + zoom_db - COLOUR_BELOW;
    float max = min + COLOUR_RANGE;

    spectrum_update_min(min);
    waterfall_update_min(min);
    spectrum_update_max(max);
    waterfall_update_max(max);
}

#ifdef BOARD_RTLSDR
/* F18: the anti-alias FIR rolls off at the span's edges (hw_rtlsdr.c: flat to about +-202 kHz,
 * into the stopband by 256 kHz), so the display's outer ~20% reads low: its edges look less
 * sensitive than its middle. The decimated stream is the input through that FIR, and a bin shows
 * its power, so hw_antialias_gain_db() is the figure to add back and a flat noise floor reads
 * flat to the edges again. On top of that a small left/right slope is left - a tuner a touch off
 * the centre, not the filter (whose own shape is symmetric and already gone): the mirrored noise
 * bins, a median across them to reject individual carriers, estimate it, and only the display
 * colours change. Display only: the demodulator works at the centre, where the filter is flat */
static void flatten_waterfall(uint32_t center, uint32_t span) {
    constexpr int half = WATERFALL_NFFT / 2;
    static uint32_t last_center, last_span;
    static float slope;
    float estimates[half / 2];
    int n = 0;

    for (int i = 0; i < WATERFALL_NFFT; ++i)
        wf_db[i] += hw_antialias_gain_db((int32_t)((i - half) * (float)span / WATERFALL_NFFT));

    for (int k = half / 4; k < 3 * half / 4; ++k) {
        float delta = wf_db[half + k] - wf_db[half - k];
        if (std::isfinite(delta))
            estimates[n++] = delta * half / (2 * k);
    }
    if (n < half / 4) return;
    std::nth_element(estimates, estimates + n / 2, estimates + n);
    float target = std::clamp(estimates[n / 2], -4.f, 4.f);
    if (span != last_span || llabs((int64_t)center - last_center) > RETUNE_FLUSH_HZ)
        slope = target;
    else
        slope += 0.08f * (target - slope);
    last_center = center;
    last_span = span;
    for (int i = 0; i < WATERFALL_NFFT; ++i)
        wf_db[i] -= slope * (i - half) / half;
}
#endif

/* A waterfall frame is in wf_db and wf_lin: the copy for the browser, the waterfall, the colours */
static void frame_out(uint64_t now, bool tx, uint32_t base_freq) {
    uint32_t span = wf_span();

#ifdef BOARD_RTLSDR
    /* F18: correct the displayed bins before the snapshot and the picture both take them, so the
     * browser, the waterfall and the colours all read the same flat floor (display only) */
    if (!tx)
        flatten_waterfall(base_freq, span);
#endif

    if (!tx) {
        pthread_mutex_lock(&snap_mux);
        memcpy(snap_db, wf_db, sizeof(snap_db));
        snap_center = base_freq ? base_freq : cur_freq;
        snap_width  = span;
        snap_seq++;
        pthread_mutex_unlock(&snap_mux);
    }

    if (tx)
        after_tx = 2;
    else
        auto_levels(now);

    if (waterfall_enabled.load(std::memory_order_relaxed))
        waterfall_data(wf_db, WATERFALL_NFFT, tx, base_freq, span);
}

/* * Entry points * */

void dsp_samples(cfloat *buf_samples, uint16_t size, bool tx, uint32_t base_freq, bool vary_freq, uint8_t fft_dec) {
    if (!ready)
        return;

    if (base_freq != 0 && base_freq != cur_freq) {
        int64_t step = llabs((int64_t)base_freq - cur_freq);

        if (step > SPAN_HZ)
            floor_reset = true;   /* another band */

        /* Small steps keep audio continuous. The display has its own boundary below. */
        if (step > RETUNE_FLUSH_HZ) {
#ifdef BOARD_RTLSDR
            /* The dial turned: the demodulator's AGC, phase and filters are of the old frequency,
             * they start clean so the retune is not a burst in the headphones */
            rx_demod_retune();
#else
            wf_rx->reset();
            sp_rx->reset();
#endif
        }
        cur_freq = base_freq;
    }
    if (fft_dec && fft_dec != zoom)
        set_zoom(fft_dec);

    uint64_t now = get_time();

    if (settle)
        settle--;

    Panorama *sp = tx ? sp_tx : sp_rx;
    Panorama *wf = vary_freq ? NULL : (tx ? wf_tx : wf_rx);

    pthread_mutex_lock(&mux);
#ifdef BOARD_RTLSDR
    /* No FFT window or accumulated power may straddle two RF centres.
     * Mixed USB packets still feed audio, even when tuning continuously. */
    static uint32_t display_hz;
    if (vary_freq) {
        sp = nullptr;
        display_hz = 0;
    } else if (!tx && base_freq && base_freq != display_hz) {
        wf_rx->reset();
        sp_rx->reset();
        if (decim_rx)
            firdecim_crcf_reset(decim_rx);
        display_hz = base_freq;
    }
#endif
    feed(buf_samples, size, tx ? decim_tx : decim_rx, sp, wf);
#ifdef BOARD_RTLSDR
    /* This board has no base: the demodulator of the audio is here, on the IQ of feed() */
    rx_demod_feed(iq, size, filter_from, filter_to, (int)cur_mode, tx);
#endif
    if (sp && spectrum_on())
        spectrum_frame(sp, now, tx, base_freq, fft_dec);
    pthread_mutex_unlock(&mux);

    bool line = wf && waterfall_frame(wf, now);

    /* The S-meter at its own 15 readings a second, whatever the waterfall's line rate is
     * (its own average, so a line taken meanwhile does not empty what it reads) */
    if (wf && !settle && now - sm_time >= FRAME_MS && wf->sm_take(sm_lin)) {
        sm_time = now;
        s_meter(sm_lin);
    }
    if (!line)
        return;

    frame_out(now, tx, base_freq);
}

/* The base's own spectrum (HW_CAP_PSD, the X6200): n bins in dB over span_hz around the tuned
 * frequency, the lowest first, one packet of the base. The base's steps are wider than the
 * screen's span: its middle part is shown. The base's S-meter reading replaces the one summed
 * from the bins. Nothing says where the base is tuned: the GUI's frequency, as with an OEM
 * X6100 base */
void dsp_psd(const float *db, uint16_t n, uint32_t span_hz, bool tx, int16_t smeter_dbm) {
    if (!ready)
        return;

    uint64_t now  = get_time();
    float    frac = span_hz ? (float)wf_span() / span_hz : 1.0f;
    bool     jumped = tune_break.exchange(false, std::memory_order_relaxed);

    if (settle)
        settle--;

    PsdFrames *sp = tx ? psd_sp_tx : psd_sp_rx;
    PsdFrames *wf = tx ? psd_wf_tx : psd_wf_rx;

    pthread_mutex_lock(&mux);
    /* Packets since the last line were averaged as one frequency. A tune in between left the
     * carrier from the old centre in the new line, on the side the dial came from. */
    if (jumped) {
        sp->reset();
        wf->reset();
        snap_spectrum = true;
    }
    if (spectrum_on()) {
        sp->push(db, n);
        if (now - sp_time > FRAME_MS && sp->ready()) {
            sp->take(sp_psd, SPECTRUM_NFFT, frac);
            for (size_t i = 0; i < SPECTRUM_NFFT; i++) {
                float v = sp_psd[i] + zoom_db;

                if (snap_spectrum)
                    sp_shown[i] = v;
                else
                    sp_shown[i] += (v - sp_shown[i]) * (v > sp_shown[i] ? 0.6f : 0.2f);
            }
            snap_spectrum = false;
            spectrum_data(sp_shown, SPECTRUM_NFFT, tx, 0, zoom);
            sp_time = now;
        }
    }
    wf->push(db, n);
    pthread_mutex_unlock(&mux);

    if (now - wf_time <= wf_frame_ms() || settle || !wf->ready())
        return;

    wf->take(wf_db, WATERFALL_NFFT, frac);
    /* The lift for the zoom, and the linear powers auto_levels() reads on the scale of the IQ path */
    for (size_t i = 0; i < WATERFALL_NFFT; i++) {
        wf_lin[i] = dsp_db_to_pow(wf_db[i] - LEVEL_DB);
        wf_db[i] += zoom_db;
    }
    wf_time = now;

    if (dialog_msg_voice_get_state() != MSG_VOICE_RECORD)
        meter_update(smeter_dbm, params.spectrum_beta.x * 0.01f);
    frame_out(now, tx, 0);
}

static void set_zoom(uint8_t z) {
    if (z == zoom)
        return;

    pthread_mutex_lock(&mux);
    zoom = z;

    if (decim_rx) {
        firdecim_crcf_destroy(decim_rx);
        firdecim_crcf_destroy(decim_tx);
        decim_rx = decim_tx = NULL;
    }
    if (zoom > 1 && !base_decim) {
        /* 80 dB stopband: strong signals out of the zoomed span do not fold into it.
         * The scale keeps the noise of a bin where it was at zoom 1. */
        decim_rx = firdecim_crcf_create_kaiser(zoom, 12, 80.0f);
        decim_tx = firdecim_crcf_create_kaiser(zoom, 12, 80.0f);
        firdecim_crcf_set_scale(decim_rx, sqrtf(1.0f / zoom));
        firdecim_crcf_set_scale(decim_tx, sqrtf(1.0f / zoom));
    }
    std::fill(sp_shown, sp_shown + SPECTRUM_NFFT, (float)S_MIN);
    sp_rx->reset();
    wf_rx->reset();
    psd_sp_rx->reset();
    psd_wf_rx->reset();
    floor_reset = true;
    pthread_mutex_unlock(&mux);
}

/* Fine gain: the trim in dB, applied by feed() to every IQ block */
static void on_gain_trim_change(Subject *subj, void *user_data) {
    gain_trim_lin.store(powf(10.f, cfg_sm.p_gain_trim.get() / 20.f), std::memory_order_relaxed);
    floor_reset = true;   /* the levels start again under the new trim */
}

static void on_zoom_change(Subject *subj, void *user_data) {
    int32_t z = cfg_sm.p_mode_zoom.get();

    if (!(caps & HW_CAP_ZOOM)) {    /* an SBC, the stub: the IQ is decimated here, by feed() */
        /* Narrower bins hold less noise: lifted back, as for a base that decimates itself */
        zoom_db = 3.0f * log2f(z);
        floor_reset = true;
        set_zoom(z);
        return;
    }
    /* Narrower bins hold less noise: lifted back (the base that sends its spectrum halves its
     * bins with the zoom too) */
    zoom_db = 3.0f * log2f(z);
    floor_reset = true;
    /* The OEM X6100 base from 1.1.9 decimates but does not report the zoom back; a base that
     * sends its spectrum says nothing either */
    if (base_ver.rev < 8)
        set_zoom(z);
}

static void on_filter_change(Subject *subj, void *user_data) {
    int32_t low   = cfg_sm.cp_cur_filter_low.get();
    int32_t high  = cfg_sm.cp_cur_filter_high.get();
    int32_t shift = cfg_sm.p_band_if_shift.get();

    switch (cfg_sm.cp_cur_mode.get()) {
        case radio_mode_lsb:
        case radio_mode_lsb_dig:
        case radio_mode_cwr:    /* below the carrier */
            filter_from = shift - high;
            filter_to   = shift - low;
            break;

        case radio_mode_am:
        case radio_mode_nfm:    /* both sides */
        case radio_mode_sam:
        case radio_mode_wfm:
            filter_from = shift - high;
            filter_to   = shift + high;
            break;

        default:
            filter_from = shift + low;
            filter_to   = shift + high;
            break;
    }
}

static void on_mode_change(Subject *subj, void *user_data) {
    cur_mode = (radio_mode_t)cfg_sm.cp_cur_mode.get();
}

static void on_freq_change(Subject *subj, void *user_data) {
    static uint64_t last_ms;
    uint64_t        now = get_time();

    /* From rest the base's next frames may still be of the frequency before: dropped. With the dial
     * turning, each step renewed the drop and the waterfall stood still until it rested (#51): the
     * frames come as they are then, at most a step behind (waterfall_view.c draws but does not keep
     * them). The average already in progress is of the frequency before, so it does not join this one. */
    tune_break.store(true, std::memory_order_relaxed);
    settle = now - last_ms > TURNING_MS ? settle_frames() : 0;
    last_ms = now;
#ifndef BOARD_RTLSDR
    if (base_ver.rev < 8)
        cur_freq = static_cast<SubjectT<int32_t> *>(subj)->get();
#endif
}

#ifdef BOARD_X6200
static void on_key_vol_change(Subject *subj, void *user_data) {
    own_tone_gain = cw_own_tone_gain(cfg_sm.p_key_vol.get());
}
#endif

static void on_spectrum_show(Subject *subj, void *user_data) {
    spectrum_shown = cfg_sm.p_spectrum_show.get() || cfg_sm.p_walkie.get();
}

void dsp_init() {
    base_ver = radio_base_ver();
    caps = radio_caps();
    base_decim = (caps & HW_CAP_ZOOM) != 0;
    base_dc_block = base_ver.rev >= 8;

    sp_rx = new Panorama(SPECTRUM_NFFT);
    sp_tx = new Panorama(SPECTRUM_NFFT);
    wf_rx = new Panorama(WATERFALL_NFFT);
    wf_tx = new Panorama(WATERFALL_NFFT);
    psd_sp_rx = new PsdFrames(RADIO_SAMPLES);
    psd_sp_tx = new PsdFrames(RADIO_SAMPLES);
    psd_wf_rx = new PsdFrames(RADIO_SAMPLES);
    psd_wf_tx = new PsdFrames(RADIO_SAMPLES);
    std::fill(sp_shown, sp_shown + SPECTRUM_NFFT, (float)S_MIN);

    /* DC blocker: keep the RTL corner near 8 Hz as the IQ rate changes,
     * so the notch it leaves on the dongle's LO - hidden under the VFO line at zoom 1 - stays under
     * a pixel even at zoom 16, where 200 Hz was a tens-of-pixels dark band by the line (#22) */
#ifdef BOARD_RTLSDR
    dc_block = iirfilt_cccf_create_dc_blocker(2.0f * M_PI * 8 / SPAN_HZ);
#else
    dc_block = iirfilt_cccf_create_dc_blocker(0.0002f);
#endif
    settle = settle_frames();
    sp_time = wf_time = sm_time = floor_time = get_time();

    /* Decoders: 1/4 of the capture rate, DC removed under 50 Hz */
    audio       = (float *)malloc(AUDIO_CAPTURE_RATE * sizeof(float));
    audio_decim = firdecim_rrrf_create_kaiser(AUDIO_DECIM, 7, 60.0f);
    firdecim_rrrf_set_scale(audio_decim, 1.0f / AUDIO_DECIM);
    audio_dc    = iirfilt_rrrf_create_dc_blocker(M_PI * 50.0f * AUDIO_DECIM / AUDIO_CAPTURE_RATE);

    cfg_sm.p_spectrum_show.subscribe_and_notify(on_spectrum_show);
    cfg_sm.p_walkie.subscribe(on_spectrum_show);
    cfg_sm.p_mode_zoom.subscribe_and_notify(on_zoom_change);
    cfg_sm.p_gain_trim.subscribe_and_notify(on_gain_trim_change);

    cfg_sm.p_band_if_shift.subscribe(on_filter_change);
    cfg_sm.cp_cur_filter_low.subscribe(on_filter_change);
    cfg_sm.cp_cur_filter_high.subscribe_and_notify(on_filter_change);
    cfg_sm.cp_cur_mode.subscribe_and_notify(on_filter_change);
    cfg_sm.cp_cur_mode.subscribe_and_notify(on_mode_change);
    cfg_sm.cp_fg_freq.subscribe(on_freq_change);
#ifdef BOARD_X6200
    cfg_sm.p_key_vol.subscribe_and_notify(on_key_vol_change);
#endif

#ifdef BOARD_RTLSDR
    rx_demod_init();
#endif

    ready = true;
}

void dsp_reset() {
    settle = settle_frames();
    iirfilt_cccf_reset(dc_block);
    sp_rx->reset();
    sp_tx->reset();
    wf_rx->reset();
    wf_tx->reset();
    psd_sp_rx->reset();
    psd_sp_tx->reset();
    psd_wf_rx->reset();
    psd_wf_tx->reset();
}

void dsp_set_waterfall_enabled(bool enabled) {
    waterfall_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        settle = 4;
        wf_time = get_time();
    }
}

void dsp_set_spectrum_enabled(bool enabled) {
    spectrum_enabled.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        settle = 4;
        sp_time = get_time();
    }
}

/* * Audio for the decoders * */

static auto decoder_sink() -> void (*)(unsigned int, float *) {
    if (rtty_get_state() == RTTY_RX)
        return rtty_put_audio_samples;
    if (cur_mode == radio_mode_cw || cur_mode == radio_mode_cwr)
        return cw_audio_wanted() ? cw_put_audio_samples : NULL;
    return dialog_need_audio() ? dialog_audio_samples : NULL;
}

bool dsp_rx_audio_wanted(void) {
    return ready && (screen_rec_audio_wanted() || dialog_msg_voice_get_state() == MSG_VOICE_RECORD ||
                     dialog_freedv_is_recording() || vnet_mic() || vnet_rx_wanted() ||
                     recorder_is_on() || decoder_sink());
}

void dsp_put_audio_samples(size_t nsamples, int16_t *samples) {
    if (!ready)
        return;

    static float   block[AUDIO_DECIM];
    static uint8_t fill;

    screen_rec_put_audio_samples(nsamples, samples);

    if (dialog_msg_voice_get_state() == MSG_VOICE_RECORD) {
        dialog_msg_voice_put_audio_samples(nsamples, samples);
        return;
    }
    if (dialog_freedv_is_recording()) {     /* RADE: the hand mic goes to the encoder */
        freedv_tx_put_mic(nsamples, samples);
        return;
    }
    if (vnet_mic()) {                       /* Zello, SVXConnect: the hand mic goes to the network, never on the air */
        vnet_put_mic(nsamples, samples);
        return;
    }
    vnet_put_rx(nsamples, samples);         /* their Simplex repeater: the squelch, RF to the network */
    if (recorder_is_on())
        recorder_put_audio_samples(nsamples, samples);

    auto sink = decoder_sink();

    if (!sink)
        return;

    size_t out = 0;

    for (size_t i = 0; i < nsamples; i++) {
        block[fill++] = samples[i] / 32768.0f;
        if (fill == AUDIO_DECIM) {
            float v;

            fill = 0;
            firdecim_rrrf_execute(audio_decim, block, &v);
            iirfilt_rrrf_execute(audio_dc, v, &audio[out++]);
        }
    }
#ifdef BOARD_X6200
    /* The X6200's base keying in CW: its sidetone, far under the band's level, raised for the decoder and the CW
     * Trainer (cw_own_tone.h, #198, #199) */
    if (sink == cw_put_audio_samples && radio_get_state() == RADIO_TX) {
        float g = own_tone_gain;

        for (size_t i = 0; i < out; i++)
            audio[i] = cw_own_tone_apply(audio[i], g);
    }
#endif
    if (out)
        sink(out, audio);
}

bool dsp_spectrum_snapshot(float *db, uint16_t n, uint32_t *center_hz, uint32_t *width_hz, uint32_t *seq) {
    pthread_mutex_lock(&snap_mux);
    bool ok = snap_seq > 0 && n <= WATERFALL_NFFT;
    if (ok) {
        memcpy(db, snap_db, n * sizeof(float));
        *center_hz = snap_center;
        *width_hz  = snap_width;
        *seq       = snap_seq;
    }
    pthread_mutex_unlock(&snap_mux);
    return ok;
}
