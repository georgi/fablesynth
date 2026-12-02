// SQ-4 master bus AudioWorklet host backed by WebAssembly
// (juce/source/seq/dsp/MasterBus.h via sq4-master.wasm).
// Self-contained ES module (no imports — loaded via audioWorklet.addModule).
// Preserves the full SQ-4 master protocol: params, gain, 5-channel side-chain
// key input, latency reporting, and live stereo WAV recording chunks.

const BLOCK = 128;

class MasterWasmProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.x = null;
    this.ids = new Map();
    this.queued = [];
    this.recording = false;
    this.recCap = 4096;
    this.recL = new Float32Array(this.recCap);
    this.recR = new Float32Array(this.recCap);
    this.recPos = 0;
    this.port.onmessage = (e) => this.onMsg(e.data);
  }

  boot(bytes) {
    const mod = bytes instanceof WebAssembly.Module ? bytes : new WebAssembly.Module(bytes);
    const inst = new WebAssembly.Instance(mod, {});
    const x = inst.exports;
    this.x = x;
    if (x._initialize) x._initialize();
    x.sqm_create();
    x.sqm_prepare(sampleRate);
    const buf = x.memory.buffer;
    this.bufL = new Float32Array(buf, x.sqm_buf_l(), BLOCK);
    this.bufR = new Float32Array(buf, x.sqm_buf_r(), BLOCK);
    this.keyIn = new Float32Array(buf, x.sqm_key_in(), BLOCK);
    this.ids.clear();
    const u8 = new Uint8Array(buf);
    const n = x.sqm_param_count();
    for (let i = 0; i < n; i++) {
      let ptr = x.sqm_param_name(i);
      let s = '';
      while (u8[ptr]) s += String.fromCharCode(u8[ptr++]);
      this.ids.set(s, i);
    }
    this.port.postMessage({ t: 'latency', n: x.sqm_latency() });
    if (this.queued.length) {
      const q = this.queued;
      this.queued = [];
      for (const m of q) this.onMsg(m);
    }
  }

  flushRecording() {
    if (this.recPos <= 0) return;
    const l = this.recL.slice(0, this.recPos);
    const r = this.recR.slice(0, this.recPos);
    this.recPos = 0;
    this.port.postMessage({ t: 'recChunk', l, r }, [l.buffer, r.buffer]);
  }

  onMsg(data) {
    if (!data) return;
    if (data.t === 'wasm') {
      if (!this.x && data.wasm) this.boot(data.wasm);
      return;
    }
    if (data.wasm && !this.x) this.boot(data.wasm);
    if (!this.x) {
      this.queued.push(data);
      return;
    }
    const x = this.x;
    if (data.t === 'params' && data.params) {
      for (const k in data.params) {
        const id = this.ids.get(k);
        const v = data.params[k];
        if (id !== undefined && Number.isFinite(v)) x.sqm_set_param(id, v);
      }
      x.sqm_commit_params();
    } else if (data.t === 'gain' && Number.isFinite(data.value)) {
      x.sqm_set_gain(Math.max(0, data.value));
    } else if (data.t === 'record') {
      if (data.on) {
        this.recPos = 0;
        this.recording = true;
      } else if (this.recording) {
        this.recording = false;
        this.flushRecording();
        this.port.postMessage({ t: 'recStop' });
      } else {
        this.port.postMessage({ t: 'recStop' });
      }
    }
  }

  process(inputs, outputs) {
    const input = inputs[0], output = outputs[0];
    if (!output || !output.length) return true;
    const left = output[0], right = output[1] ?? left;
    const total = left.length;
    const x = this.x;
    if (!x) {
      left.fill(0);
      if (right !== left) right.fill(0);
      return true;
    }
    const sourceL = input?.[0], sourceR = input?.[1] ?? sourceL;
    const keyCh = x.sqm_key_channel();
    const keySrc = keyCh >= 0 ? inputs[1]?.[keyCh] : null;

    let off = 0;
    while (off < total) {
      const run = Math.min(BLOCK, total - off);
      if (sourceL) {
        for (let i = 0; i < run; i++) {
          this.bufL[i] = sourceL[off + i] || 0;
          this.bufR[i] = (sourceR ? sourceR[off + i] : sourceL[off + i]) || 0;
        }
      } else {
        this.bufL.fill(0, 0, run);
        this.bufR.fill(0, 0, run);
      }
      if (keySrc) {
        for (let i = 0; i < run; i++) this.keyIn[i] = keySrc[off + i] || 0;
      }
      x.sqm_process(run, keySrc ? 1 : 0);
      left.set(this.bufL.subarray(0, run), off);
      if (right !== left) right.set(this.bufR.subarray(0, run), off);
      off += run;
    }

    if (this.recording) {
      let recOff = 0;
      while (recOff < total) {
        const take = Math.min(total - recOff, this.recCap - this.recPos);
        this.recL.set(left.subarray(recOff, recOff + take), this.recPos);
        this.recR.set(right.subarray(recOff, recOff + take), this.recPos);
        this.recPos += take;
        recOff += take;
        if (this.recPos >= this.recCap) this.flushRecording();
      }
    }
    return true;
  }
}

registerProcessor('fable-sq-master', MasterWasmProcessor);
