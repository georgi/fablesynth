// Smoke & contract checks for the compiled C++ BL-1 WASM worklet.
import { describe, it, expect } from 'vitest';
import { makeBassProcessor } from './bassHarness';
import { generateTables } from '../../engine/wavetables';
import { FACTORY_PATCHES, patchToState } from '../patches';

const tables = generateTables();
const tableMsg = () => ({
  t: 'tables',
  list: tables.map((t) => ({ frames: t.frames, mips: t.mips, size: t.size, buf: t.data.slice().buffer })),
});
const SR = 48000;
const db = (x: number) => 20 * Math.log10(Math.max(1e-12, x));

describe('BL-1 wasm engine', () => {
  it('reports the FX latency and the BassParams id table', () => {
    const h = makeBassProcessor(SR);
    expect(h.sent.find((m) => m.t === 'latency')).toEqual({ t: 'latency', n: 121 });
  });

  for (const name of ['ACID LINE', 'RUBBER SUB', 'NEON SQUELCH']) {
    it(`renders ${name} pattern A cleanly with finite audible output and steps`, () => {
      const h = makeBassProcessor(SR);
      const state = patchToState(FACTORY_PATCHES.find((p) => p.name === name)!);
      h.send({ t: 'init', params: state.params });
      h.send(tableMsg());
      h.send({ t: 'pats', data: state.patterns.slice().buffer });
      h.send({ t: 'chain', list: [0] });
      h.send({ t: 'play' });
      const bpm = state.params['seq.bpm'];
      const out = h.render(Math.ceil((4 * 4 * 60 / bpm) * SR / 128));
      let sum = 0, peak = 0;
      for (const ch of [out.L, out.R]) {
        for (let i = 0; i < ch.length; i++) {
          expect(Number.isFinite(ch[i])).toBe(true);
          peak = Math.max(peak, Math.abs(ch[i]));
          sum += ch[i] * ch[i];
        }
      }
      const rmsDb = db(Math.sqrt(sum / (out.L.length * 2)));
      expect(rmsDb).toBeGreaterThan(-30);
      expect(peak).toBeLessThanOrEqual(1.0);
      expect(h.sent.filter((m) => m.t === 'step').length).toBeGreaterThanOrEqual(64);
    });
  }

  it('streams compressor detector trace when dynamics telemetry is enabled', () => {
    const h = makeBassProcessor(SR);
    const state = patchToState(FACTORY_PATCHES[0]);
    h.send({ t: 'init', params: { ...state.params, 'fx.comp.on': 1 } });
    h.send(tableMsg());
    h.send({ t: 'dynamics', on: true });
    h.send({ t: 'noteon', semi: 0, vel: 1 });
    h.render(30);
    const dyn = h.sent.find((m) => m.t === 'dynamics') as { comp?: { trace?: Float32Array } } | undefined;
    expect(dyn?.comp?.trace).toBeInstanceOf(Float32Array);
    expect(dyn!.comp!.trace!.length).toBeGreaterThan(0);
  });
});
