import { describe, expect, it } from 'vitest';
import source from './master-worklet-wasm.js?raw';

const fsName = 'node:' + 'fs';
const { readFileSync } = (await import(/* @vite-ignore */ fsName)) as { readFileSync(path: URL): Uint8Array };
const MASTER_WASM = (() => {
  const bytes = readFileSync(new URL('./wasm/sq4-master.wasm', import.meta.url));
  return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength) as ArrayBuffer;
})();

interface MasterProcess {
  process(inputs: Float32Array[][], outputs: Float32Array[][]): boolean;
  port: { onmessage: ((event: { data: any }) => void) | null };
}

function boot(sampleRate = 48000): { proc: MasterProcess; sent: any[] } {
  const sent: any[] = [];
  let Processor!: new () => MasterProcess;
  class WorkletBase {
    port = {
      onmessage: null as ((event: { data: any }) => void) | null,
      postMessage: (message: any) => { sent.push(message); },
    };
  }
  new Function('sampleRate', 'AudioWorkletProcessor', 'registerProcessor', source)(
    sampleRate, WorkletBase, (_name: string, ctor: new () => MasterProcess) => { Processor = ctor; },
  );
  const proc = new Processor();
  proc.port.onmessage?.({ data: { t: 'wasm', wasm: MASTER_WASM } });
  return { proc, sent };
}

function send(proc: MasterProcess, data: any): void {
  proc.port.onmessage?.({ data });
}

function render(proc: MasterProcess, input: Float32Array, key?: Float32Array): Float32Array {
  const left = new Float32Array(input.length), right = new Float32Array(input.length);
  const inputs: Float32Array[][] = key
    ? [[input, input], [new Float32Array(input.length), new Float32Array(input.length), new Float32Array(input.length), new Float32Array(input.length), key]]
    : [[input, input]];
  proc.process(inputs, [[left, right]]);
  return left;
}

const inactiveStages = {
  'master.fx.eq.on': 0,
  'master.fx.ott.on': 0,
  'master.fx.comp.on': 0,
};

describe('SQ-4 master output ceiling (WASM)', () => {
  it('applies the selected limiter ceiling after the legacy output stage', () => {
    const { proc, sent } = boot();
    expect(sent.find((m) => m.t === 'latency')?.n).toBe(72);
    send(proc, {
      t: 'params',
      params: { ...inactiveStages, 'master.fx.limiter.on': 1, 'master.fx.limiter.ceiling': -12 },
    });
    render(proc, new Float32Array(2400));
    const impulse = new Float32Array(256);
    impulse[0] = 2;
    const out = render(proc, impulse);
    const peak = Math.max(...out.slice(0, 200).map(Math.abs));
    expect(peak).toBeLessThanOrEqual(Math.pow(10, -12 / 20) + 1e-5);
  });

  it('enforces the selected ceiling immediately when re-enabled', () => {
    const { proc } = boot();
    send(proc, {
      t: 'params',
      params: { ...inactiveStages, 'master.fx.limiter.on': 0, 'master.fx.limiter.ceiling': -12 },
    });
    render(proc, new Float32Array(2400));
    const impulse = new Float32Array([2]);
    render(proc, impulse);
    send(proc, { t: 'params', params: { 'master.fx.limiter.on': 1 } });
    const out = render(proc, new Float32Array(256));
    const peak = Math.max(...out.map(Math.abs));
    expect(peak).toBeLessThanOrEqual(Math.pow(10, -12 / 20) + 1e-5);
  });

  it('supports side-chain ducking from key channel 4 (KICK) and WAV recording chunks', () => {
    const { proc, sent } = boot();
    send(proc, {
      t: 'params',
      params: {
        'master.fx.eq.on': 0, 'master.fx.ott.on': 0,
        'master.fx.comp.on': 1, 'master.fx.comp.thr': -30, 'master.fx.comp.ratio': 10,
        'master.fx.comp.sc': 1, 'master.fx.comp.schp': 20,
        'master.fx.limiter.on': 0,
      },
    });
    const tone = Float32Array.from({ length: 4096 }, (_, i) => 0.1 * Math.sin(i * 0.08));
    const silentKey = new Float32Array(4096);
    const loudKey = Float32Array.from({ length: 4096 }, (_, i) => 0.8 * Math.sin(i * 0.03));
    const unkeyed = render(proc, tone, silentKey);
    const keyed = render(proc, tone, loudKey);
    const rms = (a: Float32Array) => Math.sqrt(a.slice(2048).reduce((s, v) => s + v * v, 0) / 2048);
    expect(rms(keyed)).toBeLessThan(rms(unkeyed) * 0.6);

    send(proc, { t: 'record', on: true });
    render(proc, new Float32Array(5000));
    send(proc, { t: 'record', on: false });
    const chunks = sent.filter((m) => m.t === 'recChunk');
    const totalFrames = chunks.reduce((s, c) => s + c.l.length, 0);
    expect(totalFrames).toBe(5000);
    expect(sent.some((m) => m.t === 'recStop')).toBe(true);
  });
});
