# FableSynth Formal DSP Specification (`dsp-spec.md`)

**Status:** Human-locked engineering contract  
**Scope:** Zone 1 pure-C++ DSP core (`fable_dsp_core`) and Zone 2 JUCE plugin boundaries for **WT-1**, **BL-1**, **DR-1**, and **SQ-4**.  
**Purpose:** Define non-negotiable signal-flow, headroom, latency (PDC), anti-aliasing, dynamics, real-time safety, and Anti-Goodhart verification invariants across all FableSynth instruments.

---

## 1. Execution Environment & Host Contract

### 1.1 Supported Sample Rates
All DSP engines, FX modules, filters, modulators, resamplers, and delay lines MUST prepare cleanly, remain numerically stable, and maintain sample-rate-invariant musical time constants and tuning across:

| Rate (Hz) | Nominal `B = 64` Budget (`B / fs`) | Lookahead Limiter `la` (`round(0.0015 * fs)`) |
|----------:|-----------------------------------:|----------------------------------------------:|
| 44,100    | 1,451.2 µs                         | 66 samples                                    |
| 48,000    | 1,333.3 µs                         | 72 samples                                    |
| 88,200    | 725.6 µs                           | 132 samples                                   |
| 96,000    | 666.7 µs                           | 144 samples                                   |
| 192,000   | 333.3 µs                           | 288 samples                                   |

All time constants (`tau`), LFO rates, filter frequencies, and delay bounds MUST be derived from the active `sampleRate` in `prepare(double sampleRate)` and clamped safely below Nyquist (`<= 0.45 * fs` for resonant filters, `<= 0.49 * fs` for biquads).

### 1.2 Arbitrary & Oversized Host Block Sizes
Processors and Zone 1 engines MUST accept any non-negative block size `N` in `processBlock()` / `render()` / `process()`:
- **`N == 0`**: Legal no-op; must not divide by zero, index out of bounds, or mutate state unexpectedly.
- **Prime / irregular block sizes** (`1, 3, 7, 13, 37, 113, 257, 512, ...`): Output MUST remain invariant (within numerical tolerance; see §7.4) relative to uniform block rendering.
- **Oversized blocks (`N > maxBlockSize` from `prepareToPlay`)**: Processors MUST slice oversized buffers into sub-blocks `<= preparedMaxBlock` so pre-allocated scratch buffers never overflow and never allocate on the audio thread.

### 1.3 Real-Time Safety (Zone 1 Isolation)
- All files under `juce/source/dsp/`, `juce/source/bass/dsp/`, `juce/source/drum/dsp/`, and `juce/source/seq/dsp/` belong to **Zone 1** (`fable_dsp_core`) and MUST have **zero JUCE headers or link dependencies**.
- Audio-thread entry points (`render`, `process`, `processSample`, `processBlock`, `processBlockBypassed`) MUST perform zero heap allocations (`new`/`malloc`/`std::vector` growth), zero blocking locks (`std::mutex`), zero file/console I/O, and zero system calls.
- Verified statically/dynamically with Clang RealtimeSanitizer (`-fsanitize=realtime` + `[[clang::nonblocking]]`).

---

## 2. Signal Flow Topologies

### 2.1 WT-1 (Polyphonic Wavetable Synthesizer)
```text
[8 Voices]
  Osc A (11-mip WT, <=16 unison, warp/FM/AM/RM) ─┐
  Osc B (11-mip WT, <=16 unison, warp/FM/AM/RM) ─┼─> Filter Section (F1, F2: SVF/Comb/Vowel)
  Sub Osc (Sine / 11-mip Band-Limited Square)   ─┤   [SERIAL | PARALLEL | SPLIT]
  Noise (White / Pink)                          ─┘   + per-filter 2x IIR + ADAA1 Drive
                                                     -> Voice Amp + DC Block -> Voice Sum
[WT-1 Master FX Chain (Fx)]
  Input Sanitize (+24 dBFS PeakGuard)
   -> 4-Band Parametric EQ (RBJ biquads, 32-sample ChunkRamp)
   -> 3-Band OTT Compressor (120 Hz / 2.5 kHz split, AutoGain)
   -> Leveling / Side-Chain Compressor (9 dB soft knee, stereo-linked)
   -> 4x Oversampled Drive (63/17-tap Kaiser HB FIR + ADAA1 SOFT/TAPE/HARD + Tone, 35-samp dry align)
   -> LAB FX (CRUSH -> RESO -> SHIFT -> SPRAY -> GLITCH)
   -> Stereo Chorus (Hermite modulated dual delay)
   -> Stereo Tape Echo (Hermite ping-pong/stereo, wow/flutter, saturation, LP/HP feedback loop)
   -> Reverb (ROOM 8-comb/4-AP Freeverb  OR  PLATE Dattorro 6-diffuser figure-8 tank)
   -> Master Gain (20 ms Smooth)
   -> DC Block (high-pass)
   -> Lookahead Safety Limiter (-1 dBFS ceiling, 1.5 ms lookahead)
```

