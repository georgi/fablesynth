// FableSynth DR-1 — AudioWorklet host for the C++ engine compiled to
// WebAssembly (juce/source/drum/wasm/drum_wasm.cpp). Self-contained (no
// imports): Vite loads worklets with ?url.

const BLOCK = 128;
const NPADS = 16;
const BUSES = 5;
const KEY_CHANNELS = 5;
const AUTO_RES = 16;
const CAPTURE_BLOCK = 4096;
const T = {
  ottIn: 0, ottOut: 1, compIn: 2, compOut: 3, echoL: 4, echoR: 5, verbL: 6, verbR: 7,
  ottLow: 8, gainLow: 11, ottAuto: 14, compAuto: 15, reduction: 16, time: 17,
  driftL: 18, driftR: 19, correlation: 20,
};

function maskToHits(mask) {
  const hits = [];
  for (let i = 0; i < NPADS; i++) if (mask & (1 << i)) hits.push(i);
  return hits;
}

class DrumWasmProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.x = null;
    this.queue = [];
    this.ids = new Map();
    this.vizCount = 0;
    this.hosted = false;
    this.hostBpm = 126;
    this.hostSwing = 0;
    this.hostAnchor = 0;
    this.meterPad = 0;
    this.meterBus = 0;
    this.padCapture = false;
    this.capFrames = 0;
    this.meter = { dynamics: false, echo: false, reverb: false };
    this.port.onmessage = (e) => this.onMsg(e.data);
  }

  boot(bytes) {
    const inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), {
      env: { emscripten_notify_memory_growth: () => {} },
    });
    const x = inst.exports;
    x._initialize();
    x.dr_create();
    x.dr_prepare(sampleRate);
    this.x = x;
    this.clipCap = x.dr_clip_data_cap();
    this.autoCap = x.dr_auto_table_cap();
    this.memBuf = null;
    this.bindViews();
    for (let i = 0, n = x.dr_param_count(); i < n; i++) this.ids.set(this.cstr(x.dr_param_name(i)), i);
    this.port.postMessage({ t: 'latency', n: x.dr_latency() });
    const q = this.queue; this.queue = [];
    for (const d of q) this.onMsg(d);
  }

  bindViews() {
    const x = this.x;
    if (!x || x.memory.buffer === this.memBuf) return;
    const mem = x.memory.buffer;
    this.memBuf = mem;
    this.u8 = new Uint8Array(mem);
    this.busL = Array.from({ length: BUSES }, (_, b) => new Float32Array(mem, x.dr_bus_out_ptr(b * 2), BLOCK));
    this.busR = Array.from({ length: BUSES }, (_, b) => new Float32Array(mem, x.dr_bus_out_ptr(b * 2 + 1), BLOCK));
    this.kickKey = new Float32Array(mem, x.dr_kick_key_out_ptr(), BLOCK);
    this.extKey = Array.from({ length: KEY_CHANNELS }, (_, c) => new Float32Array(mem, x.dr_ext_key_ptr(c), BLOCK));
    this.tele = new Float32Array(mem, x.dr_telemetry_ptr(), x.dr_telemetry_count());
    this.compTrace = new Float32Array(mem, x.dr_comp_trace_ptr(), 4800);
    this.capBuf = new Float32Array(mem, x.dr_pad_capture_ptr(), CAPTURE_BLOCK);
    this.pats = new Uint8Array(mem, x.dr_patterns_ptr(), 4 * NPADS * 16);
    this.chainBuf = new Int32Array(mem, x.dr_chain_ptr(), 64);
    this.clipBuf = new Uint8Array(mem, x.dr_clip_data_ptr(), this.clipCap);
    this.stepDelays = new Int32Array(mem, x.dr_rhythm_step_delays_ptr(), 256);
    this.autoBuf = new Float32Array(mem, x.dr_auto_table_ptr(), this.autoCap);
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
    if (id !== undefined && Number.isFinite(v)) {
      this.x.dr_set_param(id, v);
      if (k === `pad${this.meterPad}.out`) this.meterBus = Math.max(0, Math.min(BUSES - 1, v | 0));
    }
  }

  getParam(k) {
    const id = this.ids.get(k);
    return id !== undefined && this.x ? this.x.dr_get_param(id) : undefined;
  }

  isAutoHeld(k) {
    const id = this.ids.get(k);
    return id !== undefined && this.x ? this.x.dr_is_auto_held(id) !== 0 : false;
  }

  viz() {
    const x = this.x;
    if (!x) return { a: -1, b: -1, env: 0, lanes: Array(NPADS).fill(-1) };
    const lanes = new Array(NPADS);
    for (let i = 0; i < NPADS; i++) lanes[i] = x.dr_lane_pos(i);
    return { a: x.dr_viz(0), b: x.dr_viz(1), env: x.dr_viz(2), lanes };
  }

  stageRhythm(r) {
    const x = this.x;
    x.dr_rhythm_clear();
    if (!r || r.v !== 1 || !Array.isArray(r.lanes) || r.lanes.length !== NPADS) return 0;
    let any = 0;
    for (let i = 0; i < NPADS; i++) {
      const l = r.lanes[i];
      if (!l || typeof l !== 'object') continue;
      const enabled = !!l.enabled;
      const delayMs = Number.isInteger(l.delayMs) ? Math.max(-50, Math.min(50, l.delayMs)) : 0;
      let stepDelayCount = 0;
      let hasStepDelay = false;
      if (Array.isArray(l.stepDelayMs) && l.stepDelayMs.length > 0) {
        stepDelayCount = Math.min(256, l.stepDelayMs.length);
        for (let k = 0; k < stepDelayCount; k++) {
          const d = Number.isInteger(l.stepDelayMs[k]) ? Math.max(-50, Math.min(50, l.stepDelayMs[k])) : 0;
          this.stepDelays[k] = d;
          if (d !== 0) hasStepDelay = true;
        }
      }
      const micro = delayMs !== 0 || hasStepDelay;
      if (!enabled && !micro) continue;
      any = 1;
      const steps = Number.isInteger(l.steps) ? Math.max(1, Math.min(16, l.steps)) : 16;
      const rot = Number.isInteger(l.rotation) ? Math.max(0, Math.min(steps - 1, l.rotation)) : 0;
      const srcBar = Number.isInteger(l.sourceBar) ? Math.max(0, l.sourceBar) : 0;
      const fit = l.timing && l.timing.mode === 'fit' ? 1 : 0;
      const cycleBeats = fit && (l.timing.cycleBeats === 8) ? 8 : 4;
      x.dr_rhythm_set_lane(i, enabled ? 1 : 0, micro ? 1 : 0, delayMs, srcBar, steps, rot, fit, cycleBeats, stepDelayCount);
    }
    return any;
  }

  stageClipBytes(data) {
    const src = data instanceof Uint8Array ? data : new Uint8Array(data);
    const n = Math.min(src.length, this.clipCap);
    this.clipBuf.set(src.subarray(0, n));
    return n;
  }

  stageAuto(lanes) {
    const x = this.x;
    x.dr_auto_clear();
    for (const l of Array.isArray(lanes) ? lanes : []) {
      const id = typeof l.k === 'string' ? this.ids.get(l.k) : undefined;
      const len = Math.max(1, l.len | 0);
      const count = len * AUTO_RES;
      const tbl = l.table instanceof Float32Array ? l.table : new Float32Array(l.table);
      if (id === undefined || tbl.length !== count || count > this.autoCap) continue;
      this.autoBuf.set(tbl);
      const isFx = l.k.includes('fx.') || l.k === 'master.volume' ? 1 : 0;
      x.dr_auto_add_lane(id, len, Math.max(0, +l.fit || 0) | 0, (+l.rot || 0) | 0, isFx);
    }
  }

  onMsg(d) {
    if (d.t === 'dynamics' || d.t === 'echo' || d.t === 'reverb') {
      const was = this.meter[d.t];
      this.meter[d.t] = !!d.on;
      if (d.t === 'dynamics' && !was && this.meter.dynamics && this.x) {
        this.x.dr_comp_trace_reset(this.meterPad, this.meterBus);
      }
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
      case 'padCapture':
        this.padCapture = !!d.on;
        this.capFrames = 0;
        x.dr_set_pad_capture(this.padCapture ? 1 : 0);
        break;
      case 'meterPad':
        this.meterPad = Math.max(0, Math.min(NPADS - 1, d.pad | 0));
        this.meterBus = Math.max(0, Math.min(BUSES - 1, (this.getParam(`pad${this.meterPad}.out`) ?? 0) | 0));
        x.dr_comp_trace_reset(this.meterPad, this.meterBus);
        break;
      case 'init':
        for (const k in d.params) this.setParam(k, d.params[k]);
        x.dr_snap_params();
        this.meterBus = Math.max(0, Math.min(BUSES - 1, (this.getParam(`pad${this.meterPad}.out`) ?? 0) | 0));
        break;
      case 'p': this.setParam(d.k, d.v); break;
      case 'seed': x.dr_set_seed(d.v >>> 0); break;
      case 'tables':
        d.list.forEach((t, i) => {
          const ptr = x.dr_table_alloc(i, t.frames, t.mips, t.size);
          if (ptr) new Float32Array(x.memory.buffer, ptr, t.frames * t.mips * t.size).set(new Float32Array(t.buf));
        });
        x.dr_tables_commit(d.list.length);
        this.bindViews();
        break;
      case 'samples': {
        const list = Array.isArray(d.list) ? d.list : [];
        x.dr_samples_begin(list.length);
        for (let i = 0; i < list.length; i++) {
          const s = list[i];
          const f32 = s.buf instanceof Float32Array ? s.buf : new Float32Array(s.buf);
          const ptr = x.dr_sample_alloc(i, s.sampleRate | 0, f32.length);
          if (ptr) {
            const dst = new Int16Array(x.memory.buffer, ptr, f32.length);
            for (let k = 0; k < f32.length; k++) {
              const v = Math.round(f32[k] * 32768);
              dst[k] = v < -32768 ? -32768 : (v > 32767 ? 32767 : v);
            }
          }
        }
        x.dr_samples_commit();
        this.bindViews();
        break;
      }
      case 'trig': x.dr_trigger(d.pad | 0, Number.isFinite(d.v) ? d.v : 1); break;
      case 'pats':
        this.pats.set(new Uint8Array(d.data).subarray(0, this.pats.length));
        x.dr_set_patterns();
        break;
      case 'seq':
        if (d.data) {
          this.pats.set(new Uint8Array(d.data).subarray(0, this.pats.length));
          x.dr_set_patterns();
        }
        if (Array.isArray(d.chain) && d.chain.length) {
          const n = Math.min(d.chain.length, this.chainBuf.length);
          for (let i = 0; i < n; i++) this.chainBuf[i] = d.chain[i] | 0;
          x.dr_set_chain(n);
        }
        x.dr_set_rhythm(this.stageRhythm(d.rhythm ?? d.drumRhythm));
        break;
      case 'rhythm':
        x.dr_set_rhythm(this.stageRhythm(d.rhythm ?? d.drumRhythm));
        break;
      case 'chain':
        if (Array.isArray(d.list) && d.list.length) {
          const n = Math.min(d.list.length, this.chainBuf.length);
          for (let i = 0; i < n; i++) this.chainBuf[i] = d.list[i] | 0;
          x.dr_set_chain(n);
        }
        break;
      case 'play':
        if (this.hosted) break;
        x.dr_play();
        this.port.postMessage({ t: 'anchor', frame: typeof currentFrame === 'number' ? currentFrame : 0 });
        break;
      case 'stop': x.dr_stop(); break;
      case 'sel': x.dr_select_pad(Math.max(0, Math.min(NPADS - 1, d.pad | 0))); break;
      case 'panic': x.dr_panic(d.preserveTransport ? 1 : 0); break;
      case 'host':
        this.hosted = !!d.on;
        x.dr_set_host_mode(this.hosted ? 1 : 0);
        break;
      case 'tempo':
        if (Number.isFinite(d.bpm)) this.hostBpm = d.bpm;
        if (Number.isFinite(d.swing)) this.hostSwing = d.swing;
        if (Number.isFinite(d.anchor)) this.hostAnchor = d.anchor;
        x.dr_host_tempo(this.hostBpm, this.hostSwing, this.hostAnchor);
        break;
      case 'clip': {
        const bytes = this.stageClipBytes(d.data);
        const hasR = this.stageRhythm(d.rhythm ?? d.drumRhythm);
        x.dr_host_clip(bytes, Math.max(1, d.bars | 0), +d.atFrame || 0, hasR);
        break;
      }
      case 'clipstop': x.dr_host_clip_stop(+d.atFrame || 0); break;
      case 'clipupdate': {
        const bytes = this.stageClipBytes(d.data);
        const hasKey = Object.prototype.hasOwnProperty.call(d, 'rhythm') || Object.prototype.hasOwnProperty.call(d, 'drumRhythm');
        const hasR = hasKey ? this.stageRhythm(d.rhythm ?? d.drumRhythm) : 0;
        x.dr_host_clip_update(bytes, Math.max(1, d.bars | 0), hasR, hasKey ? 0 : 1);
        break;
      }
      case 'auto':
        this.stageAuto(d.lanes);
        x.dr_auto_commit();
        break;
      case 'seqauto':
        this.stageAuto(d.lanes);
        x.dr_seq_auto_commit();
        break;
      default: break;
    }
  }

  process(inputs, outputs) {
    for (const out of outputs) for (const ch of out) ch.fill(0);
    const x = this.x;
    if (!x) return true;
    this.bindViews();
    const n = Math.min(outputs[0]?.[0]?.length || BLOCK, BLOCK);
    const frame = typeof currentFrame === 'number' ? currentFrame : 0;

    let extMask = 0;
    const keyIn = inputs[0];
    if (keyIn && keyIn.length && x.dr_wants_sidechain()) {
      for (let c = 0; c < Math.min(KEY_CHANNELS, keyIn.length); c++) {
        const ch = keyIn[c];
        if (ch && ch.length) {
          this.extKey[c].set(ch.length === n ? ch : ch.subarray(0, n));
          extMask |= (1 << c);
        }
      }
    }

    x.dr_render(n, frame, extMask);

    for (let b = 0; b < BUSES; b++) {
      const out = outputs[b];
      if (!out || !out.length) continue;
      out[0].set(n === BLOCK ? this.busL[b] : this.busL[b].subarray(0, n));
      if (out.length > 1) out[1].set(n === BLOCK ? this.busR[b] : this.busR[b].subarray(0, n));
    }
    const kick = outputs[BUSES];
    if (kick && kick[0]) kick[0].set(n === BLOCK ? this.kickKey : this.kickKey.subarray(0, n));

    const nSteps = x.dr_step_events_take();
    for (let i = 0; i < nSteps; i++) {
      this.port.postMessage({
        t: 'step',
        s: x.dr_step_event_step(i),
        pat: x.dr_step_event_pat(i),
        hits: maskToHits(x.dr_step_event_hits(i)),
        frame: x.dr_step_event_frame(i),
      });
    }

    const nPoly = x.dr_poly_events_take();
    for (let i = 0; i < nPoly; i++) {
      this.port.postMessage({
        t: 'poly',
        pad: x.dr_poly_event_pad(i),
        ordinal: x.dr_poly_event_ordinal(i),
        hit: x.dr_poly_event_hit(i) !== 0,
        frame: x.dr_poly_event_frame(i),
      });
    }

    const nTrigs = x.dr_triggers_take();
    if (nTrigs) {
      const fn = typeof this.trigger === 'function' ? this.trigger : this.onTrigger;
      if (typeof fn === 'function') {
        for (let i = 0; i < nTrigs; i++) fn.call(this, x.dr_trigger_pad(i), x.dr_trigger_vel(i));
      }
    }

    const hitMask = x.dr_consume_hits();
    if (this.hosted) {
      const nHost = x.dr_host_events_take();
      let sentHits = false;
      for (let i = 0; i < nHost; i++) {
        const et = x.dr_host_event_type(i);
        if (et === 0) this.port.postMessage({ t: 'clipstart', frame: x.dr_host_event_frame(i) });
        else if (et === 1) this.port.postMessage({ t: 'clipstop', frame: x.dr_host_event_frame(i) });
        else if (et === 2) {
          const hits = !sentHits && hitMask ? maskToHits(hitMask) : [];
          sentHits = true;
          this.port.postMessage({ t: 'pos', step: x.dr_host_event_step(i), bar: x.dr_host_event_bar(i), hits });
        }
      }
    }

    if (this.padCapture) {
      this.capFrames += n;
      if (this.capFrames % CAPTURE_BLOCK < n) {
        for (let p = 0; p < NPADS; p++) {
          const got = x.dr_pad_capture_pull(p, CAPTURE_BLOCK);
          if (got === CAPTURE_BLOCK) {
            let loud = false;
            for (let k = 0; k < CAPTURE_BLOCK; k++) {
              if (Math.abs(this.capBuf[k]) > 1e-6) { loud = true; break; }
            }
            if (loud) {
              const copy = this.capBuf.slice();
              this.port.postMessage({ t: 'padAudio', pad: p, frames: this.capFrames, data: copy }, [copy.buffer]);
            }
          }
        }
      }
    }

    if (this.meter.dynamics || this.meter.echo || this.meter.reverb) {
      const fresh = x.dr_telemetry_take(this.meterPad, this.meterBus);
      if (fresh) this.postTelemetry(fresh);
    }

    this.vizCount += n;
    if (this.vizCount >= 2048) {
      this.vizCount = 0;
      const v = this.viz();
      this.port.postMessage({ t: 'viz', lanes: v.lanes, a: v.a, b: v.b, env: v.env });
    }
    return true;
  }

  postTelemetry(fresh) {
    const v = this.tele;
    if ((fresh & 2) && this.meter.reverb) {
      this.port.postMessage({ t: 'reverb', pad: this.meterPad, left: v[T.verbL], right: v[T.verbR], correlation: v[T.correlation], bus: this.meterBus, shared: true });
    }
    if ((fresh & 1) && this.meter.echo) {
      this.port.postMessage({ t: 'echo', pad: this.meterPad, input: -90, left: v[T.echoL], right: v[T.echoR], time: v[T.time], driftL: v[T.driftL], driftR: v[T.driftR] });
    }
    if ((fresh & 1) && this.meter.dynamics) {
      const nTrace = this.x.dr_comp_trace_take(this.meterPad, this.meterBus);
      const trace = nTrace > 0 ? this.compTrace.slice(0, nTrace) : new Float32Array(0);
      this.port.postMessage({ t: 'dynamics', pad: this.meterPad,
        ott: { input: v[T.ottIn], output: v[T.ottOut], levels: [v[T.ottLow], v[T.ottLow + 1], v[T.ottLow + 2]], gains: [v[T.gainLow], v[T.gainLow + 1], v[T.gainLow + 2]], makeup: v[T.ottAuto] },
        comp: { input: v[T.compIn], output: v[T.compOut], reduction: v[T.reduction], trace, makeup: v[T.compAuto] },
      });
    }
  }
}

registerProcessor('fable-dr', DrumWasmProcessor);
