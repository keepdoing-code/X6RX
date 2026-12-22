# X6RX — Compact Standalone SDR Receiver

X6RX is a self-contained, **receive-only SDR receiver** for Linux single-board
computers. It is derived from **[OpenX6X00](https://github.com/Guru-RF/OpenX6X00)**
— the open firmware for the Xiegu X6100/X6200 — and runs on a
**Banana Pi M2 Zero + [RTL-SDR Blog V4](https://www.rtl-sdr.com/rtl-sdr-blog-v4-dongle/)**
with an 800×480 touchscreen.

![X6RX main screen: tuning, S-meter and waterfall on the 40 m band](docs/screenshots/x6rx-main.png)

*Live screenshot from a Banana Pi M2 Zero with RTL-SDR Blog V4 · 800×480 touchscreen.*

![X6RX 3D waterfall on the 40 m band](docs/screenshots/x6rx-3d.png)

*3D waterfall view — 40 m band, 7200 kHz LSB.*

The interface is built with LVGL, and demodulation, AGC, the spectrum and the
waterfall are all done in software. Receive chain: **2.56 MS/s → FIR ÷10 → 256 kS/s**.

## Features

- Software demodulation (AM/SSB/CW, FM/WFM) with software AGC and RF gain.
- Spectrum and waterfall (2D and 3D), multiple speeds and zoom levels.
- Digital modes decoded on the board: FT8/FT4, WSPR, JS8, DMR voice, RADE/FreeDV, CW and RTTY.
- Winlink/ARDOP and Mercury host-mode support.
- DX cluster calls shown on the waterfall; CAT and TCI control.
- Built-in web configurator, themes and optional voice announcements.

## Sources and libraries

The project stands on the work of others. Each name links to its upstream source:

- **[OpenX6X00](https://github.com/Guru-RF/OpenX6X00)** — the X6100/X6200 open firmware by Giovanni Ricciardi IU1WXY / RF.Guru; X6RX is its RX-only SBC port.
- **[LVGL](https://github.com/gdyuldin/lvgl)** (with [lv_drivers](https://github.com/lvgl/lv_drivers)) — the embedded GUI toolkit used for the whole interface.
- **[liquid-dsp](https://github.com/jgaeddert/liquid-dsp)** (v1.4.0) — digital signal processing.
- **[ft8_lib](https://github.com/gdyuldin/ft8_lib)** — FT8/FT4 decoding.
- **[js8core](https://github.com/js8call/js8call)** — the JS8 modem from JS8Call.
- **[wsprd](https://github.com/Guenael/rtlsdr-wsprd)** — the WSPR decoder from WSJT-X by K1JT and K9AN.
- **[mbelib](https://github.com/szechyjs/mbelib)** — AMBE+2 voice decoding for DMR.
- **[ardopcf](https://github.com/pflarue/ardop)** — the ARDOP HF modem.
- **[mercury](https://github.com/Rhizomatica/mercury)** — the Mercury HF modem from Rhizomatica's HERMES project.
- **[RHVoice](https://github.com/RHVoice/RHVoice)** — speech synthesis for voice announcements.
- **[RADE](https://github.com/freedv/rade_c)** (FreeDV) with **[Opus](https://github.com/xiph/opus)** — the RADE digital-voice decoder.
- **[RTL-SDR Blog V4](https://www.rtl-sdr.com/rtl-sdr-blog-v4-dongle/)** — the USB radio receiver used as the RF front end.
- **[Banana Pi M2 Zero](https://www.banana-pi.org/)** — the single-board computer the receiver runs on.

Provenance, fixed revisions, authors and per-component licenses are recorded in
[docs/PROVENANCE.md](docs/PROVENANCE.md).

## Build

All sources are in this repository — no submodules or nested clones, and LVGL is
committed as plain files. From the repository root, with Docker running:

```sh
track-a/run.sh image
track-a/run.sh liquid
track-a/run.sh deps
track-a/run.sh gui
track-a/make-artifacts.sh
```

The result goes to `track-a/out/`. Preparing and installing on the board is
covered in [Build and deploy](docs/BUILD-AND-DEPLOY.md).

## Documentation

| Document | Contents |
|---|---|
| [State](state.md) | Last verified build and the point to continue from |
| [Build and deploy](docs/BUILD-AND-DEPLOY.md) | Environment, artifacts, installation, SSH, diagnostics |
| [Architecture](docs/ARCHITECTURE.md) | Threads, DSP, audio, spectrum, waterfall |
| [Plan](docs/FIX-PLAN.md) | Tasks and the record of fixes |
| [Provenance and licenses](docs/PROVENANCE.md) | Upstream revisions, authorship, component licenses |
| [Agent notes](AGENTS.md) | How to work on the project |
| [Archive](archive/README.md) | Older instructions, research and backups |

## Structure

- `src/` — the application and the `hw/rtlsdr/` backend.
- `lvgl/`, `lv_drivers/`, `third-party/` — dependencies with their upstream licenses.
- `rootfs/`, `images/`, `po/`, `sql/`, `themes/`, `assets/` — resources and settings.
- `track-a/`, `prepare-m2-zero.sh` — build and board preparation.
- `host/`, `tools/`, `webserver/` — development and helper tooling.
- `docs/` — working documentation; `docs/upstream/` — references from the source project.
- `archive/` — material not part of the current SBC build.

## License

The upstream OpenX6X00 license is kept in [LICENSE](LICENSE) (LGPL 2.1).
Individual components and resources carry their own licenses and restrictions;
see [PROVENANCE.md](docs/PROVENANCE.md). Copyright notices are preserved.
