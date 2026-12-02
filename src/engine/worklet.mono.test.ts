import { describe, it, expect, beforeEach } from 'vitest';
import { bootWt, type WtHarness } from './workletHarness';
import { scaleMask, scaleRemap } from '../scales';

const g = globalThis as unknown as { currentFrame: number };
const peak = (x: Float32Array) => x.reduce((m, v) => Math.max(m, Math.abs(v)), 0);

interface VoiceState { index: number; gate: boolean; note: number; pitch: number; age: number; ampEnv: { state: number; level: number } }
const voices = (h: WtHarness): VoiceState[] => {
  const x = (h.proc as unknown as {
    x: {
      wt_voice_count(): number;
      wt_voice_gate(i: number): number;
      wt_voice_note(i: number): number;
      wt_voice_pitch(i: number): number;
      wt_voice_age(i: number): number;
      wt_voice_env_state(i: number): number;
      wt_voice_env_level(i: number): number;
    };
  }).x;
  const n = x.wt_voice_count();
  return Array.from({ length: n }, (_, index) => ({
    index,
    gate: !!x.wt_voice_gate(index),
    note: x.wt_voice_note(index),
    pitch: x.wt_voice_pitch(index),
    age: x.wt_voice_age(index),
    ampEnv: { state: x.wt_voice_env_state(index), level: x.wt_voice_env_level(index) },
  }));
};
const gated = (h: WtHarness) => voices(h).filter((v) => v.gate);

describe('harness smoke', () => {
  beforeEach(() => { g.currentFrame = 0; });

  it('renders audio for a live note-on and releases on note-off', () => {
    const h = bootWt();
    expect(peak(h.render(4).L)).toBe(0);
    h.send({ t: 'on', n: 60, v: 1 });
    expect(peak(h.render(20).L)).toBeGreaterThan(0.001);
    h.send({ t: 'off', n: 60 });
    h.render(400); // default env1.r is short; let the tail die
    expect(gated(h)).toHaveLength(0);
  });
});

describe('mono mode', () => {
  beforeEach(() => { g.currentFrame = 0; });

  it('poly default: two held notes gate two voices', () => {
    const h = bootWt();
    h.send({ t: 'on', n: 60, v: 1 });
    h.send({ t: 'on', n: 64, v: 1 });
    h.render(4);
    expect(gated(h)).toHaveLength(2);
  });

  it('legato note-on retunes the sounding voice without retrigger', () => {
    const h = bootWt({ 'master.mono': 1 });
    h.send({ t: 'on', n: 60, v: 1 });
    h.render(8);
    const v0 = gated(h)[0];
    const age = v0.age;
    h.send({ t: 'on', n: 67, v: 1 });
    h.render(4);
    const gs = gated(h);
    expect(gs).toHaveLength(1);
    expect(gs[0].index).toBe(v0.index);
    expect(gs[0].note).toBe(67);
    expect(gs[0].age).toBe(age); // Voice.noteOn not called => envelopes untouched
  });

  it('legato glides: pitch approaches the new note over blocks', () => {
    const h = bootWt({ 'master.mono': 1, 'master.glide': 0.3 });
    h.send({ t: 'on', n: 48, v: 1 });
    h.render(8);
    h.send({ t: 'on', n: 72, v: 1 });
    h.render(2);
    const v = gated(h)[0];
    expect(v.pitch).toBeGreaterThan(48);
    expect(v.pitch).toBeLessThan(72);
    h.render(2000);
    expect(gated(h)[0].pitch).toBeCloseTo(72, 1);
  });

  it('releasing the top note glides back to the held note without retrigger', () => {
    const h = bootWt({ 'master.mono': 1 });
    h.send({ t: 'on', n: 60, v: 1 });
    h.render(4);
    const age = gated(h)[0].age;
    h.send({ t: 'on', n: 67, v: 1 });
    h.render(4);
    h.send({ t: 'off', n: 67 });
    h.render(4);
    const gs = gated(h);
    expect(gs).toHaveLength(1);
    expect(gs[0].note).toBe(60);
    expect(gs[0].age).toBe(age);
  });

  it('releasing the last held note releases the voice', () => {
    const h = bootWt({ 'master.mono': 1 });
    h.send({ t: 'on', n: 60, v: 1 });
    h.send({ t: 'on', n: 67, v: 1 });
    h.send({ t: 'off', n: 67 });
    h.send({ t: 'off', n: 60 });
    h.render(4);
    expect(gated(h)).toHaveLength(0);
  });

  it('first mono note-on after a poly->mono flip collapses extra gated voices', () => {
    const h = bootWt();
    h.send({ t: 'on', n: 60, v: 1 });
    h.send({ t: 'on', n: 64, v: 1 });
    h.send({ t: 'on', n: 67, v: 1 });
    h.render(4);
    expect(gated(h)).toHaveLength(3);
    h.send({ t: 'p', k: 'master.mono', v: 1 });
    h.send({ t: 'on', n: 72, v: 1 });
    h.render(4);
    const gs = gated(h);
    expect(gs).toHaveLength(1);
    expect(gs[0].note).toBe(72);
  });
});

