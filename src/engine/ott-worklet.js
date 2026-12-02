// Shared worklet module: allocation-free OTT-style dynamics, compressor, EQ,
// drive color and the common DSP primitives (globalThis.FableDsp, at the end).
// Load with audioWorklet.addModule before an instrument's processor module.
// Original implementation, not an emulation of a proprietary preset.
// Slow, stereo-linked energy matching. Measure the uncorrected wet signal so
// this is feed-forward compensation, not a feedback leveler. Hold in silence.
const FX_DB_TO_LN = Math.LN10 / 20;
const PEAK_GUARD_CEILING = 0.8912509381337456; // -1 dBFS (feedback/output guards)
const PEAK_GUARD_INTERNAL_CEILING = 16.0;      // +24 dBFS (inter-stage headroom)

function fxFlushDenormal(x) { return Math.abs(x) < 1e-24 ? 0 : x; }
function fxLcosh(z) {
  const a = Math.abs(z);
  return a + Math.log1p(Math.exp(-2 * a)) - Math.LN2;
}
function ottSoftRamp(u, w) {
  const half = 0.5 * w;
  if (u <= -half) return 0;
  if (u < half) {
    const t = u + half;
    return (t * t) / (2 * w);
  }
  return u;
}

class AutoGain {
  constructor(sr) {
    this.energyCoef = 1 - Math.exp(-1 / (0.3 * sr));
    this.gainCoef = 1 - Math.exp(-1 / (0.15 * sr));
    this.reset();
  }
  reset() { this.input = 0; this.wet = 0; this.gain = 1; this.target = 1; this.tick = 0; }
  next(inL, inR, wetL, wetR) {
    const input = 0.5 * (inL * inL + inR * inR);
    const wet = 0.5 * (wetL * wetL + wetR * wetR);
    this.input = fxFlushDenormal(this.input + (input - this.input) * this.energyCoef);
    this.wet = fxFlushDenormal(this.wet + (wet - this.wet) * this.energyCoef);
    if (this.tick === 0 && input > 1e-12 && this.input > 1e-12 && this.wet > 1e-16) {
      // -48 to +24 dB, sufficient to tame OTT boosts without runaway makeup.
      this.target = Math.max(0.003981071706, Math.min(15.848931925, Math.sqrt(this.input / this.wet)));
    }
    this.tick = (this.tick + 1) & 15;
    this.gain += (this.target - this.gain) * this.gainCoef;
    return this.gain;
  }
}

// Shared sample-peak guard. Defaults to +24 dBFS (16.0) for transparent
// inter-stage headroom; feedback guards pass 0.8912509381337456 (-1 dBFS).
class PeakGuard {
  constructor(sr, ceiling = PEAK_GUARD_INTERNAL_CEILING) {
    this.release = 1 - Math.exp(-1 / (0.08 * sr));
    this.ceiling = (Number.isFinite(ceiling) && ceiling > 0) ? ceiling : PEAK_GUARD_INTERNAL_CEILING;
    this.gain = 1;
  }
  setCeiling(c) { this.ceiling = (Number.isFinite(c) && c > 0) ? c : PEAK_GUARD_INTERNAL_CEILING; }
  reset() { this.gain = 1; }
  gainFor(l, r) {
    if (!Number.isFinite(l) || !Number.isFinite(r)) return 0;
    const pk = Math.max(Math.abs(l), Math.abs(r));
    const required = pk > this.ceiling ? this.ceiling / pk : 1;
    this.gain = Math.min(required, this.gain + (1 - this.gain) * this.release);
    if (required === 1 && 1 - this.gain < 1e-8) this.gain = 1;
    return this.gain;
  }
  process(L, R, n, offset = 0) {
    const end = offset + n;
    for (let i = offset; i < end; i++) {
      const l = L[i], r = R[i];
      if (!Number.isFinite(l) || !Number.isFinite(r)) { L[i] = 0; R[i] = 0; continue; }
      const g = this.gainFor(l, r);
      if (g !== 1) { L[i] = l * g; R[i] = r * g; }
    }
  }
}
PeakGuard.kCeiling = PEAK_GUARD_CEILING;
PeakGuard.kInternalCeiling = PEAK_GUARD_INTERNAL_CEILING;

// Stereo-linked compressor with a 9 dB knee, per-sample dB-domain gain
// reduction, and measured automatic gain.
class Compressor {
  constructor(sr) {
    this.smooth = 1 - Math.exp(-1 / (0.02 * sr));
    this.attack = 1 - Math.exp(-1 / (0.003 * sr));
    this.release = 1 - Math.exp(-1 / (0.25 * sr));
    this.autoGain = new AutoGain(sr);
    this.sr = sr; this.ratio = this.ratioTarget = 4;
    this.wet = 0; this.threshold = -16;
    // Detector input (max |L|,|R| per sample) since the last telemetry block,
    // so auto-comp can run this exact detector on the material. Bounded: an
    // undrained trace stops filling.
    this.trace = new Float32Array(Math.ceil(sr / 10)); this.traceLen = 0;
    // Side-chain: an external key drives the detector through a one-pole
    // high-pass. Automatic makeup is off while keyed, or it would undo the
    // ducking the key asks for.
    this.keyed = false; this.keyCoef = 0; this.keyLpL = 0; this.keyLpR = 0;
    this.setParams(false, -16); this.reset();
  }
  takeTrace() { const t = this.trace.slice(0, this.traceLen); this.traceLen = 0; return t; }
  setParams(on, threshold, attack = 0.003, release = 0.25, ratio = 4) {
    this.attack = 1 - Math.exp(-1 / (Math.max(0.0001, Math.min(0.1, attack)) * this.sr));
    this.release = 1 - Math.exp(-1 / (Math.max(0.01, Math.min(2, release)) * this.sr));
    this.ratioTarget = Math.max(1, Math.min(20, ratio));
    this.wetTarget = on ? 1 : 0;
    this.thresholdTarget = Math.max(-40, Math.min(0, threshold));
  }
  /** `keyed` selects the key input; `hpHz` high-passes it (20 Hz ≈ flat). */
  setKey(keyed, hpHz = 20) {
    if (keyed !== this.keyed) { this.keyLpL = this.keyLpR = 0; this.autoGain.reset(); }
    this.keyed = !!keyed;
    this.keyCoef = 1 - Math.exp(-2 * Math.PI * Math.max(10, Math.min(1000, hpHz)) / this.sr);
  }
  reset() { this.env = 0; this.gain = 1; this.grDb = 0; this.l = 0; this.r = 0; this.keyLpL = 0; this.keyLpR = 0; this.autoGain.reset(); }
  processSample(l, r, kl = 0, kr = kl) {
    let pk;
    if (this.keyed) {
      this.keyLpL = fxFlushDenormal(this.keyLpL + this.keyCoef * (kl - this.keyLpL));
      this.keyLpR = fxFlushDenormal(this.keyLpR + this.keyCoef * (kr - this.keyLpR));
      pk = Math.max(Math.abs(kl - this.keyLpL), Math.abs(kr - this.keyLpR));
    } else pk = Math.max(Math.abs(l), Math.abs(r));
    if (this.traceLen < this.trace.length) this.trace[this.traceLen++] = pk;
    if (this.wetTarget === 0 && this.wet < 1e-6) {
      if (this.wet !== 0) { this.wet = 0; this.reset(); }
      this.l = l; this.r = r; return;
    }
    this.env = fxFlushDenormal(this.env + (pk - this.env) * (pk > this.env ? this.attack : this.release));
    this.threshold += (this.thresholdTarget - this.threshold) * this.smooth;
    this.ratio += (this.ratioTarget - this.ratio) * this.smooth;
    const over = 20 * Math.log10(Math.max(1e-9, this.env)) - this.threshold;
    const slope = 1 / this.ratio - 1;
    this.grDb = over <= 0 ? 0 : over < 9 ? slope * over * over / 18 : slope * (over - 4.5);
    this.gain = this.grDb === 0 ? 1 : Math.exp(this.grDb * FX_DB_TO_LN);
    const g = this.keyed ? this.gain : this.gain * this.autoGain.next(l, r, this.gain * l, this.gain * r);
    this.wet += (this.wetTarget - this.wet) * this.smooth;
    this.l = l + this.wet * (g * l - l);
    this.r = r + this.wet * (g * r - r);
  }
  /** `KL`/`KR` are the key for these samples; omitted means no key signal. */
  process(L, R, n, KL = null, KR = KL) {
    if (this.keyed && KL) {
      for (let i = 0; i < n; i++) { this.processSample(L[i], R[i], KL[i] || 0, KR[i] || 0); L[i] = this.l; R[i] = this.r; }
    } else {
      for (let i = 0; i < n; i++) { this.processSample(L[i], R[i]); L[i] = this.l; R[i] = this.r; }
    }
  }
}

