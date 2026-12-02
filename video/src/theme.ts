import { continueRender, delayRender, staticFile } from 'remotion';

const fontHandle = delayRender('Loading Minimal Geist fonts');
Promise.all([
  new FontFace('Geist', `url(${staticFile('fonts/Geist-Light.ttf')})`, { weight: '300' }).load(),
  new FontFace('Geist', `url(${staticFile('fonts/Geist-Regular.ttf')})`, { weight: '400' }).load(),
  new FontFace('Geist Mono', `url(${staticFile('fonts/GeistMono-Light.ttf')})`, { weight: '300' }).load(),
  new FontFace('Geist Mono', `url(${staticFile('fonts/GeistMono-Regular.ttf')})`, { weight: '400' }).load(),
  new FontFace('Geist Mono', `url(${staticFile('fonts/GeistMono-Medium.ttf')})`, { weight: '600' }).load(),
])
  .then((loaded) => {
    for (const f of loaded) document.fonts.add(f);
    continueRender(fontHandle);
  })
  .catch(() => continueRender(fontHandle));

export const DISPLAY = '"Geist", "Avenir Next", sans-serif';
export const MONO = '"Geist Mono", "SF Mono", Menlo, monospace';

export const C = {
  void: '#0a0a0b',
  panel: '#0e0e10',
  ice: '#f2f2f0',
  dim: '#8a8a90',
  cyan: '#6fd0e6',
  amber: '#e8c27e',
  violet: '#c3a8ee',
  green: '#8edcae',
  orange: '#e0a57a',
};

// The soundtrack is PHASE RUNNER at 126 BPM, rendered by the SQ-4 engine.
// Everything is cut on its bar grid.
export const FPS = 30;
export const BPM = 126;
export const BEAT = (FPS * 60) / BPM; // 14.2857 frames
export const BAR = BEAT * 4; // 57.142857 frames
export const at = (bar: number) => Math.round(bar * BAR);
export const TOTAL = at(32);
