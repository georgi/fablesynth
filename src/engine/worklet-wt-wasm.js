// WT-1 AudioWorklet host backed by WebAssembly (juce/source/dsp via wt1.wasm).
// Self-contained ES module (no imports — loaded via audioWorklet.addModule).
// Mirrors the full message protocol of the retired worklet.js: params, bulk
// and incremental wavetables, MIDI notes/bend/sustain/panic, standalone
// sequencer/arp/comp/scale/POLY/seqauto, SQ-4 hosted clips/automation,
// side-chain key input, viz, live mod telemetry, and dynamics/echo/reverb metering.

const BLOCK = 128;

function isFxParam(k) {
  return k.startsWith('fx.') || k === 'master.volume';
}

function readRhythm(r) {
  if (r == null) return [0, 0, 16, 0, 4];
  if (typeof r !== 'object' || r.v !== 1 || typeof r.enabled !== 'boolean'
    || (r.mode !== 'grid' && r.mode !== 'fit')
    || !Number.isInteger(r.steps) || r.steps < 1 || r.steps > 16
    || !Number.isInteger(r.rotation) || r.rotation < 0 || r.rotation >= r.steps
    || (r.cycleBeats !== 4 && r.cycleBeats !== 8)) return null;
  return [r.enabled ? 1 : 0, r.mode === 'fit' ? 1 : 0, r.steps, r.rotation, r.cycleBeats];
}

class FableWtWasmProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.x = null;
    this.memBuf = null;
    this.pid = new Map();
    this.hosted = false;
    this.vizCount = 0;
    this.modIdleSent = true;
    this.lastTelemetrySerial = 0;
    this.meterDynamics = false;
    this.meterEcho = false;
    this.meterReverb = false;
    this.queued = [];
    this.port.onmessage = (e) => this.onMsg(e.data);
  }

  boot(bytes) {
    const mod = bytes instanceof WebAssembly.Module ? bytes : new WebAssembly.Module(bytes);
    const inst = new WebAssembly.Instance(mod, {
      env: { emscripten_notify_memory_growth: () => {} },
    });
    const x = inst.exports;
    this.x = x;
    if (x._initialize) x._initialize();
    x.wt_create();
    x.wt_prepare(sampleRate);
    this.bindViews();
    this.pid.clear();
    const u8 = new Uint8Array(x.memory.buffer);
    const n = x.wt_param_count();
    for (let i = 0; i < n; i++) {
      let ptr = x.wt_param_name(i);
      let s = '';
      while (u8[ptr]) s += String.fromCharCode(u8[ptr++]);
      this.pid.set(s, i);
    }
    this.lastTelemetrySerial = x.wt_telemetry_serial();
    this.port.postMessage({ t: 'latency', n: x.wt_latency() });
    if (this.queued.length) {
      const q = this.queued;
      this.queued = [];
      for (const m of q) this.onMsg(m);
    }
  }

  bindViews() {
    const x = this.x;
    if (!x) return;
    const buf = x.memory.buffer;
    if (this.memBuf === buf) return;
    this.memBuf = buf;
    this.outL = new Float32Array(buf, x.wt_out_l(), BLOCK);
    this.outR = new Float32Array(buf, x.wt_out_r(), BLOCK);
    this.keyIn = new Float32Array(buf, x.wt_key_in(), BLOCK);
    this.patterns = new Uint8Array(buf, x.wt_patterns_ptr(), x.wt_patterns_len());
    this.chain = new Int32Array(buf, x.wt_chain_ptr(), x.wt_chain_cap());
    this.arpNotes = new Int32Array(buf, x.wt_arp_notes_ptr(), x.wt_arp_max_cycle());
    this.arpFlags = new Uint8Array(buf, x.wt_arp_flags_ptr(), 48);
    this.arpStack = new Uint8Array(buf, x.wt_arp_stack_ptr(), x.wt_arp_max_cycle() * x.wt_arp_max_comp_notes());
    this.arpStackCount = new Uint8Array(buf, x.wt_arp_stack_count_ptr(), x.wt_arp_max_cycle());
    this.arpLens = new Uint8Array(buf, x.wt_arp_lens_ptr(), x.wt_arp_max_cycle());
    this.scaleTable = new Int8Array(buf, x.wt_scale_ptr(), 64 * 12);
    this.clipData = new Uint8Array(buf, x.wt_clip_data_ptr(), x.wt_clip_data_cap());
    this.autoTable = new Float32Array(buf, x.wt_auto_table_ptr(), x.wt_auto_table_cap());
    this.modViz = new Float32Array(buf, x.wt_mod_ptr(), x.wt_dst_count());
    this.telemetry = new Float32Array(buf, x.wt_telemetry_ptr(), 21);
    this.compTrace = new Float32Array(buf, x.wt_comp_trace_ptr(), 4800);
  }

  stageArp(a) {
    const x = this.x;
    const maxCycle = x.wt_arp_max_cycle();
    const maxComp = x.wt_arp_max_comp_notes();
    if (!a || !Array.isArray(a.notes) || a.notes.length < 16 || a.notes.length > maxCycle || a.notes.length % 16 ||
        !Array.isArray(a.hits) || !Array.isArray(a.accents) ||
        !Number.isFinite(a.rate) || !Number.isFinite(a.gate)) {
      return [0, 0.25, 0.65, 16, 0, 0];
    }
    this.bindViews();
    const len = a.notes.length;
    for (let i = 0; i < len; i++) {
      const n = a.notes[i];
      this.arpNotes[i] = Number.isInteger(n) && n >= 0 && n <= 127 ? n : -1;
    }
    this.arpFlags.fill(0);
    for (let i = 0; i < 16; i++) {
      this.arpFlags[i] = a.hits[i] ? 1 : 0;
      this.arpFlags[16 + i] = a.accents[i] ? 1 : 0;
      this.arpFlags[32 + i] = a.slides?.[i] ? 1 : 0;
    }
    let comp = 0, strum = 0;
    if (Array.isArray(a.stack) && Array.isArray(a.lens) && a.stack.length === len && a.lens.length === len) {
      comp = 1;
      strum = Number.isFinite(a.strum) ? Math.max(0, Math.min(60, Math.round(a.strum))) : 0;
      for (let s = 0; s < len; s++) {
        const raw = Array.isArray(a.stack[s]) ? a.stack[s] : [];
        let cnt = 0;
        for (let k = 0; k < raw.length && cnt < maxComp; k++) {
          const n = raw[k];
          if (Number.isInteger(n) && n >= 0 && n <= 127) {
            this.arpStack[s * maxComp + cnt++] = n;
          }
        }
        this.arpStackCount[s] = cnt;
        const l = a.lens[s];
        this.arpLens[s] = Number.isInteger(l) && l >= 0 && l <= len ? l : 1;
      }
    }
    return [1, Math.max(0.125, Math.min(1, a.rate)), Math.max(0.05, Math.min(0.95, a.gate)), len, comp, strum];
  }

  stageScale(map) {
    if (!Array.isArray(map) || !map.length || map.length > 64) return 0;
    const ok = map.every(t => Array.isArray(t) && t.length === 12 && t.every(v => Number.isInteger(v) && v > -12 && v < 12));
    if (!ok) return 0;
    this.bindViews();
    for (let i = 0; i < map.length; i++) {
      for (let k = 0; k < 12; k++) this.scaleTable[i * 12 + k] = map[i][k];
    }
    return map.length;
  }

  stageAutoLanes(lanes) {
    const x = this.x;
    this.bindViews();
    x.wt_auto_clear();
    if (!Array.isArray(lanes)) return;
    const cap = this.autoTable.length;
    for (const l of lanes) {
      const id = this.pid.get(l.k);
      const len = Math.max(1, l.len | 0);
      if (id === undefined || !l.table || l.table.length !== len * 16 || l.table.length > cap) continue;
      this.autoTable.set(l.table, 0);
      x.wt_auto_add_lane(id, len, Math.max(0, +l.fit || 0), (l.rot | 0), isFxParam(l.k) ? 1 : 0);
    }
  }

  uploadTable(slot, frames, mips, size, buf) {
    const x = this.x;
    const src = buf instanceof Float32Array ? buf : new Float32Array(buf);
    const ptr = x.wt_table_alloc(slot, frames, mips, size);
    if (!ptr) return;
    this.bindViews();
    const expected = frames * mips * size;
    const dst = new Float32Array(x.memory.buffer, ptr, expected);
    dst.set(src.length === expected ? src : src.subarray(0, expected));
  }

  getParam(k) {
    if (!this.x) return undefined;
    const id = this.pid.get(k);
    return id === undefined ? undefined : this.x.wt_get_param(id);
  }

  isAutoHeld(k) {
    if (!this.x) return false;
    const id = this.pid.get(k);
    return id !== undefined && !!this.x.wt_is_auto_held(id);
  }

  viz() {
    if (!this.x) return { a: -1, b: -1, n: 0 };
    return { a: this.x.wt_viz_a(), b: this.x.wt_viz_b(), n: this.x.wt_viz_active() };
  }

  onMsg(d) {
    if (!d) return;
    if (d.t === 'wasm') {
      if (!this.x && d.wasm) this.boot(d.wasm);
      return;
    }
    if (d.t === 'init' && d.wasm && !this.x) {
      this.boot(d.wasm);
    }
    if (!this.x) {
      this.queued.push(d);
      return;
    }
    const x = this.x;
    switch (d.t) {
      case 'reverb':
        this.meterReverb = !!d.on;
        break;
      case 'echo':
        this.meterEcho = !!d.on;
        break;
      case 'dynamics':
        this.meterDynamics = !!d.on;
        if (this.meterDynamics) x.wt_comp_trace_reset();
        break;
      case 'init':
        if (d.params) {
          for (const k in d.params) {
            const id = this.pid.get(k);
            const v = d.params[k];
            if (id !== undefined && Number.isFinite(v)) x.wt_set_param_raw(id, v);
          }
          x.wt_init_commit();
        }
        this.port.postMessage({ t: 'latency', n: x.wt_latency() });
        break;
      case 'p': {
        const id = this.pid.get(d.k);
        if (id !== undefined && Number.isFinite(d.v)) x.wt_set_param(id, d.v);
        break;
      }
      case 'tables': {
        const list = Array.isArray(d.list) ? d.list : [];
        x.wt_table_count(list.length);
        for (let i = 0; i < list.length; i++) {
          const t = list[i];
          if (t) this.uploadTable(i, t.frames, t.mips, t.size, t.buf);
        }
        x.wt_table_commit();
        this.bindViews();
        break;
      }
      case 'table': {
        const i = d.i | 0;
        if (i >= 0 && i < 256) {
          this.uploadTable(i, d.frames, d.mips, d.size, d.buf);
          x.wt_table_commit();
          this.bindViews();
        }
        break;
      }
      case 'tablecount':
        x.wt_table_count(Math.max(0, Math.min(256, d.n | 0)));
        this.bindViews();
        break;
      case 'on': x.wt_note_on(d.n | 0, +d.v || 0); break;
      case 'off': x.wt_note_off(d.n | 0); break;
      case 'bend': x.wt_pitch_bend(+d.s || 0); break;
      case 'sustain': x.wt_sustain(d.down ? 1 : 0); break;
      case 'bpm': x.wt_bpm(+d.v || 120); break;
      case 'pats': {
        this.bindViews();
        const src = d.data instanceof Uint8Array ? d.data : new Uint8Array(d.data);
        const len = Math.min(src.length, this.patterns.length);
        this.patterns.set(src.subarray(0, len), 0);
        x.wt_patterns_commit();
        break;
      }
      case 'chain':
        if (Array.isArray(d.list) && d.list.length) {
          this.bindViews();
          const len = Math.min(d.list.length, this.chain.length);
          for (let i = 0; i < len; i++) this.chain[i] = d.list[i] | 0;
          x.wt_chain_commit(len);
        }
        break;
      case 'arp': {
        if (this.hosted) break;
        const [en, rate, gate, len, comp, strum] = this.stageArp(d.config);
        x.wt_set_arp(en, rate, gate, len, comp, strum);
        break;
      }
      case 'scale':
        x.wt_set_scale(this.stageScale(d.map));
        break;
      case 'sequenceRhythm': {
        if (this.hosted) break;
        const r = readRhythm(d.rhythm);
        if (!r) break;
        x.wt_set_rhythm(r[0], r[1], r[2], r[3], r[4]);
        break;
      }
      case 'play':
        if (this.hosted) break;
        x.wt_seq_play();
        this.port.postMessage({ t: 'anchor', frame: currentFrame });
        break;
      case 'stop':
        x.wt_seq_stop();
        break;
      case 'panic':
        x.wt_panic(d.preserveTransport ? 1 : 0);
        this.lastTelemetrySerial = x.wt_telemetry_serial();
        break;
      case 'host':
        this.hosted = !!d.on;
        x.wt_set_host_mode(this.hosted ? 1 : 0);
        this.bindViews();
        break;
      case 'tempo':
        x.wt_host_tempo(
          Number.isFinite(d.bpm) ? d.bpm : 120,
          Number.isFinite(d.swing) ? d.swing : 0,
          Number.isFinite(d.anchor) ? d.anchor : 0,
        );
        break;
      case 'clip': {
        this.bindViews();
        const src = d.data instanceof Uint8Array ? d.data : new Uint8Array(d.data);
        const bytes = Math.min(src.length, this.clipData.length);
        this.clipData.set(src.subarray(0, bytes), 0);
        const [aEn, aRate, aGate, aLen, aComp, aStrum] = this.stageArp(d.arp);
        const [rEn, rFit, rSteps, rRot, rCycle] = readRhythm(d.sequenceRhythm) ?? [0, 0, 16, 0, 4];
        const scaleLen = this.stageScale(d.scale);
        x.wt_host_clip(bytes, Math.max(1, d.bars | 0), +d.atFrame || 0,
          aEn, aRate, aGate, aLen, aComp, aStrum,
          rEn, rFit, rSteps, rRot, rCycle, scaleLen);
        break;
      }
      case 'clipstop':
        x.wt_host_clip_stop(+d.atFrame || 0);
        break;
      case 'clipupdate': {
        this.bindViews();
        const src = d.data instanceof Uint8Array ? d.data : new Uint8Array(d.data);
        const bytes = Math.min(src.length, this.clipData.length);
        this.clipData.set(src.subarray(0, bytes), 0);
        const [aEn, aRate, aGate, aLen, aComp, aStrum] = this.stageArp(d.arp);
        const [rEn, rFit, rSteps, rRot, rCycle] = readRhythm(d.sequenceRhythm) ?? [0, 0, 16, 0, 4];
        const scaleLen = this.stageScale(d.scale);
        x.wt_host_clip_update(bytes, Math.max(1, d.bars | 0),
          aEn, aRate, aGate, aLen, aComp, aStrum,
          rEn, rFit, rSteps, rRot, rCycle, scaleLen);
        break;
      }
      case 'seqauto':
        this.stageAutoLanes(d.lanes);
        x.wt_set_seq_auto();
        break;
      case 'auto':
        this.stageAutoLanes(d.lanes);
        x.wt_host_auto_commit();
        break;
    }
  }

  emitTelemetry() {
    const x = this.x;
    const serial = x.wt_telemetry_serial();
    if (serial === this.lastTelemetrySerial) return;
    this.lastTelemetrySerial = serial;
    const t = this.telemetry;
    if (this.meterReverb) {
      this.port.postMessage({ t: 'reverb', left: t[6], right: t[7], correlation: t[20] });
    }
    if (this.meterEcho) {
      this.port.postMessage({
        t: 'echo', input: t[3], left: t[4], right: t[5],
        time: t[17], driftL: t[18], driftR: t[19],
      });
    }
    if (this.meterDynamics) {
      const ottActive = !!x.wt_ott_active();
      const compActive = !!x.wt_comp_active();
      const traceLen = x.wt_comp_trace_take();
      const trace = this.compTrace.slice(0, traceLen);
      this.port.postMessage({
        t: 'dynamics',
        ott: {
          input: t[0], output: t[1],
          levels: ottActive ? [t[8], t[9], t[10]] : [-90, -90, -90],
          gains: ottActive ? [t[11], t[12], t[13]] : [0, 0, 0],
          makeup: ottActive ? t[14] : 0,
        },
        comp: {
          input: t[2], output: t[3],
          reduction: compActive ? t[16] : 0,
          trace,
          makeup: compActive ? t[15] : 0,
        },
      });
    }
  }

  process(inputs, outputs) {
    const out = outputs[0];
    if (!out || !out.length) return true;
    const L = out[0];
    const R = out.length > 1 ? out[1] : null;
    const x = this.x;
    if (!x) {
      L.fill(0);
      if (R) R.fill(0);
      return true;
    }
    this.bindViews();
    const total = L.length;
    const keyBus = inputs[0];
    const keyCh = keyBus && keyBus.length ? x.wt_key_channel() : -1;
    const keySrc = keyCh >= 0 && keyBus[keyCh] ? keyBus[keyCh] : null;

    let off = 0;
    while (off < total) {
      const run = Math.min(BLOCK, total - off);
      if (keySrc) {
        this.keyIn.set(keySrc.subarray(off, off + run), 0);
      }
      x.wt_render(run, currentFrame + off, keySrc ? 1 : 0);
      L.set(this.outL.subarray(0, run), off);
      if (R) R.set(this.outR.subarray(0, run), off);

      const hc = x.wt_host_events_count();
      for (let i = 0; i < hc; i++) {
        const type = x.wt_host_event_type(i);
        if (type === 0) this.port.postMessage({ t: 'clipstart', frame: x.wt_host_event_frame(i) });
        else if (type === 1) this.port.postMessage({ t: 'clipstop', frame: x.wt_host_event_frame(i) });
        else if (type === 2) this.port.postMessage({ t: 'pos', step: x.wt_host_event_step(i), bar: x.wt_host_event_bar(i) });
      }
      const sc = x.wt_step_events_count();
      for (let i = 0; i < sc; i++) {
        this.port.postMessage({ t: 'step', s: x.wt_step_event_step(i), pat: x.wt_step_event_pat(i) });
      }

      this.vizCount += run;
      if (this.vizCount >= 2048) {
        this.vizCount = 0;
        this.port.postMessage({
          t: 'viz',
          a: x.wt_viz_a(),
          b: x.wt_viz_b(),
          n: x.wt_viz_active(),
        });
        if (x.wt_mod_any()) {
          this.port.postMessage({ t: 'mod', d: this.modViz.slice() });
          this.modIdleSent = false;
        } else if (!this.modIdleSent) {
          this.modIdleSent = true;
          this.port.postMessage({ t: 'mod', d: null });
        }
      }
      this.emitTelemetry();
      off += run;
    }
    return true;
  }
}

registerProcessor('fable-wt', FableWtWasmProcessor);