### 2.2 BL-1 (Acid Bassline Synthesizer)
```text
[Mono Last-Note-Priority Voice]
  Osc (11-mip WT, <=7 unison) ─┐
  Sub (Sine / 11-mip Square)  ─┴─> 2x Elliptic IIR + ADAA1 Drive -> SVF (LP12/LP24/BP/HP/Notch)
                                   (LP24: single resonant stage 1 + critically damped stage 2)
                                   -> Amp/Accent/Slide Slew -> DC Block
[BL-1 FX Chain (BassFx)]
  Input Sanitize -> 4-Band Parametric EQ -> OTT -> Leveling/SC Compressor
   -> 4x Oversampled Drive (35-samp dry align) -> Chorus -> Ping-Pong Delay -> ROOM Reverb
   -> Master Gain -> DC Block -> Lookahead Safety Limiter (-1 dBFS ceiling)
```

### 2.3 DR-1 (16-Pad Drum Machine)
```text
[16 One-Shot Pad Voices]
  Osc A (11-mip WT, <=7 unison)          ─┐
  Osc B (One-Shot Sample, Kaiser-sinc)   ─┼─> SVF + 2x Elliptic IIR + ADAA1 Drive
  Tilted Noise                           ─┘   -> AHD Amp Env + Choke Group (0.3 ms tau slew)
                                              -> Per-Pad Insert (DrumFx: EQ -> OTT -> Comp -> 4x Drive -> Chorus -> Delay)
                                                 + Reverb Send tap (equal-power)
[5 Output Buses: MAIN + AUX 1..4]
  Pad Bus Sum -> + Shared Per-Bus DrumReverb (Freeverb)
              -> Per-Bus Group Strip (DrumFx: EQ -> OTT -> Comp -> 4x Drive -> LAB -> Chorus -> Delay -> Reverb)
              -> DrumBusOut (Master Gain -> DC Block -> Lookahead Safety Limiter @ -1 dBFS)
```

### 2.4 SQ-4 (4-Track Session Launcher & Master Bus)
```text
  Track 0: DR-1  (latency = 70 + la)  ─> PDC Align Delay (0)                    ─┐
  Track 1: BL-1  (latency = 35 + la)  ─> PDC Align Delay (longest - track1Lat)  ─┼─> Fader / Mute / Solo
  Track 2: WT-1A (latency = 35 + la)  ─> PDC Align Delay (longest - track2Lat)  ─┤   + Key Bus Tap (Ch 0..3 + Dry Kick Ch 4)
  Track 3: WT-1B (latency = 35 + la)  ─> PDC Align Delay (longest - track3Lat)  ─┘
                                                                                 |
                                                                                 v
[Zone 1 SQ-4 MasterBus (juce/source/seq/dsp/MasterBus.h)]
  Track Sum -> 4-Band Master EQ -> Master OTT -> Master Leveling/SC Compressor
            -> Master Gain -> DC Block -> Lookahead Safety Limiter (-1 dBFS ceiling)
```

---

## 3. Headroom & Numerical Safety Contract

| Bus / Boundary | Ceiling | Linear Value | Mechanism |
|----------------|--------:|-------------:|-----------|
| Internal inter-stage buses (`PeakGuard`) | **+24.0 dBFS** | `16.0` | Soft transparent peak protection preventing runaway feedback while preserving full 32-bit float headroom between FX stages |
| In-voice 2× oversampler input clamp (`kDriveOsInputLimit`) | **+24.0 dBFS** | `16.0` | Bounds ADAA1 argument before `log(cosh(x))` |
| Final output safety ceiling (`LookaheadLimiter::kCeiling`) | **-1.0 dBFS** | `0.8912509381337456` | Stereo-linked 1.5 ms lookahead brickwall limiter with monotonic sliding-window minimum and ~200 ms release |
| Non-finite input sanitization | `0.0` | `0.0` | Any `NaN`, `+Inf`, or `-Inf` sample at processor or guard inputs is zeroed before entering recursive state |

