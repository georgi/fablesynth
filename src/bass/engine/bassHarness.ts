// src/bass/engine/bassHarness.ts — evaluate the BL-1 WASM AudioWorklet
// in-process so vitest can drive the compiled C++ DSP offline.
import WASM_SRC from './worklet-bass-wasm.js?raw';

const fsName = 'node:' + 'fs';
const { readFileSync } = (await import(/* @vite-ignore */ fsName)) as { readFileSync(path: URL): Uint8Array };
const bl1Bytes = (): ArrayBuffer => {
  const bytes = readFileSync(new URL('./wasm/bl1.wasm', import.meta.url));
  return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength) as ArrayBuffer;
};

export interface BassHarness {
  proc: {
    port: { onmessage: ((e: { data: unknown }) => void) | null; postMessage(m: unknown): void };
    process(inputs: unknown[], outputs: Float32Array[][]): boolean;
  };
  sent: { t: string; [k: string]: unknown }[];
  send(msg: unknown): void;
  render(blocks: number): { L: Float32Array; R: Float32Array };
}

export function makeBassProcessor(sampleRate = 48000): BassHarness {
  const sent: BassHarness['sent'] = [];
  let Proc: new () => BassHarness['proc'];
  class AWP {
    port = {
      onmessage: null as BassHarness['proc']['port']['onmessage'],
      postMessage: (m: unknown) => { sent.push(m as BassHarness['sent'][number]); },
    };
  }
  const register = (_name: string, cls: new () => BassHarness['proc']) => { Proc = cls; };
  new Function('sampleRate', 'AudioWorkletProcessor', 'registerProcessor', WASM_SRC)(
    sampleRate, AWP, register,
  );
  const proc = new Proc!();
  const send = (msg: unknown) => proc.port.onmessage!({ data: msg });
  send({ t: 'wasm', wasm: bl1Bytes() });
  const render = (blocks: number) => {
    const L = new Float32Array(blocks * 128);
    const R = new Float32Array(blocks * 128);
    for (let b = 0; b < blocks; b++) {
      const l = new Float32Array(128), r = new Float32Array(128);
      proc.process([], [[l, r]]);
      L.set(l, b * 128); R.set(r, b * 128);
    }
    return { L, R };
  };
  return { proc, sent, send, render };
}
