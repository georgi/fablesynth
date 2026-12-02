// FableSynth BL-1 — AudioWorklet host for the C++ engine compiled to
// WebAssembly (juce/source/bass/wasm/bass_wasm.cpp). Self-contained (no
// imports): Vite loads worklets with ?url.
//
// In:  wasm init p tables pats chain play stop noteon noteoff panic arp scale
//      sequenceRhythm host tempo clip clipstop clipupdate auto
//      dynamics echo reverb
// Out: latency step viz clipstart clipstop pos dynamics echo reverb

const BLOCK = 128;
const STEPS = 16;
const AUTO_RES = 16;
// FxTelemetry::Field order (juce/source/dsp/FxTelemetry.h).
const T = {
  ottIn: 0, ottOut: 1, compIn: 2, compOut: 3, echoL: 4, echoR: 5, verbL: 6, verbR: 7,
  ottLow: 8, gainLow: 11, ottAuto: 14, compAuto: 15, reduction: 16, time: 17,
  driftL: 18, driftR: 19, correlation: 20,
};

function readSequenceRhythm(r) {
  if (!r || r.v !== 1 || typeof r.enabled !== 'boolean' || !['grid', 'fit'].includes(r.mode)
    || !Number.isInteger(r.steps) || r.steps < 1 || r.steps > 16
    || !Number.isInteger(r.rotation) || r.rotation < 0 || r.rotation >= r.steps
    || ![4, 8].includes(r.cycleBeats)) return null;
  return r;
}

class BassWasmProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.x = null;        // wasm exports once ready
    this.queue = [];
    this.ids = new Map(); // 'flt.cut' -> flat id, read from BassParams in wasm
    this.vizCount = 0;
    this.hosted = false;
    this.hostBpm = 120;
    this.hostSwing = 0;
    this.hostAnchor = 0;
    this.meter = { dynamics: false, echo: false, reverb: false };
    this.port.onmessage = (e) => this.onMsg(e.data);
  }

  boot(bytes) {
    // Synchronous compile: the bytes are small (~240 kB) and this runs once,
    // on a message, before any audio is rendered through the module.
    const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), {});
    const x = inst.exports;
    x._initialize();
    x.bl_create();
    x.bl_prepare(sampleRate);
    const mem = x.memory.buffer; // fixed size, never detaches
    this.u8 = new Uint8Array(mem);
    this.outL = new Float32Array(mem, x.bl_out_l(), BLOCK);
    this.outR = new Float32Array(mem, x.bl_out_r(), BLOCK);
    this.keyIn = new Float32Array(mem, x.bl_key_in(), BLOCK);
    this.tele = new Float32Array(mem, x.bl_telemetry_ptr(), x.bl_telemetry_count());
    this.compTrace = new Float32Array(mem, x.bl_comp_trace_ptr(), 4800);
    this.pats = new Uint8Array(mem, x.bl_patterns_ptr(), 4 * STEPS * 3);
    this.chainBuf = new Int32Array(mem, x.bl_chain_ptr(), 64);
    this.arpMax = x.bl_arp_max();
    this.arpNotes = new Int32Array(mem, x.bl_arp_notes_ptr(), this.arpMax);
    this.arpFlags = new Uint8Array(mem, x.bl_arp_flags_ptr(), 48);
    this.scaleBuf = new Int8Array(mem, x.bl_scale_ptr(), 64 * 12);
    this.clipCap = x.bl_clip_data_cap();
    this.clipBuf = new Uint8Array(mem, x.bl_clip_data_ptr(), this.clipCap);
    this.autoCap = x.bl_auto_table_cap();
    this.autoBuf = new Float32Array(mem, x.bl_auto_table_ptr(), this.autoCap);
    for (let i = 0, n = x.bl_param_count(); i < n; i++) this.ids.set(this.cstr(x.bl_param_name(i)), i);
    this.x = x;
    this.port.postMessage({ t: 'latency', n: x.bl_latency() });
    const q = this.queue; this.queue = [];
    for (const d of q) this.onMsg(d);
  }

  cstr(ptr) {
    let end = ptr;
    while (this.u8[end]) end++;
    let s = '';
    for (let i = ptr; i < end; i++) s += String.fromCharCode(this.u8[i]);
    return s;
  }

  setParam(k, v) {
    const id = this.ids.get(k);
    if (id !== undefined && Number.isFinite(v)) this.x.bl_set_param(id, v);
  }

  getParam(k) {
    const id = this.ids.get(k);
    return id !== undefined && this.x ? this.x.bl_get_param(id) : undefined;
  }

  isAutoHeld(k) {
    const id = this.ids.get(k);
    return id !== undefined && this.x ? this.x.bl_is_auto_held(id) !== 0 : false;
  }

  viz() {
    const x = this.x;
    if (!x) return { pos: -1, env: 0, fenv: 0, cut: -1, gate: false, semi: -100 };
    return { pos: x.bl_viz(0), env: x.bl_viz(1), fenv: x.bl_viz(2), cut: x.bl_viz(3), gate: x.bl_viz(4) > 0, semi: x.bl_viz(5) };
  }

  stageArp(a) {
    if (!a || !Array.isArray(a.notes) || a.notes.length < STEPS || a.notes.length > this.arpMax || a.notes.length % STEPS
      || !Array.isArray(a.hits) || !Array.isArray(a.accents) || !Number.isFinite(a.rate) || !Number.isFinite(a.gate)) {
      return { enabled: 0, rate: 0.25, gate: 0.65, len: 16 };
    }
    for (let i = 0; i < a.notes.length; i++) {
      const n = a.notes[i];
      this.arpNotes[i] = Number.isInteger(n) && n >= 0 && n <= 127 ? n : -1;
    }
    for (let i = 0; i < STEPS; i++) {
      this.arpFlags[i] = a.hits[i] ? 1 : 0;
      this.arpFlags[16 + i] = a.accents[i] ? 1 : 0;
      this.arpFlags[32 + i] = Array.isArray(a.slides) && a.slides[i] ? 1 : 0;
    }
    return {
      enabled: 1,
      rate: Math.max(0.125, Math.min(1, a.rate)),
      gate: Math.max(0.05, Math.min(0.95, a.gate)),
      len: a.notes.length,
    };
  }

  stageScale(m) {
    const ok = Array.isArray(m) && m.length > 0 && m.length <= 64
      && m.every((t) => Array.isArray(t) && t.length === 12 && t.every((v) => Number.isInteger(v) && v > -12 && v < 12));
    if (!ok) return 0;
    for (let i = 0; i < m.length; i++) this.scaleBuf.set(m[i], i * 12);
    return m.length;
  }

  stageRhythm(raw) {
    const r = readSequenceRhythm(raw);
    if (!r) return { enabled: 0, fit: 0, steps: 16, rot: 0, cycle: 4 };
    return { enabled: r.enabled ? 1 : 0, fit: r.mode === 'fit' ? 1 : 0, steps: r.steps | 0, rot: r.rotation | 0, cycle: r.cycleBeats | 0 };
  }

  stageClipBytes(data) {
    const src = data instanceof Uint8Array ? data : new Uint8Array(data);
    const n = Math.min(src.length, this.clipCap);
    this.clipBuf.set(src.subarray(0, n));
    return n;
  }

  onMsg(d) {
    if (d.t === 'dynamics' || d.t === 'echo' || d.t === 'reverb') {
      const was = this.meter[d.t];
      this.meter[d.t] = !!d.on;
      if (d.t === 'dynamics' && !was && this.meter.dynamics && this.x) this.x.bl_comp_trace_reset();
      return;
    }
    if (!this.x) {
      if ((d.t === 'wasm' || d.t === 'init') && d.wasm) {
        this.boot(d.wasm);
        if (d.t === 'wasm') return;
      } else {
        this.queue.push(d);
        return;
      }
    }
    const x = this.x;
    switch (d.t) {
      case 'wasm': break;
      case 'init':
        for (const k in d.params) this.setParam(k, d.params[k]);
        x.bl_snap_params(); // a patch load is not a glide
        break;
      case 'p': this.setParam(d.k, d.v); break;
      case 'tables':
        d.list.forEach((t, i) => {
          const ptr = x.bl_table_alloc(i, t.frames, t.mips, t.size);
          if (ptr) new Float32Array(x.memory.buffer, ptr, t.frames * t.mips * t.size).set(new Float32Array(t.buf));
        });
        x.bl_tables_commit(d.list.length);
        break;
      case 'pats': this.pats.set(new Uint8Array(d.data).subarray(0, this.pats.length)); x.bl_set_patterns(); break;
      case 'chain':
        if (Array.isArray(d.list) && d.list.length) {
          const n = Math.min(d.list.length, this.chainBuf.length);
          for (let i = 0; i < n; i++) this.chainBuf[i] = d.list[i] | 0;
          x.bl_set_chain(n);
        }
        break;
      case 'play': x.bl_play(); break;
      case 'stop': x.bl_stop(); break;
      case 'noteon': x.bl_key_on(d.semi | 0, Number.isFinite(d.vel) ? d.vel : 0.72); break;
      case 'noteoff': x.bl_key_off(d.semi | 0); break;
      case 'panic': x.bl_panic(d.preserveTransport ? 1 : 0); break;
      case 'arp': {
        if (d.config == null) { x.bl_set_arp(0, 0.25, 0.65, 16); break; }
        const a = this.stageArp(d.config);
        if (a.enabled) x.bl_set_arp(1, a.rate, a.gate, a.len);
        break;
      }
      case 'scale': x.bl_set_scale(this.stageScale(d.map)); break;
      case 'sequenceRhythm': {
        if (d.rhythm == null) { x.bl_set_rhythm(0, 0, 16, 0, 4); break; }
        const r = readSequenceRhythm(d.rhythm);
        if (r) x.bl_set_rhythm(r.enabled ? 1 : 0, r.mode === 'fit' ? 1 : 0, r.steps | 0, r.rotation | 0, r.cycleBeats | 0);
        break;
      }
      case 'host':
        this.hosted = !!d.on;
        x.bl_set_host_mode(this.hosted ? 1 : 0);
        break;
      case 'tempo':
        if (Number.isFinite(d.bpm)) this.hostBpm = d.bpm;
        if (Number.isFinite(d.swing)) this.hostSwing = d.swing;
        if (Number.isFinite(d.anchor)) this.hostAnchor = d.anchor;
        x.bl_host_tempo(this.hostBpm, this.hostSwing, this.hostAnchor);
        break;
      case 'clip': {
        const bytes = this.stageClipBytes(d.data);
        const a = this.stageArp(d.arp);
        const r = this.stageRhythm(d.sequenceRhythm);
        const sc = this.stageScale(d.scale);
        x.bl_host_clip(bytes, Math.max(1, d.bars | 0), +d.atFrame || 0,
          a.enabled, a.rate, a.gate, a.len,
          r.enabled, r.fit, r.steps, r.rot, r.cycle, sc);
        break;
      }
      case 'clipstop':
        x.bl_host_clip_stop(+d.atFrame || 0);
        break;
      case 'clipupdate': {
        const bytes = this.stageClipBytes(d.data);
        const a = this.stageArp(d.arp);
        const r = this.stageRhythm(d.sequenceRhythm);
        const sc = this.stageScale(d.scale);
        x.bl_host_clip_update(bytes, Math.max(1, d.bars | 0),
          a.enabled, a.rate, a.gate, a.len,
          r.enabled, r.fit, r.steps, r.rot, r.cycle, sc);
        break;
      }
      case 'auto': {
        x.bl_auto_clear();
        for (const l of Array.isArray(d.lanes) ? d.lanes : []) {
          const id = typeof l.k === 'string' ? this.ids.get(l.k) : undefined;
          const len = Math.max(1, l.len | 0);
          const count = len * AUTO_RES;
          const tbl = l.table instanceof Float32Array ? l.table : new Float32Array(l.table);
          if (id === undefined || tbl.length !== count || count > this.autoCap) continue;
          this.autoBuf.set(tbl);
          const isFx = l.k.startsWith('fx.') || l.k === 'master.volume' ? 1 : 0;
          x.bl_auto_add_lane(id, len, Math.max(0, +l.fit || 0) | 0, (+l.rot || 0) | 0, isFx);
        }
        x.bl_auto_commit();
        break;
      }
      default: break;
    }
  }

  process(inputs, outputs) {
    const out = outputs[0];
    const L = out[0];
    const x = this.x;
    if (!x) { for (const ch of out) ch.fill(0); return true; }
    const n = Math.min(L.length, BLOCK);
    const frame = typeof currentFrame === 'number' ? currentFrame : 0;

    let hasKey = 0;
    const keyCh = x.bl_key_channel();
    if (keyCh >= 0 && inputs[0]?.[keyCh]) {
      const src = inputs[0][keyCh];
      this.keyIn.set(src.length === n ? src : src.subarray(0, n));
      hasKey = 1;
    }

    x.bl_render(n, frame, hasKey);
    L.set(n === BLOCK ? this.outL : this.outL.subarray(0, n));
    if (out.length > 1) out[1].set(n === BLOCK ? this.outR : this.outR.subarray(0, n));
    else for (let i = 0; i < n; i++) L[i] = 0.5 * (L[i] + this.outR[i]);

    const nSteps = x.bl_step_events_take();
    for (let i = 0; i < nSteps; i++) {
      const f = x.bl_step_event_flags(i);
      this.port.postMessage({
        t: 'step',
        s: x.bl_step_event_step(i),
        pat: x.bl_step_event_pat(i),
        semi: x.bl_step_event_semi(i),
        acc: !!(f & 1),
        slide: !!(f & 2),
      });
    }

    if (this.hosted) {
      const nHost = x.bl_host_events_take();
      for (let i = 0; i < nHost; i++) {
        const et = x.bl_host_event_type(i);
        if (et === 0) this.port.postMessage({ t: 'clipstart', frame: x.bl_host_event_frame(i) });
        else if (et === 1) this.port.postMessage({ t: 'clipstop', frame: x.bl_host_event_frame(i) });
        else if (et === 2) this.port.postMessage({ t: 'pos', step: x.bl_host_event_step(i), bar: x.bl_host_event_bar(i) });
      }
    }

    if ((this.meter.dynamics || this.meter.echo || this.meter.reverb) && x.bl_telemetry_take()) this.postTelemetry();

    this.vizCount += n;
    if (this.vizCount >= 2048) {
      this.vizCount = 0;
      this.port.postMessage({
        t: 'viz', pos: x.bl_viz(0), env: x.bl_viz(1), fenv: x.bl_viz(2), cut: x.bl_viz(3),
        gate: x.bl_viz(4) > 0, semi: x.bl_viz(5),
      });
    }
    return true;
  }

  postTelemetry() {
    const v = this.tele;
    if (this.meter.reverb) this.port.postMessage({ t: 'reverb', left: v[T.verbL], right: v[T.verbR], correlation: v[T.correlation] });
    // The native meter does not measure the delay input; -90 dB marks it unknown.
    if (this.meter.echo) this.port.postMessage({ t: 'echo', input: -90, left: v[T.echoL], right: v[T.echoR], time: v[T.time], driftL: v[T.driftL], driftR: v[T.driftR] });
    if (this.meter.dynamics) {
      const nTrace = this.x.bl_comp_trace_take();
      const trace = nTrace > 0 ? this.compTrace.slice(0, nTrace) : new Float32Array(0);
      this.port.postMessage({ t: 'dynamics',
        ott: { input: v[T.ottIn], output: v[T.ottOut], levels: [v[T.ottLow], v[T.ottLow + 1], v[T.ottLow + 2]], gains: [v[T.gainLow], v[T.gainLow + 1], v[T.gainLow + 2]], makeup: v[T.ottAuto] },
        comp: { input: v[T.compIn], output: v[T.compOut], reduction: v[T.reduction], trace, makeup: v[T.compAuto] },
      });
    }
  }
}

registerProcessor('fable-bl', BassWasmProcessor);
