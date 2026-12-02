// src/drum/engine/workletHarness.ts — evaluate the DR-1 WASM AudioWorklet
// in-process so vitest can drive the compiled C++ DSP offline.
import WASM_SRC from './worklet-drum-wasm.js?raw';

const fsName = 'node:' + 'fs';
const { readFileSync } = (await import(/* @vite-ignore */ fsName)) as { readFileSync(path: URL): Uint8Array };
const dr1Bytes = (): ArrayBuffer => {
  const bytes = readFileSync(new URL('./wasm/dr1.wasm', import.meta.url));
  return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength) as ArrayBuffer;
};

export interface DrumHarness {
  proc: {
    port: { onmessage: ((e: { data: unknown }) => void) | null; postMessage(m: unknown): void };
    process(inputs: unknown[], outputs: Float32Array[][]): boolean;
  };
  sent: { t: string; [k: string]: unknown }[];
  send(msg: unknown): void;
  // Sum of every output bus, the mix a listener hears.
  render(blocks: number, blockSize?: number): { L: Float32Array; R: Float32Array };
  // One named bus, for routing and per-bus ceiling checks.
  renderBus(blocks: number, bus: number, blockSize?: number): { L: Float32Array; R: Float32Array };
  // Chain latency the worklet reports at construction.
  latency: number;
}

export const BUS_COUNT = 5;

export function makeDrumProcessor(sampleRate = 48000): DrumHarness {
  const clock = globalThis as unknown as { currentFrame?: number };
  if (clock.currentFrame === undefined) clock.currentFrame = 0;
  const sent: DrumHarness['sent'] = [];
  let Proc: new () => DrumHarness['proc'];
  class AWP {
    port = {
      onmessage: null as DrumHarness['proc']['port']['onmessage'],
      postMessage: (m: unknown) => { sent.push(m as DrumHarness['sent'][number]); },
    };
  }
  const register = (_name: string, cls: new () => DrumHarness['proc']) => { Proc = cls; };
  new Function('sampleRate', 'AudioWorkletProcessor', 'registerProcessor', WASM_SRC)(
    sampleRate, AWP, register,
  );
  const proc = new Proc!();
  const send = (msg: unknown) => proc.port.onmessage!({ data: msg });
  send({ t: 'wasm', wasm: dr1Bytes() });
  const renderBus = (blocks: number, bus: number, blockSize = 128) => {
    const L = new Float32Array(blocks * blockSize);
    const R = new Float32Array(blocks * blockSize);
    for (let b = 0; b < blocks; b++) {
      const outputs = Array.from({ length: BUS_COUNT }, () => [new Float32Array(blockSize), new Float32Array(blockSize)]);
      proc.process([], outputs);
      for (let o = 0; o < BUS_COUNT; o++) {
        if (bus >= 0 && o !== bus) continue;
        const [l, r] = outputs[o];
        for (let i = 0; i < blockSize; i++) {
          L[b * blockSize + i] += l[i];
          R[b * blockSize + i] += r[i];
        }
      }
      (globalThis as unknown as { currentFrame: number }).currentFrame += blockSize;
    }
    return { L, R };
  };
  const render = (blocks: number, blockSize = 128) => renderBus(blocks, -1, blockSize);
  const latency = (sent.find((m) => m.t === 'latency')?.n as number) ?? 0;
  return { proc, sent, send, render, renderBus, latency };
}
