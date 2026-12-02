// 24-bit stereo PCM WAV encoder for SQ-4 live audio recording.

export function recordingFilename(sessionName: string, now: Date = new Date()): string {
  const clean = sessionName
    .trim()
    .replace(/[^a-zA-Z0-9]+/g, '_')
    .replace(/^_+|_+$/g, '') || 'SQ-4_Jam';
  const pad = (n: number) => String(n).padStart(2, '0');
  const stamp = `${now.getFullYear()}-${pad(now.getMonth() + 1)}-${pad(now.getDate())}`
    + `_${pad(now.getHours())}-${pad(now.getMinutes())}-${pad(now.getSeconds())}`;
  return `${clean}_${stamp}.wav`;
}

export function encodeStereoWav24(
  chunksL: readonly Float32Array[],
  chunksR: readonly Float32Array[],
  sampleRate: number,
): Uint8Array {
  const sr = Math.max(1, Math.round(Number.isFinite(sampleRate) ? sampleRate : 48000));
  const count = Math.min(chunksL.length, chunksR.length);
  let totalFrames = 0;
  for (let i = 0; i < count; i++) {
    totalFrames += Math.min(chunksL[i].length, chunksR[i].length);
  }
  const bytesPerSample = 3;
  const numChannels = 2;
  const blockAlign = numChannels * bytesPerSample;
  const dataBytes = totalFrames * blockAlign;
  const out = new Uint8Array(44 + dataBytes);
  const view = new DataView(out.buffer);

  const writeStr = (offset: number, s: string) => {
    for (let i = 0; i < s.length; i++) out[offset + i] = s.charCodeAt(i);
  };

  writeStr(0, 'RIFF');
  view.setUint32(4, 36 + dataBytes, true);
  writeStr(8, 'WAVE');
  writeStr(12, 'fmt ');
  view.setUint32(16, 16, true);
  view.setUint16(20, 1, true); // PCM
  view.setUint16(22, numChannels, true);
  view.setUint32(24, sr, true);
  view.setUint32(28, sr * blockAlign, true);
  view.setUint16(32, blockAlign, true);
  view.setUint16(34, 24, true);
  writeStr(36, 'data');
  view.setUint32(40, dataBytes, true);

  let pos = 44;
  for (let c = 0; c < count; c++) {
    const l = chunksL[c];
    const r = chunksR[c];
    const n = Math.min(l.length, r.length);
    for (let i = 0; i < n; i++) {
      const vl = Number.isFinite(l[i]) ? Math.max(-1, Math.min(1, l[i])) : 0;
      const vr = Number.isFinite(r[i]) ? Math.max(-1, Math.min(1, r[i])) : 0;
      let il = Math.round(vl * 8388607);
      let ir = Math.round(vr * 8388607);
      if (il < -8388608) il = -8388608;
      if (il > 8388607) il = 8388607;
      if (ir < -8388608) ir = -8388608;
      if (ir > 8388607) ir = 8388607;
      out[pos++] = il & 0xff;
      out[pos++] = (il >> 8) & 0xff;
      out[pos++] = (il >> 16) & 0xff;
      out[pos++] = ir & 0xff;
      out[pos++] = (ir >> 8) & 0xff;
      out[pos++] = (ir >> 16) & 0xff;
    }
  }
  return out;
}
