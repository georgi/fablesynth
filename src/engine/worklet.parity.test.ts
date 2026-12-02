import { describe, it, expect } from 'vitest';
import { MOD_DESTS, dstTarget, PARAM_DEFS, PARAMS } from '../params';
import { makeWtProcessor } from './workletHarness';

// Verify the compiled WT-1 WASM parameter store (juce/source/dsp/Params.cpp)
// matches params.ts: parameter id list, curve/range metadata, and mod-matrix
// destination targets.

interface WtParamExports {
  memory: WebAssembly.Memory;
  wt_param_count(): number;
  wt_param_name(id: number): number;
  wt_param_curve(id: number): number; // 0 = lin, 1 = log, 2 = int
  wt_param_min(id: number): number;
  wt_param_max(id: number): number;
  wt_dst_count(): number;
  wt_dst_target(dst: number): number;
}

const SENTINELS: Record<number, string> = {
  [-1]: 'none',
  [-2]: 'pitch',
  [-3]: 'amp',
  [-4]: 'pan',
};
const CURVES = ['lin', 'log', 'int'] as const;

function readCString(mem: WebAssembly.Memory, ptr: number): string {
  const u8 = new Uint8Array(mem.buffer);
  let s = '';
  while (u8[ptr]) s += String.fromCharCode(u8[ptr++]);
  return s;
}

describe('WT-1 WASM param & mod-dest parity with params.ts', () => {
  const h = makeWtProcessor();
  const x = (h.proc as unknown as { x: WtParamExports }).x;
  const count = x.wt_param_count();
  const ids = Array.from({ length: count }, (_, i) => readCString(x.memory, x.wt_param_name(i)));

  it('contains every params.ts id (C++ also retains legacy seq.gate for host compatibility)', () => {
    const idSet = new Set(ids);
    for (const def of PARAM_DEFS) {
      expect(idSet.has(def.id), `WASM defines ${def.id}`).toBe(true);
    }
    const extra = ids.filter((id) => !PARAMS[id]);
    expect(extra).toEqual(['seq.gate']);
  });

  it('matches {curve, min, max} for every continuous parameter', () => {
    for (let i = 0; i < count; i++) {
      const id = ids[i];
      const def = PARAMS[id];
      if (!def) continue;
      if (def.curve) expect(CURVES[x.wt_param_curve(i)], `${id}.curve`).toBe(def.curve);
      if (def.min !== undefined) expect(x.wt_param_min(i), `${id}.min`).toBeCloseTo(def.min, 5);
      if (def.max !== undefined) expect(x.wt_param_max(i), `${id}.max`).toBeCloseTo(def.max, 5);
    }
  });

  it('maps every MOD_DESTS index to the same target as params.ts dstTarget()', () => {
    expect(x.wt_dst_count()).toBe(MOD_DESTS.length);
    for (let d = 0; d < MOD_DESTS.length; d++) {
      const raw = x.wt_dst_target(d);
      const actual = raw >= 0 ? ids[raw] : SENTINELS[raw];
      expect(actual, `dstTarget(${d}) (${MOD_DESTS[d]})`).toBe(dstTarget(d));
    }
  });

  it('boots without touching an unknown parameter', () => {
    const h2 = makeWtProcessor();
    h2.send({ t: 'init', params: { 'oscA.on': 1 } });
    h2.send({ t: 'p', k: 'not.a.param', v: 1 });
    expect(() => h2.render(1)).not.toThrow();
  });
});
