import { describe, expect, it } from 'vitest';
import { arpNotes, newArp } from '../../arp';
import { generateTables } from '../../engine/wavetables';
import { defaultBassParams } from '../params';
import { makeBassProcessor, type BassHarness } from './bassHarness';

const tables = generateTables();
const config = () => {
  const a = { ...newArp(), notes: [36, 39, 43, 46], slides: Array(16).fill(false) };
  return { ...a, notes: arpNotes(a) };
};
function boot() {
  const h = makeBassProcessor();
  h.send({ t: 'init', params: { ...defaultBassParams(), 'seq.bpm': 120, 'master.swing': 0 } });
  h.send({ t: 'tables', list: tables.map(t => ({ frames: t.frames, mips: t.mips, size: t.size, buf: t.data.slice().buffer })) });
  return h;
}
const viz = (h: BassHarness) => (h.proc as unknown as { viz(): { gate: boolean; semi: number; fenv: number; cut: number } }).viz();

describe('BL-1 arpeggiator', () => {
  it('renders finite, audible bass and releases at the gate boundary and on stop', () => {
    const h = boot(); h.send({ t: 'arp', config: config() }); h.send({ t: 'play' });
    const { L, R } = h.render(20);
    expect([...L, ...R].every(Number.isFinite)).toBe(true);
    const peak = Math.max(...L.map(Math.abs), ...R.map(Math.abs));
    expect(peak).toBeGreaterThan(.001); expect(peak).toBeLessThanOrEqual(1);
    expect(viz(h).semi).toBe(0);
    h.render(14); expect(viz(h).gate).toBe(false);
    h.render(14); expect(viz(h).semi).toBe(3); expect(viz(h).gate).toBe(true);
    h.send({ t: 'stop' }); h.render(1); expect(viz(h).gate).toBe(false);
  });
  it('slides into the destination without restarting envelopes, including across the loop', () => {
    const h = boot(); const a = config(); a.slides.fill(true);
    h.send({ t: 'arp', config: a }); h.send({ t: 'play' });
    h.render(2);
    const initialFenv = viz(h).fenv;
    expect(initialFenv).toBeGreaterThan(0.7);
    h.render(46);
    expect(viz(h).semi).toBe(3);
    expect(viz(h).gate).toBe(true);
    expect(viz(h).fenv).toBeLessThan(initialFenv * 0.7); // filter env kept decaying, did not retrigger
    h.render(703); // 96128 samples, into the second loop
    expect(h.sent.filter(m => m.t === 'step').slice(-1)[0]).toMatchObject({ s: 0, slide: true });
    expect(viz(h).fenv).toBeLessThan(0.01); // still decayed across the loop
  });
  it('rests break slides and the next note retriggers', () => {
    const h = boot(); const a = config(); a.slides.fill(true); a.hits[1] = false;
    h.send({ t: 'arp', config: a }); h.send({ t: 'play' });
    h.render(48); expect(viz(h).gate).toBe(false);
    h.render(46); // 12032 samples
    expect(viz(h).gate).toBe(true);
    expect(h.sent.filter(m => m.t === 'step').slice(-1)[0]).toMatchObject({ s: 2, slide: false });
    h.render(2); // past the 1 ms (48-sample) filter attack: env is near peak
    expect(viz(h).fenv).toBeGreaterThan(0.7); // retriggered filter envelope
  });
  it('clearing a sustained pool and switching modes release the voice', () => {
    const h = boot(); const a = config(); a.slides.fill(true);
    h.send({ t: 'arp', config: a }); h.send({ t: 'play' }); h.render(1);
    h.send({ t: 'arp', config: { ...a, notes: Array(16).fill(-1) } });
    h.render(1);
    expect(viz(h).gate).toBe(false);
    h.send({ t: 'arp', config: a }); h.render(48);
    expect(viz(h).gate).toBe(true);
    h.send({ t: 'arp', config: null }); h.render(1); expect(viz(h).gate).toBe(false);
  });
  it('keeps fractional timing independent of render block size', () => {
    function run(size: number) {
      const h = boot();
      h.send({ t: 'p', k: 'seq.bpm', v: 127 });
      h.send({ t: 'p', k: 'master.swing', v: .19 });
      h.send({ t: 'arp', config: { ...config(), rate: 1 / 6 } }); h.send({ t: 'play' });
      const total = 49152;
      const outL = new Float32Array(total);
      const stepFrames: number[] = [];
      let prevCount = 0;
      for (let off = 0; off < total; off += size) {
        const l = new Float32Array(size), r = new Float32Array(size);
        h.proc.process([], [[l, r]]);
        outL.set(l, off);
        const steps = h.sent.filter(m => m.t === 'step');
        while (prevCount < steps.length) { stepFrames.push(off); prevCount++; }
      }
      return { outL, stepFrames };
    }
    const r64 = run(64), r128 = run(128), r96 = run(96);
    expect(r64.stepFrames.length).toBe(r128.stepFrames.length);
    const dur = 60 / 127 / 6 * 48000;
    // Every step fires within its enclosing render quantum of the ideal swung grid time.
    r96.stepFrames.forEach((frame, i) => {
      const expected = i * dur + (i % 2 ? .19 * .667 * dur : 0);
      expect(frame).toBeLessThanOrEqual(expected + 1);
      expect(frame + 96).toBeGreaterThanOrEqual(expected - 1);
    });
  });
  it('does not start a second clock in hosted SQ-4 mode', () => {
    const old = Object.getOwnPropertyDescriptor(globalThis, 'currentFrame');
    Object.defineProperty(globalThis, 'currentFrame', { value: 0, configurable: true });
    try {
      const h = boot(); h.send({ t: 'host', on: true });
      h.send({ t: 'arp', config: config() }); h.send({ t: 'play' }); h.render(1);
      expect(viz(h).gate).toBe(false);
      expect(h.sent.filter(m => m.t === 'step')).toHaveLength(0);
    } finally {
      if (old) Object.defineProperty(globalThis, 'currentFrame', old);
      else Reflect.deleteProperty(globalThis, 'currentFrame');
    }
  });
});
