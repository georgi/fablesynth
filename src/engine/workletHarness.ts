// src/engine/workletHarness.ts — evaluate the WT-1 WASM AudioWorklet
// host in-process so vitest can drive the real C++ DSP offline.
import WT_WASM_SRC from './worklet-wt-wasm.js?raw';
import { generateTables } from './wavetables';
import { defaultParams, type ParamValues } from '../params';

const fsName = 'node:' + 'fs';
const { readFileSync } = (await import(/* @vite-ignore */ fsName)) as { readFileSync(path: URL): Uint8Array };
const WT_WASM_BYTES = (() => {
  const bytes = readFileSync(new URL('./wasm/wt1.wasm', import.meta.url));
  return bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength) as ArrayBuffer;
})();

export interface WtHarness {
  proc: {
    port: { onmessage: ((e: { data: unknown }) => void) | null; postMessage(m: unknown): void };
    process(inputs: unknown[], outputs: Float32Array[][]): boolean;
    getParam?(k: string): number | undefined;
    isAutoHeld?(k: string): boolean;
    viz?(): { a: number; b: number; n: number };
  };
  sent: { t: string; [k: string]: unknown }[];
  send(msg: unknown): void;
  /** Render `blocks` host blocks of `size` samples each (default 128). */
  render(blocks: number, size?: number): { L: Float32Array; R: Float32Array };
  /** Position the emulated AudioWorklet `currentFrame` clock (hosted transport tests). */
  setFrame(frame: number): void;
}

export function makeWtProcessor(sampleRate = 48000): WtHarness {
  const sent: WtHarness['sent'] = [];
  let Proc: new () => WtHarness['proc'];
  class AWP {
    port = {
      onmessage: null as WtHarness['proc']['port']['onmessage'],
      postMessage: (m: unknown) => { sent.push(m as WtHarness['sent'][number]); },
    };
  }
  const register = (_name: string, cls: new () => WtHarness['proc']) => { Proc = cls; };
  new Function('sampleRate', 'AudioWorkletProcessor', 'registerProcessor', WT_WASM_SRC)(
    sampleRate, AWP, register,
  );
  const proc = new Proc!();
  const send = (msg: unknown) => proc.port.onmessage!({ data: msg });
  let frame = 0;
  Object.defineProperty(globalThis, 'currentFrame', {
    configurable: true,
    get: () => frame,
    set: (f: number) => { frame = f; },
  });
  send({ t: 'wasm', wasm: WT_WASM_BYTES });
  let l = new Float32Array(128), r = new Float32Array(128);
  const render = (blocks: number, size = 128) => {
    if (l.length !== size) { l = new Float32Array(size); r = new Float32Array(size); }
    const L = new Float32Array(blocks * size);
    const R = new Float32Array(blocks * size);
    const out = [[l, r]];
    for (let b = 0; b < blocks; b++) {
      proc.process([], out);
      frame += size;
      L.set(l, b * size); R.set(r, b * size);
    }
    return { L, R };
  };
  return { proc, sent, send, render, setFrame: (f: number) => { frame = f; } };
}

const TABLES = generateTables();
const tableMsg = {
  t: 'tables',
  list: TABLES.map((t) => ({ frames: t.frames, mips: t.mips, size: t.size, buf: t.data.slice().buffer })),
};

export function bootWt(params: Partial<ParamValues> = {}, sampleRate = 48000): WtHarness {
  const h = makeWtProcessor(sampleRate);
  h.send({ t: 'init', params: { ...defaultParams(), ...params } });
  h.send(tableMsg);
  return h;
}