class OttCompressor {
  constructor(sr) {
    this.sr = sr;
    // Complementary one-pole splits reconstruct the input exactly at unity,
    // keeping parallel depth blending free of crossover phase cancellation.
    this.lowCoef = 1 - Math.exp(-2 * Math.PI * 120 / sr);
    this.highCoef = 1 - Math.exp(-2 * Math.PI * 2500 / sr);
    this.smooth = 1 - Math.exp(-1 / (0.015 * sr));
    this.split = new Float64Array(4);
    this.env = new Float64Array(3);
    this.gain = new Float64Array(3).fill(1);
    this.grDb = new Float64Array(3);
    this.bandsL = new Float64Array(3);
    this.bandsR = new Float64Array(3);
    this.attack = new Float64Array(3);
    this.release = new Float64Array(3);
    this.depth = 0; this.l = 0; this.r = 0;
    this.autoGain = new AutoGain(sr);
    this.setParams(false, 0.35, 1, 1, 1);
  }

  setParams(on, depth, time, up, down) {
    this.depthTarget = on ? Math.max(0, Math.min(1, depth)) : 0;
    this.up = Math.max(0, Math.min(2, up));
    this.down = Math.max(0, Math.min(2, down));
    time = Math.max(0.01, Math.min(10, time));
    if (time !== this.time) {
      this.time = time;
      for (let b = 0; b < 3; b++) {
        const aSec = Math.max(1e-4, (b === 0 ? 0.008 : b === 1 ? 0.003 : 0.001) * time);
        const rSec = Math.max(1e-4, (b === 0 ? 0.18 : b === 1 ? 0.12 : 0.08) * time);
        this.attack[b] = 1 - Math.exp(-1 / (aSec * this.sr));
        this.release[b] = 1 - Math.exp(-1 / (rSec * this.sr));
      }
    }
  }

  reset() {
    this.split.fill(0); this.env.fill(0);
    this.gain.fill(1); this.grDb.fill(0);
    this.autoGain.reset();
  }

  process(L, R, n) {
    for (let i = 0; i < n; i++) { this.processSample(L[i], R[i]); L[i] = this.l; R[i] = this.r; }
  }

  processSample(inL, inR) {
    if (this.depthTarget === 0 && this.depth < 1e-6) {
      if (this.depth !== 0) { this.depth = 0; this.reset(); }
      this.l = inL; this.r = inR; return;
    }
    const s = this.split, l = this.bandsL, r = this.bandsR;
    s[0] = fxFlushDenormal(s[0] + this.lowCoef * (inL - s[0]));
    s[1] = fxFlushDenormal(s[1] + this.lowCoef * (inR - s[1]));
    s[2] = fxFlushDenormal(s[2] + this.highCoef * (inL - s[0] - s[2]));
    s[3] = fxFlushDenormal(s[3] + this.highCoef * (inR - s[1] - s[3]));
    l[0] = s[0]; l[1] = s[2]; l[2] = inL - s[0] - s[2];
    r[0] = s[1]; r[1] = s[3]; r[2] = inR - s[1] - s[3];
    let wetL = 0, wetR = 0;
    for (let b = 0; b < 3; b++) {
      // Stereo-linked detection prevents the image moving with dynamics.
      const pk = Math.max(Math.abs(l[b]), Math.abs(r[b]));
      this.env[b] = fxFlushDenormal(this.env[b] + (pk - this.env[b]) * (pk > this.env[b] ? this.attack[b] : this.release[b]));
      const db = 20 * Math.log10(Math.max(1e-9, this.env[b]));
      // C1 6 dB soft knees at -36 dB (upward) and -18 dB (downward).
      // Fade upward gain below -72 dB; never amplify digital silence.
      const floor = Math.max(0, Math.min(1, (db + 90) / 18));
      const boost = Math.min(24, ottSoftRamp(-36 - db, 6) * 0.75) * this.up * floor;
      const cut = ottSoftRamp(db + 18, 6) * 0.9 * this.down;
      const targetGrDb = boost - cut;
      this.grDb[b] = fxFlushDenormal(this.grDb[b] + (targetGrDb - this.grDb[b]) *
        (targetGrDb < this.grDb[b] ? this.attack[b] : this.release[b]));
      this.gain[b] = this.grDb[b] === 0 ? 1 : Math.exp(this.grDb[b] * FX_DB_TO_LN);
      wetL += l[b] * this.gain[b]; wetR += r[b] * this.gain[b];
    }
    this.depth += (this.depthTarget - this.depth) * this.smooth;
    const compensation = this.autoGain.next(inL, inR, wetL, wetR);
    this.l = inL + this.depth * (wetL * compensation - inL);
    this.r = inR + this.depth * (wetR * compensation - inR);
  }
}

globalThis.FableOttCompressor = OttCompressor;
globalThis.FableAutoGain = AutoGain;
globalThis.FablePeakGuard = PeakGuard;
globalThis.FableCompressor = Compressor;

// Shared four-band EQ; coefficient formulas match WT-1.
class EqBiquad {
  constructor(sr) { this.sr = sr; this.b0 = 1; this.b1 = 0; this.b2 = 0; this.a1 = 0; this.a2 = 0; this.z1 = 0; this.z2 = 0; }
  reset() { this.z1 = 0; this.z2 = 0; }
  copyFrom(other) {
    this.b0 = other.b0; this.b1 = other.b1; this.b2 = other.b2;
    this.a1 = other.a1; this.a2 = other.a2;
    this.z1 = other.z1; this.z2 = other.z2;
  }
  process(x) {
    const y = this.b0 * x + this.z1;
    this.z1 = fxFlushDenormal(this.b1 * x - this.a1 * y + this.z2);
    this.z2 = fxFlushDenormal(this.b2 * x - this.a2 * y);
    return y;
  }
  lowpass(freq, q) {
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, this.sr * 0.49)) / this.sr;
    const cw = Math.cos(w0), alpha = Math.sin(w0) / (2 * q), a0 = 1 + alpha;
    this.b0 = (1 - cw) / 2 / a0; this.b1 = (1 - cw) / a0; this.b2 = this.b0;
    this.a1 = (-2 * cw) / a0; this.a2 = (1 - alpha) / a0;
  }
  highpass(freq, q) {
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, this.sr * 0.49)) / this.sr;
    const cw = Math.cos(w0), alpha = Math.sin(w0) / (2 * q), a0 = 1 + alpha;
    this.b0 = (1 + cw) / 2 / a0; this.b1 = -(1 + cw) / a0; this.b2 = this.b0;
    this.a1 = (-2 * cw) / a0; this.a2 = (1 - alpha) / a0;
  }
  lowShelf(freq, gainDb, q = Math.SQRT1_2) {
    const A = Math.pow(10, gainDb / 40);
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, this.sr * 0.49)) / this.sr;
    const cw = Math.cos(w0), sw = Math.sin(w0);
    const alpha = sw / (2 * q);
    const tsa = 2 * Math.sqrt(A) * alpha;
    const a0 = (A + 1) + (A - 1) * cw + tsa;
    this.b0 = A * ((A + 1) - (A - 1) * cw + tsa) / a0;
    this.b1 = 2 * A * ((A - 1) - (A + 1) * cw) / a0;
    this.b2 = A * ((A + 1) - (A - 1) * cw - tsa) / a0;
    this.a1 = -2 * ((A - 1) + (A + 1) * cw) / a0;
    this.a2 = ((A + 1) + (A - 1) * cw - tsa) / a0;
  }
  highShelf(freq, gainDb, q = Math.SQRT1_2) {
    const A = Math.pow(10, gainDb / 40);
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, this.sr * 0.49)) / this.sr;
    const cw = Math.cos(w0), sw = Math.sin(w0);
    const alpha = sw / (2 * q);
    const tsa = 2 * Math.sqrt(A) * alpha;
    const a0 = (A + 1) - (A - 1) * cw + tsa;
    this.b0 = A * ((A + 1) + (A - 1) * cw + tsa) / a0;
    this.b1 = -2 * A * ((A - 1) + (A + 1) * cw) / a0;
    this.b2 = A * ((A + 1) + (A - 1) * cw - tsa) / a0;
    this.a1 = 2 * ((A - 1) - (A + 1) * cw) / a0;
    this.a2 = ((A + 1) - (A - 1) * cw - tsa) / a0;
  }
  peaking(freq, q, gainDb) {
    const A = Math.pow(10, gainDb / 40);
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, this.sr * 0.49)) / this.sr;
    const cw = Math.cos(w0), alpha = Math.sin(w0) / (2 * q);
    const a0 = 1 + alpha / A;
    this.b0 = (1 + alpha * A) / a0; this.b1 = (-2 * cw) / a0; this.b2 = (1 - alpha * A) / a0;
    this.a1 = (-2 * cw) / a0; this.a2 = (1 - alpha / A) / a0;
  }
}