**Invariant:** A clean / bypassed FX chain or internal bus MUST pass signals up to `+18 dBFS` (`7.943`) without premature `0 dBFS` clipping prior to the final output limiter stage.

---

## 4. Plugin Delay Compensation (PDC) Contract

Let `kDriveLatency = (79 - 1) / 2 + (33 - 1) / 4 + (17 - 1) / 8 = 49` samples (8× Kaiser `beta = 8.5` half-band FIR cascade) and `la = LookaheadLimiter::latencySamples() = max(8, lround(0.0015 * fs))`.

| Plugin | Exact Reported Latency (samples) | @ 44.1 kHz | @ 48 kHz | @ 96 kHz | @ 192 kHz |
|--------|----------------------------------|-----------:|---------:|---------:|----------:|
| **WT-1** | `kDriveLatency + la` = `49 + la` | 115 | 121 | 193 | 337 |
| **BL-1** | `kDriveLatency + la` = `49 + la` | 115 | 121 | 193 | 337 |
| **DR-1** (pad FX on) | `2 * kDriveLatency + la` = `98 + la` | 164 | 170 | 242 | 386 |
| **SQ-4** | `max(tracks) + la` = `98 + 2 * la` | 230 | 242 | 386 | 674 |

**Invariants:**
1. Latency is reported via `setLatencySamples()` in `prepareToPlay()` and MUST remain **strictly constant** regardless of whether Drive, EQ, OTT, Compressor, Chorus, Delay, Reverb, or host Bypass is active or bypassed.
2. When 4× FX Drive is disabled (`MIX == 0` or `ON == false`), the signal still traverses a `kDriveLatency`-sample alignment delay line (`dryL_`/`dryR_`) so toggling Drive causes zero phase jump or PDC shift.
3. In SQ-4, tracks with shorter latency than `longest` traverse per-track alignment delay lines (`longest - trackLat`) before summing and side-chain keying so transients align sample-accurately across DR-1, BL-1, and WT-1.

---

## 5. Bypass & Transition Semantics

### 5.1 Host Bypass (`processBlockBypassed()`)
- All four plugins implement `processBlockBypassed()` with a **5–10 ms smooth crossfade** between processed and dry/silent output while maintaining the reported PDC delay line.
- Toggling host bypass during sustained audio MUST NOT produce single-sample steps, clicks, or DAW latency re-negotiation dropouts.

### 5.2 Internal Stage Bypass & Discrete Switches
- **FX stage toggles (EQ, OTT, Comp, Drive, Chorus, Delay, Reverb, LAB):** Crossfaded smoothly over `5–20 ms` (`Smooth` one-pole or equal-power wet/dry ramp). Internal recursive state is cleared only after `wet < 1e-6` so disengagement is click-free.
- **In-voice 2× Drive (`DriveOs2`):** Linear crossfade over `kDriveOsRampSec = 4 ms`; bit-identical passthrough once faded out.
- **Discrete oscillator/filter topology switches:** Equal-power crossfade over `3 ms` (`BL_SWITCH_XFADE` / WT-1 `fXfLen`, `aXfLen`, `bXfLen`) rendering frozen old state alongside new state.
- **Parameter automation:** Continuous engine parameters ramp per `<=128`-sample chunk (capped at `50 ms`); expensive FX filter/drive/reverb coefficients ramp at `kCoefChunk = 32` samples (`~15 ms` glide).

---

## 6. Anti-Aliasing & Dynamics Policies

