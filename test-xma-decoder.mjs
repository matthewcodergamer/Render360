#!/usr/bin/env node
// The XMA decoder (xma_decoder.cpp) through the kernel calls titles use:
// sounds this test encodes itself must come back out of the context's ring.
import fs from 'node:fs';
import {WASI} from 'node:wasi';
import {XBOXKRNL_EXPORTS} from './render360-kernel-export-names.mjs';
import {FRAME,PACKET_BYTES,encodeFrames,packFrames} from './tests/xma-encoder.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const mod=await WebAssembly.compile(fs.readFileSync(wasmPath));
const wasi=new WASI({version:'preview1',args:[],env:{},preopens:{},returnOnExit:true});
const imports=wasi.getImportObject(mod);
for(const im of WebAssembly.Module.imports(mod))if(im.module==='env')(imports.env||={})[im.name]??=()=>0;
const instance=await WebAssembly.instantiate(mod,imports);
wasi.initialize(instance);
const e=instance.exports,ordinals=new Map([...XBOXKRNL_EXPORTS].map(([o,i])=>[i.name,o]));
const k=(name,...a)=>e.r360_kernel_service_call(1,ordinals.get(name),...[...a,0,0,0,0,0,0,0,0].slice(0,8))>>>0;
const expect=(cond,message)=>{if(!cond)throw new Error(message);};
e.r360_sparse_guest_memory_reset();e.r360_kernel_runtime_reset();e.r360_kernel_service_reset();e.r360_kernel_services_reset();
const map=(address,pages)=>{const b=e.r360_sparse_guest_memory_alloc(pages)>>>0;expect(b&&e.r360_sparse_guest_memory_map(address,pages,b,0,3)>>>0===1,'map');};
const w8=e.r360_sparse_guest_memory_write_u8,r8=e.r360_sparse_guest_memory_read_u8;
const w32=(a,v)=>{for(let i=0;i<4;i++)w8(a+i,(v>>>(24-8*i))&255);};
const r32=a=>((r8(a)<<24)|(r8(a+1)<<16)|(r8(a+2)<<8)|r8(a+3))>>>0;
const PCR=0x50000000,P=0x51000000,IN=[0x52000000,0x52100000],OUT=0x53000000;
map(PCR,4);map(P,1);map(IN[0],64);map(IN[1],64);map(OUT,4);
w32(PCR+0x100,PCR+0x2000);w32(PCR+0x214C,1);
e.r360_kernel_service_set_caller(PCR,0x82000100,P+0xF00);

const tones=(length,rate,...hz)=>Float64Array.from({length},(_,i)=>hz.reduce((s,f)=>s+Math.sin(2*Math.PI*f*i/rate),0)*.4/hz.length);
const RATES=[24000,32000,44100,48000];
// Plays packets through one context, `chunk` packets per input buffer, as a
// title does: refill whichever buffer is free, drain the ring, kick again.
function play(packets,{channels,rate,chunk=2,blocks=16,loop=null,maxFrames=Infinity}){
  expect(k('XMACreateContext',P)===0,'XMACreateContext');
  const ctx=r32(P);
  for(let i=0;i<64;i+=4)w32(P+64+i,0);
  const init=[0,0,0,0,32,OUT,blocks,0,8,channels-1,RATES.indexOf(rate)];
  init.forEach((v,i)=>w32(P+64+i*4,v));
  if(loop){w32(P+64+44,loop.start);w32(P+64+48,loop.end);w8(P+64+52,loop.count);w8(P+64+53,loop.subframeEnd??0);w8(P+64+54,loop.subframeSkip??0);}
  expect(k('XMAInitializeContext',ctx,P+64)===0,'XMAInitializeContext');
  // The kernel's channel field is 0-based; mono streams clear it.
  w32(ctx+4,((r32(ctx+4)&~(1<<29))|((channels-1)<<29))>>>0);
  let next=0,buffer=0;const out=[];
  const refill=()=>{
    while(next<packets.length&&!k(`XMAIsInputBuffer${buffer}Valid`,ctx)){
      const part=packets.slice(next,next+chunk);next+=chunk;
      part.forEach((p,i)=>p.forEach((v,j)=>w8(IN[buffer]+i*PACKET_BYTES+j,v)));
      k(`XMASetInputBuffer${buffer}`,ctx,IN[buffer],part.length);k(`XMASetInputBuffer${buffer}Valid`,ctx);buffer^=1;
    }
  };
  for(let round=0;round<4000;round++){
    refill();
    k('XMASetOutputBufferValid',ctx);
    k('XMAEnableContext',ctx);
    expect(k('XMABlockWhileInUse',ctx)===0,'XMABlockWhileInUse');
    const read=k('XMAGetOutputBufferReadOffset',ctx),write=k('XMAGetOutputBufferWriteOffset',ctx);
    const full=!k('XMAIsOutputBufferValid',ctx),count=full?blocks:(write-read+blocks)%blocks;
    for(let b=0;b<count;b++)for(let i=0;i<256;i+=2){const a=OUT+((read+b)%blocks)*256+i;out.push(((r8(a)<<8|r8(a+1))<<16>>16)/32768);}
    k('XMASetOutputBufferReadOffset',ctx,(read+count)%blocks);
    // Room left and no input: all of it was played. (The rings here are sized
    // so that the last frame does not fill them exactly.)
    if(!full&&!k('XMAIsInputBuffer0Valid',ctx)&&!k('XMAIsInputBuffer1Valid',ctx)&&next>=packets.length)break;
    if(out.length/channels/FRAME>=maxFrames)break;
  }
  expect(k('XMAReleaseContext',ctx)===0,'XMAReleaseContext');
  return {pcm:Float64Array.from(out)};
}
const channel=(pcm,channels,c)=>pcm.filter((_,i)=>i%channels===c);
// How well `got` is `want` at the best delay within a frame, and its gain.
function match(want,got,range=FRAME*2){
  let best={r:-1};
  for(let d=-range;d<=range;d++){
    let xy=0,xx=0,yy=0;
    for(let i=FRAME*2;i<want.length-FRAME*2;i+=3){const g=got[i+d]??0;xy+=want[i]*g;xx+=want[i]*want[i];yy+=g*g;}
    const r=Math.abs(xy)/Math.sqrt(xx*yy||1);if(r>best.r)best={r,d,gain:xy/xx};
  }
  return best;
}
const errors=()=>e.r360_xma_stat(1)>>>0;