const EQ_FIELDS = ['on','low','mid','mfreq','high','lfreq','m2freq','hfreq','mid2','lq','ltype','lon','mq','mtype','mon','m2q','m2type','m2on','hq','htype','hon'].map(k => 'fx.eq.' + k);
const EQ_DEFAULTS = [0,0,0,900,0,120,2500,6000,0,Math.SQRT1_2,0,1,.9,1,1,.9,1,1,Math.SQRT1_2,2,1];
const EQ_KEYS = [[5,1,9,10,11],[3,2,12,13,14],[6,8,15,16,17],[7,4,18,19,20]];
class ParametricEq {
  constructor(sr) {
    this.sr = sr; this.steps = Math.max(1, Math.floor(sr * .015 / 32));
    this.wetCoef = 1 - Math.exp(-1 / (.005 * sr));
    this.guard = new PeakGuard(sr, PEAK_GUARD_INTERNAL_CEILING); this.wet = this.targetWet = 0; this.primed = false;
    this.typeFadeSamples = Math.max(1, Math.round(.003 * sr));
    this.bands = EQ_KEYS.map(keys => ({keys, l:new EqBiquad(sr), r:new EqBiquad(sr),
      oldL:new EqBiquad(sr), oldR:new EqBiquad(sr),
      cur:[0,0,0], target:[0,0,0], step:[0,0,0], left:[0,0,0],
      type:1, pendingType:1, xfLeft:0, dirty:true}));
    this.reset();
  }
  reset() {
    this.wet = this.targetWet; this.left = 0; this.guard.reset();
    for (const b of this.bands) {
      b.l.reset(); b.r.reset(); b.oldL.reset(); b.oldR.reset(); b.xfLeft=0; b.type=b.pendingType; b.dirty = true;
      for (let i=0;i<3;i++) { b.cur[i]=b.target[i]; b.left[i]=0; }
    }
  }
  setParams(read) {
    const get = i => { const v=read(EQ_FIELDS[i]); return Number.isFinite(v)?v:EQ_DEFAULTS[i]; };
    const eqOn = get(0) > .5;
    this.targetWet = eqOn ? 1 : 0;
    if (!this.primed) this.wet = this.targetWet;
    for (const b of this.bands) {
      const k=b.keys;
      const values=[Math.log2(Math.max(20,Math.min(20000,get(k[0])))),
        eqOn&&get(k[4])>.5?Math.max(-15,Math.min(15,get(k[1]))):0, Math.max(.2,Math.min(12,get(k[2])))];
      for(let i=0;i<3;i++) {
        if(!this.primed) { b.cur[i]=b.target[i]=values[i]; b.left[i]=0; }
        else if(values[i]!==b.target[i]) { b.target[i]=values[i]; b.step[i]=(values[i]-b.cur[i])/this.steps; b.left[i]=this.steps; }
      }
      const type=Math.max(0,Math.min(2,get(k[3])|0));
      if (!this.primed) { b.type = b.pendingType = type; b.xfLeft = 0; b.dirty = true; }
      else if (b.pendingType !== type) { b.pendingType = type; b.dirty = true; }
    }
    this.primed=true;
  }
  process(L,R,n) {
    const halfPi = 0.5 * Math.PI;
    for(let i=0;i<n;i++) {
      if(this.left--<=0) {
        this.left=31;
        for(const b of this.bands) {
          let changed=b.dirty;
          for(let j=0;j<3;j++) if(b.left[j]>0) { changed=true; b.cur[j]=--b.left[j]===0?b.target[j]:b.cur[j]+b.step[j]; }
          if(!changed) continue;
          const f=Math.pow(2,b.cur[0]),g=b.cur[1],q=b.cur[2];
          if(b.type!==b.pendingType) {
            b.oldL.copyFrom(b.l); b.oldR.copyFrom(b.r);
            b.type=b.pendingType; b.xfLeft=this.typeFadeSamples;
          }
          if(b.type===0) { b.l.lowShelf(f,g,q); b.r.lowShelf(f,g,q); }
          else if(b.type===2) { b.l.highShelf(f,g,q); b.r.highShelf(f,g,q); }
          else { b.l.peaking(f,q,g); b.r.peaking(f,q,g); }
          b.dirty=false;
        }
      }
      this.wet+=(this.targetWet-this.wet)*this.wetCoef;
      if(this.targetWet===0 && this.wet<1e-6) {
        if(this.wet!==0) { this.wet=0; for(const b of this.bands) { b.l.reset(); b.r.reset(); b.oldL.reset(); b.oldR.reset(); b.xfLeft=0; } }
        continue;
      }
      let l=L[i],r=R[i];
      for(const b of this.bands) {
        const inL=l,inR=r,newL=b.l.process(inL),newR=b.r.process(inR);
        if(b.xfLeft>0) {
          const oldL=b.oldL.process(inL),oldR=b.oldR.process(inR);
          const mix=1-b.xfLeft/this.typeFadeSamples;
          const gNew=Math.sin(mix*halfPi), gOld=Math.cos(mix*halfPi);
          l=gOld*oldL+gNew*newL; r=gOld*oldR+gNew*newR; b.xfLeft--;
        } else { l=newL; r=newR; }
      }
      L[i]+=this.wet*(l-L[i]); R[i]+=this.wet*(r-R[i]);
      const gain=this.guard.gainFor(L[i],R[i]); L[i]*=gain; R[i]*=gain;
    }
  }
}
globalThis.FableParametricEq = ParametricEq;
globalThis.FableEqFields = EQ_FIELDS;

