// Render360 WebGPU play path: the core records draws, textures and resolves
// for render360-webgpu-backend.mjs (Xenia's Vulkan backend ported to
// WebGPU) and the software renderer does no work; each frame the stream is
// replayed and the swapped front buffer is drawn to the canvas.
//
// The default renderer (Auto) wherever the browser has WebGPU; the software
// renderer takes over when it is missing or fails. `?gpu=xenos` or
// `?gpu=software` in the page URL overrides the setting.
import {XenosWebGpuBackend} from './render360-webgpu-backend.mjs';
import {captureTitleFrontbuffer,ensureTitleWebGPUCanvas,presentTitleFrontbuffer} from './render360-title-frontbuffer.mjs';

// 'webgpu-xenos', or 'software' (every other choice draws the software
// renderer's picture).
export function titleRendererFor(config){
  let asked=config?.renderer||'auto';
  try{
    const query=new URLSearchParams(globalThis.location?.search||'').get('gpu');
    if(query==='xenos')asked='webgpu-xenos';else if(query==='software')asked='software';
  }catch{}
  return (asked==='auto'||asked==='webgpu-xenos')&&globalThis.navigator?.gpu?'webgpu-xenos':'software';
}
export function webGpuPlayPathRequested(config){return titleRendererFor(config)==='webgpu-xenos';}

export async function createXenosWebGpuPlayPath(bootstrap,canvas){
  const e=bootstrap.exports;
  if(typeof e.r360_gpu_set_mode!=='function')throw new Error('core has no WebGPU recorder');
  const adapter=await navigator.gpu?.requestAdapter({powerPreference:'high-performance'});
  if(!adapter)throw new Error('no WebGPU adapter');
  globalThis.render360GpuAdapterInfo={vendor:adapter.info?.vendor,architecture:adapter.info?.architecture,device:adapter.info?.device,description:adapter.info?.description};
  const requestedFeatures=['float32-filterable','timestamp-query'].filter(f=>adapter.features.has(f));
  const device=await adapter.requestDevice({
    requiredFeatures:requestedFeatures,
    requiredLimits:{maxBufferSize:adapter.limits.maxBufferSize,maxStorageBufferBindingSize:adapter.limits.maxStorageBufferBindingSize}});
  const context=canvas.getContext('webgpu');
  const format=navigator.gpu.getPreferredCanvasFormat();
  context.configure({device,format,alphaMode:'opaque'});
  const backend=await new XenosWebGpuBackend(device,e).init();
  let lost=null,framesPresented=0;
  const reported=new Set();
  // Draws of pipelines this browser rejected are left out of the picture. A
  // few are better than the software renderer's speed; many are not.
  let checkedDraws=0,checkedSkips=0;
  const checkSkippedDraws=()=>{
    const {draws,skippedDraws}=backend.stats,seen=draws-checkedDraws+skippedDraws-checkedSkips;
    if(seen<2000)return;
    const missing=(skippedDraws-checkedSkips)/seen;checkedDraws=draws;checkedSkips=skippedDraws;
    if(missing>.25)throw new Error(`${Math.round(missing*100)}% of the draws cannot be drawn with WebGPU here${reported.size?` (${[...reported][0]})`:''}`);
  };
  let frameMetrics={jsReplayMs:0,presentCpuMs:0};
  // Frames the GPU has not finished. More than two would only add delay (and
  // memory) when the GPU is what limits the frame rate.
  let framesInFlight=0,wake=null;
  const finished=()=>{framesInFlight=Math.max(0,framesInFlight-1);const w=wake;wake=null;w?.();};
  device.lost.then(info=>{lost=info?.message||'device lost';const w=wake;wake=null;w?.();});
  e.r360_gpu_set_mode(1);
  e.r360_xenos_soft_set_rasterize?.(0);
  // Replays at least this often (loading screens can go long without swaps;
  // the stream holds uploaded pages until it is replayed).
  const maxPendingWords=4*1024*1024;
  return {
    backend,
    get lost(){return lost;},
    slice(){if(!lost&&(e.r360_gpu_stream_words()>>>0)>maxPendingWords)backend.replay();},
    // A promise while the GPU is too far behind for another frame.
    throttle(){return lost||framesInFlight<=2?null:new Promise(resolve=>{wake=resolve;});},
    takeGpuTimestampMs(){return backend.takeGpuTimestampMs();},
    takeFrameMetrics(){const m=frameMetrics;frameMetrics={jsReplayMs:0,presentCpuMs:0};return m;},
    frame(){
      if(lost)return false;
      backend.replay();
      const jsReplayMs=backend.takeReplayCpuMs();
      for(const [id,entry] of backend.pipelines)if(entry?.error&&!entry.reported){
        entry.reported=true;reported.add(String(entry.error).slice(0,200));
        console.warn(`[Render360] WebGPU pipeline ${id} failed:`,entry.error);
      }
      checkSkippedDraws();
      // Close any remaining guest command buffer before the un-timestamped
      // canvas blit so GPU timestamps represent guest GPU work only.
      backend.submit();
      const presentStart=performance.now();
      const front=backend.frontTexture;
      if(front&&(canvas.width!==front.width||canvas.height!==front.height)){canvas.width=front.width;canvas.height=front.height;}
      canvas.style.display='block';
      const presented=backend.present(context,format);
      if(presented)canvas.dataset.render360Generation=String(++framesPresented);
      framesInFlight++;device.queue.onSubmittedWorkDone().then(finished,finished);
      frameMetrics={jsReplayMs,presentCpuMs:performance.now()-presentStart};
      return presented;
    },
    destroy(){
      e.r360_gpu_set_mode(0);
      e.r360_xenos_soft_set_rasterize?.(1);
      try{device.destroy();}catch{}
    },
  };
}

