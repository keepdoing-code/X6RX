/*
 *  SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  Xiegu X6100 LVGL GUI
 *
 *  The receiver's demodulator for the boards without a base (the SBC port): the IQ of
 *  the SDR becomes the audio of the headphones and of the decoders, the same way the
 *  X6100's base does it there.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <liquid/liquid.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The demodulator's chain, built once and fed from dsp_samples(): 512 IQ samples at
 * 100 kHz, the filter band relative to the dial, the mode and the TX state. On TX it
 * takes nothing and clears what the headphones still hold. */
void rx_demod_init(void);
void rx_demod_feed(liquid_float_complex *iq, uint16_t n, int32_t filter_from, int32_t filter_to, int mode, bool tx);
/* The dial changed frequency: hw emptied its ring, but the demodulator still holds the old
 * frequency's gain, phase and filter state. This clears them and starts the audio in softly,
 * so a retune is not heard as a burst and the noise does not settle over seconds */
void rx_demod_retune(void);
void rx_demod_destroy(void);

#ifdef __cplusplus
}
#endif