// Per-channel drive color. Saturation switches crossfade at 4x; the tone
// shelf runs after decimation. Zero tone is exactly transparent.
class DriveColor {
  constructor(sr) {
    this.fade = 1 - Math.exp(-1 / (0.005 * sr * 8));
    this.smooth = 1 - Math.exp(-1 / (0.02 * sr));
    this.pole = 1 - Math.exp(-2 * Math.PI * 1000 / sr);
    this.tapeTarget = this.hardTarget = this.toneTarget = 0;
    this.reset();
  }
  setParams(type = 0, tone = 0) {
    this.tapeTarget = Math.round(type) === 1 ? 1 : 0;
    this.hardTarget = Math.round(type) === 2 ? 1 : 0;
    this.toneTarget = Math.max(-1, Math.min(1, tone));
  }
  reset() {
    this.low = 0; this.tape = this.tapeTarget; this.hard = this.hardTarget; this.tone = this.toneTarget;
    this.zPrev = 0; this.fSoftPrev = 0; this.hasSoftPrev = true;
  }
  copyShapeFrom(o) {
    this.tape = o.tape; this.hard = o.hard;
    this.zPrev = o.zPrev; this.fSoftPrev = o.fSoftPrev; this.hasSoftPrev = o.hasSoftPrev;
  }
  _advanceWeights() {
    this.tape += (this.tapeTarget - this.tape) * this.fade;
    if (Math.abs(this.tapeTarget - this.tape) < 1e-9) this.tape = this.tapeTarget;
    this.hard += (this.hardTarget - this.hard) * this.fade;
    if (Math.abs(this.hardTarget - this.hard) < 1e-9) this.hard = this.hardTarget;
  }
  static _evalTape(z) { return Math.abs(z) < 1 ? 1.5 * z - 0.5 * z * z * z : Math.sign(z); }
  static _fTape(z) { const a = Math.abs(z); if (a < 1) { const z2 = z * z; return 0.75 * z2 - 0.125 * z2 * z2; } return a - 0.375; }
  static _fHard(z) { const a = Math.abs(z); return a < 1 ? 0.5 * z * z : a - 0.5; }
  shape(x, k, norm) {
    this._advanceWeights();
    const z = x * k;
    const softW = Math.max(0, 1 - this.tape - this.hard);
    let y = 0;
    if (softW > 0) y += softW * Math.tanh(z);
    if (this.tape > 0) y += this.tape * DriveColor._evalTape(z);
    if (this.hard > 0) y += this.hard * Math.max(-1, Math.min(1, z));
    return y * norm;
  }
  shapeAdaa(x, k, norm) {
    this._advanceWeights();
    let z = x * k;
    if (!Number.isFinite(z)) z = 0;
    z = Math.max(-1000, Math.min(1000, z));
    const dz = z - this.zPrev;
    const useMid = Math.abs(dz) <= 1e-5;
    const zm = 0.5 * (z + this.zPrev);
    const softW = Math.max(0, 1 - this.tape - this.hard);
    let y = 0;
    if (softW > 0) {
      if (!this.hasSoftPrev) { this.fSoftPrev = fxLcosh(this.zPrev); this.hasSoftPrev = true; }
      const fSoft = fxLcosh(z);
      const s = useMid ? Math.tanh(zm) : (fSoft - this.fSoftPrev) / dz;
      this.fSoftPrev = fSoft;
      y += softW * s;
    } else {
      this.hasSoftPrev = false;
    }
    if (this.tape > 0) {
      const t = useMid ? DriveColor._evalTape(zm) : (DriveColor._fTape(z) - DriveColor._fTape(this.zPrev)) / dz;
      y += this.tape * t;
    }
    if (this.hard > 0) {
      const h = useMid ? Math.max(-1, Math.min(1, zm)) : (DriveColor._fHard(z) - DriveColor._fHard(this.zPrev)) / dz;
      y += this.hard * h;
    }
    this.zPrev = z;
    return y * norm;
  }
  processTone(x) {
    this.tone += (this.toneTarget - this.tone) * this.smooth;
    this.low = fxFlushDenormal(this.low + this.pole * (x - this.low));
    // ±6 dB high shelf, neutral at centre; keeps the low-end foundation.
    return x + this.tone * (this.tone < 0 ? 0.5 : 1) * (x - this.low);
  }
}
globalThis.FableDriveColor = DriveColor;

