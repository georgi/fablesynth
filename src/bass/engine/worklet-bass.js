// Melodic POLY web prototype; mirrored in shared/sequenceRhythm.ts.
function readSequenceRhythm(r) {
  if (!r || r.v !== 1 || typeof r.enabled !== 'boolean' || !['grid', 'fit'].includes(r.mode)
    || !Number.isInteger(r.steps) || r.steps < 1 || r.steps > 16
    || !Number.isInteger(r.rotation) || r.rotation < 0 || r.rotation >= r.steps
    || ![4, 8].includes(r.cycleBeats)) return null;
  return { v: 1, enabled: r.enabled, mode: r.mode, steps: r.steps, rotation: r.rotation, cycleBeats: r.cycleBeats };
}
// FableSynth BL-1 DSP core — AudioWorklet thread. Self-contained (no imports).
// One mono last-note-priority acid voice + sample-accurate pitch sequencer.
// See worklet.js / worklet-drum.js for the reference implementations of the
// shared primitives (mip playback, SVF, ADAA drive) — copied here because
// worklets can't import.
//
// In:  {t:'init',params} {t:'tables',list} {t:'p',k,v}
//      {t:'pats',data} {t:'chain',list} {t:'play'} {t:'stop'} {t:'panic'}
//      {t:'noteon',semi,vel} {t:'noteoff',semi}
// Out: {t:'step',s,pat,semi,acc,slide} per step while playing
//      {t:'viz',pos,env,cut,gate,semi} every 2048 samples

// Scale mode (src/scales.ts scaleMap): up to 64 sixteenths, each a remap table
// of 12 semitone offsets by pitch class. The map loops; one table = a static scale.
function readScaleMap(m) {
  if (!Array.isArray(m) || !m.length || m.length > 64) return null;
  const ok = m.every(t => Array.isArray(t) && t.length === 12 && t.every(x => Number.isInteger(x) && x > -12 && x < 12));
  return ok ? m.map(t => t.slice()) : null;
}
// A step's semitone offset from ROOT_MIDI, moved into the scale at sixteenth `pos`.
function scaleSemi(map, pos, semi) {
  if (!map) return semi;
  const t = map[((Math.floor(pos) % map.length) + map.length) % map.length];
  const note = ROOT_MIDI + semi;
  return Math.max(0, Math.min(127, note + t[((note % 12) + 12) % 12])) - ROOT_MIDI;
}
const MAXUNI = 7;
const STEPS = 16;
const NPATTERNS = 4;
const STEP_STRIDE = 3;
const SLIDE_MASK = 0x80;
const ACCENT_VEL = 1.0;
const PLAIN_VEL = 0.72;
const GATE_FRAC = 0.55;
const SWING_MAX = 0.667;
const ROOT_MIDI = 36;
// Shared DSP primitives (ott-worklet.js, loaded first).
const {
  ADAA_FADE_WIDTH, DRIVE_OS_RAMP_SEC, lcosh, adaaInput, makeDriveOs, resetDriveOs, copyDriveOs,
  driveOsStep, rdH, subSquareTable, subSquareMip, subSquareRead, besselI0, LfoClock, Biquad,
  DelayLine, LookaheadLimiter, FvComb, FvAllpass, mixGate,
} = globalThis.FableDsp;
// Filter env sweep span (octaves at flt.env = ±100%) and LFO span (octaves at
// depth = 100%). Accent multiplies the env peak and shortens its decay.
const FENV_OCT = 5;
const LFO_OCT = 2;
const ACC_GAIN = 0.7;
// Declick slew on the amp level (s). Rounds the corners of a fast attack or
// release without audibly softening the transient.
const AMP_SLEW = 0.0012;
// Total cutoff slew in log2(Hz) (s): prevents resonant filter chirps when a
// fast 1 ms filter envelope + accent jumps the cutoff to 20 kHz in one step.
const CUT_LOG2_SLEW = 0.002;
// Non-legato pitch slew (s) when retriggering over a still-sounding release.
const PITCH_SLEW = 0.0015;
// Accent/velocity gain slew (s): time-based, so a gain change never depends
// on how the render is split into chunks.
// 4 ms: a retrigger that changes accent or velocity on a sounding voice
// clicked at 1 ms.
const GAIN_SLEW = 0.004;
const ACC_DEC_SHORTEN = 0.35;
const KEYTRACK_REF = 60;
// DC blocker pole at the 48 kHz reference rate; remapped to the device rate in
// the constructor so the corner sits at the same frequency everywhere.
const DC_R = 0.9998;
// Chunk-invariant smoothing constants. The engine used to apply a fixed
// coefficient per call (0.35 per 16-sample osc sub-block, 0.5 per chunk), which
// makes the glide depend on the block size and the device rate. Expressed as
// time constants they reproduce the old 48 kHz behaviour exactly and hold it at
// any rate. -ln(1 - 0.35) = 0.4307829160924542, -ln(1 - 0.5) = ln 2.
const POS_TAU = 16 / (48000 * 0.4307829160924542);
const CUT_TAU = 128 / (48000 * Math.LN2);
// Accent charge/discharge slew (s): charges cleanly on accented notes and
// discharges on release without stepping gain or cutoff.
const ACC_TAU = 0.006;
// Match the native ADAA transition: the drive amount is a linear blend over
// the full 100 ms control range, rather than a block-size-dependent one-pole.
// Cutoff coefficient update rate inside a chunk (samples).
const FLT_SUB = 16;
// Cycles per beat for each lfo.rate index — mirrors LFO_DIV_F in src/params.ts.
const LFO_DIV_F = [0.25, 0.5, 1, 2 / 3, 1.5, 2, 4 / 3, 3, 4, 6, 8];

// One-pole coefficient for n samples at time constant tauSr (in samples).
function smoothCoef(n, tauSr) {
  return 1 - Math.exp(-n / tauSr);
}

function flushDenormal(x) {
  return Math.abs(x) < 1e-25 ? 0 : x;
}

// Smooth C1 soft-knee limiter for extreme-resonance (res > 0.96) SVF feedback:
// 100% linear inside [-3, +3] (exact small-signal Q / transfer curve),
// asymptoting smoothly to +/-6 so LP24 self-oscillation at res = 0.999 rings
// musically without exploding. Lockstep with BassEngine.cpp softLimitSvf().
function softLimitSvf(v) {
  const a = Math.abs(v);
  if (a <= 3) return v;
  const excess = (a - 3) / 3;
  const lim = 3 + 3 * (excess / (1 + excess));
  return v > 0 ? lim : -lim;
}

function resToK1(res, twoPole) {
  const r = Math.min(0.999, Math.max(0, res));
  if (twoPole) {
    const r2 = r * r;
    const resT = r + 0.0035 * r2 * r2;
    const kk = 2 - 1.93 * resT;
    return Math.max(0.002, 0.5 * kk * kk);
  }
  return 2 - 1.93 * r;
}

const SUBSQ_MIP = { off: 0, offFine: 0, blend: 0 };

// ---------------------------------------------------------------------------
// Master FX chain — JS port of juce/source/bass/dsp/BassFx.cpp and the shared
// primitives in juce/source/dsp/Fx.{h,cpp}. BL-1 used to run this rack as a
// graph of native WebAudio nodes (WaveShaper 2x, DelayNode, ConvolverNode,
// DynamicsCompressor); those are a different algorithm from the plugin's, so
// accents and resonance peaks came out several dB apart between the two
// products (audio-engine review B5/W6). One algorithm now runs in both.
//
// OTT -> compressor -> drive -> chorus -> ping-pong delay -> Freeverb ->
// master gain -> DC block -> lookahead limiter (-1 dBFS hard ceiling).
// ---------------------------------------------------------------------------

const HB1_TAPS = 79;
const HB2_TAPS = 33;
const HB3_TAPS = 17;
const HB_BETA = 8.5;
// Up+shape+down group delay, exact in base samples.
const DRIVE_LATENCY = (HB1_TAPS - 1) / 2 + (HB2_TAPS - 1) / 4 + (HB3_TAPS - 1) / 8; // 49
// Safety-limiter static curve: threshold -6 dB, ratio 14 — the settings of the
// DynamicsCompressorNode this replaces, kept only to reproduce its makeup gain.
const LIM_THR = 0.501;
const LIM_RATIO = 14;
// Freeverb tuning (classic constants, scaled to the device rate).
const COMB_TUNE = [1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617];
const AP_TUNE = [556, 441, 341, 225];
const STEREO_SPREAD = 23;
const FX_COEF_CHUNK = 32;

// Kaiser-windowed odd-length half-band FIR (cutoff = rate/4), polyphase.
// Every tap at an even offset from the centre is structurally zero and the
// centre tap is exactly 0.5, so the 2x interpolator is one branch plus a pure
// delay and the 2x decimator is one branch plus a delayed tap: 86 MACs per
// base sample through the 4x drive path instead of 324 (review finding J4).
// pe[j] = h[2j], po[j] = h[2j+1]; [A,B] is each phase's non-zero index range.
// Same decomposition as HalfBandFir in juce/source/dsp/Fx.cpp.
class HalfBand {
  constructor(taps, beta) {
    const h = new Float64Array(taps);
    const M = taps - 1, ib = besselI0(beta);
    for (let i = 0; i < taps; i++) {
      const m = i - M * 0.5;
      const sinc = m === 0 ? 0.5 : Math.sin(Math.PI * 0.5 * m) / (Math.PI * m);
      const t = (2 * m) / M;
      h[i] = (sinc * besselI0(beta * Math.sqrt(Math.max(0, 1 - t * t)))) / ib;
    }
    // sin(PI*m/2) for an even integer m evaluates to ~1e-16, not 0. Forcing
    // those taps to zero makes the polyphase split exact.
    const c = (taps - 1) >> 1;
    for (let i = 0; i < taps; i++) if (i !== c && (i - c) % 2 === 0) h[i] = 0;

    // The centre tap is exactly 0.5 and it is the only non-zero tap of its
    // phase, so one polyphase branch is a bare delay and the other is a dense
    // FIR of ceil(taps/4) taps. g[] holds that dense branch.
    const ne = (taps + 1) >> 1, no = taps >> 1;
    this.cEven = (c & 1) === 0;
    const branch = new Float64Array(this.cEven ? no : ne);
    for (let j = 0; j < branch.length; j++) branch[j] = h[this.cEven ? 2 * j + 1 : 2 * j];
    this.g = branch;
    this.dly = c >> 1; // delay-branch tap, in phase samples
    this.np = Math.max(ne, no + 1);
    // mirror-written histories, so a branch reads a contiguous window
    this.hx = new Float64Array(2 * this.np);
    this.he = new Float64Array(2 * this.np);
    this.ho = new Float64Array(2 * this.np);
    this.px = 0; this.pd = 0;
    this.y0 = 0; this.y1 = 0;
  }

  reset() {
    this.hx.fill(0); this.he.fill(0); this.ho.fill(0);
    this.px = 0; this.pd = 0; this.y0 = 0; this.y1 = 0;
  }

  copyFrom(o) {
    this.hx.set(o.hx); this.he.set(o.he); this.ho.set(o.ho);
    this.px = o.px; this.pd = o.pd; this.y0 = o.y0; this.y1 = o.y1;
  }

  // One base-rate sample in, both upsampled samples out (y0, y1). Equivalent
  // to the direct form's process(2*x) then process(0).
  interpolate(x) {
    let p = this.px - 1;
    if (p < 0) p = this.np - 1;
    this.px = p;
    const hx = this.hx, g = this.g, nb = g.length;
    hx[p] = x; hx[p + this.np] = x;
    let a = 0, j = 0;
    for (; j + 3 < nb; j += 4) {
      a += g[j] * hx[p + j] + g[j + 1] * hx[p + j + 1]
         + g[j + 2] * hx[p + j + 2] + g[j + 3] * hx[p + j + 3];
    }
    for (; j < nb; j++) a += g[j] * hx[p + j];
    a += a;
    const d = hx[p + this.dly];
    if (this.cEven) { this.y0 = d; this.y1 = a; } else { this.y0 = a; this.y1 = d; }
  }

  // The two high-rate samples of one output period in, the kept (first) phase
  // out. Equivalent to process(x0) then process(x1), keeping the first result.
  decimate(x0, x1) {
    let p = this.pd - 1;
    if (p < 0) p = this.np - 1;
    this.pd = p;
    const he = this.he, ho = this.ho, g = this.g, nb = g.length, np = this.np;
    he[p] = x0; he[p + np] = x0;
    ho[p] = x1; ho[p + np] = x1;
    // The dense branch reads the phase the centre tap does not.
    const b = this.cEven ? ho : he;
    const q = this.cEven ? p + 1 : p;
    let a = 0, j = 0;
    for (; j + 3 < nb; j += 4) {
      a += g[j] * b[q + j] + g[j + 1] * b[q + j + 1]
         + g[j + 2] * b[q + j + 2] + g[j + 3] * b[q + j + 3];
    }
    for (; j < nb; j++) a += g[j] * b[q + j];
    return a + 0.5 * (this.cEven ? he[p + this.dly] : ho[p + this.dly + 1]);
  }

  // Block forms of the two entry points above. Identical arithmetic in
  // identical order — the taps and the ring pointer just land in locals once
  // per segment instead of once per sample, which is most of the cost at these
  // tap counts. Verified bit-identical against the per-sample form.
  interpolateBlock(src, at, n, dst) {
    const g = this.g, nb = g.length, hx = this.hx, np = this.np, dly = this.dly, cEven = this.cEven;
    let p = this.px;
    for (let i = 0; i < n; i++) {
      if (--p < 0) p = np - 1;
      const x = src[at + i];
      hx[p] = x; hx[p + np] = x;
      let a = 0, j = 0;
      for (; j + 3 < nb; j += 4) {
        a += g[j] * hx[p + j] + g[j + 1] * hx[p + j + 1]
           + g[j + 2] * hx[p + j + 2] + g[j + 3] * hx[p + j + 3];
      }
      for (; j < nb; j++) a += g[j] * hx[p + j];
      a += a;
      const d = hx[p + dly];
      if (cEven) { dst[2 * i] = d; dst[2 * i + 1] = a; } else { dst[2 * i] = a; dst[2 * i + 1] = d; }
    }
    this.px = p;
  }