### 6.1 Anti-Aliasing Policy
1. **Oscillators:** 11-mip FFT band-limited wavetable pyramids (`SIZE = 2048`, `FRAMES = 16`, `MIPS = 11`, harmonics `1..(1024 >> m)`, coarsest mip pure sine). Band-limited square sub uses a dedicated `4096`-sample 11-mip pyramid (`SUBSQ_SIZE = 4096`). Both use 4-point cubic Hermite interpolation with mip-boundary crossfading.
2. **In-Voice Filter Drive (`DriveOs2`):** 2× polyphase 11th-order elliptic IIR half-band oversampling (Valenzuela/Constantinides allpass branches, flat within `1e-6 dB` to `16 kHz`, `>83 dB` image rejection below `18 kHz`) wrapping overflow-safe 1st-order ADAA `tanh` (`F1(x) = |x| + log(0.5 * (1 + exp(-2|x|)))`).
3. **FX Drive (WT-1 / BL-1 / DR-1):** 4× polyphase Kaiser-windowed half-band FIR cascade (`kHB1Taps = 63`, `kHB2Taps = 17`, `kDriveLatency = 35`) wrapping ADAA1 nonlinear shapers (`SOFT`, `TAPE`, `HARD`).
4. **One-Shot Sample & Glitch Resampling:** Kaiser-windowed sinc interpolation (`beta = 7.5`, 8 zero crossings per side, 512 sub-sample phases) with rate-adaptive cutoff `fc = min(0.94, 0.94 / rate)` when pitching up.
5. **LAB Frequency Shifter & Granular Spray:** 8th-order Butterworth band-limiting filters (`Butter8`) ahead of Hilbert SSB shifting and up-pitched granular reads.

### 6.2 Dynamics Policy
1. **dB-Domain Gain Smoothing:** Gain computer outputs gain reduction in dB; attack and release smoothing operate in the log/dB domain (or smooth monotonic lookahead envelope for brickwall limiting) so release curves are perceptually consistent regardless of gain-reduction depth.
2. **C¹ Quadratic Soft Knees:** `WebCompressor` uses a continuous 9 dB quadratic soft knee (`over < 9 dB -> slope * over^2 / 18`, `over >= 9 dB -> slope * (over - 4.5)`) eliminating transfer-curve slope discontinuities at threshold.
3. **Stereo-Linked Detection:** All compressors, OTT bands, PeakGuards, and LookaheadLimiters compute a linked stereo peak/energy key (`max(|L|, |R|)` or `0.5*(L^2 + R^2)`) and apply identical gain to both channels, preventing stereo image wander.
4. **Clamped Time Constants:** All dynamics attack/release parameters enforce `tau >= 1e-4 s` (0.1 ms attack floor; 10 ms release floor on `WebCompressor`), guaranteeing strictly bounded one-pole coefficients at all supported sample rates.

---

## 7. Quantitative Anti-Goodhart Verification Gates

All gates below are enforced by `juce/test/dsp_audit_test.cpp` (and complemented by `bl1_quality_test`, `declick_test`, `engine_test`, `drum_engine_test`, `bass_engine_test`, `sq4_engine_test`). No test may satisfy a gate by weakening the measurement window, muting the test signal, or hardcoding expected values.