// ---------------------------------------------------------------------------
// Shared DSP primitives for the instrument worklets (WT-1, DR-1, BL-1) and the
// SQ-4 master. Each one used to be hand-copied into every worklet. They live
// in an IIFE so their names cannot collide with a processor module that tests
// concatenate after this file; consumers destructure globalThis.FableDsp at
// their top level, which runs after this module because every loader adds it
// first. Rate-dependent constructors and designs take the rate explicitly.
// ---------------------------------------------------------------------------
(() => {
const ADAA_FADE_WIDTH = 0.1;
const ADAA_INPUT_LIMIT = 16;
const LIM_CEILING = 0.8912509381337456; // -1 dBFS

// Numerically stable ln(cosh(z)) — the antiderivative of tanh, used by the
// anti-aliased (ADAA) saturator below. cosh overflows for |z| > ~710, so we
// fold large arguments to |z| - ln2 + log1p(e^-2|z|). Exact for small z too
// (ln cosh 0 = 0), so it is safe across the whole drive range.
function lcosh(z) {
  const a = Math.abs(z);
  return a + Math.log1p(Math.exp(-2 * a)) - Math.LN2;
}
function adaaInput(x) {
  return Number.isFinite(x) ? Math.max(-ADAA_INPUT_LIMIT, Math.min(ADAA_INPUT_LIMIT, x)) : 0;
}

// 2x oversampler for the in-voice drive saturator. Only the nonlinearity runs
// at 2x (interpolate -> ADAA tanh at the high rate -> decimate); the SVF stays
// at the base rate. Both converters are the polyphase IIR half-band that
// juce/source/dsp/DriveOs.h documents: allpass branches A0 = {c0, c2, c4} and
// A1 = {c1, c3}. While the saturator is idle and the stage has faded out, the
// input is returned unchanged (bit-identical to a voice without the stage); the
// stage fades in and out over DRIVE_OS_RAMP_SEC with a linear crossfade.
const DRIVE_OS_COEF = new Float64Array([
  0.058131122888383423, 0.21191463147606193, 0.4170395803350932,
  0.63844438482644794, 0.87095859811277021]);
const DRIVE_OS_RAMP_SEC = 0.004;
// Allpass state, (x1, y1) pairs: u0 at 0,2,4; u1 at 6,8; d0 at 10,12,14; d1 at 16,18.
function makeDriveOs() {
  return {
    s: new Float64Array(20), dprev: 0,
    xp: 0,   // previous high-rate ADAA input
    F: 0,    // kF * lcosh(dg * xp), valid while the saturator is active
    w: 0,    // stage weight: 0 = bypass, 1 = stage
  };
}
function resetDriveOs(o) { o.s.fill(0); o.dprev = 0; o.xp = 0; o.F = 0; o.w = 0; }
function copyDriveOs(d, s) { d.s.set(s.s); d.dprev = s.dprev; d.xp = s.xp; d.F = s.F; d.w = s.w; }
function driveOsAp(s, i, a, x) {
  const y = fxFlushDenormal(a * (x - s[i + 1]) + s[i]);
  s[i] = fxFlushDenormal(x); s[i + 1] = y;
  return y;
}
function driveOsSat(o, a, xpv, dg, dcomp, kF) {
  const dx = a - xpv;
  const F = kF * lcosh(dg * a);
  // |dx| tiny (scaled by 1/dg, matching C++ Engine/BassEngine) -> midpoint tanh.
  const tiny = 1e-5 / dg;
  const r = Math.abs(dx) > tiny ? (F - o.F) / dx : dcomp * Math.tanh(dg * 0.5 * (a + xpv));
  o.F = F;
  return r;
}
// One base-rate sample. engage: the stage belongs in the path; satOn: the
// saturator runs with dry/wet mix m.
function driveOsStep(o, x, engage, satOn, m, wStep, dg, dcomp, kF) {
  const target = engage ? 1 : 0;
  if (o.w < target) o.w = Math.min(target, o.w + wStep);
  else if (o.w > target) o.w = Math.max(target, o.w - wStep);
  if (o.w <= 0 && !engage) { o.xp = adaaInput(x); return x; }
  const s = o.s, C = DRIVE_OS_COEF;
  const u0 = driveOsAp(s, 4, C[4], driveOsAp(s, 2, C[2], driveOsAp(s, 0, C[0], x)));
  const u1 = driveOsAp(s, 8, C[3], driveOsAp(s, 6, C[1], x));
  const a0 = adaaInput(u0), a1 = adaaInput(u1);
  let o0 = a0, o1 = a1;
  if (satOn) {
    o0 = a0 + m * (driveOsSat(o, a0, o.xp, dg, dcomp, kF) - a0);
    o1 = a1 + m * (driveOsSat(o, a1, a0, dg, dcomp, kF) - a1);
  }
  o.xp = a1;
  const da = driveOsAp(s, 14, C[4], driveOsAp(s, 12, C[2], driveOsAp(s, 10, C[0], o0)));
  const db = driveOsAp(s, 18, C[3], driveOsAp(s, 16, C[1], o1));
  const y = 0.5 * (da + o.dprev);
  o.dprev = fxFlushDenormal(db);
  return o.w >= 1 ? y : x + o.w * (y - x);
}

// Finding W1: 4-point cubic Hermite (Catmull-Rom) table read, replacing the
// linear read. Indices are pre-wrapped by the caller (branchless & mask), `off`
// selects the frame/mip. Mirrors Engine.cpp's rdH — the interpolation images
// this removes were 10-20 dB above the JUCE engine's below C6.
function rdH(d, off, im1, i0, i1, i2, f) {
  const ym1 = d[off + im1], y0 = d[off + i0], y1 = d[off + i1], y2 = d[off + i2];
  const c1 = 0.5 * (y1 - ym1);
  const c2 = ym1 - 2.5 * y0 + 2 * y1 - 0.5 * y2;
  const c3 = 0.5 * (y2 - ym1) + 1.5 * (y0 - y1);
  return ((c3 * f + c2) * f + c1) * f + y0;
}

// Band-limited square for the SUB oscillator. Mirrors subSquareTable() /
// subSquareMip() / subSquareRead() in juce/source/dsp/Wavetables.{h,cpp}: odd
// harmonics 1/k, coarsest mip first (mip m keeps harmonics 1..(1024>>m)), a
// 4096-point cycle with 1 wrapped guard sample before and 2 after, read with
// the same mip rule and cubic Hermite as the wavetable oscillators. Built once
// per worklet scope (constructors call it), never on the audio thread.
const SUBSQ_SIZE = 4096, SUBSQ_STRIDE = SUBSQ_SIZE + 3, SUBSQ_MIPS = 11;
let subSquareTbl = null;
function subSquareTable() {
  if (subSquareTbl) return subSquareTbl;
  const lut = new Float64Array(SUBSQ_SIZE), acc = new Float64Array(SUBSQ_SIZE);
  for (let j = 0; j < SUBSQ_SIZE; j++) lut[j] = Math.sin(2 * Math.PI * j / SUBSQ_SIZE);
  const out = new Float32Array(SUBSQ_MIPS * SUBSQ_STRIDE);
  const coef = 4 / Math.PI;
  let k = 1;
  for (let m = SUBSQ_MIPS - 1; m >= 0; m--) {
    const maxHarm = 1024 >> m;
    for (; k <= maxHarm; k += 2) {
      const inv = 1 / k;
      for (let i = 0; i < SUBSQ_SIZE; i++) acc[i] += lut[(k * i) & (SUBSQ_SIZE - 1)] * inv;
    }
    const base = m * SUBSQ_STRIDE;
    for (let i = -1; i < SUBSQ_SIZE + 2; i++)
      out[base + i + 1] = acc[(i + SUBSQ_SIZE) & (SUBSQ_SIZE - 1)] * coef;
  }
  return (subSquareTbl = out);
}
// Mip for phase increment `inc` into the reusable `r` {off, offFine, blend}.
function subSquareMip(r, inc) {
  const mipF = Math.log2((inc * 1024) / 0.475);
  let mip = 0; r.blend = 0;
  if (mipF > 0) {
    mip = Math.min(SUBSQ_MIPS - 1, Math.ceil(mipF));
    const over = mipF - (mip - 1);
    if (over < 0.07) r.blend = 1 - over / 0.07;
  }
  r.off = mip * SUBSQ_STRIDE;
  r.offFine = (mip > 0 ? mip - 1 : 0) * SUBSQ_STRIDE;
  return r;
}
function subSquareReadMip(t, off, ph) {
  const p = ph * SUBSQ_SIZE;
  const idx = p | 0;
  const f = p - idx;
  const q = off + idx;
  const ym1 = t[q], y0 = t[q + 1], y1 = t[q + 2], y2 = t[q + 3];
  const c1 = 0.5 * (y1 - ym1);
  const c2 = ym1 - 2.5 * y0 + 2 * y1 - 0.5 * y2;
  const c3 = 0.5 * (y2 - ym1) + 1.5 * (y0 - y1);
  return ((c3 * f + c2) * f + c1) * f + y0;
}
function subSquareRead(t, m, ph) {
  const sc = subSquareReadMip(t, m.off, ph);
  if (m.blend < 0.001) return sc;
  return sc + m.blend * (subSquareReadMip(t, m.offFine, ph) - sc);
}

function besselI0(x) {
  let sum = 1, term = 1;
  for (let k = 1; k < 64; k++) {
    term *= x * x / (4 * k * k);
    sum += term;
    if (term < 1e-16 * sum) break;
  }
  return sum;
}

class LfoClock {
  constructor() { this.ready = false; }
  reset() { this.ready = false; }
  update(position, rate) {
    if (!this.ready || position < this.position) {
      this.cycles = position * rate;
      this.ready = true;
    } else this.cycles += (position - this.position) * this.rate;
    this.position = position; this.rate = rate;
    return this.cycles;
  }
  phase(position, rate) { const c = this.update(position, rate); return c - Math.floor(c); }
}

// RBJ cookbook biquad, transposed direct form II.
class Biquad {
  constructor() { this.b0 = 1; this.b1 = 0; this.b2 = 0; this.a1 = 0; this.a2 = 0; this.z1 = 0; this.z2 = 0; }
  reset() { this.z1 = 0; this.z2 = 0; }
  process(x) {
    const y = this.b0 * x + this.z1;
    this.z1 = fxFlushDenormal(this.b1 * x - this.a1 * y + this.z2);
    this.z2 = fxFlushDenormal(this.b2 * x - this.a2 * y);
    return y;
  }
  lowpass(freq, q, sr) {
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, sr * 0.49)) / sr;
    const cw = Math.cos(w0), alpha = Math.sin(w0) / (2 * q), a0 = 1 + alpha;
    this.b0 = (1 - cw) / 2 / a0; this.b1 = (1 - cw) / a0; this.b2 = this.b0;
    this.a1 = (-2 * cw) / a0; this.a2 = (1 - alpha) / a0;
  }
  highpass(freq, q, sr) {
    const w0 = 2 * Math.PI * Math.max(5, Math.min(freq, sr * 0.49)) / sr;
    const cw = Math.cos(w0), alpha = Math.sin(w0) / (2 * q), a0 = 1 + alpha;
    this.b0 = (1 + cw) / 2 / a0; this.b1 = -(1 + cw) / a0; this.b2 = this.b0;
    this.a1 = (-2 * cw) / a0; this.a2 = (1 - alpha) / a0;
  }
}

// Power-of-two circular delay line with bitmask wrapping, strict delay clamping,
// and linear / 4-point Catmull-Rom (Hermite) reads. Float32 storage mirrors the
// plugin's `float` buffers, so a feedback path quantizes identically.
class DelayLine {
  constructor(n) {
    const req = Math.max(4, n | 0) + 4;
    let sz = 4;
    while (sz < req && sz < (1 << 28)) sz <<= 1;
    this.buf = new Float32Array(sz);
    this.mask = sz - 1;
    this.maxDelay = sz - 4;
    this.w = 0;
  }
  reset() { this.buf.fill(0); this.w = 0; }
  write(x) { this.buf[this.w] = x; this.w = (this.w + 1) & this.mask; }
  read(d) {
    const b = this.buf, mask = this.mask;
    if (!Number.isFinite(d)) d = 0;
    if (d < 0) d = 0; else if (d > this.maxDelay) d = this.maxDelay;
    const dInt = d | 0, frac = d - dInt;
    const yNew = b[(this.w - dInt) & mask];
    const yOld = b[(this.w - dInt - 1) & mask];
    return yNew + frac * (yOld - yNew);
  }
  // For the modulated reads (chorus, echo). Chromium's DelayNode interpolated
  // linearly; this is what the plugin does.
  readHermite(d) {
    const b = this.buf, mask = this.mask;
    const minD = this.maxDelay >= 2 ? 2 : 0;
    if (!Number.isFinite(d)) d = minD;
    if (d < minD) d = minD; else if (d > this.maxDelay) d = this.maxDelay;
    const dInt = d | 0, t = d - dInt;
    const y0 = b[(this.w - dInt + 1) & mask];
    const y1 = b[(this.w - dInt) & mask];
    const y2 = b[(this.w - dInt - 1) & mask];
    const y3 = b[(this.w - dInt - 2) & mask];
    const c1 = 0.5 * (y2 - y0);
    const c2 = y0 - 2.5 * y1 + 2 * y2 - 0.5 * y3;
    const c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
  }
  // Adopt another line's contents and write position (mono fast path).
  copyFrom(o) { this.buf.set(o.buf); this.w = o.w; }
  // Block form of write-then-read at a fixed delay (the drive's dry path).
  blockRead(src, dst, n, d) {
    for (let i = 0; i < n; i++) { this.write(src[i]); dst[i] = this.read(d); }
  }
}

