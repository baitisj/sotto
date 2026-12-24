# SNT1-Inspired Fast Synthesizer for Sotto (`FX_FAST_SYNTH`)

Decoder-side synthesis upgrades inspired by [SanoTTS](https://github.com/Ampixa/sanoTTS)'s
harmonic-plus-noise architecture, implemented clean-room under MIT in
[`c/fixed/sotto_fx_dec.c`](../c/fixed/sotto_fx_dec.c) with **zero bitstream changes**
(100% wire-compatible with Sotto 2400, 1200, 600, and 400, and bit-exact `fx_dec_info_t`
handoff to `sotto_fx_hiss.c`).

Default builds remain bit-for-bit identical to Sotto main; each stage is gated behind its
own compile-time flag, with `-DFX_FAST_SYNTH` enabling all five together.

## Compile-Time Flags

| Flag | Stage | What it changes |
|---|---|---|
| `-DFX_SKIP_UNV_MP` | Stage 1 | Skip `min_phase()` on unvoiced halves (`!vc`); assign `rnd_phase(d)` directly. |
| `-DFX_FFT_MP` | Stage 2 | 128-point real FFT cepstral `min_phase()` via Sotto's existing 64-pt `fx_fft` + `fx_cos512`; drops `fx_mp_cos`/`fx_mp_sin` (−8,064 B flash). |
| `-DFX_GLOTTAL_DISP` | Stage 3 | Clean-room MIT 2-stage all-pass glottal phase dispersion (`fx_glottal_ph[65]`, 130 B ROM, `a = 0.72, 0.45`) added to voiced harmonics. |
| `-DFX_WAVETABLE` | Stage 4 | 256-sample single-period voiced wavetable built with 128-pt complex `fx_fft` (256-pt real IFFT), Q32 phase accumulator with sample-accurate linear `f0` glide, and 10 ms table cross-fade. |
| `-DFX_IFFT_NOISE` | Stage 5 | 256-point real IFFT broadband noise for unvoiced (`v == 0`, 125–3969 Hz) and `MIXED` (`v == 2`, 1000–3969 Hz) using the same `fx_fft`, Parseval dB power normalization (−0.51 dB Hann vs. `fx_pn` factor), and 160-sample periodic Hann 50% COLA (`fx_hann80[81]`, 162 B ROM). |
| `-DFX_FAST_SYNTH` | All 5 | Enables all five flags together. Under `--gc-sections`, also drops `fx_oa_block`, `fx_cs512` (−2,048 B BSS RAM on M0), and `fx_pn` (−320 B flash). |

All five stages follow `c/fixed/fx.h` rules: exact-width types, 40-bit C55x accumulator safety
(`-DFX_CHECK`), zero `__aeabi_lmul` on Cortex-M0 (`-DFX_NARROW_MUL`), Cortex-M4 DSP parity
(`-DFX_ARM_DSP`), and K6 low-stack arena compatibility (`-DFX_SYNTH_STATE`).

---

## Pre-Implementation Simulation Results

Driven from bit-identical decoded 10 ms Sotto half-frames `(wo, v, en, g, rk[20])` dumped
out of `c/fixed/sotto_fx_dec.c` (`v3.7`) on real `sotto_enc_fx` bitstreams.

### Real Human Speech — 44 s (`ve9qrp` 15 s + `libri3436` 15 s + `libri198` 14 s)

Unvoiced frame fraction: `ve9qrp` 39.1%, `libri3436` 25.7%, `libri198` 32.7% (mean 32.5%).

**Sotto 2400 (v3.7):**

| Ablation | NB PESQ ↑ | `ovrl` ↑ | `sig` ↑ | `bak` ↑ | Crest pk ↓ | p99.5 ↓ |
|---|---:|---:|---:|---:|---:|---:|
| `0. sotto_fx_ref` (unmodified baseline) | 3.028 | 2.98 | 3.44 | 3.69 | 20.1 dB | 13.4 dB |
| `1. skip_unv_mp` (`if (vc)`) | 3.022 | 2.95 | 3.42 | 3.65 | 20.1 dB | 13.4 dB |
| `2. fft_mp_128` (128-pt real FFT cepstrum) | **3.060** | **3.06** | **3.48** | **3.78** | 20.0 dB | 13.5 dB |
| `3. glottal_allpass` (1-stage AP) | 3.052 | 3.00 | 3.43 | 3.74 | 19.6 dB | 13.3 dB |
| `4. glottal_lf` (2-stage AP, MIT) | **3.079** | 2.96 | 3.40 | 3.70 | 19.6 dB | 13.2 dB |
| `5. glottal_quad` (Schroeder) | 3.032 | 3.07 | 3.47 | 3.80 | 20.1 dB | 13.4 dB |
| `7. ifft_noise_256` (unv/MIXED IFFT) | 2.995 | 2.94 | 3.42 | 3.63 | 20.0 dB | 13.5 dB |
| `8. wavetable_256` (voiced WT + linear `f0`) | **3.063** | **3.10** | **3.48** | **3.85** | 19.8 dB | 13.6 dB |
| `11. FULL` (WT + IFFT noise + `glottal_lf`) | 3.020 | 2.98 | 3.46 | 3.64 | **19.2 dB** | 13.3 dB |

**Sotto 1200 (v3.7):**

| Ablation | NB PESQ ↑ | `ovrl` ↑ | `sig` ↑ | `bak` ↑ | Crest pk ↓ | p99.5 ↓ |
|---|---:|---:|---:|---:|---:|---:|
| `0. sotto_fx_ref` (unmodified baseline) | 2.821 | 3.02 | 3.43 | 3.78 | 19.7 dB | 13.4 dB |
| `1. skip_unv_mp` | 2.806 | 3.03 | 3.44 | 3.78 | 19.7 dB | 13.4 dB |
| `2. fft_mp_128` | **2.847** | 2.99 | 3.41 | 3.76 | 19.8 dB | 13.5 dB |
| `4. glottal_lf` | 2.836 | 2.96 | 3.40 | 3.74 | **19.2 dB** | 13.3 dB |
| `8. wavetable_256` | 2.807 | 2.99 | 3.43 | 3.70 | 19.7 dB | 13.6 dB |
| `11. FULL` (WT + IFFT noise + `glottal_lf`) | 2.778 | 2.96 | 3.43 | 3.65 | **19.3 dB** | 13.4 dB |

### Kokoro `af_heart` — 45 Round-2 Sentences (344 words, Sotto 1200)

| Ablation | `wer_pk` ↓ | `wer_wh` ↓ | NB PESQ ↑ | `ovrl` ↑ | `sig` ↑ | p99.5 ↓ |
|---|---:|---:|---:|---:|---:|---:|
| `0. sotto_fx_ref` (unmodified baseline) | 0.046 | 0.105 | 2.422 | 2.67 | 3.03 | 11.8 dB |
| `1. skip_unv_mp` | **0.040** | 0.102 | 2.413 | 2.65 | 3.03 | 11.8 dB |
| `2. fft_mp_128` | 0.052 | 0.112 | 2.447 | 2.65 | 3.04 | 12.2 dB |
| `4. glottal_lf` | 0.049 | 0.110 | **2.450** | 2.64 | 3.03 | **11.6 dB** |
| `7. ifft_noise_256` | 0.052 | 0.119 | 2.437 | 2.62 | 3.05 | 12.2 dB |
| `8. wavetable_256` | 0.046 | **0.101** | 2.423 | **2.72** | 3.09 | 12.3 dB |
| `10. FULL` (WT + IFFT noise + `glottal_lf`) | **0.040** | 0.125 | 2.404 | 2.67 | **3.11** | 11.7 dB |

---

## Measured Cortex-M0 Results (KD32F328 @ 96 MHz, 2 Flash Wait States)

Measured via `LR=1 sh tools/cm0_build.sh ...` and `c/fixed/cm0/run.py --lr` on 5 s of
`ve9qrp` (125 Sotto 1200 superframes, ARMv6-M `clang 18` `-O2`, 2 flash wait states):

| Build | Mean MHz | p99 MHz | Worst MHz | ms / 20 ms (@ 96 MHz) | Heap | Stack | BSS Δ | Flash |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **Baseline (`main`)** | 59.14 | 74.23 | 74.56 | 12.32 / 15.53 | 1,144 B | 2,860 B | 0 B | 110,441 B |
| Stage 1 (`-DFX_SKIP_UNV_MP`) | 50.66 | 65.49 | 66.19 | 10.55 / 13.79 | 1,144 B | 2,844 B | 0 B | 110,697 B |
| Stage 1+2 (`+FX_FFT_MP`) | 43.65 | 53.78 | 54.48 | 9.09 / 11.35 | 1,144 B | 3,780 B | 0 B | 101,853 B (−8,588 B) |
| Stage 1–4 (`+FX_GLOTTAL_DISP +FX_WAVETABLE`) | 42.73 | 58.38 | 61.80 | 8.90 / 12.88 | 2,176 B | 4,868 B | 0 B | 102,759 B (−7,682 B) |
| **FULL `-DFX_FAST_SYNTH`** | **27.98** | **35.63** | **42.26** | **5.83 / 8.80** | 1,696 B | 3,420 B | **−2,056 B** | **101,665 B (−8,776 B)** |
| **FULL `-DFX_FAST_SYNTH -DFX_SYNTH_STATE` (K6)** | **27.87** | **35.50** | **42.12** | **5.81 / 8.77** | 3,824 B | **1,372 B** | **−2,056 B** | **101,741 B (−8,700 B)** |

Highlights from the Cortex-M0 ELF (`llvm-size` / `llvm-nm` / `cm0/run.py --pcm`):

- **−52.9% mean CPU** (`59.14 → 27.87 MHz`, `12.32 → 5.81 ms` per 20 ms frame at 96 MHz) and
  **−43.5% worst-case CPU** (`74.56 → 42.12 MHz`, fitting even inside a 48 MHz UV-K5 / DP32G030).
- **−8,776 B flash:** `--gc-sections` drops `fx_mp_cos` (4,032 B), `fx_mp_sin` (4,032 B),
  `fx_mp_sums` (864 B), `fx_oa_block` (776 B), and `fx_pn` (320 B), while adding only
  `fx_glottal_ph` (130 B) and `fx_hann80` (162 B).
- **−2,056 B BSS RAM (`fx_cs512` dropped):** Net persistent RAM (`heap + BSS`) drops by
  **−1,504 B** (`3,200 B → 1,696 B`), and K6 `-DFX_SYNTH_STATE` stack drops to **1,372 B**.
- **Bit-exact cross-target parity:** Real Cortex-M0 ELF PCM output (`--pcm`), `-DFX_NARROW_MUL`,
  `-DFX_NARROW_MUL -DFX_SYNTH_STATE`, `-DFX_ARM_DSP`, and x86 `-DFX_CHECK` produce identical bytes.

---

## Measured Fixed-Point C Audio Quality (43.9 s Real Human Speech)

Compiled fixed-point C decoder (`c/fixed/sotto_fx_dec.c`, `v3.7`, `-DFX_CHECK`) scored across
`male_ve9qrp` (15.0 s), `male_libri3436` (15.0 s), and `female_libri198` (13.9 s) using
delay-aligned `sim/audio_race.py` (NB PESQ, ESTOI) and DNSMOS:

### Sotto 2400 (Fixed-Point C)

| Build | NB PESQ ↑ | ESTOI ↑ | `ovrl` ↑ | `sig` ↑ | `bak` ↑ | RMS | Crest pk ↓ | p99.5 ↓ |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `0. baseline` | 3.079 | 0.826 | 2.99 | 3.46 | 3.70 | −25.92 dB | 20.9 dB | 13.4 dB |
| `1. -DFX_SKIP_UNV_MP` | 3.064 | 0.826 | 2.99 | 3.44 | 3.72 | −25.92 dB | 20.9 dB | 13.4 dB |
| `2. -DFX_FFT_MP` | 3.077 | 0.826 | 2.99 | 3.46 | 3.70 | −25.92 dB | 20.9 dB | 13.4 dB |
| `3. -DFX_GLOTTAL_DISP` | 3.115 | 0.826 | 3.00 | 3.46 | 3.70 | −25.91 dB | 19.8 dB | **13.0 dB** |
| `4. -DFX_WAVETABLE` | **3.135** | **0.833** | **3.12** | **3.52** | **3.84** | −25.75 dB | 20.5 dB | 13.4 dB |
| `5. -DFX_IFFT_NOISE` | 3.019 | 0.819 | 2.93 | 3.44 | 3.57 | −25.93 dB | 20.9 dB | 13.4 dB |
| **`6. -DFX_FAST_SYNTH`** | **3.131** | 0.824 | 2.95 | 3.48 | 3.56 | −25.77 dB | **19.6 dB** | 13.1 dB |

### Sotto 1200 (Fixed-Point C)

| Build | NB PESQ ↑ | ESTOI ↑ | `ovrl` ↑ | `sig` ↑ | `bak` ↑ | RMS | Crest pk ↓ | p99.5 ↓ |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `0. baseline` | 2.811 | 0.776 | 3.00 | 3.41 | 3.80 | −25.93 dB | 20.3 dB | 13.4 dB |
| `1. -DFX_SKIP_UNV_MP` | 2.802 | 0.777 | 3.01 | 3.43 | 3.78 | −25.93 dB | 20.3 dB | 13.4 dB |
| `2. -DFX_FFT_MP` | 2.823 | 0.776 | 3.00 | 3.41 | 3.80 | −25.93 dB | 20.3 dB | 13.4 dB |
| `3. -DFX_GLOTTAL_DISP` | 2.792 | 0.776 | 3.00 | 3.41 | 3.77 | −25.92 dB | 20.0 dB | **13.2 dB** |
| `4. -DFX_WAVETABLE` | **2.843** | **0.782** | **3.02** | 3.43 | 3.78 | −25.77 dB | 20.1 dB | 13.6 dB |
| `5. -DFX_IFFT_NOISE` | 2.803 | 0.774 | 2.98 | 3.46 | 3.67 | −25.93 dB | 20.3 dB | 13.4 dB |
| **`6. -DFX_FAST_SYNTH`** | 2.799 | 0.778 | **3.00** | **3.47** | 3.69 | −25.78 dB | **19.7 dB** | 13.3 dB |

---

## Verification & Test Plan

All checks below are automated in [`tests/test_fast_synth.py`](../tests/test_fast_synth.py):

1. **Default build regression check:** `make -C c clean all fixed check check-rowgen check-synthstate` and `pytest tests/test_fx_lr.py` pass with zero changes to default output.
2. **Stage 2 numeric parity (`FX_FFT_MP`):** `ph[0..64]` matches dense `min_phase()` within `< 0.02 rad` across real decoded speech with zero `FX_CHECK` overflows.
3. **Cross-target bit-exact parity:** `-DFX_FAST_SYNTH` produces identical bytes across x86 (`FX_CHECK`), M0 (`FX_NARROW_MUL`), K6 arena (`FX_NARROW_MUL + FX_SYNTH_STATE`), M4 (`FX_ARM_DSP`), and real Cortex-M0 ELF emulation (`cm0/run.py --pcm`), including packet-loss runs (`good = 0` bursts of 1–6 frames).
4. **Hiss-layer handoff parity:** `sotto_dec_info()` (`env`, `cls`, `run`, `b2`) is bit-identical between baseline and `-DFX_FAST_SYNTH`, and v3.8 K6 16 kHz hiss builds cleanly with `-DFX_FAST_SYNTH`.
5. **Quality & stability gates:** Concealment bursts decay cleanly to near silence, synthetic `90 → 260 Hz` pitch-glide chirps stay finite and RMS-matched, RMS matches baseline within `±0.6 dB`, and delay-aligned PESQ stays within gate.
