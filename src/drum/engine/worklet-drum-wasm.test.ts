// Smoke & contract checks for the compiled C++ DR-1 WASM worklet.
import { describe, it, expect } from 'vitest';
import { makeDrumProcessor } from './workletHarness';
import { generateDrumTables } from './drumtables';
import { generateTables } from '../../engine/wavetables';
import { FACTORY_KITS, kitToState } from '../kits';

const tables = [...generateDrumTables(), ...generateTables()];
const tableMsg = () => ({
  t: 'tables',
  list: tables.map((t) => ({ frames: t.frames, mips: t.mips, size: t.size, buf: t.data.slice().buffer })),
});
const db = (x: number) => 20 * Math.log10(Math.max(1e-12, x));

describe('DR-1 wasm engine', () => {
  it('reports expected latency and renders factory kits cleanly', () => {
    expect(makeDrumProcessor(48000).latency).toBe(170);

    for (const kit of FACTORY_KITS.slice(0, 3)) {
      const state = kitToState(kit);
      const h = makeDrumProcessor(48000);
      h.send({ t: 'init', params: state.params });
      h.send(tableMsg());
      h.send({ t: 'pats', data: state.patterns.slice().buffer });
      h.send({ t: 'chain', list: [0] });
      h.send({ t: 'play' });
      const out = h.render(Math.ceil((2 * 4 * 60 / state.params['seq.bpm']) * 48000 / 128));
      let sum = 0, peak = 0;
      for (const ch of [out.L, out.R]) {
        for (let i = 0; i < ch.length; i++) {
          expect(Number.isFinite(ch[i])).toBe(true);
          peak = Math.max(peak, Math.abs(ch[i]));
          sum += ch[i] * ch[i];
        }
      }
      expect(db(Math.sqrt(sum / (out.L.length * 2)))).toBeGreaterThan(-35);
      expect(peak).toBeLessThanOrEqual(1.0);
    }
  });
});