// Stereo-linked lookahead peak limiter: a 1.5 ms delay, a monotonic ring queue
// for the minimum required gain reduction (dB <= 0) over the window, dB-domain
// attack/release smoothing, and a brickwall clamp at the ceiling (-1 dBFS default).
class LookaheadLimiter {
  constructor(sr, makeup = 1) {
    this.la = Math.max(8, Math.round(0.0015 * sr));
    this.qcap = this.la + 2;
    this.dlL = new Float32Array(this.la);
    this.dlR = new Float32Array(this.la);
    this.avgBuf = new Float64Array(this.la);
    this.qv = new Float64Array(this.qcap);
    this.qi = new Float64Array(this.qcap);
    this.invLa = 1 / this.la;
    this.rel = 1 - Math.exp(-1 / (0.2 * sr));
    this.holdSamples = Math.max(1, Math.round(0.012 * sr));
    this.makeup = makeup;
    this.reset();
  }
  reset() {
    this.dlL.fill(0); this.dlR.fill(0); this.avgBuf.fill(0); this.qv.fill(0); this.qi.fill(0);
    this.qh = 0; this.qt = 0; this.w = 0; this.t = 0;
    this.envDb = 0; this.relDb = 0; this.avgSum = 0; this.holdLeft = 0;
    this.tpL0 = 0; this.tpL1 = 0; this.tpL2 = 0;
    this.tpR0 = 0; this.tpR1 = 0; this.tpR2 = 0;
    this.outL = 0; this.outR = 0;
  }
  process(l, r, ceiling = LIM_CEILING) {
    const cap = this.qcap, qv = this.qv, qi = this.qi, avgBuf = this.avgBuf;
    let xl = l * this.makeup, xr = r * this.makeup;
    if (!Number.isFinite(xl)) xl = 0;
    if (!Number.isFinite(xr)) xr = 0;
    const m50L = -0.0625 * (this.tpL0 + xl) + 0.5625 * (this.tpL1 + this.tpL2);
    const m25L = -0.0703125 * this.tpL0 + 0.8671875 * this.tpL1 + 0.2265625 * this.tpL2 - 0.0234375 * xl;
    const m75L = -0.0234375 * this.tpL0 + 0.2265625 * this.tpL1 + 0.8671875 * this.tpL2 - 0.0703125 * xl;
    const m50R = -0.0625 * (this.tpR0 + xr) + 0.5625 * (this.tpR1 + this.tpR2);
    const m25R = -0.0703125 * this.tpR0 + 0.8671875 * this.tpR1 + 0.2265625 * this.tpR2 - 0.0234375 * xr;
    const m75R = -0.0234375 * this.tpR0 + 0.2265625 * this.tpR1 + 0.8671875 * this.tpR2 - 0.0703125 * xr;
    const pk = Math.max(Math.abs(xl), Math.abs(m25L), Math.abs(m50L), Math.abs(m75L),
                        Math.abs(xr), Math.abs(m25R), Math.abs(m50R), Math.abs(m75R));
    this.tpL0 = this.tpL1; this.tpL1 = this.tpL2; this.tpL2 = xl;
    this.tpR0 = this.tpR1; this.tpR1 = this.tpR2; this.tpR2 = xr;
    const gDb = pk > ceiling ? 20 * Math.log10(ceiling / pk) : 0;
    while (this.qh !== this.qt) {
      const prev = this.qt > 0 ? this.qt - 1 : cap - 1;
      if (qv[prev] < gDb) break;
      this.qt = prev;
    }
    qv[this.qt] = gDb; qi[this.qt] = this.t;
    this.qt = this.qt + 1 < cap ? this.qt + 1 : 0;
    if (qi[this.qh] < this.t - this.la) this.qh = this.qh + 1 < cap ? this.qh + 1 : 0;
    const wminDb = qv[this.qh];
    if (wminDb < this.relDb) {
      this.relDb = wminDb;
      this.holdLeft = this.holdSamples;
    } else if (wminDb < 0 && wminDb <= this.relDb + 0.6) {
      this.holdLeft = this.holdSamples;
    } else if (this.holdLeft > 0) {
      this.holdLeft--;
    } else {
      this.relDb = fxFlushDenormal(this.relDb + (wminDb - this.relDb) * this.rel);
    }
    if (wminDb === 0 && this.relDb > -1e-7) this.relDb = 0;
    this.avgSum += this.relDb - avgBuf[this.w];
    avgBuf[this.w] = this.relDb;
    this.envDb = fxFlushDenormal(this.avgSum * this.invLa);
    if (this.relDb === 0 && this.envDb > -1e-7) this.envDb = 0;
    const dl = this.dlL[this.w], dr = this.dlR[this.w];
    this.dlL[this.w] = xl; this.dlR[this.w] = xr;
    if (++this.w >= this.la) {
      this.w = 0;
      let s = 0;
      for (let k = 0; k < this.la; k++) s += avgBuf[k];
      this.avgSum = s;
    }
    this.t++;
    let gg = this.envDb >= 0 ? 1 : Math.exp(this.envDb * FX_DB_TO_LN);
    const pd = Math.max(Math.abs(dl), Math.abs(dr));
    if (gg * pd > ceiling) gg = ceiling / pd;
    this.outL = dl * gg; this.outR = dr * gg;
  }
  processBlock(L, R, n) {
    const la = this.la, qcap = this.qcap, qv = this.qv, qi = this.qi, avgBuf = this.avgBuf;
    const dlL = this.dlL, dlR = this.dlR, mk = this.makeup, holdSamples = this.holdSamples, invLa = this.invLa;
    let w = this.w, qh = this.qh, qt = this.qt, t = this.t;
    let envDb = this.envDb, relDb = this.relDb, avgSum = this.avgSum, holdLeft = this.holdLeft;
    let tpL0 = this.tpL0, tpL1 = this.tpL1, tpL2 = this.tpL2;
    let tpR0 = this.tpR0, tpR1 = this.tpR1, tpR2 = this.tpR2;
    for (let i = 0; i < n; i++) {
      let xl = L[i] * mk, xr = R[i] * mk;
      if (!Number.isFinite(xl)) xl = 0;
      if (!Number.isFinite(xr)) xr = 0;
      const m50L = -0.0625 * (tpL0 + xl) + 0.5625 * (tpL1 + tpL2);
      const m25L = -0.0703125 * tpL0 + 0.8671875 * tpL1 + 0.2265625 * tpL2 - 0.0234375 * xl;
      const m75L = -0.0234375 * tpL0 + 0.2265625 * tpL1 + 0.8671875 * tpL2 - 0.0703125 * xl;
      const m50R = -0.0625 * (tpR0 + xr) + 0.5625 * (tpR1 + tpR2);
      const m25R = -0.0703125 * tpR0 + 0.8671875 * tpR1 + 0.2265625 * tpR2 - 0.0234375 * xr;
      const m75R = -0.0234375 * tpR0 + 0.2265625 * tpR1 + 0.8671875 * tpR2 - 0.0703125 * xr;
      const pk = Math.max(Math.abs(xl), Math.abs(m25L), Math.abs(m50L), Math.abs(m75L),
                          Math.abs(xr), Math.abs(m25R), Math.abs(m50R), Math.abs(m75R));
      tpL0 = tpL1; tpL1 = tpL2; tpL2 = xl;
      tpR0 = tpR1; tpR1 = tpR2; tpR2 = xr;
      const gDb = pk > LIM_CEILING ? 20 * Math.log10(LIM_CEILING / pk) : 0;
      for (;;) {
        if (qh === qt) break;
        const prev = qt > 0 ? qt - 1 : qcap - 1;
        if (qv[prev] < gDb) break;
        qt = prev;
      }
      qv[qt] = gDb; qi[qt] = t; qt = qt + 1 < qcap ? qt + 1 : 0;
      if (qi[qh] < t - la) qh = qh + 1 < qcap ? qh + 1 : 0;
      const wminDb = qv[qh];
      if (wminDb < relDb) {
        relDb = wminDb;
        holdLeft = holdSamples;
      } else if (wminDb < 0 && wminDb <= relDb + 0.6) {
        holdLeft = holdSamples;
      } else if (holdLeft > 0) {
        holdLeft--;
      } else {
        relDb = fxFlushDenormal(relDb + (wminDb - relDb) * this.rel);
      }
      if (wminDb === 0 && relDb > -1e-7) relDb = 0;
      avgSum += relDb - avgBuf[w];
      avgBuf[w] = relDb;
      envDb = fxFlushDenormal(avgSum * invLa);
      if (relDb === 0 && envDb > -1e-7) envDb = 0;
      const dl = dlL[w], dr = dlR[w];
      dlL[w] = xl; dlR[w] = xr;
      if (++w >= la) {
        w = 0;
        let s = 0;
        for (let k = 0; k < la; k++) s += avgBuf[k];
        avgSum = s;
      }
      t++;
      let gg = envDb >= 0 ? 1 : Math.exp(envDb * FX_DB_TO_LN);
      const pd = Math.max(Math.abs(dl), Math.abs(dr));
      if (gg * pd > LIM_CEILING) gg = LIM_CEILING / pd;
      L[i] = dl * gg; R[i] = dr * gg;
    }
    this.w = w; this.qh = qh; this.qt = qt; this.t = t;
    this.envDb = envDb; this.relDb = relDb; this.avgSum = avgSum; this.holdLeft = holdLeft;
    this.tpL0 = tpL0; this.tpL1 = tpL1; this.tpL2 = tpL2;
    this.tpR0 = tpR0; this.tpR1 = tpR1; this.tpR2 = tpR2;
  }
}