  decimateBlock(src, n, dst, at) {
    const g = this.g, nb = g.length, he = this.he, ho = this.ho;
    const np = this.np, dly = this.dly, cEven = this.cEven;
    let p = this.pd;
    for (let i = 0; i < n; i++) {
      if (--p < 0) p = np - 1;
      const x0 = src[2 * i], x1 = src[2 * i + 1];
      he[p] = x0; he[p + np] = x0;
      ho[p] = x1; ho[p + np] = x1;
      const b = cEven ? ho : he;
      const q = cEven ? p + 1 : p;
      let a = 0, j = 0;
      for (; j + 3 < nb; j += 4) {
        a += g[j] * b[q + j] + g[j + 1] * b[q + j + 1]
           + g[j + 2] * b[q + j + 2] + g[j + 3] * b[q + j + 3];
      }
      for (; j < nb; j++) a += g[j] * b[q + j];
      dst[at + i] = a + 0.5 * (cEven ? he[p + dly] : ho[p + dly + 1]);
    }
    this.pd = p;
  }

  // Copy the whole filter state out of `o`. An FIR's state is its input
  // history, so after a stretch of identical input two instances hold the same
  // numbers; this makes that explicit when one of them was skipped.
  copyStateFrom(o) {
    this.hx.set(o.hx); this.he.set(o.he); this.ho.set(o.ho);
    this.px = o.px; this.pd = o.pd; this.y0 = o.y0; this.y1 = o.y1;
  }
}

// One-pole smoother toward a target (setTargetAtTime equivalent).
class Smooth {
  constructor() { this.cur = 0; this.target = 0; this.coef = 0.01; }
  setTime(tau, sr) { this.coef = 1 - Math.exp(-1 / (tau * sr)); }
  next() { this.cur += (this.target - this.cur) * this.coef; return this.cur; }
  snap(v) { this.cur = v; this.target = v; }
}

// Finding J1: AMT, chorus RATE/DEPTH and reverb SIZE arrive as block values, so
// their derived coefficients used to jump once per render quantum. They now ramp
// over ~15 ms in FX_COEF_CHUNK-sample steps. (Mix, feedback, delay time and
// master gain were already per-sample Smooths.) Lockstep with ChunkRamp in
// juce/source/dsp/Fx.h.
class ChunkRamp {
  constructor() { this.cur = 0; this.target = 0; this.step = 0; this.left = 0; this.steps = 8; }
  setSteps(s) { this.steps = s > 1 ? s : 1; }
  setTarget(t) {
    if (t === this.target) return;
    this.target = t; this.step = (t - this.cur) / this.steps; this.left = this.steps;
  }
  // Advances one chunk; true while the value still moves, so the caller only
  // pays for a coefficient rebuild during the ramp.
  next() {
    if (this.left <= 0) return false;
    this.cur = --this.left === 0 ? this.target : this.cur + this.step;
    return true;
  }
  snapToTarget() { this.cur = this.target; this.left = 0; this.step = 0; }
}

class BassFx {
  constructor(sr) {
    this.keyChannel = -1; this.keyIn = null; // COMP side-chain, see setParams
    this.sr = sr;
    const scale = sr / 44100;
    this.headroom = {};
    for (const stage of ['input', 'ott', 'comp', 'drive', 'chorus', 'delay', 'reverb']) {
      // Inter-stage headroom defaults to 16.0 (+24 dBFS); only delay feedback is held at -1 dBFS.
      this.headroom[stage] = new globalThis.FablePeakGuard(sr);
    }
    this.delayFeedbackGuard = new globalThis.FablePeakGuard(sr, 0.8912509381337456);

    this.combL = []; this.combR = [];
    for (let i = 0; i < 8; i++) {
      this.combL.push(new FvComb(COMB_TUNE[i] * scale));
      this.combR.push(new FvComb((COMB_TUNE[i] + STEREO_SPREAD) * scale));
    }
    this.apL = []; this.apR = [];
    for (let i = 0; i < 4; i++) {
      this.apL.push(new FvAllpass(AP_TUNE[i] * scale));
      this.apR.push(new FvAllpass((AP_TUNE[i] + STEREO_SPREAD) * scale));
    }

    this.chDl1 = new DelayLine(0.05 * sr);
    this.chDl2 = new DelayLine(0.05 * sr);
    this.dlLine = [new DelayLine(2 * sr + 4), new DelayLine(2 * sr + 4)];

    const sm = (tau) => { const s = new Smooth(); s.setTime(tau, sr); return s; };
    this.driveWet = sm(0.02); this.driveDry = sm(0.02);
    this.driveColorL = new globalThis.FableDriveColor(sr);
    this.driveColorR = new globalThis.FableDriveColor(sr);
    this.comp = new globalThis.FableCompressor(sr);
    this.eq = new globalThis.FableParametricEq(sr);
    this.ott = new globalThis.FableOttCompressor(sr);
    this.chWet = sm(0.02); this.chDry = sm(0.02);
    this.dlTime = sm(0.08); this.dlFb = sm(0.02);
    this.dlWet = sm(0.02); this.dlDry = sm(0.02);
    this.verbWet = sm(0.02); this.verbDry = sm(0.02);
    this.masterGain = sm(0.02);
    this.driveDry.snap(1); this.chDry.snap(1); this.dlDry.snap(1); this.verbDry.snap(1);

    this.dcL = new Biquad(); this.dcL.highpass(8, 0.707, sr);
    this.dcR = new Biquad(); this.dcR.highpass(8, 0.707, sr);
    this.dlDamp = new Biquad(); this.dlDamp.lowpass(4500, 0.707, sr);

    // 8x drive oversampler, one cascade per channel.
    const os = () => ({
      u1: new HalfBand(HB1_TAPS, HB_BETA), u2: new HalfBand(HB2_TAPS, HB_BETA), u3: new HalfBand(HB3_TAPS, HB_BETA),
      d3: new HalfBand(HB3_TAPS, HB_BETA), d2: new HalfBand(HB2_TAPS, HB_BETA), d1: new HalfBand(HB1_TAPS, HB_BETA),
    });
    this.osL = os(); this.osR = os();
    this.dryL = new DelayLine(DRIVE_LATENCY + 4);
    this.dryR = new DelayLine(DRIVE_LATENCY + 4);
    // Drive scratch, sized for one coefficient chunk. The chain runs a segment
    // at a time so the shaper's coefficients still change exactly where the
    // per-sample form changed them.
    this.dvIn = new Float64Array(FX_COEF_CHUNK);
    this.dvUp1 = new Float64Array(2 * FX_COEF_CHUNK);
    this.dvUp2 = new Float64Array(4 * FX_COEF_CHUNK);
    this.dvUp3 = new Float64Array(8 * FX_COEF_CHUNK);
    this.dvDn3 = new Float64Array(4 * FX_COEF_CHUNK);
    this.dvDn2 = new Float64Array(2 * FX_COEF_CHUNK);
    this.wetL = new Float64Array(FX_COEF_CHUNK);
    this.wetR = new Float64Array(FX_COEF_CHUNK);
    // True once a full mono block has passed through the shaper, so the two
    // oversamplers provably hold the same history and the right one can be
    // skipped. Cleared by any stereo block.
    this.driveMonoReady = false;

    // WebAudio's DynamicsCompressor applies a spec-defined makeup gain
    // ((1/c(1))^0.6, c = static curve at 0 dBFS). The node this replaces WAS
    // that limiter, so keep its makeup ahead of the lookahead stage or the
    // patch loudness drops several dB.
    const c1 = Math.pow(1 / LIM_THR, 1 / LIM_RATIO - 1);
    this.lim = new LookaheadLimiter(sr, Math.pow(1 / c1, 0.6));

    // ~15 ms of coefficient ramp, in FX_COEF_CHUNK-sample steps (finding J1).
    const steps = Math.max(1, Math.round((0.015 * sr) / FX_COEF_CHUNK));
    this.driveAmtR = new ChunkRamp(); this.chRateR = new ChunkRamp();
    this.chDepthR = new ChunkRamp(); this.verbSizeR = new ChunkRamp();
    for (const r of [this.driveAmtR, this.chRateR, this.chDepthR, this.verbSizeR]) r.setSteps(steps);
    this.chunkPos = 0;

    this.chRe = 1; this.chIm = 0; this.chCos = 1; this.chSin = 0;
    this.driveK = 1; this.drivePre = 1; this.driveNorm = 1;
    this.chRate = 0.6; this.chDepth = 0.3;
    this.roomSize = 0.84;
    this.driveOff = false; this.chorusOff = false; this.delayOff = false; this.verbOff = false;
    this.driveGated = false; this.chorusGated = false; this.delayGated = false; this.verbGated = false;
    // Opt-in UI telemetry. These accumulators are idle unless a panel is
    // subscribed, so the normal audio path does not pay for metering.
    this.metering = false; this.meterSamples = 0; this.meterEnergy = new Float64Array(4); this.meterReduction = 0;
    this.echoMetering = false; this.echoSamples = 0; this.echoEnergy = new Float64Array(3);
    this.reverbMetering = false; this.reverbSamples = 0; this.reverbEnergy = new Float64Array(3);
    this.reset();
  }

  get latencySamples() { return DRIVE_LATENCY + this.lim.la; }

  reset() {
    this.chDl1.reset(); this.chDl2.reset();
    this.meterEnergy.fill(0); this.meterSamples = 0; this.meterReduction = 0;
    this.echoEnergy.fill(0); this.echoSamples = 0;
    this.reverbEnergy.fill(0); this.reverbSamples = 0;
    this.dlLine[0].reset(); this.dlLine[1].reset();
    this.dryL.reset(); this.dryR.reset();
    for (const c of this.combL) c.reset();
    for (const c of this.combR) c.reset();
    for (const a of this.apL) a.reset();
    for (const a of this.apR) a.reset();
    this.dcL.reset(); this.dcR.reset(); this.dlDamp.reset();
    for (const guard of Object.values(this.headroom)) guard.reset();
    this.delayFeedbackGuard.reset();
    this.driveColorL.reset(); this.driveColorR.reset(); this.comp.reset(); this.ott.reset(); this.eq.reset();
    for (const o of [this.osL, this.osR]) { o.u1.reset(); o.u2.reset(); o.u3.reset(); o.d3.reset(); o.d2.reset(); o.d1.reset(); }
    this.driveMonoReady = false; this.driveMonoSkipped = false;
    this.lim.reset();
    this.chRe = 1; this.chIm = 0;
    this.chunkPos = 0;
    this.snapRamps();
    this.driveGated = false; this.chorusGated = false; this.delayGated = false; this.verbGated = false;
    this.meterSamples = 0; this.meterEnergy.fill(0); this.meterReduction = 0;
    this.echoSamples = 0; this.echoEnergy.fill(0);
    this.reverbSamples = 0; this.reverbEnergy.fill(0);
    for (const s of [this.driveWet, this.driveDry, this.chWet, this.chDry, this.dlTime,
      this.dlFb, this.dlWet, this.dlDry, this.verbWet, this.verbDry, this.masterGain]) s.snap(s.target);
  }

  setParams(p) {
    this.eq.setParams(k => p[k]);
    const num = (k, d) => (Number.isFinite(p[k]) ? p[k] : d);

    // AMT ramps; the shaper gains are rebuilt in updateCoefs.
    this.driveAmtR.setTarget(num('fx.drive.amt', 0));
    const dOn = num('fx.drive.on', 0) > 0.5;
    this.driveOff = !dOn;
    const dMix = num('fx.drive.mix', 0);
    this.driveWet.target = mixGate(dOn, dMix, true);
    this.driveDry.target = mixGate(dOn, dMix, false);

    this.driveColorL.setParams(num('fx.drive.type', 0), num('fx.drive.tone', 0));
    this.driveColorR.setParams(num('fx.drive.type', 0), num('fx.drive.tone', 0));
    this.comp.setParams(num('fx.comp.on', 0) > 0.5, num('fx.comp.thr', -16), num('fx.comp.att', 0.003), num('fx.comp.rel', 0.25), num('fx.comp.ratio', 4));
    // Side-chain (src/engine/sidechain.ts): 1 KICK → key channel 4, TRACK n → n-1.
    const sc = Math.round(num('fx.comp.sc', 0));
    this.keyChannel = sc === 1 ? 4 : sc >= 2 ? sc - 2 : -1;
    this.comp.setKey(this.keyChannel >= 0, num('fx.comp.schp', 20));
    this.ott.setParams(num('fx.ott.on', 0) > 0.5, num('fx.ott.depth', 0.35),
      num('fx.ott.time', 1), num('fx.ott.up', 1), num('fx.ott.down', 1));

    this.chRateR.setTarget(num('fx.chorus.rate', 0.6));
    this.chDepthR.setTarget(num('fx.chorus.depth', 0.3));
    const cOn = num('fx.chorus.on', 0) > 0.5;
    this.chorusOff = !cOn;
    const cMix = num('fx.chorus.mix', 0) * 0.8;
    this.chWet.target = mixGate(cOn, cMix, true);
    this.chDry.target = mixGate(cOn, cMix, false);

    this.dlTime.target = num('fx.delay.time', 0.375);
    this.dlFb.target = num('fx.delay.fb', 0);
    const delOn = num('fx.delay.on', 0) > 0.5;
    this.delayOff = !delOn;
    const delMix = num('fx.delay.mix', 0) * 0.85;
    this.dlWet.target = mixGate(delOn, delMix, true);
    this.dlDry.target = mixGate(delOn, delMix, false);

    // SIZE maps to roomsize/decay — a longer, brighter tail. Unlike the
    // ConvolverNode it replaces there is no buffer to re-render, so the tail
    // stays continuous across a SIZE change.
    // The comb coefficients follow SIZE in updateCoefs.
    this.verbSizeR.setTarget(Math.min(1, Math.max(0, num('fx.reverb.size', 0.3))));
    const rOn = num('fx.reverb.on', 0) > 0.5;
    this.verbOff = !rOn;
    const rMix = num('fx.reverb.mix', 0) * 0.9;
    this.verbWet.target = mixGate(rOn, rMix, true);
    this.verbDry.target = mixGate(rOn, rMix, false);

    const vol = num('master.volume', 0.78);
    this.masterGain.target = vol * vol * 1.6;
  }

