import { describe, expect, it } from 'vitest';
import { encodeStereoWav24, recordingFilename } from './wavEncode';

describe('SQ-4 WAV recording encoder', () => {
  it('encodes valid 24-bit stereo PCM WAV headers and sample data', () => {
    const l = new Float32Array([0, 0.5, -0.5, 1.0, -1.0, Number.NaN]);
    const r = new Float32Array([0.25, -0.25, 0.75, -0.75, 0, Number.POSITIVE_INFINITY]);
    const wav = encodeStereoWav24([l.subarray(0, 3), l.subarray(3)], [r.subarray(0, 3), r.subarray(3)], 48000);
    const view = new DataView(wav.buffer);
    const tag = (off: number) => String.fromCharCode(wav[off], wav[off + 1], wav[off + 2], wav[off + 3]);

    expect(tag(0)).toBe('RIFF');
    expect(tag(8)).toBe('WAVE');
    expect(tag(12)).toBe('fmt ');
    expect(tag(36)).toBe('data');
    expect(view.getUint16(20, true)).toBe(1); // PCM
    expect(view.getUint16(22, true)).toBe(2); // stereo
    expect(view.getUint32(24, true)).toBe(48000);
    expect(view.getUint16(34, true)).toBe(24);
    expect(view.getUint32(40, true)).toBe(6 * 2 * 3);
    expect(wav.byteLength).toBe(44 + 6 * 6);

    const readSample24 = (frame: number, ch: number) => {
      const p = 44 + frame * 6 + ch * 3;
      let v = wav[p] | (wav[p + 1] << 8) | (wav[p + 2] << 16);
      if (v & 0x800000) v |= ~0xffffff;
      return v / 8388607;
    };
    expect(readSample24(1, 0)).toBeCloseTo(0.5, 5);
    expect(readSample24(2, 1)).toBeCloseTo(0.75, 5);
    expect(readSample24(5, 0)).toBe(0); // NaN clamped to 0
    expect(readSample24(5, 1)).toBe(0); // Inf clamped to 0
  });

  it('builds a clean timestamped WAV filename from the session name', () => {
    const fixed = new Date(2026, 11, 1, 23, 55, 7);
    expect(recordingFilename('TIDAL MEMORY', fixed)).toBe('TIDAL_MEMORY_2026-12-01_23-55-07.wav');
    expect(recordingFilename('   !!!   ', fixed)).toBe('SQ-4_Jam_2026-12-01_23-55-07.wav');
  });
});