// Freeverb building blocks (WT-1 and BL-1; DR-1 inlines its own network).
class FvComb {
  constructor(n) { this.buf = new Float32Array(Math.max(1, n | 0)); this.idx = 0; this.filt = 0; this.damp1 = 0.2; this.damp2 = 0.8; this.feedback = 0.84; }
  reset() { this.buf.fill(0); this.filt = 0; }
  process(x) {
    const out = this.buf[this.idx];
    this.filt = fxFlushDenormal(out * this.damp2 + this.filt * this.damp1);
    this.buf[this.idx] = fxFlushDenormal(x + this.filt * this.feedback);
    if (++this.idx >= this.buf.length) this.idx = 0;
    return out;
  }
}
class FvAllpass {
  constructor(n) { this.buf = new Float32Array(Math.max(1, n | 0)); this.idx = 0; this.feedback = 0.5; }
  reset() { this.buf.fill(0); }
  process(x) {
    const bo = this.buf[this.idx];
    const out = -x + bo;
    this.buf[this.idx] = fxFlushDenormal(x + bo * this.feedback);
    if (++this.idx >= this.buf.length) this.idx = 0;
    return out;
  }
}

// ---------- PLATE reverb ----------
// A dense allpass-loop tank after Dattorro ("Effect Design, Part 1", JAES
// 1997): six input diffusers feed a figure-eight of two branches, each a
// modulated allpass, a delay, a damping low-pass, a second allpass and a
// delay. The output sums fourteen taps of the tank. Every element is an
// allpass or a pure delay, so the tail has no comb coloration, and the slow
// delay modulation breaks up the remaining modes. Lengths are the paper's, in
// samples at its 29761 Hz rate. Line-for-line the same as PlateReverb.h.
const PLATE_FS = 29761;
// Input diffusers: the paper's four, then two longer ones. The extra pair
// raises the echo density of the first 150 ms above the ROOM network's.
const PLATE_IN_AP = [142, 107, 379, 277, 613, 491];
const PLATE_IN_G = [0.75, 0.75, 0.625, 0.625, 0.6, 0.6];
const PLATE_EXCURSION = 16;       // modulation depth of the tank allpasses
const PLATE_MOD_HZ = [0.5, 0.31]; // one slow rate per branch
const PLATE_DIFFUSION1 = 0.7;
// Output taps as [line, position]. Lines: 0/1 delays and 2 allpass of the
// left branch (4453, 3720, 1800), 3/4 delays and 5 allpass of the right
// branch (4217, 3163, 2656). The sign is the paper's.
const PLATE_TAPS_L = [[3, 266, 1], [3, 2974, 1], [5, 1913, -1], [4, 1996, 1], [0, 1990, -1], [2, 187, -1], [1, 1066, -1]];
const PLATE_TAPS_R = [[0, 353, 1], [0, 3627, 1], [2, 1228, -1], [1, 2673, 1], [3, 2111, -1], [5, 335, -1], [4, 121, -1]];
// One half of the tank holds the signal for this long (seconds, mean of the
// two branches), and passes it through DECAY twice.
const PLATE_BRANCH_SEC = (672 + 4453 + 1800 + 3720 + 908 + 4217 + 2656 + 3163) / 2 / PLATE_FS;
// SIZE -> RT60, the same law as the ROOM comb network: its eight combs have a
// mean delay of 31.2 ms and a feedback of 0.7 + 0.28 * size.
function plateDecay(size) {
  const rt60 = (-3 * 0.0312) / Math.log10(0.7 + 0.28 * Math.min(1, Math.max(0, size)));
  return Math.pow(10, (-3 * PLATE_BRANCH_SEC) / (2 * rt60));
}
// DAMP -> the tank low-pass corner: 16 kHz at 0, 4 kHz at 0.5, 1 kHz at 1.
function plateDampHz(damp) { return 16000 * Math.pow(2, -4.2 * Math.min(1, Math.max(0, damp))); }

class PlateLine {
  constructor(len) { this.len = Math.max(2, len | 0); this.n = this.len + 6; this.buf = new Float32Array(this.n); this.w = 0; }
  reset() { this.buf.fill(0); this.w = 0; }
  // Sample written `d` writes ago (1 = the newest).
  tap(d) {
    let i = this.w - d;
    if (i < 0) i += this.n;
    else if (i >= this.n) i -= this.n;
    return this.buf[i];
  }
  // 4-point Catmull-Rom cubic Hermite read at fractional delay d.
  tapFrac(d) {
    if (!Number.isFinite(d)) d = 2;
    if (d < 2) d = 2; else if (d > this.len) d = this.len;
    const i = Math.floor(d), t = d - i;
    const y0 = this.tap(i - 1), y1 = this.tap(i), y2 = this.tap(i + 1), y3 = this.tap(i + 2);
    const c1 = 0.5 * (y2 - y0);
    const c2 = y0 - 2.5 * y1 + 2 * y2 - 0.5 * y3;
    const c3 = 0.5 * (y3 - y0) + 1.5 * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + y1;
  }
  write(x) { this.buf[this.w] = fxFlushDenormal(x); if (++this.w >= this.n) this.w = 0; }
}