describe('mono + hosted clip chords', () => {
  function playChordStep(h: WtHarness) {
    g.currentFrame = 0;
    h.send({ t: 'host', on: 1 });
    h.send({ t: 'tempo', bpm: 120, swing: 0, anchor: 0 });
    const data = new Uint8Array(16 * 8 * 3);
    const set = (step: number, lane: number, semi: number) => {
      const o = (step * 8 + lane) * 3;
      data[o] = 1 | (4 << 2); // on, duration 4 steps
      data[o + 1] = semi;
      data[o + 2] = 1; // oct 0
    };
    set(0, 0, 0); // root (48)
    set(0, 1, 7); // fifth (55)
    h.send({ t: 'clip', data: data.buffer, bars: 1, atFrame: 0 });
    for (let b = 0; b < 4; b++) h.render(1); // render() advances currentFrame per block
  }

  it('poly: a two-lane chord step gates two voices', () => {
    const h = bootWt();
    playChordStep(h);
    expect(gated(h).map((v) => v.note).sort()).toEqual([48, 55]);
  });

  it('mono: the chord collapses to the first active lane', () => {
    const h = bootWt({ 'master.mono': 1 });
    playChordStep(h);
    const gs = gated(h);
    expect(gs).toHaveLength(1);
    expect(gs[0].note).toBe(48);
  });
});

describe('held stack survives mono<->poly flips', () => {
  beforeEach(() => { g.currentFrame = 0; });

  it('a key released while in poly must not linger in the held stack for a later mono note-off', () => {
    const h = bootWt({ 'master.mono': 1 });
    h.send({ t: 'on', n: 57, v: 1 });      // mono: held=[57]
    h.render(4);
    h.send({ t: 'p', k: 'master.mono', v: 0 }); // flip poly
    h.send({ t: 'off', n: 57 });           // poly off: must drain held too
    h.render(4);
    h.send({ t: 'p', k: 'master.mono', v: 1 }); // flip back to mono
    h.send({ t: 'on', n: 64, v: 1 });      // from silence
    h.render(4);
    h.send({ t: 'off', n: 64 });           // no keys held anywhere
    h.render(200);
    expect(gated(h)).toHaveLength(0);      // stuck note if held=[57] leaked
  });
});

describe('mono without legato (Serum MONO)', () => {
  beforeEach(() => { g.currentFrame = 0; });

  it('a new note retriggers the envelope of the single mono voice', () => {
    const h = bootWt({ 'master.mono': 1, 'master.legato': 0, 'env1.a': 0.01, 'env1.d': 0.05, 'env1.s': 0.5 });
    h.send({ t: 'on', n: 60, v: 1 });
    h.render(200); // 533 ms: past the attack, in sustain
    h.send({ t: 'on', n: 64, v: 1 });
    h.render(1);
    expect(gated(h)).toHaveLength(1);
    expect(gated(h)[0]!.note).toBe(64);
    expect(gated(h)[0]!.ampEnv.state).toBe(1);
  });

  it('releasing the top note retriggers on the held note', () => {
    const h = bootWt({ 'master.mono': 1, 'master.legato': 0, 'env1.a': 0.001, 'env1.d': 0.05, 'env1.s': 0.5 });
    h.send({ t: 'on', n: 60, v: 1 });
    h.send({ t: 'on', n: 64, v: 1 });
    h.render(100); // settled at sustain
    h.send({ t: 'off', n: 64 });
    h.render(1);
    const v = gated(h)[0]!;
    expect(v.note).toBe(60);
    expect(v.ampEnv.state).not.toBe(3); // attack/decay again, not sustain
  });

  it('legato stays the default: no retrigger', () => {
    const h = bootWt({ 'master.mono': 1, 'env1.a': 0.001, 'env1.s': 0.5, 'env1.d': 0.05 });
    h.send({ t: 'on', n: 60, v: 1 });
    h.render(100);
    h.send({ t: 'on', n: 64, v: 1 });
    h.render(1);
    expect(gated(h)[0]!.ampEnv.state).toBe(3);
  });
});

describe('hosted clip scale mode', () => {
  const clip = (semis: number[]) => {
    const data = new Uint8Array(16 * 8 * 3);
    semis.forEach((semi, step) => { const o = step * 8 * 3; data[o] = 1 | (1 << 2); data[o + 1] = semi; data[o + 2] = 1; });
    return data;
  };
  const play = (scale?: number[][]) => {
    g.currentFrame = 0;
    const h = bootWt();
    h.send({ t: 'host', on: 1 });
    h.send({ t: 'tempo', bpm: 120, swing: 0, anchor: 0 });
    h.send({ t: 'clip', data: clip([6, 6]).buffer, bars: 1, atFrame: 0, scale });
    h.render(4);
    const first = gated(h).map(v => v.note);
    h.render(47); // 6000-frame steps: step 1 fires inside this span
    return [first, gated(h).map(v => v.note)];
  };
  it('plays written notes unchanged without a map', () => {
    expect(play()).toEqual([[54], [54]]);
  });
  it('snaps notes to the scale the map holds at each sixteenth', () => {
    const cMajor = scaleRemap(scaleMask(0, 'major'));
    const gMajor = scaleRemap(scaleMask(7, 'major'));
    expect(play([cMajor])).toEqual([[53], [53]]); // F♯ → F
    expect(play([cMajor, gMajor])).toEqual([[53], [54]]); // the second sixteenth allows F♯
  });
});