for(const [name,rate,channels,options] of [
  ['mono 48 kHz',48000,1,{}],
  ['mono 24 kHz, one packet per buffer, small ring',24000,1,{chunk:1,blocks:5}],
  ['stereo 44.1 kHz',44100,2,{}],
  ['stereo 48 kHz, ring smaller than a frame, interleaved with another stream',48000,2,{chunk:3,blocks:6,interleave:2}],
]){
  const length=FRAME*40,sources=[tones(length,rate,440,1000)];
  if(channels===2)sources.push(tones(length,rate,660,1500));
  const {packets}=packFrames(encodeFrames(sources,rate,{coefficients:128}),options);
  const before=e.r360_xma_stat(0)>>>0,{pcm}=play(packets,{channels,rate,...options});
  const frames=(e.r360_xma_stat(0)>>>0)-before;
  expect(errors()===0,`${name}: ${errors()} frames in error`);
  expect(frames===41,`${name}: ${frames} frames decoded, 41 encoded`);
  expect(pcm.length===41*FRAME*channels,`${name}: ${pcm.length} samples`);
  sources.forEach((source,c)=>{
    const m=match(source,channel(pcm,channels,c));
    expect(m.r>.99,`${name}: channel ${c} does not match (r ${m.r.toFixed(3)} at ${m.d})`);
    expect(Math.abs(m.gain)>.2&&Math.abs(m.gain)<3,`${name}: gain ${m.gain}`);
    console.log(`XMA_DECODE ${name} channel=${c} r=${m.r.toFixed(4)} delay=${m.d} gain=${m.gain.toFixed(2)}`);
  });
}
{
  // Loops: frames 8..15, then half of frame 16, twice more; the loop starts
  // one subframe into frame 8.
  const rate=48000,source=tones(FRAME*30,rate,440),{packets,starts}=packFrames(encodeFrames([source],rate,{coefficients:64}));
  const plain=play(packets,{channels:1,rate,chunk:packets.length}).pcm;
  const looped=play(packets,{channels:1,rate,chunk:packets.length,loop:{start:starts[8],end:starts[16],count:2,subframeEnd:2,subframeSkip:1}}).pcm;
  const once=FRAME*8+256-128;
  expect(looped.length===plain.length+2*once,`loop: ${looped.length} samples, ${plain.length+2*once} expected`);
  const same=(a,b)=>{for(let i=0;i<b.length;i++)if(Math.abs(a[i]-b[i])>1e-3)return i;return -1;};
  expect(same(looped.subarray(0,FRAME*16+256),plain.subarray(0,FRAME*16+256))===-1,'loop: before the first jump');
  // The frame after a jump overlaps with the one before it; the rest repeats.
  expect(same(looped.subarray(FRAME*16+256+FRAME-128,FRAME*16+256+once),plain.subarray(FRAME*9,FRAME*16+256))===-1,'loop: repeated part');
  console.log('XMA_LOOP=PASS');
}
{
  // Damaged input must neither trap nor hang.
  let seed=1;const random=()=>(seed=(Math.imul(seed,1103515245)+12345)>>>0)>>>16;
  const junk=Array.from({length:12},()=>Uint8Array.from({length:PACKET_BYTES},()=>random()&255));
  play(junk,{channels:2,rate:48000,chunk:4,maxFrames:200});
  const {packets}=packFrames(encodeFrames([tones(FRAME*20,48000,440)],48000));
  packets.forEach(p=>{for(let i=0;i<20;i++)p[random()%PACKET_BYTES]^=1<<(random()&7);});
  play(packets,{channels:1,rate:48000,maxFrames:200});
  expect(errors()>0,'the damaged stream decoded without an error');
  console.log(`XMA_DAMAGED=PASS errors=${errors()}`);
}
console.log('XMA_DECODER=PASS');