// The picture of a title run, for browserGuestRunOptions: WebGPU when the
// settings ask for it and it works, else the software renderer. `ready`
// resolves once the first renderer is chosen (start the title after it).
export function createTitleRenderer({bootstrap,config={},onMessage=null,createPath=createXenosWebGpuPlayPath,ensureCanvas=ensureTitleWebGPUCanvas,maxRestarts=3}={}){
  let path=null,closed=false,restarts=0,opening=null;
  const message=text=>{try{onMessage?.(text);}catch{}};
  const drop=()=>{const p=path;path=null;try{p?.destroy?.();}catch{}};
  const open=()=>opening??=(async()=>{
    try{
      const canvas=ensureCanvas();
      if(!canvas)throw new Error('no canvas');
      const next=await createPath(bootstrap,canvas);
      if(closed){next.destroy?.();return;}
      path=next;message('Drawing with WebGPU');
    }catch(error){
      console.warn('[Render360] WebGPU renderer unavailable:',error);
      message(`WebGPU is not available (${error?.message||error}); drawing with the slower software renderer`);
    }finally{opening=null;}
  })();
  const webgpu=titleRendererFor(config)==='webgpu-xenos';
  if(!webgpu)message('Drawing with the software renderer');
  const ready=webgpu?open():Promise.resolve();
  const software=()=>{
    const frame=captureTitleFrontbuffer({bootstrap,view:true});
    const p0=globalThis.performance?.now?.()??Date.now();
    if(frame?.captured)presentTitleFrontbuffer(frame);
    return {presentCpuMs:(globalThis.performance?.now?.()??Date.now())-p0,jsReplayMs:0};
  };
  const renderer={
    ready,
    get path(){return path;},
    get backend(){return path?'webgpu-xenos':'software';},
    onSlice(){path?.slice();},
    throttle(){return path?.throttle?.()??null;},
    gpuTimestampMs(){return path?.takeGpuTimestampMs?.()??null;},
    onFrame(){
      if(path?.lost){
        // Phones drop the GPU of a page in the background; ask for another.
        const reason=path.lost;drop();
        if(!closed&&restarts++<maxRestarts){message(`The GPU was reset (${reason}); restarting WebGPU`);open();}
        else message('The GPU keeps resetting; drawing with the slower software renderer');
      }
      if(path){
        try{if(path.frame())return path.takeFrameMetrics?.()??null;return null;}
        catch(error){
          console.warn('[Render360] WebGPU renderer failed:',error);
          drop();message(`WebGPU failed (${error?.message||error}); drawing with the slower software renderer`);
        }
      }
      return software();
    },
    destroy(){closed=true;drop();},
  };
  globalThis.render360TitleRenderer=renderer; // diagnostics
  return renderer;
}
