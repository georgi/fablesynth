import { describe, it, expect } from 'vitest';
import { bootWt } from './workletHarness';
import { FACTORY_PRESETS } from '../presets';

function rmsDb(L: Float32Array, R: Float32Array): number {
  let sum = 0;
  for (let i = 0; i < L.length; i++) sum += 0.5 * (L[i] * L[i] + R[i] * R[i]);
  return 10 * Math.log10(Math.max(1e-12, sum / L.length));
}

function peak(L: Float32Array, R: Float32Array): number {
  let p = 0;
  for (let i = 0; i < L.length; i++) p = Math.max(p, Math.abs(L[i]), Math.abs(R[i]));
  return p;
}

describe('WT-1 WASM engine', () => {
  const names = ['VELVET PAD', 'ACID LINE', 'VOWEL TALK', 'NEURO WOBBLE', 'MELLOW RHODES'];

  it.each(names)('renders %s with finite, audible, limited stereo output', (name) => {
    const preset = FACTORY_PRESETS.find((p) => p.name === name)!;
    expect(preset).toBeDefined();
    const h = bootWt(preset.params, 48000);
    expect(h.sent.find((m) => m.t === 'latency')!.n).toBe(121);
    h.send({ t: 'on', n: 48, v: 0.85 });
    h.send({ t: 'on', n: 55, v: 0.75 });
    const a = h.render(240);
    h.send({ t: 'off', n: 48 });
    h.send({ t: 'off', n: 55 });
    const r = h.render(160);
    expect(a.L.every(Number.isFinite) && a.R.every(Number.isFinite)).toBe(true);
    expect(r.L.every(Number.isFinite) && r.R.every(Number.isFinite)).toBe(true);
    expect(rmsDb(a.L, a.R)).toBeGreaterThan(-45);
    expect(peak(a.L, a.R)).toBeLessThanOrEqual(0.90);
  });

  it('boots and renders finite audio at 44.1 kHz, 48 kHz, and 96 kHz', () => {
    for (const sr of [44100, 48000, 96000]) {
      const h = bootWt({ 'fx.reverb.on': 1, 'fx.reverb.type': 1, 'fx.delay.on': 1 }, sr);
      h.send({ t: 'on', n: 60, v: 0.9 });
      const { L, R } = h.render(120);
      expect(L.every(Number.isFinite) && R.every(Number.isFinite)).toBe(true);
      expect(peak(L, R)).toBeGreaterThan(0.01);
    }
  });
});
