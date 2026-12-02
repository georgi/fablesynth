import { describe, expect, it } from 'vitest';
import { makeBassProcessor } from '../bass/engine/bassHarness';
import { makeDrumProcessor } from '../drum/engine/workletHarness';
import { defaultBassParams } from '../bass/params';
import { defaultDrumParams } from '../drum/params';
import { EQ_BANDS, eqCoefficients, eqResponseDb, readEqBands } from './eqResponse';

interface Fx { setParams(p: unknown): void; process(l: Float32Array, r: Float32Array, n: number): void }
function makeFx(machine: 'bass' | 'drum', sr: number): Fx {
  if (machine === 'bass') {
    const h = makeBassProcessor(sr);
    const p = h.proc as unknown as {
      x: { bl_fx_process(n: number): void };
      outL: Float32Array;
      outR: Float32Array;
    };
    return {
      setParams: (params) => h.send({ t: 'init', params }),
      process: (l, r, n) => {
        p.outL.set(l.subarray(0, n));
        p.outR.set(r.subarray(0, n));
        p.x.bl_fx_process(n);
        l.set(p.outL.subarray(0, n));
        r.set(p.outR.subarray(0, n));
      },
    };
  }
  const h = makeDrumProcessor(sr);
  const p = h.proc as unknown as {
    x: { dr_pad_fx_process(pad: number, n: number): void };
    busL: Float32Array[];
    busR: Float32Array[];
    bindViews(): void;
  };
  return {
    setParams: (params) => h.send({ t: 'init', params }),
    process: (l, r, n) => {
      p.bindViews();
      p.busL[0].set(l.subarray(0, n));
      p.busR[0].set(r.subarray(0, n));
      p.x.dr_pad_fx_process(7, n);
      l.set(p.busL[0].subarray(0, n));
      r.set(p.busR[0].subarray(0, n));
    },
  };
}

describe.each(['bass', 'drum'] as const)('%s four-band EQ', machine => {
  it.each([44100, 48000, 96000])('matches the displayed response at %i Hz, with exact bypass and independent channels', sr => {
    const measure = (on: boolean, gain: number, shape = 1, selected = 1, frequency = 1000) => {
      const fx = makeFx(machine, sr);
      const p = machine === 'bass' ? defaultBassParams() : defaultDrumParams();
      const prefix = machine === 'bass' ? '' : 'pad7.';
      for (const id of Object.keys(p)) if (id.includes('fx.') && id.endsWith('.on')) p[id] = 0;
      const keys = EQ_BANDS[selected];
      p[prefix + 'fx.eq.on'] = +on;
      p[prefix + keys.gain] = gain;
      p[prefix + keys.freq] = frequency;
      p[prefix + keys.type] = shape;
      p[prefix + keys.q] = 1.7;
      fx.setParams(p);
      let energy = 0, finite = true, rightPeak = 0;
      for (let offset = 0; offset < sr; offset += 127) {
        const n = Math.min(127, sr - offset), l = new Float32Array(n), r = new Float32Array(n);
        for (let i = 0; i < n; i++) l[i] = .01 * Math.sin(2 * Math.PI * frequency * (offset + i) / sr);
        fx.process(l, r, n);
        for (let i = 0; i < n; i++) {
          finite &&= Number.isFinite(l[i]) && Number.isFinite(r[i]);
          rightPeak = Math.max(rightPeak, Math.abs(r[i]));
          if (offset + i >= sr / 2) energy += l[i] * l[i];
        }
      }
      expect(finite).toBe(true);
      expect(rightPeak).toBeLessThan(1e-8);
      // Drum group keys share the unprefixed fx.eq.* names; read only the pad.
      const normalized = Object.fromEntries(Object.entries(p).flatMap(([k, v]) => k.startsWith(prefix) ? [[k.slice(prefix.length), v]] : []));
      const response = readEqBands(normalized).reduce((db, b) => db + eqResponseDb(eqCoefficients(b, sr), frequency, sr), 0);
      return { energy, response };
    };
    const bypass = measure(false, 0).energy;
    expect(measure(false, 6).energy).toBe(bypass);
    expect(10 * Math.log10(measure(true, 0).energy / bypass)).toBeCloseTo(0, 2);
    for (let band = 0; band < 4; band++) for (const shape of [0, 1, 2]) for (const gain of [-6, 6]) {
      const result = measure(true, gain, shape, band);
      expect(10 * Math.log10(result.energy / bypass)).toBeCloseTo(result.response, 1);
    }
    const highBypass = measure(false, 0, 1, 3, 20000).energy;
    const high = measure(true, 6, 1, 3, 20000);
    expect(10 * Math.log10(high.energy / highBypass)).toBeCloseTo(high.response, 1);
  }, 30000);
});