  // Rebuild every coefficient that derives from a ramped parameter. Called once
  // per FX_COEF_CHUNK samples, and only while something is moving.
  updateCoefs(force) {
    let moved = force;
    if (this.driveAmtR.next()) moved = true;
    if (this.chRateR.next()) moved = true;
    if (this.chDepthR.next()) moved = true;
    const verbMoved = this.verbSizeR.next();
    if (moved) {
      const amt = this.driveAmtR.cur;
      this.drivePre = 1 + amt * 2;
      this.driveK = 1 + amt * 12;
      this.driveNorm = 1 / (this.drivePre * Math.tanh(this.driveK));
      this.chRate = this.chRateR.cur;
      this.chDepth = this.chDepthR.cur;
      const w = (2 * Math.PI * this.chRate) / this.sr;
      this.chCos = Math.cos(w);
      this.chSin = Math.sin(w);
    }
    if (verbMoved || force) {
      // SIZE maps to roomsize/decay — a longer, brighter tail. Unlike the
      // ConvolverNode this replaces there is no buffer to re-render, so the
      // tail stays continuous across a SIZE change.
      // Sample-rate-invariant Freeverb comb damping (44.1 kHz reference).
      const size = this.verbSizeR.cur;
      this.roomSize = 0.7 + size * 0.28;
      const damp441 = 0.4 - size * 0.2;
      const damp = Math.pow(damp441, 44100 / this.sr);
      for (let i = 0; i < 8; i++) {
        this.combL[i].feedback = this.roomSize; this.combR[i].feedback = this.roomSize;
        this.combL[i].damp1 = damp; this.combR[i].damp1 = damp;
        this.combL[i].damp2 = 1 - damp; this.combR[i].damp2 = 1 - damp;
      }
    }
  }

  // A patch load or a fresh start is not a 15 ms glide up from silence.
  snapRamps() {
    this.driveAmtR.snapToTarget(); this.chRateR.snapToTarget();
    this.chDepthR.snapToTarget(); this.verbSizeR.snapToTarget();
    this.updateCoefs(true);
  }

  shape(x) { return Math.tanh(x * this.driveK) * this.driveNorm; }

  // One channel of one segment through the 4x oversampled shaper: up to 2x,
  // up to 4x, shape every sample in one flat loop, then back down. The
  // per-sample form interleaved these six filters; each one still sees exactly
  // the same input sequence in the same order, so the result is bit-identical.
  driveSegment(o, src, at, m, dst) {
    const inb = this.dvIn, up1 = this.dvUp1, up2 = this.dvUp2, up3 = this.dvUp3, dn3 = this.dvDn3, dn2 = this.dvDn2;
    const pre = this.drivePre;
    for (let i = 0; i < m; i++) inb[i] = pre * src[at + i];
    o.u1.interpolateBlock(inb, 0, m, up1);
    o.u2.interpolateBlock(up1, 0, 2 * m, up2);
    o.u3.interpolateBlock(up2, 0, 4 * m, up3);
    const color = o === this.osL ? this.driveColorL : this.driveColorR;
    const k = this.driveK, norm = this.driveNorm, n8 = 8 * m;
    for (let i = 0; i < n8; i++) up3[i] = color.shapeAdaa(up3[i], k, norm);
    o.d3.decimateBlock(up3, 4 * m, dn3, 0);
    o.d2.decimateBlock(dn3, 2 * m, dn2, 0);
    o.d1.decimateBlock(dn2, m, dst, 0);
  }

  process(L, R, n) {
    // Gate only when OFF; mix == 0 while ON must keep state accumulating.
    const driveGate = this.driveOff && this.driveWet.target === 0 && Math.abs(this.driveWet.cur) < 1e-6;
    const chorusGate = this.chorusOff && this.chWet.target === 0 && Math.abs(this.chWet.cur) < 1e-6;
    const delayGate = this.delayOff && this.dlWet.target === 0 && Math.abs(this.dlWet.cur) < 1e-6;
    const verbGate = this.verbOff && this.verbWet.target === 0 && Math.abs(this.verbWet.cur) < 1e-6;

    if (driveGate && !this.driveGated) {
      this.driveWet.snap(0); this.driveDry.snap(1);
      this.driveColorL.reset(); this.driveColorR.reset();
      for (const o of [this.osL, this.osR]) { o.u1.reset(); o.u2.reset(); o.u3.reset(); o.d3.reset(); o.d2.reset(); o.d1.reset(); }
    }
    if (chorusGate && !this.chorusGated) {
      this.chWet.snap(0); this.chDry.snap(1);
      this.chDl1.reset(); this.chDl2.reset();
    }
    if (delayGate && !this.delayGated) {
      this.dlWet.snap(0); this.dlDry.snap(1);
      this.dlLine[0].reset(); this.dlLine[1].reset(); this.dlDamp.reset();
    }
    if (verbGate && !this.verbGated) {
      this.verbWet.snap(0); this.verbDry.snap(1);
      for (const c of this.combL) c.reset();
      for (const c of this.combR) c.reset();
      for (const a of this.apL) a.reset();
      for (const a of this.apR) a.reset();
    }
    this.driveGated = driveGate; this.chorusGated = chorusGate;
    this.delayGated = delayGate; this.verbGated = verbGate;

    const sr = this.sr;
    const dlL = this.dlLine[0], dlR = this.dlLine[1];
    this.headroom.input.process(L, R, n);
    this.eq.process(L, R, n);

    // ---- OTT -> compressor (automatic level matching) ----
    // These stages precede the oversampled drive. Process the source arrays
    // first so both the drive's wet segment and latency-aligned dry path see
    // the dynamics-processed signal.
    const key = this.keyChannel >= 0 ? this.keyIn?.[this.keyChannel] : null;
    for (let i = 0; i < n; i++) {
      if (this.metering) this.meterEnergy[0] += 0.5 * (L[i] * L[i] + R[i] * R[i]);
      this.ott.processSample(L[i], R[i]);
      let l = this.ott.l, r = this.ott.r;
      if (this.metering) this.meterEnergy[1] += 0.5 * (l * l + r * r);
      const og = this.headroom.ott.gainFor(l, r);
      l *= og; r *= og;
      if (this.metering) this.meterEnergy[2] += 0.5 * (l * l + r * r);
      this.comp.processSample(l, r, key ? key[i] : 0);
      l = this.comp.l; r = this.comp.r;
      if (this.metering) {
        this.meterEnergy[3] += 0.5 * (l * l + r * r);
        this.meterReduction = Math.max(this.meterReduction, Math.max(0, -20 * Math.log10(Math.max(1e-9, this.comp.gain))));
      }
      const cg = this.headroom.comp.gainFor(l, r);
      L[i] = l * cg; R[i] = r * cg;
    }

    // The two channels carry the same signal whenever the voice ran its own
    // mono fast path (uni 1 or spread 0 — review finding B8), which is the
    // common case for a 303 patch. The shaper is memoryless per channel and an
    // FIR's state is its input history, so after one full mono block the two
    // oversamplers hold identical numbers and the right one can be skipped
    // outright. The first mono block still runs both, which is what makes the
    // histories converge; only from the second does the fast path engage.
    let monoIn = !this.driveGated;
    if (monoIn) {
      for (let i = 0; i < n; i++) if (L[i] !== R[i]) { monoIn = false; break; }
    }
    const monoDrive = monoIn && this.driveMonoReady;
    if (!monoDrive && this.driveMonoSkipped) {
      this.osR.u1.copyFrom(this.osL.u1); this.osR.u2.copyFrom(this.osL.u2); this.osR.u3.copyFrom(this.osL.u3);
      this.osR.d3.copyFrom(this.osL.d3); this.osR.d2.copyFrom(this.osL.d2); this.osR.d1.copyFrom(this.osL.d1);
      this.driveColorR.copyShapeFrom(this.driveColorL);
      this.driveMonoSkipped = false;
    }
    if (monoDrive) this.driveMonoSkipped = true;
    // A short block cannot refill the deepest history (39 base samples), so it
    // is never allowed to arm the fast path.
    this.driveMonoReady = monoIn && n >= 64;

    const wetLB = this.wetL, wetRB = this.wetR;
    let pos = 0;
    while (pos < n) {
      // One coefficient chunk at a time, so the shaper's gains still step
      // exactly where the per-sample loop stepped them.
      if (this.chunkPos === 0) {
        this.updateCoefs(false);
        const inv = 0.5 * (3 - (this.chRe * this.chRe + this.chIm * this.chIm));
        this.chRe *= inv;
        this.chIm *= inv;
      }
      const m = Math.min(FX_COEF_CHUNK - this.chunkPos, n - pos);
      this.chunkPos += m;
      if (this.chunkPos >= FX_COEF_CHUNK) this.chunkPos = 0;

      if (!this.driveGated) {
        this.driveSegment(this.osL, L, pos, m, wetLB);
        if (monoDrive) {
          wetRB.set(wetLB.subarray(0, m));
        } else {
          this.driveSegment(this.osR, R, pos, m, wetRB);
        }
      }

      for (let i = pos; i < pos + m; i++) {
        let l = L[i], r = R[i];

        // ---- drive (4x oversampled tanh waveshaper) ----
        // The bypass path always runs through the same DRIVE_LATENCY delay, so
        // the dry/wet mix stays time-aligned with the shaper's FIR group delay
        // and the reported chain latency is constant whether drive is on or off.
        this.dryL.write(l); this.dryR.write(r);
        const dryLv = this.dryL.read(DRIVE_LATENCY + 1);
        const dryRv = this.dryR.read(DRIVE_LATENCY + 1);
        if (!this.driveGated) {
          const wet = this.driveWet.next(), dry = this.driveDry.next();
          l = dry * dryLv + wet * this.driveColorL.processTone(wetLB[i - pos]);
          r = dry * dryRv + wet * this.driveColorR.processTone(wetRB[i - pos]);
        } else {
          l = dryLv; r = dryRv;
        }

        const driveGuard = this.headroom.drive.gainFor(l, r);
        l *= driveGuard; r *= driveGuard;

        // ---- chorus (two modulated taps, stereo) ----
        if (!this.chorusGated) {
          const nre = this.chRe * this.chCos - this.chIm * this.chSin;
          this.chIm = this.chRe * this.chSin + this.chIm * this.chCos;
          this.chRe = nre;
          const lfo = this.chIm;
          const depth = 0.0008 + this.chDepth * 0.0045;
          const mono = 0.5 * (l + r);
          this.chDl1.write(mono); this.chDl2.write(mono);
          // +1 compensates for write() advancing w before readHermite().
          const c1 = this.chDl1.readHermite((0.012 + depth * lfo) * sr + 1);
          const c2 = this.chDl2.readHermite((0.017 - depth * 0.8 * lfo) * sr + 1);
          const wet = this.chWet.next(), dry = this.chDry.next();
          l = dry * l + wet * c1;
          r = dry * r + wet * c2;
        }
        const chorusGuard = this.headroom.chorus.gainFor(l, r);
        l *= chorusGuard; r *= chorusGuard;

        // ---- ping-pong delay ----
        if (!this.delayGated) {
          const dt = this.dlTime.next() * sr;
          const fb = this.dlFb.next();
          const dLv = dlL.readHermite(dt);
          const dRv = dlR.readHermite(dt);
          if (this.echoMetering) this.echoEnergy[0] += 0.5 * (l * l + r * r);
          const mono = 0.5 * (l + r);
          const feedbackL = mono + fb * dRv;
          const feedbackR = this.dlDamp.process(fb * dLv);
          const feedbackGain = this.delayFeedbackGuard.gainFor(feedbackL, feedbackR);
          dlL.write(flushDenormal(feedbackL * feedbackGain));
          dlR.write(flushDenormal(feedbackR * feedbackGain));
          const wet = this.dlWet.next(), dry = this.dlDry.next();
          if (this.echoMetering) {
            this.echoEnergy[1] += (wet * dLv) * (wet * dLv);
            this.echoEnergy[2] += (wet * dRv) * (wet * dRv);
          }
          l = dry * l + wet * dLv;
          r = dry * r + wet * dRv;
        }
        const delayGuard = this.headroom.delay.gainFor(l, r);
        l *= delayGuard; r *= delayGuard;

        // ---- reverb (Freeverb) ----
        if (!this.verbGated) {
          const input = (l + r) * 0.015; // fixed input gain (Freeverb convention)
          let outL = 0, outR = 0;
          for (let c = 0; c < 8; c++) { outL += this.combL[c].process(input); outR += this.combR[c].process(input); }
          for (let a = 0; a < 4; a++) { outL = this.apL[a].process(outL); outR = this.apR[a].process(outR); }
          const wet = this.verbWet.next(), dry = this.verbDry.next();
          if (this.reverbMetering) {
            const wetL = wet * outL, wetR = wet * outR;
            this.reverbEnergy[0] += wetL * wetL; this.reverbEnergy[1] += wetR * wetR; this.reverbEnergy[2] += wetL * wetR;
          }
          l = dry * l + wet * outL;
          r = dry * r + wet * outR;
        }
        const reverbGuard = this.headroom.reverb.gainFor(l, r);
        l *= reverbGuard; r *= reverbGuard;

        // ---- master gain, DC block, lookahead limiter ----
        const g = this.masterGain.next();
        l = this.dcL.process(l * g);
        r = this.dcR.process(r * g);
        this.lim.process(l, r);
        L[i] = this.lim.outL;
        R[i] = this.lim.outR;
      }
      if (this.metering) this.meterSamples += m;
      if (this.echoMetering) this.echoSamples += m;
      if (this.reverbMetering) this.reverbSamples += m;
      pos += m;
    }

    // Defensive denormal flush for recursive FX states (JS has no hardware FTZ/DAZ).
    this.dlDamp.z1 = flushDenormal(this.dlDamp.z1); this.dlDamp.z2 = flushDenormal(this.dlDamp.z2);
    this.dcL.z1 = flushDenormal(this.dcL.z1); this.dcL.z2 = flushDenormal(this.dcL.z2);
    this.dcR.z1 = flushDenormal(this.dcR.z1); this.dcR.z2 = flushDenormal(this.dcR.z2);
    if (!this.verbGated) {
      for (let c = 0; c < 8; c++) {
        this.combL[c].filt = flushDenormal(this.combL[c].filt);
        this.combR[c].filt = flushDenormal(this.combR[c].filt);
      }
    }

    // Keep the skipped oversampler in step, so the moment the channels diverge
    // its history is what it would have been had it run all along.
    if (monoDrive) {
      this.driveColorR.copyShapeFrom(this.driveColorL);
      this.osR.u1.copyStateFrom(this.osL.u1); this.osR.u2.copyStateFrom(this.osL.u2);
      this.osR.d2.copyStateFrom(this.osL.d2); this.osR.d1.copyStateFrom(this.osL.d1);
    }
  }
}

class BassProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    subSquareTable(); // build the sub-square table now, not on the audio thread
    this.p = Object.create(null);
    this.tables = [];
    this.pats = new Uint8Array(NPATTERNS * STEPS * STEP_STRIDE);
    this.chain = [0]; this.chainPos = 0;
    this.playing = false;
    this.arp = null;
    this.seqScale = null; // standalone scale map (message 'scale')
    this.step = -1;
    this.sequenceRhythm = null; this.polyK = 0;
    this.samplesToNext = 0;
    this.samplesToGateOff = -1;
    this.songPos = 0; // samples since play, for the bar-locked LFO
    // ---- hosted clip transport (SQ-4, docs/sq4-clips.md §6) ----
    this.hosted = false;
    this.hostBpm = 120;
    this.hostSwing = 0;
    this.hostAnchor = 0; // songStartFrame — the shared timebase's beat zero
    this.clip = null; // { data: Uint8Array, bars } — 3 bytes/step, bar-major
    this.clipPend = null; // { data, bars, at }
    this.clipStopAt = -1;
    this.clipStep = -1;
    this.clipToNext = 0;
    this.autoHeld = new Map(); // param id -> stored value while automated
    this.autoLanes = null;

    // ---- voice ----
    this.gate = false;
    this.acc = false;
    this.sliding = false;
    this.vel = PLAIN_VEL;
    this.semi = 0; // slid/current semitone offset from ROOT_MIDI
    this.semiTarget = 0;
    this.fenvT = 1e9; // samples since (non-slid) trigger
    this.ampStage = 0; // 0 idle · 1 att · 2 dec/sus · 3 rel
    this.ampLevel = 0; this.ampSm = 0;
    this.held = []; // keyboard stack, last = current

    // osc state
    this.phases = new Float64Array(MAXUNI);
    this.incs = new Float64Array(MAXUNI);
    this.gl = new Float32Array(MAXUNI);
    this.gr = new Float32Array(MAXUNI);
    this.uni = 1; this.off0 = 0; this.off1 = 0; this.off0b = 0; this.off1b = 0;
    this.mipBlend = 0; this.ft = 0; this.oscGain = 0;
    this.mask = 0; this.size = 0; this.data = null; this.posSm = -1;
    this.subPhase = 0; this.subIncPrev = -1;
    this.oscMono = true;
    // previous sub-block osc targets — renderOsc ramps from these
    this.pIncs = new Float64Array(MAXUNI);
    this.pGl = new Float32Array(MAXUNI);
    this.pGr = new Float32Array(MAXUNI);
    this.pFt = 0; this.pOff0 = -1; this.pUni = 0; this.havePrev = false;
    // filter state
    this.svf = new Float64Array(8);
    this.cutSm = 0; this.curCut = 0;
    this.cutPrev = -1; // previous chunk's smoothed base cutoff
    this.cutLog2Sm = -1e9; // slewed total cutoff in log2(Hz) (CUT_LOG2_SLEW)
    this.cutSub = new Float64Array(16); // per-sub-block cutoff incl. envelope
    this.nSub = 0;
    this.osL = makeDriveOs(); this.osR = makeDriveOs(); this.adaaMix = 0;
    this.ftype = 1; this.twoPole = true;
    this.k1 = 0; this.k2 = 0; this.k1Prev = -1; this.fltSoftSat = false;
    // 3 ms equal-power filter-type crossfade matching BassEngine.cpp (J2).
    this.xfLen = Math.max(8, Math.round(0.003 * sampleRate));
    this.fltXfPos = 1 << 30;
    this.svfOld = new Float64Array(8);
    this.ftypeOld = 1; this.twoPoleOld = true;
    this.fxL = new Float32Array(128); this.fxR = new Float32Array(128);
    this.accSm = 0; // ramped accent amount (0..1)
    this.gainSm = -1; // slewed amp gain (-1 = new note from silence)
    this.lfoClock = new LfoClock();
    this.shVal = 0; this.shPhase = -1;
    this.rngState = 0x9e3779b9; // seeded xorshift — renders are reproducible
    this.dcR = Math.pow(DC_R, 48000 / sampleRate);
    this.dcxL = 0; this.dcxR = 0; this.dcyL = 0; this.dcyR = 0;

    this.tmpL = new Float32Array(128); this.tmpR = new Float32Array(128);
    this.fL = new Float32Array(128); this.fR = new Float32Array(128);
    this.vizCount = 0;
    // Master FX rack. Used to be a graph of native WebAudio nodes on the main
    // thread; it now runs the plugin's algorithm here so both products sound
    // the same and the chain is testable offline.
    this.fx = new BassFx(sampleRate);
    this.fxDirty = true; this.fxSnap = true;
    this.monoR = null; // scratch right channel for a mono output
    this.port.postMessage({ t: 'latency', n: this.fx.latencySamples });
    this.port.onmessage = (e) => this.onMsg(e.data);
  }

  onMsg(d) {
    switch (d.t) {
      case 'dynamics':
        this.fx.metering = !!d.on; this.fx.meterEnergy.fill(0); this.fx.meterSamples = 0; this.fx.meterReduction = 0;
        break;
      case 'echo':
        this.fx.echoMetering = !!d.on; this.fx.echoEnergy.fill(0); this.fx.echoSamples = 0;
        break;
      case 'reverb':
        this.fx.reverbMetering = !!d.on; this.fx.reverbEnergy.fill(0); this.fx.reverbSamples = 0;
        break;
      case 'init':
        for (const k in d.params) {
          const v = d.params[k];
          if (Number.isFinite(v)) this.p[k] = v;
        }
        if (this.ampStage === 0 && !this.gate && this.ampSm < 1e-4) {
          const c = Math.max(20, Math.min(sampleRate * 0.45, this.p['flt.cut'] || 340));
          this.cutSm = c; this.cutPrev = c; this.cutLog2Sm = Math.log2(c);
          this.ftype = this.p['flt.type'] | 0;
          this.twoPole = this.ftype === 1;
          this.fltXfPos = 1 << 30;
          this.k1Prev = -1;
        }
        this.fxDirty = true;
        this.fxSnap = true; // a patch load is not a 15 ms glide
        break;
      case 'p':
        if (Number.isFinite(d.v)) {
          // An automated param keeps the knob edit as its stored value.
          if (this.autoHeld.has(d.k)) this.autoHeld.set(d.k, d.v);
          else this.p[d.k] = d.v;
          if (d.k.startsWith('fx.') || d.k === 'master.volume') this.fxDirty = true;
        }
        break;
      case 'tables':
        this.tables = d.list.map((x) => ({
          frames: x.frames, mips: x.mips, size: x.size, mask: x.size - 1,
          data: new Float32Array(x.buf),
        }));
        this.havePrev = false; // new offsets — nothing to ramp from
        break;
      case 'pats': this.pats = new Uint8Array(d.data.slice(0)); break;
      case 'sequenceRhythm': {
        if (this.hosted) break;
        const r = readSequenceRhythm(d.rhythm);
        if (d.rhythm != null && !r) break;
        const old = this.sequenceRhythm;
        this.sequenceRhythm = r;
        if (!!old?.enabled !== !!r?.enabled || (r?.enabled && (old?.mode !== r.mode || old?.cycleBeats !== r.cycleBeats || (r.mode === 'fit' && old?.steps !== r.steps)))) {
          this.release(); this.samplesToGateOff = -1;
          if (r?.enabled) {
            const dur = this.polyDuration(r, this.p['seq.bpm'] || 138);
            const sw = Math.min(1, Math.max(0, this.p['master.swing'] || 0));
            this.polyK = this.polyPhase(r, this.songPos, dur, sw, Math.ceil);
            this.samplesToNext = this.polyFrame(r, this.polyK, dur, sw) - this.songPos;
          } else {
            const grid = { mode: 'grid' }, dur = this.polyDuration(grid, this.p['seq.bpm'] || 138);
            const elapsed = this.songPos, sw = this.p['master.swing'] || 0;
            const k = this.polyPhase(grid, elapsed, dur, sw, Math.ceil);
            this.step = k % 16 - 1;
            this.chainPos = Math.floor(k / 16) % this.chain.length;
            this.samplesToNext = this.polyFrame(grid, k, dur, sw) - elapsed;
          }
        }
        break;
      }
      case 'arp': {
        if (this.hosted) break;
        const a = d.config;
        // STEPS notes, or a chord-track cycle (a multiple of STEPS) whose
        // rhythm lanes repeat every STEPS steps.
        if (a && (!Array.isArray(a.notes) || a.notes.length < STEPS || a.notes.length > 1024 || a.notes.length % STEPS ||
          !Array.isArray(a.hits) || !Array.isArray(a.accents) ||
          !Number.isFinite(a.rate) || !Number.isFinite(a.gate))) break;
        const changedMode = !!a !== !!this.arp;
        this.arp = a ? {
          notes: a.notes.map(n => Number.isInteger(n) && n >= 0 && n <= 127 ? n : -1),
          hits: a.hits.slice(0, STEPS), accents: a.accents.slice(0, STEPS),
          slides: Array.isArray(a.slides) ? a.slides.slice(0, STEPS) : [],
          rate: Math.max(.125, Math.min(1, a.rate)), gate: Math.max(.05, Math.min(.95, a.gate)),
        } : null;
        if (changedMode || (a && !a.notes.some(n => n >= 0))) {
          this.release(); this.held.length = 0; this.samplesToGateOff = -1;
        }
        if (changedMode) { this.step = -1; this.chainPos = 0; this.samplesToNext = 0; }
        break;
      }
      case 'scale': this.seqScale = readScaleMap(d.map); break;
      case 'chain':
        if (Array.isArray(d.list) && d.list.length) {
          this.chain = d.list.map((x) => x | 0);
          this.chainPos = Math.min(this.chainPos, this.chain.length - 1);
        }
        break;
      case 'play':
        if (this.hosted) break; // conductor owns the transport
        this.playing = true; this.step = -1; this.chainPos = 0;
        this.polyK = 0;
        this.samplesToNext = 0; this.samplesToGateOff = -1; this.songPos = 0;
        this.held.length = 0;
        break;
      case 'stop':
        this.playing = false; this.step = -1;
        this.samplesToGateOff = -1;
        this.release();
        break;
      case 'noteon': this.keyOn(d.semi | 0, d.vel); break;
      case 'noteoff': this.keyOff(d.semi | 0); break;
      case 'panic':
        this.kill(); this.held.length = 0;
        this.samplesToGateOff = -1;
        this.fx.reset();
        if (!d.preserveTransport) {
          this.clip = null; this.clipPend = null; this.clipStopAt = -1; this.clipStep = -1;
        }
        break;
      case 'host': this.hosted = !!d.on; break;
      case 'tempo':
        if (Number.isFinite(d.bpm)) { this.hostBpm = d.bpm; this.p['seq.bpm'] = d.bpm; } // bar-locked LFO follows
        if (Number.isFinite(d.swing)) this.hostSwing = d.swing;
        const anchorMoved = Number.isFinite(d.anchor) && d.anchor !== this.hostAnchor;
        if (Number.isFinite(d.anchor)) this.hostAnchor = d.anchor;
        if (anchorMoved) this.polyClipArm(); else this.polyClipRetime();
        break;
      case 'clip':
        this.clipPend = { data: new Uint8Array(d.data), bars: Math.max(1, d.bars | 0), at: +d.atFrame || 0, arp: this.readClipArp(d.arp), sequenceRhythm: readSequenceRhythm(d.sequenceRhythm), scale: readScaleMap(d.scale) };
        this.clipStopAt = -1;
        break;
      case 'clipstop':
        this.clipPend = null;
        this.clipStopAt = +d.atFrame || 0;
        break;
      case 'auto': {
        // Follows its clip/clipupdate message: attach to the pending launch,
        // else to the playing clip.
        const lanes = this.autoRead(d.lanes);
        if (this.clipPend) this.clipPend.auto = lanes;
        else if (this.clip) this.clip.auto = lanes;
        break;
      }
      case 'clipupdate': {
        // Hosted hot-swap (SQ-4): replace pattern bytes in place. Position is
        // derived arithmetic, so a live swap never moves the playhead.
        const data = new Uint8Array(d.data);
        const bars = Math.max(1, d.bars | 0);
        const arp = this.readClipArp(d.arp);
        const sequenceRhythm = readSequenceRhythm(d.sequenceRhythm), scale = readScaleMap(d.scale);
        if (this.clipPend) {
          this.clipPend = { data, bars, at: this.clipPend.at, arp, sequenceRhythm, scale, auto: this.clipPend.auto };
        } else if (this.clip) {
          const resized = bars !== this.clip.bars || this.clip.arp?.notes.length !== arp?.notes.length;
          const oldRhythm = this.clip.sequenceRhythm;
          const rephase = this.clip.arp?.rate !== arp?.rate || !!oldRhythm?.enabled !== !!sequenceRhythm?.enabled
            || (sequenceRhythm?.enabled && (oldRhythm?.mode !== sequenceRhythm.mode || oldRhythm?.cycleBeats !== sequenceRhythm.cycleBeats
              || (sequenceRhythm.mode === 'fit' && oldRhythm?.steps !== sequenceRhythm.steps)));
          this.clip = { data, bars, arp, sequenceRhythm, scale, auto: this.clip.auto };
          if (rephase) { this.release(); this.samplesToGateOff = -1; this.clipStep = this.clipPhase(Math.round) - 1; this.clipToNext = 0; this.polyClipArm(); }
          else if (arp && !arp.notes.some((n, i) => n >= 0 && arp.hits[i % STEPS])) { this.release(); this.samplesToGateOff = -1; }
          // Re-derive the phase only on a bar-count change (plain modulo can
          // land a grown clip half a cycle off). Same-length edits — every
          // sequencer click — are a pure data swap: touching the phase inside
          // a swing/quantization window would skip a step and desync devices.
          if (resized && !rephase && this.clipStep >= 0) this.clipStep = this.clipPhase(Math.floor);
        }
        break;
      }
    }
  }


  polyDuration(r, bpm) {
    return 60 / Math.max(60, Math.min(200, bpm || 120)) * sampleRate * (r.mode === 'fit' ? r.cycleBeats / r.steps : .25);
  }
  polyFrame(r, k, dur, swing) {
    return k * dur + (r.mode === 'grid' && k % 2 ? Math.min(1, Math.max(0, swing || 0)) * SWING_MAX * dur : 0);
  }
  polyPhase(r, elapsed, dur, swing, quantize) {
    let k = Math.max(0, Math.floor(elapsed / dur));
    if (this.polyFrame(r, k, dur, swing) > elapsed + 1e-6) k = Math.max(0, k - 1);
    if (quantize === Math.floor) return k;
    if (quantize === Math.ceil) return this.polyFrame(r, k, dur, swing) >= elapsed - 1e-6 ? k : k + 1;
    return elapsed - this.polyFrame(r, k, dur, swing) < this.polyFrame(r, k + 1, dur, swing) - elapsed ? k : k + 1;
  }
  polySource(r, k) { return ((k - r.rotation) % r.steps + r.steps) % r.steps; }
  polyClipArm() {
    const r = this.clip?.sequenceRhythm;
    if (!r?.enabled || this.clip.arp) return;
    const dur = this.polyDuration(r, this.hostBpm);
    const elapsed = Math.max(0, currentFrame - this.hostAnchor);
    const k = this.polyPhase(r, elapsed, dur, this.hostSwing, Math.ceil);
    this.clipStep = k - 1;
    this.clipToNext = this.hostAnchor + this.polyFrame(r, k, dur, this.hostSwing) - currentFrame;
  }
  // Tempo/swing change: keep the last fired step and only re-time the next one,
  // so a boundary that already fired can never fire again. Messages land between
  // quanta, so currentFrame is the right "now" here (frameNow would be stale).
  polyClipRetime() {
    const r = this.clip?.sequenceRhythm;
    if (!r?.enabled || this.clip.arp) return;
    if (this.clipStep < 0) { this.polyClipArm(); return; }
    const dur = this.polyDuration(r, this.hostBpm);
    this.clipToNext = this.hostAnchor + this.polyFrame(r, this.clipStep + 1, dur, this.hostSwing) - currentFrame;
  }
  polyClipFire() {
    const r = this.clip.sequenceRhythm, k = this.clipStep + 1;
    const dur = this.polyDuration(r, this.hostBpm);
    const s = this.polySource(r, k);
    this.polyEmit(r, k, dur, true);
    this.clipStep = k;
    this.clipToNext = this.hostAnchor + this.polyFrame(r, k + 1, dur, this.hostSwing) - currentFrame;
    this.port.postMessage({ t: 'pos', step: s, bar: 0 });
  }
  polyFire(bpm) {
    const r = this.sequenceRhythm, k = this.polyK++;
    const dur = this.polyDuration(r, bpm);
    const s = this.polySource(r, k);
    const event = this.polyEmit(r, k, dur, false);
    this.step = s;
    const sw = Math.min(1, Math.max(0, this.p['master.swing'] || 0));
    this.samplesToNext += this.polyFrame(r, k + 1, dur, sw) - this.polyFrame(r, k, dur, sw);
    this.port.postMessage({ t: 'step', s, pat: 0, ...event });
  }
  polyEmit(r, k, dur, hosted) {
    const s = this.polySource(r, k);
    const st = hosted ? this.clipRead(s) : this.readStep(0, s);
    let semi = -100;
    if (st.on) {
      const bpm = Math.max(60, Math.min(200, (hosted ? this.hostBpm : this.p['seq.bpm']) || 138));
      semi = scaleSemi(hosted ? this.clip.scale : this.seqScale, this.polyFrame(r, k, dur, 0) / (60 / bpm / 4 * sampleRate) + .1, st.semi);
      if (st.slide && this.gate) this.glideTo(semi, st.acc);
      else this.noteOn(semi, st.acc);
      const nextS = this.polySource(r, k + 1);
      const next = hosted ? this.clipRead(nextS) : this.readStep(0, nextS);
      this.samplesToGateOff = next.on && next.slide ? -1 : st.duration * dur;
    } else if (this.samplesToGateOff < 0) {
      // A rest breaks a held slide; written note durations may span rests.
      this.release();
    }
    return { semi, acc: st.on && st.acc, slide: st.on && st.slide };
  }

  // ---------- hosted clip transport ----------
  readClipArp(a) {
    // 16 notes, or a chord-track cycle (a multiple of 16) whose rhythm lanes repeat.
    if (!a || !Array.isArray(a.notes) || a.notes.length < STEPS || a.notes.length > 1024 || a.notes.length % STEPS ||
      !Array.isArray(a.hits) || !Array.isArray(a.accents) ||
      !Number.isFinite(a.rate) || !Number.isFinite(a.gate)) return null;
    return { notes: a.notes.map(n => Number.isInteger(n) && n >= 0 && n <= 127 ? n : -1),
      hits: a.hits.slice(0, STEPS), accents: a.accents.slice(0, STEPS),
      slides: Array.isArray(a.slides) ? a.slides.slice(0, STEPS) : [],
      rate: Math.max(.125, Math.min(1, a.rate)), gate: Math.max(.05, Math.min(.95, a.gate)) };
  }

  clipRead(abs) {
    const o = abs * STEP_STRIDE;
    const flags = this.clip.data[o];
    return {
      on: (flags & 1) !== 0,
      acc: (flags & 2) !== 0,
      slide: (this.clip.data[o + 1] & SLIDE_MASK) !== 0,
      duration: Math.max(1, Math.min(63, (flags >> 2) & 0x3f)),
      semi: Math.min(11, this.clip.data[o + 1] & ~SLIDE_MASK) + 12 * (Math.min(2, this.clip.data[o + 2]) - 1),
    };
  }

  // ---------- clip automation (SQ-4) ----------
  // Each lane is an absolute-value table {i, table, len, fit, rot} played on
  // the shared anchor clock: grid lanes cycle every `len` sixteenths, FIT
  // lanes spread `len` slots over `fit` beats. autoHeld keeps the stored knob
  // value of every automated param; it returns when the lane leaves the clip.
  autoRead(list) {
    const lanes = [];
    for (const l of Array.isArray(list) ? list : []) {
      const i = typeof l.k === 'string' && l.k in this.p ? l.k : undefined;
      const len = Math.max(1, l.len | 0);
      const table = new Float32Array(l.table);
      if (i === undefined || table.length !== len * 16) continue;
      lanes.push({ i, table, len, fit: Math.max(0, +l.fit || 0), rot: +l.rot || 0, fx: l.k.startsWith('fx.') || l.k === 'master.volume' });
    }
    return lanes;
  }

  autoTick(frame) {
    const lanes = this.clip ? this.clip.auto || null : null;
    if (lanes !== this.autoLanes) {
      this.autoLanes = lanes;
      for (const [i, v] of this.autoHeld) {
        if (lanes && lanes.some((l) => l.i === i)) continue;
        this.autoHeld.delete(i);
        this.p[i] = v;
        this.fxDirty = true;
      }
    }
    if (!lanes || !lanes.length) return;
    const bpm = Math.max(60, Math.min(200, this.hostBpm || 120));
    const steps = Math.max(0, frame - this.hostAnchor) / ((60 / bpm / 4) * sampleRate);
    for (let n = 0; n < lanes.length; n++) {
      const l = lanes[n];
      let x = ((l.fit ? ((steps / 4) % l.fit) / l.fit * l.len : steps) - l.rot) % l.len;
      if (x < 0) x += l.len;
      // A tiny negative remainder can round up to len when adding len.
      if (x >= l.len) x = 0;
      const f = x * 16, a = f | 0, b = a + 1 < l.table.length ? a + 1 : 0;
      if (!this.autoHeld.has(l.i)) this.autoHeld.set(l.i, this.p[l.i]);
      this.p[l.i] = l.table[a] + (l.table[b] - l.table[a]) * (f - a);
      if (l.fx) this.fxDirty = true;
    }
  }

  hostTick(n) {
    const end = currentFrame + n;
    if (this.clipStopAt >= 0 && this.clipStopAt < end) {
      this.clipStopAt = -1;
      if (this.clip) {
        this.clip = null;
        this.clipStep = -1;
        this.samplesToGateOff = -1;
        this.release();
      }
      // ack even when nothing was playing — the stop may have targeted a
      // pending-only launch and the conductor clears its STOP marker on this
      this.port.postMessage({ t: 'clipstop', frame: currentFrame });
    }
    if (this.clipPend && this.clipPend.at < end) {
      if (this.clip?.arp || this.clipPend.arp) { this.release(); this.samplesToGateOff = -1; }
      this.clip = this.clipPend;
      this.clipPend = null;
      // Phase-lock to the shared timebase: enter at the global song position
      // modulo the clip length, so a (re)launch can never desync devices —
      // position is derived from the anchor, never restarted at step 0.
      this.clipStep = this.clipPhase(Math.round) - 1;
      this.clipToNext = 0;
      this.polyClipArm();
      this.songPos = Math.max(0, currentFrame - this.hostAnchor); // bar-locked LFO follows the global clock
      this.port.postMessage({ t: 'clipstart', frame: currentFrame });
    }
    if (this.clip) {
      if (this.clipToNext <= 0) this.clipFire();
      this.clipToNext -= n;
    }
  }

  // Global step index (mod clip length) at the current frame. Activation
  // rounds (atFrame sits at a boundary, block-quantized slightly early);
  // mid-flight resizes floor (the last fired step).
  clipPhase(quantize) {
    const r = this.clip.sequenceRhythm;
    if (r?.enabled && !this.clip.arp) {
      const dur = this.polyDuration(r, this.hostBpm);
      return this.polyPhase(r, Math.max(0, currentFrame - this.hostAnchor), dur, this.hostSwing, quantize);
    }
    const bpm = Math.max(60, Math.min(200, this.hostBpm || 120));
    const dur = (60 / bpm) * (this.clip.arp?.rate ?? .25) * sampleRate;
    const total = this.clip.arp ? this.clip.arp.notes.length : this.clip.bars * STEPS;
    const idx = quantize(Math.max(0, currentFrame - this.hostAnchor) / dur);
    return ((idx % total) + total) % total;
  }

  clipFire() {
    if (this.clip.arp) { this.clipArpFire(); return; }
    if (this.clip.sequenceRhythm?.enabled) { this.polyClipFire(); return; }
    const bpm = Math.max(60, Math.min(200, this.hostBpm || 120));
    const dur = (60 / bpm / 4) * sampleRate;
    const swing = Math.min(1, Math.max(0, this.hostSwing || 0));
    const total = this.clip.bars * STEPS;
    const abs = (this.clipStep + 1) % total;
    const s = abs % STEPS;
    const st = this.clipRead(abs);
    const offNow = s % 2 === 1 ? swing * SWING_MAX * dur : 0;
    // The anchor-grid sixteenth of this step: it also places the scale map.
    const idx = Math.round((currentFrame - this.hostAnchor - offNow) / dur);

    if (st.on) {
      const semi = scaleSemi(this.clip.scale, idx, st.semi);
      if (st.slide && this.gate) this.glideTo(semi, st.acc);
      else this.noteOn(semi, st.acc);
      const next = this.clipRead((abs + 1) % total);
      this.samplesToGateOff = next.on && next.slide ? -1 : st.duration * dur;
    }

    this.clipStep = abs;
    const sNext = (s + 1) % STEPS;
    const offNext = sNext % 2 === 1 ? swing * SWING_MAX * dur : 0;
    // Schedule the next step at its absolute anchor-grid time. A free-running
    // countdown (dur - offNow + offNext) drops the block-quantization residue
    // each fire and drifts late without bound against the shared timebase.
    this.clipToNext = this.hostAnchor + (idx + 1) * dur + offNext - currentFrame;
    this.port.postMessage({ t: 'pos', step: s, bar: (abs / STEPS) | 0 });
  }

  // ---------- voice control ----------
  clipArpFire() {
    const a = this.clip.arp;
    const s = (this.clipStep + 1) % a.notes.length, r = s % STEPS;
    const bpm = Math.max(60, Math.min(200, this.hostBpm || 120));
    const dur = 60 / bpm * a.rate * sampleRate;
    const swing = Math.max(0, Math.min(1, this.hostSwing || 0));
    const offNow = s % 2 ? swing * SWING_MAX * dur : 0;
    const idx = Math.round((currentFrame - this.hostAnchor - offNow) / dur);
    const next = this.hostAnchor + (idx + 1) * dur + ((s + 1) % 2 ? swing * SWING_MAX * dur : 0);
    const interval = Math.max(1, next - currentFrame);
    if (a.hits[r] && a.notes[s] >= 0) {
      const semi = a.notes[s] - ROOT_MIDI;
      if (a.slides[r] && this.gate) this.glideTo(semi, a.accents[r]);
      else this.noteOn(semi, a.accents[r]);
      const nextStep = (s + 1) % a.notes.length, nr = nextStep % STEPS;
      this.samplesToGateOff = a.hits[nr] && a.notes[nextStep] >= 0 && a.slides[nr]
        ? -1 : interval * a.gate;
    } else { this.release(); this.samplesToGateOff = -1; }
    this.clipStep = s;
    this.clipToNext = interval;
    this.port.postMessage({ t: 'pos', step: s, bar: 0 });
  }

  noteOn(semi, acc, vel) {
    const cold = this.ampStage === 0 && this.ampSm < 1e-4;
    this.gate = true;
    this.acc = !!acc;
    this.vel = Number.isFinite(vel) ? Math.max(0, Math.min(1, vel)) : (acc ? ACCENT_VEL : PLAIN_VEL);
    this.semiTarget = semi;
    this.sliding = false;
    this.fenvT = 0;
    if (cold) {
      this.semi = semi;
      this.accSm = 0;
      this.gainSm = this.vel * 0.9;
      this.k1Prev = -1;
      const ti = this.p['osc.table'] | 0;
      const tblSize = this.tables[ti]?.size > 0 ? this.tables[ti].size : 2048;
      this.phases.fill(0.5 * tblSize);
      this.subPhase = 0.5;
      this.subIncPrev = -1;
      this.havePrev = false;
      const track = Math.min(1, Math.max(0, this.p['flt.track'] || 0));
      const noteAbs = ROOT_MIDI + semi + (this.p['osc.tune'] || 0);
      const keyOct = ((noteAbs - KEYTRACK_REF) / 12) * track;
      const baseCut = Math.max(20, this.p['flt.cut'] || 340);
      const minLog2 = Math.log2(20);
      const maxLog2 = Math.log2(sampleRate * 0.45);
      this.cutLog2Sm = Math.min(maxLog2, Math.max(minLog2, Math.log2(baseCut) + keyOct));
      this.cutSm = Math.pow(2, this.cutLog2Sm);
      this.cutPrev = this.cutSm;
    }
    this.ampStage = 1;
  }

  glideTo(semi, acc) {
    this.semiTarget = semi;
    this.sliding = true;
    if (acc) this.acc = true;
    this.gate = true;
  }

  release() {
    this.gate = false;
    this.acc = false;
    if (this.ampStage !== 0) this.ampStage = 3;
  }

  // Deterministic xorshift32 — replaces Math.random() in the render path so an
  // offline render of the same patch is bit-reproducible.
  rand() {
    let s = this.rngState;
    s ^= s << 13; s >>>= 0;
    s ^= s >>> 17;
    s ^= s << 5; s >>>= 0;
    this.rngState = s;
    return (s >>> 8) * (1 / 16777216);
  }

  // Full reset: every recursive state cleared, the way BassEngine::prepare does
  // it. Leaving phases, the DC blocker or the ramp history behind makes the
  // first block after a panic depend on what played before it.
  kill() {
    this.gate = false; this.acc = false; this.sliding = false; this.ampStage = 0; this.ampLevel = 0; this.ampSm = 0;
    this.fenvT = 1e9;
    this.svf.fill(0); resetDriveOs(this.osL); resetDriveOs(this.osR); this.adaaMix = 0;
    this.posSm = -1; this.cutSm = 0; this.cutPrev = -1; this.cutLog2Sm = -1e9;
    this.k1Prev = -1; this.fltSoftSat = false;
    this.fltXfPos = 1 << 30; this.svfOld.fill(0);
    this.accSm = 0; this.gainSm = -1;
    this.phases.fill(0);
    this.subPhase = 0; this.subIncPrev = -1;
    this.havePrev = false; this.pOff0 = -1; this.pUni = 0;
    this.dcxL = 0; this.dcxR = 0; this.dcyL = 0; this.dcyR = 0;
    this.lfoClock.reset();
    this.shVal = 0; this.shPhase = -1;
    this.rngState = 0x9e3779b9;
  }

  keyOn(semi, vel) {
    if (this.playing || this.clip) return; // audition when stopped · sequencer owns the voice
    const i = this.held.indexOf(semi);
    if (i >= 0) this.held.splice(i, 1);
    const legato = this.held.length > 0 && this.gate;
    this.held.push(semi);
    if (legato) this.glideTo(semi, false);
    else this.noteOn(semi, false, vel);
  }

  keyOff(semi) {
    const i = this.held.indexOf(semi);
    if (i >= 0) this.held.splice(i, 1);
    if (this.playing || this.clip) return;
    if (this.held.length === 0) {
      this.release();
    } else if (this.semiTarget !== this.held[this.held.length - 1]) {
      this.glideTo(this.held[this.held.length - 1], false);
    }
  }

  // ---------- sequencer ----------
  readStep(pat, s) {
    const o = (pat * STEPS + s) * STEP_STRIDE;
    const flags = this.pats[o];
    return {
      on: (flags & 1) !== 0,
      acc: (flags & 2) !== 0,
      slide: (this.pats[o + 1] & SLIDE_MASK) !== 0,
      duration: Math.max(1, Math.min(63, (flags >> 2) & 0x3f)),
      semi: Math.min(11, this.pats[o + 1] & ~SLIDE_MASK) + 12 * (Math.min(2, this.pats[o + 2]) - 1),
    };
  }

  fireStep() {
    const bpm = Math.max(60, Math.min(200, this.p['seq.bpm'] || 138));
    if (this.arp) {
      const a = this.arp;
      const s = (this.step + 1) % a.notes.length, r = s % STEPS;
      const dur = 60 / bpm * a.rate * sampleRate;
      const swing = Math.max(0, Math.min(1, this.p['master.swing'] || 0));
      const interval = dur * (1 + (s % 2 ? -1 : 1) * swing * SWING_MAX);
      let semi = -100, slide = false, acc = false;
      if (a.hits[r] && a.notes[s] >= 0) {
        semi = a.notes[s] - ROOT_MIDI;
        acc = !!a.accents[r];
        slide = !!a.slides[r] && this.step >= 0 && this.gate;
        if (slide) this.glideTo(semi, acc);
        else this.noteOn(semi, acc);
        const next = (s + 1) % a.notes.length;
        // A slide belongs to the destination step, matching BL-1's editor.
        this.samplesToGateOff = a.hits[next % STEPS] && a.notes[next] >= 0 && a.slides[next % STEPS]
          ? -1 : interval * a.gate;
      } else {
        this.release(); this.samplesToGateOff = -1;
      }
      this.step = s;
      this.samplesToNext += interval;
      this.port.postMessage({ t: 'step', s, pat: 0, semi, acc, slide });
      return;
    }
    if (this.sequenceRhythm?.enabled) { this.polyFire(bpm); return; }
    const dur = (60 / bpm / 4) * sampleRate;
    const swing = this.p['master.swing'] || 0;
    const next = this.step + 1;
    if (next >= STEPS) {
      this.step = -1;
      this.chainPos = (this.chainPos + 1) % this.chain.length;
    }
    const s = (this.step + 1) % STEPS;
    const pat = this.chain[this.chainPos] | 0;
    const st = this.readStep(pat, s);

    let semi = -100;
    if (st.on) {
      semi = scaleSemi(this.seqScale, this.chainPos * STEPS + s, st.semi);
      if (st.slide && this.gate) this.glideTo(semi, st.acc);
      else this.noteOn(semi, st.acc);
      const sN = (s + 1) % STEPS;
      const patN = sN === 0 ? this.chain[(this.chainPos + 1) % this.chain.length] | 0 : pat;
      const nextStep = this.readStep(patN, sN);
      this.samplesToGateOff = nextStep.on && nextStep.slide ? -1 : st.duration * dur;
    }

    this.step = s;
    const offNow = s % 2 === 1 ? swing * SWING_MAX * dur : 0;
    const sNext = (s + 1) % STEPS;
    const offNext = sNext % 2 === 1 ? swing * SWING_MAX * dur : 0;
    // Accumulate, never reassign: the run is split at ceil(samplesToNext), so a
    // reassignment throws away the sub-sample residue every step and the clock
    // runs ~0.01 % slow (~35 ms over five minutes). Adding the step length to
    // the (negative) leftover keeps the average step exact.
    this.samplesToNext += dur - offNow + offNext;
    this.port.postMessage({ t: 'step', s, pat, semi, acc: st.on && st.acc, slide: st.on && st.slide });
  }

  // ---------- osc setup / render (per 16-sample sub-block) ----------
  setupOsc(noteAbs, n) {
    const p = this.p;
    const table = this.tables[p['osc.table'] | 0];
    if (!table) return false;
    const freq = 440 * Math.pow(2, (noteAbs - 69) / 12);
    if (!(freq > 0 && freq <= sampleRate * 0.45)) return false;

    let level = Math.min(1.2, Math.max(0, p['osc.level']));
    level *= level;
    if (!(level >= 1e-5)) return false;

    const uni = Math.max(1, Math.min(MAXUNI, p['osc.unison'] | 0));
    let det = p['osc.detune'];
    det = Number.isFinite(det) ? Math.min(1, Math.max(0, det)) : 0;
    const spr = Math.min(1, Math.max(0, p['osc.spread']));

    const pos = Math.min(1, Math.max(0, p['osc.pos']));
    if (this.posSm < 0) this.posSm = pos;
    this.posSm += (pos - this.posSm) * smoothCoef(n, POS_TAU * sampleRate);
    const posF = this.posSm * (table.frames - 1);
    const f0 = posF | 0;
    const f1 = Math.min(table.frames - 1, f0 + 1);
    this.ft = posF - f0;

    const cps = freq / sampleRate;
    const maxRatio = Math.pow(2, (det * 50) / 1200);
    // Cover the larger of inc0 (previous sub-block) and inc1 (this sub-block)
    // across the 16-sample ramp so downward slides never alias.
    let maxInc = cps * maxRatio * table.size;
    if (this.havePrev && this.pUni === uni) {
      for (let u = 0; u < uni; u++) {
        if (this.pIncs[u] > maxInc) maxInc = this.pIncs[u];
      }
    }
    const mipCps = maxInc / table.size;
    const W = 0.07;
    const mipF = Math.log2((mipCps * 1024) / 0.475);
    let mip = 0, mipBlend = 0;
    if (mipF > 0) {
      mip = Math.min(table.mips - 1, Math.ceil(mipF));
      const over = mipF - (mip - 1);
      if (over < W) mipBlend = 1 - over / W;
    }
    const fineMip = mip > 0 ? mip - 1 : 0;

    this.off0 = (f0 * table.mips + mip) * table.size;
    this.off1 = (f1 * table.mips + mip) * table.size;
    this.off0b = (f0 * table.mips + fineMip) * table.size;
    this.off1b = (f1 * table.mips + fineMip) * table.size;
    this.mipBlend = mipBlend;
    this.data = table.data;
    this.mask = table.mask;
    this.size = table.size;
    this.uni = uni;
    // With one voice, or no spread, every pan lands at centre and the two
    // channels carry the same signal. Say so exactly (cos and sin of pi/4
    // differ by one ulp) so the filter can take its mono path.
    const mono = uni === 1 || spr <= 0;
    this.oscMono = mono;

    for (let u = 0; u < uni; u++) {
      const sprd = uni > 1 ? (u / (uni - 1)) * 2 - 1 : 0;
      const cents = sprd * det * 50;
      const ratio = Math.pow(2, cents / 1200);
      this.incs[u] = cps * ratio * table.size;
      if (mono) {
        this.gl[u] = Math.SQRT1_2;
        this.gr[u] = Math.SQRT1_2;
      } else {
        const pan = Math.max(-1, Math.min(1, sprd * spr));
        const a = ((pan + 1) * Math.PI) / 4;
        this.gl[u] = Math.cos(a);
        this.gr[u] = Math.sin(a);
      }
    }
    this.oscGain = (level * 0.32) / Math.sqrt(uni);
    return true;
  }

  // Increments, morph fraction and pan gains ramp from the previous sub-block's
  // targets across this one (staircase-free slides and pos sweeps), and the
  // table read is cubic Hermite. Same scheme as BassEngine::renderOsc: the ramp
  // is only valid while the voice count and the table offsets are unchanged.
  renderOsc(tmpL, tmpR, off, n) {
    const data = this.data, mask = this.mask, size = this.size, g = this.oscGain;
    const off0 = this.off0, off1 = this.off1;
    const blend = this.mipBlend;
    const invN = 1 / n;
    const rp = this.havePrev && this.pUni === this.uni;
    const ft1 = this.ft;
    const ft0 = rp && this.pOff0 === off0 ? this.pFt : ft1;
    const dFt = (ft1 - ft0) * invN;
    for (let u = 0; u < this.uni; u++) {
      let ph = this.phases[u];
      const inc1 = this.incs[u];
      const inc0 = rp ? this.pIncs[u] : inc1;
      const dInc = (inc1 - inc0) * invN;
      const gl1 = this.gl[u] * g, gr1 = this.gr[u] * g;
      const gl0 = rp ? this.pGl[u] : gl1, gr0 = rp ? this.pGr[u] : gr1;
      const dGl = (gl1 - gl0) * invN, dGr = (gr1 - gr0) * invN;
      if (blend < 0.001) {
        for (let i = 0; i < n; i++) {
          const idx = ph | 0;
          const frac = ph - idx;
          const im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
          const s0 = rdH(data, off0, im1, idx, i2, i3, frac);
          const s1 = rdH(data, off1, im1, idx, i2, i3, frac);
          const s = s0 + (ft0 + dFt * i) * (s1 - s0);
          tmpL[off + i] += s * (gl0 + dGl * i);
          tmpR[off + i] += s * (gr0 + dGr * i);
          ph += inc0 + dInc * i;
          if (ph >= size) ph -= size;
        }
      } else {
        const off0b = this.off0b, off1b = this.off1b;
        for (let i = 0; i < n; i++) {
          const idx = ph | 0;
          const frac = ph - idx;
          const im1 = (idx - 1) & mask, i2 = (idx + 1) & mask, i3 = (idx + 2) & mask;
          const ftN = ft0 + dFt * i;
          const sc0 = rdH(data, off0, im1, idx, i2, i3, frac);
          const sc1 = rdH(data, off1, im1, idx, i2, i3, frac);
          const sc = sc0 + ftN * (sc1 - sc0);
          const sf0 = rdH(data, off0b, im1, idx, i2, i3, frac);
          const sf1 = rdH(data, off1b, im1, idx, i2, i3, frac);
          const sf = sf0 + ftN * (sf1 - sf0);
          const s = sc + blend * (sf - sc);
          tmpL[off + i] += s * (gl0 + dGl * i);
          tmpR[off + i] += s * (gr0 + dGr * i);
          ph += inc0 + dInc * i;
          if (ph >= size) ph -= size;
        }
      }
      this.phases[u] = ph;
      this.pIncs[u] = inc1;
      this.pGl[u] = gl1; this.pGr[u] = gr1;
    }
    this.pFt = ft1; this.pOff0 = off0; this.pUni = this.uni;
    this.havePrev = true;
  }

  renderSub(tmpL, tmpR, off, n, noteRootAbs) {
    const p = this.p;
    let level = Math.min(1, Math.max(0, p['sub.level']));
    level *= level;
    const gain = level * 0.35;
    if (gain < 1e-6) return;
    const oct = Math.max(-2, Math.min(-1, p['sub.oct'] | 0 || -1));
    const freq = 440 * Math.pow(2, (noteRootAbs + 12 * oct - 69) / 12);
    if (!(freq > 4 && freq <= sampleRate * 0.45)) { this.subIncPrev = -1; return; }
    // Ramp the increment across the sub-block, so a slide moves the sub
    // continuously instead of in 16-sample steps.
    const inc1 = freq / sampleRate;
    const inc0 = this.subIncPrev > 0 ? this.subIncPrev : inc1;
    const dInc = (inc1 - inc0) / n;
    const square = (p['sub.shape'] | 0) === 1;
    let ph = this.subPhase;
    if (square) {
      // Band-limited table read (mip chosen from the larger chunk increment).
      const tbl = subSquareTable();
      const mip = subSquareMip(SUBSQ_MIP, Math.max(inc0, inc1));
      for (let i = 0; i < n; i++) {
        const inc = inc0 + dInc * i;
        const v = subSquareRead(tbl, mip, ph) * gain * 0.8;
        tmpL[off + i] += v; tmpR[off + i] += v;
        ph += inc; if (ph >= 1) ph -= 1;
      }
    } else {
      const scale = gain * 1.2;
      const ang0 = ph * 2 * Math.PI;
      let re = Math.cos(ang0), im = Math.sin(ang0);
      if (Math.abs(dInc) < 1e-12) {
        const w = inc0 * 2 * Math.PI;
        const cw = Math.cos(w), sw = Math.sin(w);
        for (let i = 0; i < n; i++) {
          const v = im * scale;
          tmpL[off + i] += v; tmpR[off + i] += v;
          const nre = re * cw - im * sw;
          im = re * sw + im * cw;
          re = nre;
        }
        ph += inc0 * n;
        ph -= Math.floor(ph);
      } else {
        const w0 = inc0 * 2 * Math.PI;
        const dw = dInc * 2 * Math.PI;
        let cw = Math.cos(w0), sw = Math.sin(w0);
        const cdw = Math.cos(dw), sdw = Math.sin(dw);
        for (let i = 0; i < n; i++) {
          const v = im * scale;
          tmpL[off + i] += v; tmpR[off + i] += v;
          const nre = re * cw - im * sw;
          im = re * sw + im * cw;
          re = nre;
          const ncw = cw * cdw - sw * sdw;
          sw = cw * sdw + sw * cdw;
          cw = ncw;
        }
        ph += inc0 * n + dInc * (0.5 * n * (n - 1));
        ph -= Math.floor(ph);
      }
    }
    this.subPhase = ph;
    this.subIncPrev = inc1;
  }

  // ---------- LFO (bar-locked while playing) ----------
  advanceLfoClock() {
    const p = this.p;
    const bpm = Math.max(60, Math.min(200, (this.hosted ? this.hostBpm : p['seq.bpm']) || 138));
    const cpb = LFO_DIV_F[p['lfo.rate'] | 0] || 2;
    return this.lfoClock.update(this.songPos / sampleRate, (bpm / 60) * cpb);
  }

  lfoValue() {
    const p = this.p;
    const cycles = this.advanceLfoClock();
    const phase = cycles - Math.floor(cycles);
    const shape = p['lfo.shape'] | 0;
    switch (shape) {
      case 1: return 1 - 4 * Math.abs(phase - 0.5); // tri
      case 2: return 1 - 2 * phase; // saw (falling)
      case 3: return phase < 0.5 ? 1 : -1; // sqr
      case 4: { // s&h
        const step = Math.floor(cycles);
        if (step !== this.shPhase) { this.shPhase = step; this.shVal = this.rand() * 2 - 1; }
        return this.shVal;
      }
      default: return Math.sin(phase * 2 * Math.PI);
    }
  }

  // ---------- filter ----------
  setupFilter(noteAbs, n) {
    const p = this.p;
    const accAmt = Math.min(1, Math.max(0, p['acc.amt']));
    const accTarget = this.acc ? 1 : 0;

    // filter AD env — accent raises the peak and shortens the decay
    const att = Math.max(1, p['fenv.att'] * sampleRate);
    const accBoost0 = accAmt * this.accSm;
    const dec0 = Math.max(1, p['fenv.dec'] * sampleRate * (1 - ACC_DEC_SHORTEN * accBoost0));
    let env;
    if (this.fenvT < att) env = this.fenvT / att;
    else env = Math.exp(-4.5 * (this.fenvT - att) / dec0);
    env *= 1 + accBoost0;
    this.fenvVal = flushDenormal(env);

    const lfo = (this.playing || this.clip) ? this.lfoValue() * Math.min(1, Math.max(0, p['lfo.depth'])) : 0;
    const track = Math.min(1, Math.max(0, p['flt.track']));
    const key = ((noteAbs - KEYTRACK_REF) / 12) * track;
    const oct = lfo * LFO_OCT + key;

    // Base cutoff + LFO + keytrack, then filter envelope, all smoothed in
    // log2(Hz) with a 2 ms one-pole slew (CUT_LOG2_SLEW) so fast 1 ms filter
    // attacks with high resonance do not chirp/click.
    let base = p['flt.cut'] * Math.pow(2, oct);
    if (!Number.isFinite(base) || base <= 0) base = 20;
    if (this.cutSm <= 0) this.cutSm = base;
    this.cutSm += (base - this.cutSm) * smoothCoef(n, CUT_TAU * sampleRate);
    const b0 = this.cutPrev > 0 ? this.cutPrev : this.cutSm;
    const envOct = p['flt.env'] * FENV_OCT;
    const minLog2 = Math.log2(20);
    const maxLog2 = Math.log2(sampleRate * 0.45);
    if (this.cutLog2Sm < -1e8) this.cutLog2Sm = Math.min(maxLog2, Math.max(minLog2, Math.log2(Math.max(20, b0))));
    this.nSub = 0;
    for (let at = 0; at < n && this.nSub < this.cutSub.length; at += FLT_SUB) {
      const m = Math.min(FLT_SUB, n - at);
      const e = at + m;
      this.accSm += (accTarget - this.accSm) * smoothCoef(m, ACC_TAU * sampleRate);
      if (Math.abs(this.accSm - accTarget) < 1e-5) this.accSm = accTarget;
      const accBoost = accAmt * this.accSm;
      const dec = Math.max(1, p['fenv.dec'] * sampleRate * (1 - ACC_DEC_SHORTEN * accBoost));
      const t = this.fenvT + e;
      let ev = t < att ? t / att : Math.exp(-4.5 * (t - att) / dec);
      ev *= 1 + accBoost;
      const baseAt = Math.max(20, b0 + (this.cutSm - b0) * (e / n));
      let targetLog2 = Math.log2(baseAt) + envOct * ev;
      if (!Number.isFinite(targetLog2)) targetLog2 = minLog2;
      targetLog2 = Math.min(maxLog2, Math.max(minLog2, targetLog2));
      this.cutLog2Sm += (targetLog2 - this.cutLog2Sm) * smoothCoef(m, CUT_LOG2_SLEW * sampleRate);
      this.cutSub[this.nSub++] = Math.pow(2, this.cutLog2Sm);
    }
    this.cutPrev = this.cutSm;
    this.curCut = this.nSub > 0 ? this.cutSub[this.nSub - 1] : this.cutSm;
    const res = Math.min(0.999, Math.max(0, p['flt.res']));
    this.fltSoftSat = res > 0.96;

    const ftype = p['flt.type'] | 0;
    const twoPole = ftype === 1;
    if (ftype !== this.ftype) {
      // 3 ms equal-power crossfade matching BassEngine.cpp (J2): keep the old
      // filter running on a copy of the SVF state instead of wiping live state.
      if (this.ampStage !== 0) {
        this.svfOld.set(this.svf);
        this.ftypeOld = this.ftype;
        this.twoPoleOld = this.twoPole;
        this.fltXfPos = 0;
      }
      // Clear the dormant LP24 second stage as it re-engages (B8).
      if (twoPole && !this.twoPole) {
        this.svf[4] = this.svf[5] = this.svf[6] = this.svf[7] = 0;
      }
      if (twoPole !== this.twoPole) this.k1Prev = -1;
    }
    this.ftype = ftype;
    this.twoPole = twoPole;
    // Finding B3: LP24 puts resonance in stage 1 alone with a critically
    // damped stage 2; one-pole-pair types keep k = 2 - 1.93*res.
    this.k1 = resToK1(res, twoPole);
    this.k2 = twoPole ? 2 : this.k1;
  }

  // One Cytomic SVF stage over buf[at, at+m). Matches BASS_FILTER_TYPES:
  // mode 0 = LP (LP12 / LP24), 2 = BP12, 3 = HP12, 4 (default) = NOTCH.
  // The type test is hoisted out of the sample loop.
  svfStage(F, buf, at, m, o1, a1, a2, a3, k1, mode, softSat) {
    let ic1 = F[o1], ic2 = F[o1 + 1];
    const end = at + m;
    if (softSat) {
      if (mode === 0) {
        for (let i = at; i < end; i++) {
          const x = buf[i];
          const v3 = x - ic2;
          const v1 = a1 * ic1 + a2 * v3;
          const v2 = ic2 + a2 * ic1 + a3 * v3;
          ic1 = softLimitSvf(2 * v1 - ic1); ic2 = softLimitSvf(2 * v2 - ic2);
          buf[i] = v2; // LP
        }
      } else if (mode === 2) {
        for (let i = at; i < end; i++) {
          const x = buf[i];
          const v3 = x - ic2;
          const v1 = a1 * ic1 + a2 * v3;
          const v2 = ic2 + a2 * ic1 + a3 * v3;
          ic1 = softLimitSvf(2 * v1 - ic1); ic2 = softLimitSvf(2 * v2 - ic2);
          buf[i] = k1 * v1; // BP
        }
      } else if (mode === 3) {
        for (let i = at; i < end; i++) {
          const x = buf[i];
          const v3 = x - ic2;
          const v1 = a1 * ic1 + a2 * v3;
          const v2 = ic2 + a2 * ic1 + a3 * v3;
          ic1 = softLimitSvf(2 * v1 - ic1); ic2 = softLimitSvf(2 * v2 - ic2);
          buf[i] = x - k1 * v1 - v2; // HP
        }
      } else {
        for (let i = at; i < end; i++) {
          const x = buf[i];
          const v3 = x - ic2;
          const v1 = a1 * ic1 + a2 * v3;
          const v2 = ic2 + a2 * ic1 + a3 * v3;
          ic1 = softLimitSvf(2 * v1 - ic1); ic2 = softLimitSvf(2 * v2 - ic2);
          buf[i] = x - k1 * v1; // NOTCH
        }
      }
    } else if (mode === 0) {
      for (let i = at; i < end; i++) {
        const x = buf[i];
        const v3 = x - ic2;
        const v1 = a1 * ic1 + a2 * v3;
        const v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2 * v1 - ic1; ic2 = 2 * v2 - ic2;
        buf[i] = v2; // LP
      }
    } else if (mode === 2) {
      for (let i = at; i < end; i++) {
        const x = buf[i];
        const v3 = x - ic2;
        const v1 = a1 * ic1 + a2 * v3;
        const v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2 * v1 - ic1; ic2 = 2 * v2 - ic2;
        buf[i] = k1 * v1; // BP
      }
    } else if (mode === 3) {
      for (let i = at; i < end; i++) {
        const x = buf[i];
        const v3 = x - ic2;
        const v1 = a1 * ic1 + a2 * v3;
        const v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2 * v1 - ic1; ic2 = 2 * v2 - ic2;
        buf[i] = x - k1 * v1 - v2; // HP
      }
    } else {
      for (let i = at; i < end; i++) {
        const x = buf[i];
        const v3 = x - ic2;
        const v1 = a1 * ic1 + a2 * v3;
        const v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2 * v1 - ic1; ic2 = 2 * v2 - ic2;
        buf[i] = x - k1 * v1; // NOTCH
      }
    }
    F[o1] = flushDenormal(ic1); F[o1 + 1] = flushDenormal(ic2);
  }

  svfChain(bufL, bufR, n, ftype, twoPole, k1Start, k1End, k2, F, mono, softSat) {
    const mode = ftype === 1 ? 0 : ftype;
    const chans = mono ? 1 : 2;
    const invN = n > 0 ? 1 / n : 0;
    for (let at = 0; at < n; at += FLT_SUB) {
      const m = Math.min(FLT_SUB, n - at);
      const e = at + m;
      const k1 = k1Start + (k1End - k1Start) * (e * invN);
      const cut = this.cutSub[Math.min((at / FLT_SUB) | 0, this.nSub - 1)];
      const gC = Math.tan((Math.PI * cut) / sampleRate);
      const a1 = 1 / (1 + gC * (gC + k1));
      const a2 = gC * a1, a3 = gC * a2;
      for (let ch = 0; ch < chans; ch++) {
        this.svfStage(F, ch === 0 ? bufL : bufR, at, m, ch * 2, a1, a2, a3, k1, mode, softSat);
      }
      if (twoPole) {
        // Stage 2 carries no resonance (B3), so it needs its own coefficients.
        const b1 = 1 / (1 + gC * (gC + k2));
        const b2 = gC * b1, b3 = gC * b2;
        for (let ch = 0; ch < chans; ch++) {
          this.svfStage(F, ch === 0 ? bufL : bufR, at, m, 4 + ch * 2, b1, b2, b3, k2, 0, false);
        }
      }
    }
    if (mono) {
      // Keep the unused channel's state in step, so a later switch to a spread
      // patch starts from the same place instead of stale numbers.
      bufR.set(bufL.subarray(0, n));
      F[2] = F[0]; F[3] = F[1]; F[6] = F[4]; F[7] = F[5];
    }
  }

  // ADAA lcosh drive, then the SVF. `mono` says the two input channels are
  // identical (uni 1 or spread 0): the right channel is then a copy, which
  // halves the exp/log1p count. The cutoff and resonance k1 ramp from the
  // previous chunk's values and coefficients are recomputed every FLT_SUB samples.
  runFilter(inL, inR, outL, outR, drive, n, mono) {
    // Drive: 2x oversampled ADAA tanh. The stage is in the path only while the
    // saturator is active; at drive 0 it is a bit-exact copy.
    const adaaTarget = Math.max(0, Math.min(1, drive / ADAA_FADE_WIDTH));
    const adaaStart = this.adaaMix;
    const active = adaaTarget > 0 || adaaStart > 1e-6;
    const dg = active ? 1 + drive * 7 : 1;
    const dcomp = active ? 1 / Math.pow(dg, 0.55) : 1;
    const kF = dcomp / dg;
    const osL = this.osL, osR = this.osR;
    if (active) {
      osL.F = kF * lcosh(dg * osL.xp);
      if (!mono) osR.F = kF * lcosh(dg * osR.xp);
    }
    const wStep = 1 / (DRIVE_OS_RAMP_SEC * sampleRate);
    for (let i = 0; i < n; i++) {
      const m = adaaStart + (adaaTarget - adaaStart) * ((i + 1) / n);
      outL[i] = driveOsStep(osL, inL[i], active, active, m, wStep, dg, dcomp, kF);
      if (!mono) outR[i] = driveOsStep(osR, inR[i], active, active, m, wStep, dg, dcomp, kF);
    }
    // A mono chunk leaves the right history equal to the left one.
    if (mono) copyDriveOs(osR, osL);
    this.adaaMix = active ? adaaTarget : 0;

    const fade = this.fltXfPos < this.xfLen;
    if (fade) {
      this.fxL.set(outL.subarray(0, n));
      if (!mono) this.fxR.set(outR.subarray(0, n));
    }

    const k1Start = this.k1Prev > 0 ? this.k1Prev : this.k1;
    this.svfChain(outL, outR, n, this.ftype, this.twoPole, k1Start, this.k1, this.k2, this.svf, mono, this.fltSoftSat);
    this.k1Prev = this.k1;

    if (fade) {
      const res = Math.min(0.999, Math.max(0, this.p['flt.res']));
      const ok1 = resToK1(res, this.twoPoleOld);
      const ok2 = this.twoPoleOld ? 2 : ok1;
      this.svfChain(this.fxL, this.fxR, n, this.ftypeOld, this.twoPoleOld, ok1, ok1, ok2, this.svfOld, mono, this.fltSoftSat);
      for (let i = 0; i < n; i++) {
        const w = Math.min(1, (this.fltXfPos + i) / this.xfLen);
        const gOld = Math.cos(w * Math.PI * 0.5), gNew = Math.sin(w * Math.PI * 0.5);
        outL[i] = this.fxL[i] * gOld + outL[i] * gNew;
        outR[i] = this.fxR[i] * gOld + outR[i] * gNew;
      }
      this.fltXfPos += n;
    }
  }

  // ---------- render ----------
  // After the amp closes, the DC blocker still holds the negated DC offset of
  // the last note. Let it ring out on silent input; cutting it at voice end clicked.
  dcTail(L, R, off, n) {
    this.ampSm = 0;
    if (Math.abs(this.dcyL) + Math.abs(this.dcyR) + Math.abs(this.dcxL) + Math.abs(this.dcxR) < 1e-9) {
      this.dcxL = this.dcxR = this.dcyL = this.dcyR = 0;
      return;
    }
    for (let i = 0; i < n; i++) {
      this.dcyL = this.dcR * this.dcyL - this.dcxL; this.dcxL = 0;
      this.dcyR = this.dcR * this.dcyR - this.dcxR; this.dcxR = 0;
      L[off + i] += this.dcyL;
      R[off + i] += this.dcyR;
    }
    this.dcyL = flushDenormal(this.dcyL);
    this.dcyR = flushDenormal(this.dcyR);
  }

  renderVoice(L, R, off, n) {
    const p = this.p;
    // The voice sounds until the slewed amp level is silent too: a release
    // shorter than AMP_SLEW reaches ampStage 0 while ampSm still lags.
    if (this.ampStage === 0 && !this.gate && this.ampSm < 1e-4) {
      // still advance the LFO clock
      this.dcTail(L, R, off, n);
      return;
    }
    const tmpL = this.tmpL, tmpR = this.tmpR;
    tmpL.fill(0, 0, n); tmpR.fill(0, 0, n);

    // glide: legato slide uses slide.time; non-legato retrigger uses PITCH_SLEW (1.5 ms)
    const tau = (this.sliding ? Math.max(0.005, p['slide.time']) : PITCH_SLEW) * sampleRate;

    let mono = true;
    for (let at = 0; at < n; at += 16) {
      const count = Math.min(16, n - at);
      if (this.semi !== this.semiTarget) {
        const glide = 1 - Math.exp(-count / tau);
        this.semi += (this.semiTarget - this.semi) * glide;
        if (Math.abs(this.semiTarget - this.semi) < 0.001) this.semi = this.semiTarget;
      }
      const noteRootAbs = ROOT_MIDI + this.semi;
      const noteAbs = noteRootAbs + p['osc.tune'] + p['osc.fine'] / 100;
      if (this.setupOsc(noteAbs, count)) {
        if (!this.oscMono) mono = false;
        this.renderOsc(tmpL, tmpR, at, count);
      } else {
        this.havePrev = false; // no ramp across a silent gap
      }
      this.renderSub(tmpL, tmpR, at, count, noteRootAbs);
    }

    this.setupFilter(ROOT_MIDI + this.semi + p['osc.tune'], n);
    this.runFilter(tmpL, tmpR, this.fL, this.fR, p['flt.drive'], n, mono);
    this.fenvT += n;

    // amp ADSR + accent gain
    const attK = 1 / Math.max(1, p['aenv.att'] * sampleRate);
    const sus = Math.min(1, Math.max(0, p['aenv.sus']));
    const decK = 1 - Math.exp(-4.5 / Math.max(1, p['aenv.dec'] * sampleRate));
    const relK = 1 - Math.exp(-4.5 / Math.max(1, p['aenv.rel'] * sampleRate));
    const accAmt = Math.min(1, Math.max(0, p['acc.amt']));
    const gBase = this.vel * 0.9;
    const gAcc = gBase * accAmt * ACC_GAIN;
    const g1 = gBase + gAcc * this.accSm;
    if (this.gainSm < 0) this.gainSm = gBase;
    const gainK = 1 - Math.exp(-1 / (GAIN_SLEW * sampleRate));
    const dcR = this.dcR;
    const slewK = 1 - Math.exp(-1 / (AMP_SLEW * sampleRate));

    for (let i = 0; i < n; i++) {
      switch (this.ampStage) {
        case 1:
          this.ampLevel += attK;
          if (this.ampLevel >= 1) { this.ampLevel = 1; this.ampStage = 2; }
          break;
        case 2:
          this.ampLevel += (sus - this.ampLevel) * decK;
          break;
        case 3:
          this.ampLevel += (0 - this.ampLevel) * relK;
          if (this.ampLevel < 1e-4) { this.ampLevel = 0; this.ampStage = 0; }
          break;
        default: this.ampLevel = 0;
      }
      this.ampSm += (this.ampLevel - this.ampSm) * slewK;
      this.gainSm += (g1 - this.gainSm) * gainK;
      const amp = this.ampSm * this.gainSm;
      const sl = this.fL[i] * amp, sr = this.fR[i] * amp;
      const yL = sl - this.dcxL + dcR * this.dcyL;
      const yR = sr - this.dcxR + dcR * this.dcyR;
      this.dcxL = sl; this.dcyL = yL;
      this.dcxR = sr; this.dcyR = yR;
      L[off + i] += yL;
      R[off + i] += yR;
    }
    this.ampLevel = flushDenormal(this.ampLevel);
    this.ampSm = flushDenormal(this.ampSm);
    this.dcxL = flushDenormal(this.dcxL);
    this.dcxR = flushDenormal(this.dcxR);
    this.dcyL = flushDenormal(this.dcyL);
    this.dcyR = flushDenormal(this.dcyR);
  }

  process(inputs, outputs) {
    // The SQ-4 key bus (five mono channels); empty when nothing is connected.
    this.fx.keyIn = inputs[0]?.length ? inputs[0] : null;
    const out = outputs[0];
    const L = out[0];
    const n = L.length;
    // The FX rack is stereo end to end (ping-pong delay, stereo reverb). On a
    // mono output the right channel is a scratch buffer that is thrown away,
    // rather than aliasing L and double-writing it.
    if (out.length <= 1 && (this.monoR === null || this.monoR.length !== n)) this.monoR = new Float32Array(n);
    const R = out.length > 1 ? out[1] : this.monoR;
    L.fill(0); R.fill(0);

    if (this.hosted) { this.hostTick(n); this.autoTick(currentFrame); }
    const standalone = this.playing && !this.hosted;

    let pos = 0;
    while (pos < n) {
      let run = n - pos;
      if (standalone) {
        if (this.samplesToNext <= 0) this.fireStep();
        run = Math.min(run, Math.ceil(this.samplesToNext));
      }
      if (this.samplesToGateOff >= 0) {
        run = Math.min(run, Math.max(1, Math.ceil(this.samplesToGateOff)));
      }
      this.advanceLfoClock();
      this.renderVoice(L, R, pos, run);
      if (standalone) this.samplesToNext -= run;
      if (standalone || this.clip) {
        this.songPos += run; // the bar-locked LFO tracks either transport
      }
      if (this.samplesToGateOff >= 0) {
        this.samplesToGateOff -= run;
        if (this.samplesToGateOff <= 0) {
          this.release();
          this.samplesToGateOff = -1;
        }
      }
      pos += run;
    }

    // FX run over the whole quantum, always — the delay and reverb tails and
    // the limiter release have to keep developing after the voice goes silent.
    if (this.fxDirty) {
      this.fx.setParams(this.p);
      if (this.fxSnap) { this.fx.snapRamps(); this.fxSnap = false; }
      this.fxDirty = false;
    }
    this.fx.process(L, R, n);

    // Telemetry is deliberately emitted at ~30 Hz and only after an explicit
    // subscription. It reports measured stage/bus levels, never simulated
    // values, and resets after each packet.
    if (this.fx.reverbMetering && this.fx.reverbSamples >= sampleRate / 30) {
      const fx = this.fx, e = fx.reverbEnergy;
      const rms = i => Math.max(-90, 10 * Math.log10(Math.max(1e-9, e[i] / fx.reverbSamples)));
      const product = Math.sqrt(e[0] * e[1]);
      this.port.postMessage({ t: 'reverb', left: rms(0), right: rms(1), correlation: product > fx.reverbSamples * 1e-9 ? Math.max(-1, Math.min(1, e[2] / product)) : 0 });
      e.fill(0); fx.reverbSamples = 0;
    }
    if (this.fx.echoMetering && this.fx.echoSamples >= sampleRate / 30) {
      const fx = this.fx, e = fx.echoEnergy;
      const rms = i => Math.max(-90, 10 * Math.log10(Math.max(1e-9, e[i] / fx.echoSamples)));
      this.port.postMessage({ t: 'echo', input: rms(0), left: rms(1), right: rms(2), time: fx.dlTime.cur, driftL: 0, driftR: 0 });
      e.fill(0); fx.echoSamples = 0;
    }
    if (this.fx.metering && this.fx.meterSamples >= sampleRate / 30) {
      const fx = this.fx, e = fx.meterEnergy, ott = fx.ott, comp = fx.comp;
      const db = value => Math.max(-90, Math.min(60, 20 * Math.log10(Math.max(1e-9, value))));
      const rms = i => db(Math.sqrt(e[i] / fx.meterSamples));
      const active = ott.depthTarget > 0;
      this.port.postMessage({ t: 'dynamics',
        ott: { input: rms(0), output: rms(1), levels: Array.from(ott.env, v => active ? db(v) : -90), gains: Array.from(ott.gain, (v, i) => active && ott.env[i] > 1e-7 ? db(v) : 0), makeup: active ? db(ott.autoGain.gain) : 0 },
        comp: { input: rms(2), output: rms(3), reduction: fx.meterReduction, trace: comp.takeTrace(), makeup: comp.wetTarget ? db(comp.autoGain.gain) : 0 },
      });
      e.fill(0); fx.meterSamples = 0; fx.meterReduction = 0;
    }

    this.vizCount += n;
    if (this.vizCount >= 2048) {
      this.vizCount = 0;
      this.port.postMessage({
        t: 'viz',
        pos: this.ampStage !== 0 ? this.posSm : -1,
        env: this.ampLevel,
        fenv: this.ampStage !== 0 ? (this.fenvVal || 0) : 0,
        cut: this.ampStage !== 0 ? this.curCut : -1,
        gate: this.gate,
        semi: this.ampStage !== 0 ? Math.round(this.semiTarget) : -100,
      });
    }
    return true;
  }
}

registerProcessor('fable-bl', BassProcessor);
