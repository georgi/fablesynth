#!/usr/bin/env node
import { readFile } from 'node:fs/promises'; import vm from 'node:vm'; import { createServer } from 'vite';
const sr=48000, block=128, frames=sr*4, vite=await createServer({server:{middlewareMode:true,hmr:false},appType:'custom'});
const { FACTORY_PRESETS }=await vite.ssrLoadModule('/src/presets.ts'); const { defaultParams }=await vite.ssrLoadModule('/src/params.ts'); const { generateTables }=await vite.ssrLoadModule('/src/engine/wavetables.ts');
const wasm=await readFile(new URL('../src/engine/wasm/wt1.wasm',import.meta.url));
const c=vm.createContext({Float32Array,Float64Array,Int32Array,Int8Array,Uint8Array,WebAssembly,Math,sampleRate:sr,currentFrame:0,AudioWorkletProcessor:class{constructor(){this.port={onmessage:null,postMessage(){}}}},registerProcessor:(_,Ctor)=>c.Ctor=Ctor});
new vm.Script(await readFile(new URL('../src/engine/worklet-wt-wasm.js',import.meta.url),'utf8')).runInContext(c);
const tableList=generateTables().map(t=>({frames:t.frames,mips:t.mips,size:t.size,buf:t.data.slice().buffer}));
const db=a=>{let s=0;for(const x of a)s+=x*x;return -.691+10*Math.log10(s/a.length)}; const r=[];
for(const preset of FACTORY_PRESETS){const p=new c.Ctor();p.port.onmessage({data:{t:'wasm',wasm}});p.port.onmessage({data:{t:'init',params:{...defaultParams(),...preset.params}}});p.port.onmessage({data:{t:'tables',list:tableList}});p.port.onmessage({data:{t:'on',n:60,v:1}});const a=new Float32Array(frames);for(let at=0;at<frames;at+=block){const o=[[new Float32Array(block),new Float32Array(block)]];if(at===sr*2)p.port.onmessage({data:{t:'off',n:60}});c.currentFrame=at;p.process([],o);a.set(o[0][0],at)}r.push({name:preset.name,lufs:db(a)})}
const target=r.reduce((s,x)=>s+x.lufs,0)/r.length;console.table(r.map(x=>({...x,trimDb:+(target-x.lufs).toFixed(2)})));console.log(`Target: ${target.toFixed(2)} dB (4 s C4 note)`);await vite.close();
