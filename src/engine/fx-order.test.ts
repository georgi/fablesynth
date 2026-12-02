import { describe, expect, it } from 'vitest';
import { makeWtProcessor } from './workletHarness';
import { makeBassProcessor } from '../bass/engine/bassHarness';
import { makeDrumProcessor } from '../drum/engine/workletHarness';
import { defaultParams } from '../params';
import { defaultBassParams } from '../bass/params';
import { defaultDrumParams } from '../drum/params';

interface FxRunner {
  process(l: Float32Array, r: Float32Array, n: number): void;
}

function makeRunner(machine: 'WT-1' | 'BL-1' | 'DR-1', overrides: Record<string, number>): FxRunner {
  if (machine === 'WT-1') {
    const h = makeWtProcessor();
    h.send({ t: 'init', params: { ...defaultParams(), ...overrides } });
    const p = h.proc as unknown as {
      x: { wt_fx_process(n: number): void };
      outL: Float32Array; outR: Float32Array; bindViews(): void;
    };
    return {
      process(l, r, n) {
        p.bindViews();
        p.outL.set(l.subarray(0, n)); p.outR.set(r.subarray(0, n));
        p.x.wt_fx_process(n);
        l.set(p.outL.subarray(0, n)); r.set(p.outR.subarray(0, n));
      },
    };
  }
  if (machine === 'BL-1') {
    const h = makeBassProcessor();
    h.send({ t: 'init', params: { ...defaultBassParams(), ...overrides } });
    const p = h.proc as unknown as {
      x: { bl_fx_process(n: number): void };
      outL: Float32Array; outR: Float32Array;
    };
    return {
      process(l, r, n) {
        p.outL.set(l.subarray(0, n)); p.outR.set(r.subarray(0, n));
        p.x.bl_fx_process(n);
        l.set(p.outL.subarray(0, n)); r.set(p.outR.subarray(0, n));
      },
    };
  }
  const h = makeDrumProcessor();
  const prefixed: Record<string, number> = {};
  for (const [k, v] of Object.entries(overrides)) prefixed[`pad0.${k}`] = v;
  h.send({ t: 'init', params: { ...defaultDrumParams(), ...prefixed } });
  const p = h.proc as unknown as {
    x: { dr_pad_fx_process(pad: number, n: number): void };
    busL: Float32Array[]; busR: Float32Array[]; bindViews(): void;
  };
  return {
    process(l, r, n) {
      p.bindViews();
      p.busL[0].set(l.subarray(0, n)); p.busR[0].set(r.subarray(0, n));
      p.x.dr_pad_fx_process(0, n);
      l.set(p.busL[0].subarray(0, n)); r.set(p.busR[0].subarray(0, n));
    },
  };
}

describe.each(['WT-1', 'BL-1', 'DR-1'] as const)('%s FX routing', (machine) => {
  it('processes OTT, compressor, then oversampled drive with finite headroom-protected stereo output', () => {
    const off: Record<string, number> = {
      'fx.eq.on': 0, 'fx.ott.on': 0, 'fx.comp.on': 0, 'fx.drive.on': 0,
      'fx.chorus.on': 0, 'fx.delay.on': 0, 'fx.reverb.on': 0,
    };
    const on: Record<string, number> = {
      ...off,
      'fx.ott.on': 1, 'fx.ott.depth': 0.6,
      'fx.comp.on': 1, 'fx.comp.thr': -24,
      'fx.drive.on': 1, 'fx.drive.amt': 0.7, 'fx.drive.mix': 1,
    };
    const run = (cfg: Record<string, number>) => {
      const fx = makeRunner(machine, cfg);
      const L = new Float32Array(2048), R = new Float32Array(2048);
      for (let offIdx = 0; offIdx < L.length; offIdx += 128) {
        const l = Float32Array.from({ length: 128 }, (_, i) => 0.15 * Math.sin((offIdx + i) * 0.1));
        const r = Float32Array.from({ length: 128 }, (_, i) => 0.12 * Math.sin((offIdx + i) * 0.1));
        fx.process(l, r, 128);
        L.set(l, offIdx); R.set(r, offIdx);
      }
      return { L, R };
    };
    const dry = run(off);
    const wet = run(on);
    expect(wet.L.every(Number.isFinite) && wet.R.every(Number.isFinite)).toBe(true);
    let diff = 0, peak = 0;
    for (let i = 512; i < wet.L.length; i++) {
      diff = Math.max(diff, Math.abs(wet.L[i] - dry.L[i]));
      peak = Math.max(peak, Math.abs(wet.L[i]), Math.abs(wet.R[i]));
    }
    expect(diff).toBeGreaterThan(0.01);
    expect(peak).toBeGreaterThan(0.01);
    expect(peak).toBeLessThanOrEqual(16.1);
  });
});