| # | Gate | Stimulus & Measurement | Pass Threshold |
|---|------|------------------------|----------------|
| 1a | **Single-Tone Aliasing** | `13,347 Hz` and `15,000 Hz` sine at `-1 dBFS`, `fs = 48 kHz`, 16,384-pt 4-term Blackman-Harris FFT (`-92 dB` sidelobes), masking fundamental + true harmonics | `DriveOs2`: `<= -60 dB` (moderate), `<= -55 dB` (heavy); 4× FX Drive: `<= -65 dB` (SOFT/TAPE), `<= -55 dB` (HARD) |
| 1b | **Two-Tone IMD Separation** | `18.5 kHz + 19.5 kHz` at `-6 dBFS` each, `fs = 48 kHz`, 16,384-pt Blackman-Harris FFT; separates baseband IMD (`1 kHz, 2 kHz, 17.5 kHz, 20.5 kHz`) from folded alias bins | Folded alias energy relative to carriers: `<= -60 dB` (SOFT/TAPE), `<= -50 dB` (HARD) |
| 2 | **Dynamic Transfer-Curve Sweep** | `1 kHz` sine swept `-60 dBFS` to `+18 dBFS` in `3 dB` steps on `WebCompressor` (keyed/uncompensated + auto-gain) and clean/neutral `Fx` chain | Unity gain `< ±0.25 dB` below threshold; clean internal headroom up to `+18 dBFS` without premature `0 dBFS` clipping; compressor ratio slope within `±0.5 dB` of analytical soft-knee curve |
| 3 | **Slew-Rate & Modulation Click Detector** | Clean `440 Hz` sine subjected to continuous sweeps (cutoff, drive, delay, mix, EQ freq/gain/Q) and discrete toggles (FX/EQ/reverb-type bypass); 4th-order HPF `> 2 kHz` + `|d2|` | Smooth sweeps: max `|d2| <= 0.02`, HPF RMS `<= -45 dBFS`; discrete toggles: max `|d2| <= 0.05` (no unsmoothed step discontinuity) |
| 4 | **Randomized Prime Block-Size Invariance** | Broadband stimulus processed in `4096`-sample blocks vs randomized prime sizes `{1, 3, 7, 13, 37, 113, 257, 512}` | `<= 1e-6` peak sample residual on `DelayLine`, `ParametricEq`, `WebCompressor`, `PlateReverb`; `<= 1e-5` on full engines (`Engine`, `BassEngine`, `DrumEngine`) with deterministic PRNG |
| 5 | **Multi-SR, Impulse/NaN Chaos & Denormal CPU Ratio** | All 5 rates (`44.1, 48, 88.2, 96, 192 kHz`); `0 dBFS` Dirac impulse + 10 s silence tail; `NaN`/`+Inf`/`-Inf` injection; active vs silence-tail timing | 100% finite output at all 5 rates; impulse tail decays cleanly with zero `NaN`/`Inf`; NaN/Inf contained & recovered; silence/active CPU ratio `< 1.25×` (target `< 1.2×`) |
| 6 | **Tail-Latency Benchmark (`B = 64`)** | 2,000+ consecutive `64`-sample callbacks at `48 kHz` (`1333.3 µs` budget) and `96 kHz` (`666.7 µs` budget) across WT-1, BL-1, DR-1 | Report median, p99, p99.9, max (µs & % of `B / fs`); p99.9 and max `< 20%` of `B / fs` on reference Apple Silicon Release build; `0` deadline exceedances |
| 7 | **Real-Time & Memory Sanitizers** | Dedicated ASan + UBSan build (`FABLE_ENABLE_ASAN_UBSAN=ON`) and Clang RTSan build (`FABLE_ENABLE_RTSAN=ON`) | Zero ASan/UBSan violations; zero RTSan blocking/allocation violations in `[[clang::nonblocking]]` render paths |

---

## 8. Controlled Loudness-Matched Listening Protocol

Numerical verification catches regressions and prevents DSP defects, **but never substitutes for human listening**. Every audible DSP change MUST follow this protocol before acceptance:

1. **Loudness Matching (ITU-R BS.1770-4):**
   - Measure integrated loudness (LUFS) of baseline (`A`) and candidate (`B`) renders.
   - Normalize both files to matched integrated loudness within **`±0.1 LU`** (`-18.0 LUFS` for solo instrument stems, `-14.0 LUFS` for full SQ-4 mixes) while preserving headroom below `-1.0 dBTP`.
   - Never judge a louder revision as "punchier" or "clearer".
2. **Dual Audition Corpus:**
   - **Fixed Regression Corpus:** Canonical authored tracks and instrument benchmarks (*TIDAL MEMORY*, *PHASE RUNNER*, BL-1 16th-note acid line, DR-1 `soft808DubKit` groove, WT-1 resonant sweep + plate/echo tail).
   - **Held-Out Corpus:** Unseen material not tuned against during development (high-register polyphonic chords C5–C7, rapid pitch-bend + FM warp, dense drum rolls with choke overlaps, automated EQ/drive sweeps at `44.1 kHz` and `96 kHz`).
3. **Structured Artifact Classification:**
   Evaluate each A/B pair across seven explicit failure modes:
   - *Aliasing / inharmonic hash* (upper-register grit, metallic birdies during bends or drive)
   - *Zipper / stepping noise* (block-rate roughness during slow automation)
   - *Transient clicks / pops* (note onset/release, voice steal, choke, stage bypass toggle)
   - *Pumping / breathing / gain-ride artifacts* (compressor/OTT/limiter attack-release distortion)
   - *Stereo image shift / phase collapse* (unlinked dynamics, dry/wet latency mismatch)
   - *DC offset / sub-sonic thump* (filter resets, asymmetric clipping, bypass switching)
   - *Reverb / delay tail anomalies* (metallic comb ringing, premature activity-gate cutoff, runaway feedback)
4. **Honesty Rule:** Never claim to have listened when only numerical measurements were run. Report numerical gates separately from human listening feedback.
