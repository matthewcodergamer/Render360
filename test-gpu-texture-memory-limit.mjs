// The WebGPU texture cache stays within its memory limits. It used to keep
// every texture a title ever showed: an open world streams new ones for as
// long as it runs.
import fs from 'node:fs';
import {createRender360BrowserImports,attachRender360BrowserInstance} from './render360-browser-wasi.mjs';
import {GPU_STREAM_TEXTURE,GPU_STREAM_TEXTURE_DESTROY,GPU_STREAM_SWAP} from './render360-webgpu-backend.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const module=await WebAssembly.compile(fs.readFileSync(wasmPath));
const host=createRender360BrowserImports({onStdout:()=>{},onStderr:()=>{}});
const e=attachRender360BrowserInstance(host,await WebAssembly.instantiate(module,host.imports)).exports;
const expect=(cond,message)=>{if(!cond)throw new Error(message);};

const packet3=(op,count)=>((3<<30)|((count-1)<<16)|(op<<8))>>>0,packet0=(reg,count)=>(((count-1)<<16)|reg)>>>0;
const WIDTH=1280,HEIGHT=720;
// One frame showing the 1280x720 image at `base`: returns the stream it recorded.
function frame(base){
  const fetch=[((WIDTH>>>5)<<22)|2,(base|6)>>>0,((WIDTH-1)|((HEIGHT-1)<<13))>>>0,(0|(1<<3)|(2<<6)|(3<<9))<<1,0,1<<9];
  const words=[packet0(0x4800,6),...fetch,packet3(0x64,4),0x50415753,base,WIDTH,HEIGHT];
  new Uint32Array(e.memory.buffer,e.r360_xenos_ring_buffer()>>>0,words.length).set(words.map(w=>w>>>0));
  expect((e.r360_xenos_submit(words.length)>>>0)===1,'swap rejected');
  const stream=new Uint32Array(e.memory.buffer,e.r360_gpu_stream_data()>>>0,e.r360_gpu_stream_words()>>>0).slice();
  e.r360_gpu_stream_reset();
  const ops=[];
  for(let i=0;i<stream.length;){const op=stream[i]&0xFF,n=stream[i]>>>8;ops.push({op,p:stream.subarray(i+1,i+1+n)});i+=1+n;}
  return ops;
}
const stat=i=>e.r360_gpu_texture_stat(i)>>>0;
function run(soft,hard,frames,baseOf){
  e.r360_xenos_reset();e.r360_gpu_set_mode(1);e.r360_gpu_texture_set_limits_mb(soft,hard);
  const live=new Set(),before=stat(4);let peak=0;
  for(let n=0;n<frames;n++){
    const created=[],destroyed=[];
    for(const {op,p} of frame(baseOf(n))){
      if(op===GPU_STREAM_TEXTURE){expect(!live.has(p[0]),`texture id ${p[0]} reused while alive`);live.add(p[0]);created.push(p[0]);}
      if(op===GPU_STREAM_SWAP&&p[6])expect(live.has(p[6]),`frame ${n} shows a destroyed texture`);
      if(op===GPU_STREAM_TEXTURE_DESTROY){expect(live.delete(p[0]),`texture ${p[0]} destroyed twice`);destroyed.push(p[0]);}
    }
    expect(!created.some(id=>destroyed.includes(id)),'a texture was destroyed in the frame that made it');
    expect(live.size===stat(0),`the page holds ${live.size} textures, the core ${stat(0)}`);
    peak=Math.max(peak,stat(5));
  }
  return {live:live.size,peak,destroyed:stat(4)-before};
}
const MIB=1<<20,at=n=>0x02000000+n*4*MIB;

const many=run(16,32,100,at);
console.log(`100 different 720p images, 32 MiB limit: ${many.live} alive, peak ${many.peak} MiB, ${many.destroyed} freed`);
expect(many.peak<=36,`texture memory reached ${many.peak} MiB with a 32 MiB limit`);
expect(many.destroyed>=85&&many.live+many.destroyed===100,'textures were not freed');
// Two alternating front buffers are in use all the time: nothing to free.
const two=run(16,32,200,n=>at(n&1));
expect(two.destroyed===0&&two.live===2,`textures in use were freed (${two.destroyed})`);
// Between the limits only textures unused for 30 s go.
const between=run(16,256,40,at);
expect(between.destroyed===0,'recently used textures were freed below the hard limit');
// A freed image shown again is created again.
const again=run(16,32,60,n=>at(n%20));
expect(again.destroyed>0&&again.live<=9,'images shown again after being freed');
console.log('GPU_TEXTURE_MEMORY_LIMIT=PASS');
