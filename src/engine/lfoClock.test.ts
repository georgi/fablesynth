import { describe, it, expect } from 'vitest';
import { LfoClock } from './lfoClock';
import { bootWt } from './workletHarness';
import { makeBassProcessor } from '../bass/engine/bassHarness';
import { defaultBassParams } from '../bass/params';

describe('continuous LFO rate edits', () => {
  it('keeps phase through repeated edits and advances at the new rate', () => {
    const clock = new LfoClock();
    expect(clock.phase(100.125, 2)).toBeCloseTo(.25);
    for (const rate of [3, 9, .1, 7]) expect(clock.phase(100.125, rate)).toBeCloseTo(.25);
    expect(clock.phase(100.175, 7)).toBeCloseTo(.6);
    expect(clock.phase(0, 7)).toBe(0);
    clock.reset(); expect(clock.phase(4.25, 2)).toBeCloseTo(.5);
  });

  it('preserves WT synced phase and sample-and-hold during division edits', () => {
    const h = bootWt({ 'lfo1.sync': 1, 'lfo1.syncrate': 2 });
    const x = (h.proc as unknown as {
      x: { wt_glfo_phase(i: number): number; wt_glfo_hold(i: number): number };
    }).x;
    h.send({ t: 'host', on: 1 });
    h.send({ t: 'tempo', bpm: 120, swing: 0, anchor: 0 });
    h.setFrame(411000); // 17.125 beats @ 120 BPM, 48 kHz
    h.render(1);
    const phase = x.wt_glfo_phase(0);
    const hold = x.wt_glfo_hold(0);
    for (const rate of [0, 4, 7, 1]) {
      h.send({ t: 'p', k: 'lfo1.syncrate', v: rate });
      h.setFrame(411000);
      h.render(1);
      expect(x.wt_glfo_phase(0)).toBeCloseTo(phase, 5);
      expect(x.wt_glfo_hold(0)).toBe(hold);
    }
    h.setFrame(0);
    h.render(1);
    expect(x.wt_glfo_phase(0)).toBeCloseTo(0, 5);
  });

  it('preserves BL phase continuity during division edits', () => {
    const h = makeBassProcessor();
    const base = {
      ...defaultBassParams(),
      'osc.level': 0, 'sub.level': 1, 'aenv.sus': 1,
      'flt.cut': 1000, 'flt.env': 0, 'lfo.depth': 1, 'lfo.rate': 2, 'lfo.shape': 0,
      'fx.delay.on': 0, 'fx.reverb.on': 0, 'fx.chorus.on': 0, 'fx.drive.on': 0, 'fx.ott.on': 0, 'fx.comp.on': 0,
    };
    h.send({ t: 'init', params: base });
    h.send({ t: 'host', on: 1 });
    h.send({ t: 'tempo', bpm: 120, swing: 0, anchor: 0 });
    h.send({ t: 'noteon', semi: 0, vel: 1 });
    let frame = 0;
    Object.defineProperty(globalThis, 'currentFrame', { configurable: true, get: () => frame });
    for (let b = 0; b < 40; b++) { h.render(1); frame += 128; }
    const viz = () => (h.proc as unknown as { viz(): { cut: number } }).viz().cut;
    const before = viz();
    for (const rate of [0, 4, 7, 1]) {
      h.send({ t: 'p', k: 'lfo.rate', v: rate });
      // Same frame -> LfoClock anchors phase so cutoff stays continuous across rate edits.
      h.render(1);
      expect(viz()).toBeCloseTo(before, 0);
    }
  });
});
