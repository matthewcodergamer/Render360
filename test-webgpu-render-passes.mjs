// Render passes of the WebGPU backend (render360-webgpu-backend.mjs) on a
// recording fake device: a frame drawn in tiles copies its color out of the
// color target (it came out of the depth target, which reached over it), and
// clears, uploads and texture loads do not add passes.
import {XenosWebGpuBackend,GPU_STREAM_UPLOAD,GPU_STREAM_RENDER_TARGETS,GPU_STREAM_DRAW,GPU_STREAM_EDRAM_DUMP,
  GPU_STREAM_CLEAR,GPU_STREAM_SWAP} from './render360-webgpu-backend.mjs';

const expect=(cond,message)=>{if(!cond)throw new Error(message);};
let log=[];
const object=(kind,fields={})=>new Proxy({kind,...fields},{get:(t,k)=>k in t||typeof k==='symbol'||k==='then'?t[k]:()=>object(String(k))});
function encoder(name){
  return object('encoder',{
    beginRenderPass(d){log.push({name,pass:'render',d});return object('pass',{draw:()=>log.push({name,draw:1}),drawIndexed:()=>log.push({name,draw:1})});},
    beginComputePass(d){log.push({name,pass:'compute',label:d.label});return object('pass',{setBindGroup:(i,g)=>log.push({name,group:g})});},
    copyBufferToBuffer:(a,b,c,dest,n)=>log.push({name,copy:dest,n}),finish:()=>({name})});
}
const device=object('device',{features:new Set(),limits:{maxStorageBufferBindingSize:2**29,maxBufferSize:2**29,minUniformBufferOffsetAlignment:256,minStorageBufferOffsetAlignment:256},
  createCommandEncoder:d=>encoder(d?.label),
  createTexture:d=>object('texture',{label:d.label,createView:()=>({view:d.label,size:d.size}),destroy(){}}),
  createBuffer:d=>object('buffer',{size:d.size,destroy(){}}),
  createBindGroup:d=>({entries:d.entries}),
  queue:{writeBuffer:()=>log.push({write:1}),submit:l=>log.push({submit:l.map(c=>c.name)}),writeTexture(){}}});

const NONE=0xFFFFFFFF,backend=new XenosWebGpuBackend(device,{});
const layout={layout:{},entries:[],group:{}};
const pipeline=(id,touches)=>backend.pipelines.set(id,{pipeline:{},touches,layouts:[layout,layout,layout,layout],description:{vertexShader:0,pixelShader:0}});
pipeline(1,1|16);pipeline(2,1);
const words=[],op=(code,...p)=>words.push((code|p.length<<8)>>>0,...p.map(v=>v>>>0));
const targets=(height,depth)=>op(GPU_STREAM_RENDER_TARGETS,1280,2,height,0,NONE,NONE,NONE,0,0,0,0,depth,0);
function draw(id,height,scissor=height){
  const p=new Uint32Array(26+5*4);
  p.set([id,0,0,1280,height,0,0x3F800000,0,0,1280,scissor]);p.fill(4,16,21);p[22]=3;
  op(GPU_STREAM_DRAW,...p);
}
const clear=depth=>op(GPU_STREAM_CLEAR,depth,depth?1024:0,32,2,0,0,0,1280,256,0,0);
const upload=(at,early)=>op(GPU_STREAM_UPLOAD,at|(early?1:0),16,1,2,3,4);
function run(){log=[];backend.replayWords(new Uint32Array(words));words.length=0;return log;}
const renders=()=>log.filter(l=>l.pass==='render'),dumped=()=>log.filter(l=>l.group?.entries?.length>=3).map(l=>l.group.entries[2].resource);

// A 1280x720 frame, 4x MSAA, in 256-row tiles: color at EDRAM tile 0, depth
// at 1024.
targets(256,1024);
for(let tile=0;tile<3;tile++){
  draw(1,256,8192);upload(0x1000*(tile+1),true);draw(2,256);draw(1,256);
  op(GPU_STREAM_EDRAM_DUMP,0,32,32,32);clear(1);clear(0);
}
op(GPU_STREAM_SWAP,0,0,0,0,0,0,0,0);
run();
expect(dumped().length===3&&dumped().every(v=>/ c:0:/.test(v.view)),`the color strips come from the color target: ${JSON.stringify(dumped())}`);
expect(renders().length===3,`one render pass per tile, not ${renders().length}`);
expect(renders().slice(1).every(r=>r.d.colorAttachments[0].loadOp==='clear'&&r.d.depthStencilAttachment.depthLoadOp==='clear'),'a clear is the next pass\'s load operation');
expect(renders().every(r=>r.d.colorAttachments[0].view.size.height===256),'targets are as tall as their EDRAM');
const early=log.findIndex(l=>l.submit?.[0]==='Render360 Xenos uploads'),main=log.findIndex(l=>l.submit?.[0]==='Render360 Xenos');
expect(early>=0&&early<main,'early uploads are submitted before the frame');
console.log('TILED_FRAME_PASSES=PASS');

// An upload of bytes the frame already used stays between the draws.
draw(1,256);upload(0x1000,false);draw(1,256);op(GPU_STREAM_SWAP,0,0,0,0,0,0,0,0);run();
expect(renders().length===2&&log.findIndex(l=>l.copy===0x1000)>log.findIndex(l=>l.draw),'an ordered upload splits the pass');
console.log('ORDERED_UPLOAD=PASS');

// A clear nobody draws over still reaches the copy.
clear(0);op(GPU_STREAM_EDRAM_DUMP,0,32,32,32);op(GPU_STREAM_SWAP,0,0,0,0,0,0,0,0);run();
expect(renders().length===1&&renders()[0].d.colorAttachments[0].loadOp==='clear'&&dumped().length===1,'the clear runs before the copy');
console.log('CLEAR_BEFORE_COPY=PASS');

// A draw that only touches color does not take the EDRAM of the attached
// depth target from a target drawn there since.
op(GPU_STREAM_RENDER_TARGETS,1280,2,256,1024,NONE,NONE,NONE,0,0,0,0,NONE,0);draw(2,256);
targets(256,1024);draw(2,256);op(GPU_STREAM_EDRAM_DUMP,1024,32,32,32);op(GPU_STREAM_SWAP,0,0,0,0,0,0,0,0);run();
expect(dumped().length===1&&/ c:1024:/.test(dumped()[0].view),'an untouched depth target owns nothing');
console.log('UNTOUCHED_TARGET=PASS');
expect(backend.stats.skippedDraws===0&&backend.stats.draws===13,`draws ${backend.stats.draws}, skipped ${backend.stats.skippedDraws}`);
console.log('WEBGPU_RENDER_PASSES=PASS');