class PlateReverb {
  constructor(sr) {
    this.sr = sr;
    const k = sr / PLATE_FS;
    const len = (n) => Math.max(2, Math.round(n * k));
    this.inAp = PLATE_IN_AP.map((n) => new PlateLine(len(n)));
    this.exc = PLATE_EXCURSION * k;
    // Modulated allpasses carry the excursion as extra length (+4 for Hermite support).
    this.modAp = [new PlateLine(len(672) + Math.ceil(this.exc) + 4), new PlateLine(len(908) + Math.ceil(this.exc) + 4)];
    this.modLen = [len(672), len(908)];
    // Index order matches PLATE_TAPS_*: left delay 1, left delay 2, left
    // allpass, right delay 1, right delay 2, right allpass.
    this.lines = [4453, 3720, 1800, 4217, 3163, 2656].map((n) => new PlateLine(len(n)));
    const taps = (list) => list.map(([line, pos, sign]) => [this.lines[line], Math.min(this.lines[line].len, Math.max(1, Math.round(pos * k))), sign]);
    this.tapsL = taps(PLATE_TAPS_L); this.tapsR = taps(PLATE_TAPS_R);
    this.modCos = PLATE_MOD_HZ.map((hz) => Math.cos((2 * Math.PI * hz) / sr));
    this.modSin = PLATE_MOD_HZ.map((hz) => Math.sin((2 * Math.PI * hz) / sr));
    this.hpK = 1 - Math.exp((-2 * Math.PI * 120) / sr); // input low cut, 120 Hz
    this.decay = 0.5; this.diffusion2 = 0.5; this.damp = 0;
    this.outL = 0; this.outR = 0;
    this.setParams(0.5, 0.5);
    this.reset();
  }
  reset() {
    for (const l of this.inAp) l.reset();
    for (const l of this.modAp) l.reset();
    for (const l of this.lines) l.reset();
    this.hp = 0; this.lpL = 0; this.lpR = 0;
    this.osc0Re = 1; this.osc0Im = 0; // phase 0
    this.osc1Re = 0; this.osc1Im = 1; // phase pi/2
    this.renormTick = 0;
    this.outL = this.outR = 0;
  }
  setParams(size, damp) {
    this.decay = plateDecay(size);
    this.diffusion2 = Math.min(0.5, Math.max(0.25, this.decay + 0.15));
    this.damp = Math.exp((-2 * Math.PI * plateDampHz(damp)) / this.sr);
  }
  // One mono input sample; the stereo result is in outL / outR.
  process(x) {
    this.hp = fxFlushDenormal(this.hp + this.hpK * (x - this.hp));
    x -= this.hp;
    for (let i = 0; i < this.inAp.length; i++) {
      const line = this.inAp[i], g = PLATE_IN_G[i];
      const d = line.tap(line.len);
      const v = x - g * d;
      line.write(v);
      x = d + g * v;
    }
    const ln = this.lines, decay = this.decay, g2 = this.diffusion2, damp = this.damp;
    const endL = ln[1].tap(ln[1].len), endR = ln[4].tap(ln[4].len);

    // Complex phasor rotation replaces per-sample Math.sin.
    const n0Re = this.osc0Re * this.modCos[0] - this.osc0Im * this.modSin[0];
    const n0Im = this.osc0Re * this.modSin[0] + this.osc0Im * this.modCos[0];
    this.osc0Re = n0Re; this.osc0Im = n0Im;
    const n1Re = this.osc1Re * this.modCos[1] - this.osc1Im * this.modSin[1];
    const n1Im = this.osc1Re * this.modSin[1] + this.osc1Im * this.modCos[1];
    this.osc1Re = n1Re; this.osc1Im = n1Im;
    if ((++this.renormTick & 1023) === 0) {
      const g0 = 0.5 * (3 - (this.osc0Re * this.osc0Re + this.osc0Im * this.osc0Im));
      this.osc0Re *= g0; this.osc0Im *= g0;
      const g1 = 0.5 * (3 - (this.osc1Re * this.osc1Re + this.osc1Im * this.osc1Im));
      this.osc1Re *= g1; this.osc1Im *= g1;
    }

    // Left branch, fed by the input and the end of the right branch.
    let a = x + decay * endR;
    let d = this.modAp[0].tapFrac(this.modLen[0] + this.exc * this.osc0Im);
    let v = a + PLATE_DIFFUSION1 * d;
    this.modAp[0].write(v);
    a = d - PLATE_DIFFUSION1 * v;
    d = ln[0].tap(ln[0].len); ln[0].write(a);
    this.lpL = fxFlushDenormal(d + damp * (this.lpL - d));
    a = this.lpL * decay;
    d = ln[2].tap(ln[2].len);
    v = a - g2 * d;
    ln[2].write(v);
    ln[1].write(d + g2 * v);

    // Right branch, fed by the input and the end of the left branch.
    a = x + decay * endL;
    d = this.modAp[1].tapFrac(this.modLen[1] + this.exc * this.osc1Im);
    v = a + PLATE_DIFFUSION1 * d;
    this.modAp[1].write(v);
    a = d - PLATE_DIFFUSION1 * v;
    d = ln[3].tap(ln[3].len); ln[3].write(a);
    this.lpR = fxFlushDenormal(d + damp * (this.lpR - d));
    a = this.lpR * decay;
    d = ln[5].tap(ln[5].len);
    v = a - g2 * d;
    ln[5].write(v);
    ln[4].write(d + g2 * v);

    let l = 0, r = 0;
    for (let i = 0; i < 7; i++) {
      const tl = this.tapsL[i], tr = this.tapsR[i];
      l += tl[2] * tl[0].tap(tl[1]);
      r += tr[2] * tr[0].tap(tr[1]);
    }
    this.outL = 0.6 * l; this.outR = 0.6 * r;
  }
}

// ---------- drawn LFO shape ----------
// Value in -1..+1 of a drawn LFO shape at phase `ph` (0..1). The shape is `n`
// points in the flat parameter store from index `b`: x (cycle position), y
// (0..1) and c per point, sorted by x. c is the bend of the segment that
// leaves the point (-1..1); above 1.5 the point holds its y (a step). The
// last point runs on to the first one, a cycle later. Mirrors evalLane in
// src/seq/clipAutomation.ts (through src/lfoShape.ts) and LfoShape.h.
function lfoShapeValue(p, b, n, ph) {
  if (n < 1) return 0;
  let i = -1;
  for (let k = 0; k < n; k++) { if (p[b + 3 * k] <= ph) i = k; else break; }
  let x0;
  if (i < 0) { i = n - 1; x0 = p[b + 3 * i] - 1; } else x0 = p[b + 3 * i];
  const ya = p[b + 3 * i + 1], c = p[b + 3 * i + 2];
  if (c > 1.5) return 2 * ya - 1;
  const wraps = i === n - 1;
  const j = wraps ? 0 : i + 1;
  const x1 = wraps && ph >= p[b + 3 * i] ? p[b + 3 * j] + 1 : p[b + 3 * j];
  const yb = p[b + 3 * j + 1];
  if (!(x1 - x0 > 1e-9)) return 2 * yb - 1;
  let f = (ph - x0) / (x1 - x0);
  if (Math.abs(c) >= 1e-3) {
    // Exponential bend: c > 0 starts slow, c < 0 starts fast.
    const k = Math.max(-1, Math.min(1, c)) * 6;
    f = (Math.exp(k * f) - 1) / (Math.exp(k) - 1);
  }
  return 2 * (ya + (yb - ya) * f) - 1;
}

// Equal-power wet/dry gain for an FX stage's mix knob.
function mixGate(on, amount, wet) {
  if (wet) return on ? Math.sin(amount * Math.PI / 2) : 0;
  return on ? Math.cos(amount * Math.PI / 2) : 1;
}

globalThis.FableDsp = {
  ADAA_FADE_WIDTH, DRIVE_OS_RAMP_SEC, LIM_CEILING,
  lcosh, adaaInput, makeDriveOs, resetDriveOs, copyDriveOs, driveOsStep,
  rdH, subSquareTable, subSquareMip, subSquareRead,
  besselI0, LfoClock, Biquad, DelayLine, LookaheadLimiter, FvComb, FvAllpass, PlateReverb, plateDecay, lfoShapeValue, mixGate,
};
})();
