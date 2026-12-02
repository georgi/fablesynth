import { describe, expect, it } from 'vitest';
import { defaultParams, type ParamValues } from '../params';
import { EQ_BANDS, eqCoefficients, eqResponseDb, readEqBands } from './eqResponse';
import { bootWt } from './workletHarness';

const FX_OFF: Partial<ParamValues> = {
  'fx.eq.on': 0, 'fx.ott.on': 0, 'fx.comp.on': 0, 'fx.drive.on': 0,
  'fx.chorus.on': 0, 'fx.delay.on': 0, 'fx.reverb.on': 0,
  'master.volume': 0.5,
};

function makeWtFx(params: Partial<ParamValues>, sr = 48000) {
  const h = bootWt({ ...FX_OFF, ...params }, sr);
  h.render(2);
  const proc = h.proc as unknown as {
    x: { wt_fx_process(n: number): void };
    outL: Float32Array;
    outR: Float32Array;
    bindViews(): void;
  };
  const process = (l: Float32Array, r: Float32Array, n: number) => {
    proc.bindViews();
    proc.outL.set(l.subarray(0, n));
    proc.outR.set(r.subarray(0, n));
    proc.x.wt_fx_process(n);
    l.set(proc.outL.subarray(0, n));
    r.set(proc.outR.subarray(0, n));
  };
  return { h, process };
}

function measureToneDb(params: Partial<ParamValues>, freq: number, sr = 48000) {
  const run = (p: Partial<ParamValues>) => {
    const { process } = makeWtFx(p, sr);
    let eL = 0, eR = 0, finite = true;
    for (let off = 0; off < sr; off += 128) {
      const n = Math.min(128, sr - off);
      const l = new Float32Array(n), r = new Float32Array(n);
      for (let i = 0; i < n; i++) {
        const s = 0.01 * Math.sin(2 * Math.PI * freq * (off + i) / sr);
        l[i] = s;
        r[i] = -s;
      }
      process(l, r, n);
      for (let i = 0; i < n; i++) {
        finite &&= Number.isFinite(l[i]) && Number.isFinite(r[i]);
        if (off + i >= sr / 2) { eL += l[i] * l[i]; eR += r[i] * r[i]; }
      }
    }
    return { eL, eR, finite };
  };
  const ref = run({ ...params, 'fx.eq.on': 0 });
  const wet = run(params);
  expect(wet.finite).toBe(true);
  return {
    dbL: 10 * Math.log10(wet.eL / ref.eL),
    dbR: 10 * Math.log10(wet.eR / ref.eR),
  };
}

describe('WT-1 four-band EQ', () => {
  it('preserves the original three-band response when loading an old patch', () => {
    const p: ParamValues = {
      ...defaultParams(), ...FX_OFF,
      'fx.eq.on': 1, 'fx.eq.low': -4, 'fx.eq.mid': 3,
      'fx.eq.mfreq': 650, 'fx.eq.high': -6,
    };
    const original = [
      { freq: 120, gain: -4, q: Math.SQRT1_2, type: 0, on: true },
      { freq: 650, gain: 3, q: 0.9, type: 1, on: true },
      { freq: 6000, gain: -6, q: Math.SQRT1_2, type: 2, on: true },
    ].map(b => eqCoefficients(b, 48000));
    for (const freq of [60, 120, 650, 2500, 6000, 14000]) {
      const { dbL, dbR } = measureToneDb(p, freq, 48000);
      const old = original.reduce((sum, c) => sum + eqResponseDb(c, freq, 48000), 0);
      expect(dbL).toBeCloseTo(old, 1);
      expect(dbR).toBeCloseTo(old, 1);
    }
  });

  it.each([44100, 48000, 96000])('matches the displayed response to both audio channels at %i Hz', sampleRate => {
    for (const type of [0, 1, 2]) {
      const p: ParamValues = { ...defaultParams(), ...FX_OFF, 'fx.eq.on': 1 };
      EQ_BANDS.forEach((k, i) => Object.assign(p, {
        [k.freq]: [80, 400, 3200, 12000][i], [k.gain]: [5, -6, 6, -4][i],
        [k.q]: [0.7, 0.9, 2.0, 1.5][i], [k.type]: type,
      }));
      const bands = readEqBands(p);
      for (const freq of [120, 400, 3200, 12000]) {
        const expected = bands.reduce((sum, b) => sum + eqResponseDb(eqCoefficients(b, sampleRate), freq, sampleRate), 0);
        const { dbL, dbR } = measureToneDb(p, freq, sampleRate);
        expect(dbL).toBeCloseTo(expected, 1);
        expect(dbR).toBeCloseTo(expected, 1);
      }
    }
  }, 30000);

  it('the added bell processes audio, with independent bypass and global bypass', () => {
    const p: ParamValues = { ...defaultParams(), ...FX_OFF, 'fx.eq.on': 1, 'fx.eq.mid2': 9, 'fx.eq.m2freq': 2500 };
    expect(measureToneDb(p, 2500).dbL).toBeCloseTo(9, 1);
    expect(measureToneDb({ ...p, 'fx.eq.m2on': 0 }, 2500).dbL).toBeCloseTo(0, 2);
    expect(measureToneDb({ ...p, 'fx.eq.on': 0 }, 2500).dbL).toBeCloseTo(0, 2);
  });

  it('handles a live discrete EQ topology change cleanly and stays finite', () => {
    const p = { ...defaultParams(), ...FX_OFF, 'fx.eq.on': 1, 'fx.eq.low': 12,
      'fx.eq.lfreq': 700, 'fx.eq.lq': 5, 'fx.eq.ltype': 0 };
    const h = bootWt(p);
    h.send({ t: 'on', n: 84, v: 1 });
    h.render(30);
    h.send({ t: 'p', k: 'fx.eq.ltype', v: 2 });
    const { L, R } = h.render(16);
    expect(L.every(v => Number.isFinite(v) && Math.abs(v) <= 1)).toBe(true);
    expect(R.every(v => Number.isFinite(v) && Math.abs(v) <= 1)).toBe(true);
  });
});
