// Driver for the native core's guest-thread fibers (src/xenia_web_bootstrap/
// guest_fibers.cpp). Xenia runs each XThread on its own host thread; the
// browser core runs them as fibers on the HIR executor. When a guest thread
// blocks in the kernel, the core snapshots it and unwinds the wasm stack back
// here (Binaryen Asyncify); this loop then starts or rewinds the next guest
// thread on its own C stack until the title's primary thread returns.

import {PerfStats,createPerfOverlay} from './render360-perf-overlay.mjs';
import {createTitleAudio,pauseTitleAudio,titleAudioStats} from './render360-audio.mjs';
import {applyMemoryLimits,hasGuestAsyncIo,pendingGuestVfsRead} from './render360-guest-vfs.mjs';
const pick=(bootstrap,name)=>bootstrap?.exports?.[name]??bootstrap?.exports?.[`_${name}`];

export function hasGuestFibers(bootstrap){
  return ['r360_fiber_reset','r360_fiber_prepare','r360_fiber_entry','asyncify_get_state','asyncify_stop_unwind','asyncify_start_rewind','_emscripten_stack_restore']
    .every(name=>typeof bootstrap?.exports?.[name]==='function');
}

// Gives the page a turn between guest slices. A nested setTimeout(0) sleeps
// at least 4 ms in every browser, about a seventh of the time next to 25 ms
// slices; a message is delivered at once. Every few turns still go through a
// timer so timers and painting cannot be starved.
function createHostTurn(){
  const sleep=ms=>new Promise(resolve=>setTimeout(resolve,ms));
  if(typeof MessageChannel!=='function')return {turn:()=>sleep(0),wait:us=>sleep(us/1000),close(){}};
  const {port1,port2}=new MessageChannel();
  let done=null,turns=0;
  port1.onmessage=()=>{const resolve=done;done=null;resolve?.();};
  const message=()=>new Promise(resolve=>{done=resolve;port2.postMessage(0);});
  const now=()=>globalThis.performance?.now?.()??Date.now();
  return {
    turn:()=>++turns%8===0?sleep(0):message(),
    // Every guest thread sleeps for `us`: rest instead of polling the guest.
    // Timers come late by a millisecond or more, so the end is timed with
    // page turns.
    async wait(us){
      const until=now()+us/1000;turns=0;
      if(us>=5500)await sleep(us/1000-1.5);else await message();
      while(now()<until-.05)await message();
    },
    close(){port1.onmessage=null;port1.close();port2.close();},
  };
}

// Runs `callPrimary` (the export that enters the title's primary thread) with
// guest-thread scheduling. Resolves to the primary thread's result. When a
// title-created thread stops on a blocker, the run ends with that thread's
// state current (so diagnostics name it) and its root result is returned.
//
// sliceMs > 0 time-slices the run for the browser: after sliceMs of host time
// the core unwinds back here, `onSlice(stats)` runs and the page gets a turn
// (frames, input, UI) before the guest is rewound. `signal` (AbortSignal)
// stops a sliced run at the next slice; the result is then
// {stopped:'aborted'}.
//
// hostIo(pending) reads file bytes the host cannot supply synchronously
// (render360-guest-vfs.mjs fetchPending). The guest thread that asked waits
// in place and carries on once it resolves true.
export async function runWithGuestFibers(bootstrap,callPrimary,{maxSwitches=1e9,sliceMs=0,onSlice=null,signal=null,yieldToHost=null,hostIo=null,resume=null}={}){
  if(!hasGuestFibers(bootstrap))return {result:callPrimary(),fibers:null};
  const e=bootstrap.exports;
  const restoreStack=e._emscripten_stack_restore;
  const baseStack=typeof e.emscripten_stack_get_current==='function'?(e.emscripten_stack_get_current()>>>0):0;
  const slicing=sliceMs>0&&typeof e.r360_fiber_set_host_slice==='function';
  const asyncIo=typeof hostIo==='function'&&hasGuestAsyncIo(bootstrap);
  const host=yieldToHost?{turn:yieldToHost,wait:yieldToHost,close(){}}:createHostTurn();
  const takeIdle=typeof e.r360_fiber_take_idle_us==='function'?()=>e.r360_fiber_take_idle_us()>>>0:()=>0;
  const threadsStarted=()=>typeof e.r360_fiber_threads_started==='function'?e.r360_fiber_threads_started()>>>0:Math.max(0,(e.r360_fiber_count()>>>0)-1);
  e.r360_fiber_reset(1);
  if(asyncIo)e.r360_fiber_set_host_io(1);
  const stats={switches:0,threads:0,endedOn:0,slices:0,ioWaits:0,ioWaitMs:0,stopped:null};
  let result;
  try{
    if(slicing)e.r360_fiber_set_host_slice(sliceMs);
    result=callPrimary();
    for(;;){
      const state=e.asyncify_get_state();
      if(state===1){
        e.asyncify_stop_unwind();
        if(asyncIo&&(e.r360_fiber_take_host_io()>>>0)){
          const started=globalThis.performance?.now?.()??Date.now();
          let ready=false;
          try{ready=!!(await hostIo(pendingGuestVfsRead(bootstrap)));}
          catch(error){console.warn('[Render360] game file read failed:',error?.message||error);}
          ++stats.ioWaits;stats.ioWaitMs+=(globalThis.performance?.now?.()??Date.now())-started;
          if(signal?.aborted){stats.stopped='aborted';result=0;break;}
          e.r360_fiber_complete_host_io(ready?1:0);
          if(slicing)e.r360_fiber_set_host_slice(sliceMs);
        }else if(slicing&&(e.r360_fiber_take_host_yield()>>>0)){
          ++stats.slices;
          stats.threads=threadsStarted();
          if(onSlice)await onSlice(stats);
          const idle=takeIdle();
          if(idle)await host.wait(idle);else await host.turn();
          // Paused: the title's clocks stand still meanwhile.
          const pausing=resume?.();
          if(pausing){
            const from=globalThis.performance?.now?.()??Date.now();
            await pausing;
            e.r360_guest_clock_skip_us?.(Math.min(0xFFFFFFFF,Math.round(((globalThis.performance?.now?.()??Date.now())-from)*1000))>>>0);
          }
          if(signal?.aborted){stats.stopped='aborted';result=0;break;}
          e.r360_fiber_set_host_slice(sliceMs);
        }
      }else if(state!==0){
        throw new Error(`guest fiber driver: unexpected Asyncify state ${state}`);
      }else{
        // A root returned normally: the primary thread finished, or a
        // title-created thread finished (switch queued) or stopped.
        if((e.r360_fiber_current()>>>0)===0||!(e.r360_fiber_switch_pending()>>>0))break;
      }
      if(++stats.switches>maxSwitches)throw new Error('guest fiber driver: switch limit exceeded');
      const kind=e.r360_fiber_prepare()>>>0;
      if(kind===0)throw new Error('guest fiber driver: unwound without a switch target');
      restoreStack(e.r360_fiber_stack_pointer()>>>0);
      if(kind===2)e.asyncify_start_rewind(e.r360_fiber_asyncify_data()>>>0);
      result=(e.r360_fiber_current()>>>0)===0?callPrimary():(e.r360_fiber_entry()>>>0);
    }
    stats.threads=threadsStarted();
    stats.endedOn=e.r360_fiber_current()>>>0;
    stats.endedOnThread=stats.endedOn?(e.r360_fiber_thread(stats.endedOn)>>>0):0;
  }finally{
    // Leave a clean core for the next title even after a trap mid-switch.
    try{if(e.asyncify_get_state()!==0){e.asyncify_stop_unwind();e.asyncify_stop_rewind?.();}}catch{}
    if(baseStack)restoreStack(baseStack);
    if(slicing)e.r360_fiber_set_host_slice(0);
    e.r360_fiber_reset(0);
    host.close();
  }
  return {result,fibers:stats};
}

// Browser options for a continuous title run: ~16 ms host slices, Stop and
// pause through globalThis.render360GuestRun (.stop() aborts at the next
// slice), sound, and a progress line about twice a second.
export function browserGuestRunOptions({bootstrap,config=null,onProgress=null,onFrame=null,onSlice=null,gpuTimestampMs=null,throttle=null,sliceMs=16}={}){
  let lastFrames=-1;
  globalThis.render360GuestRun?.stop?.();
  const controller=new AbortController();
  const now=()=>globalThis.performance?.now?.()??Date.now();
  const started=now();
  let lastReport=0;
  const audio=createTitleAudio(bootstrap);
  let paused=null,unpause=null;
  const run=globalThis.render360GuestRun={
    signal:controller.signal,
    get paused(){return !!paused;},
    stop(){controller.abort();run.resume();audio.stop();},
    pause(){if(paused||controller.signal.aborted)return;paused=new Promise(resolve=>{unpause=resolve;});pauseTitleAudio(true);},
    resume(){if(!paused)return;paused=null;unpause();pauseTitleAudio(false);},
  };
  const read=name=>{const f=bootstrap?.exports?.[name];return typeof f==='function'?(f()>>>0):0;};
  applyMemoryLimits(bootstrap);
  // System message boxes (XamShowMessageBoxUI) are answered by the player.
  if(globalThis.document)bootstrap?.exports?.r360_xam_dialog_set_host_answers?.(1);
  // Separate guest CPU, software rasterizer, WebGPU JS replay, GPU timestamps,
  // and synchronous page/present work; these are distinct measurements.
  const perf=new PerfStats();
  globalThis.render360Perf=perf;
  // The detailed measurements: shown in developer mode, or with the ` key.
  const overlay=globalThis.document?createPerfOverlay(document,{visible:!!config?.developerMode}):null;
  let sliceExit=now(),lastSoftRenderUs=read('r360_xenos_soft_render_us'),lastOverlay=0,lastIoWaitMs=0;
  return {guestSliceMs:sliceMs,signal:controller.signal,guestResume:()=>paused,onGuestSlice:s=>{
    const t=now();
    audio.pump();
    const renderUs=read('r360_xenos_soft_render_us');
    const softRasterizerMs=((renderUs-lastSoftRenderUs)>>>0)/1000;lastSoftRenderUs=renderUs;
    pushGuestControllerState(bootstrap);
    showGuestDialog(bootstrap);
    try{onSlice?.();}catch{}
    const frames=read('r360_title_gpu_vd_swap_calls');
    perf.submitted(t,frames);
    // Present every new guest frame (software Xenos backend output).
    let presentMs=0,jsReplayMs=0;
    if(onFrame&&frames!==lastFrames){
      lastFrames=frames;const p0=now();let frameResult=null;
      try{frameResult=onFrame();}catch{}
      presentMs=Number(frameResult?.presentCpuMs??(now()-p0));
      jsReplayMs=Number(frameResult?.jsReplayMs??0);
      perf.framePresented(now());
    }
    // Waiting for the disc is not guest CPU time.
    const ioWaitMs=(s?.ioWaitMs||0)-lastIoWaitMs;lastIoWaitMs=s?.ioWaitMs||0;
    perf.slice(t,Math.max(0,t-sliceExit-ioWaitMs),softRasterizerMs,presentMs,jsReplayMs);
    const counter=bootstrap?.exports?.r360_perf_counter,idle=bootstrap?.exports?.r360_fiber_idle_ms;
    if(typeof counter==='function')perf.counters(t,counter(0),counter(1),typeof idle==='function'?idle():0);
    const gpuTimestamp=gpuTimestampMs?.();
    if(gpuTimestamp!==null&&gpuTimestamp!==undefined)perf.gpuTimestamp(t,gpuTimestamp);
    perf.record(t);
    if(overlay&&t-lastOverlay>=1000){lastOverlay=t;overlay.update({...perf.snapshot(t),audio:titleAudioStats()});}
    sliceExit=now();
    // The GPU is behind: the guest waits for it, as on the console.
    const gpu=throttle?.();
    if(gpu)return gpu.then(()=>{sliceExit=now();});
    if(t-lastReport<500)return;
    lastReport=t;
    const draws=read('r360_xenos_draws');
    const seconds=Math.max(0.001,(t-started)/1000);
    onProgress?.(`Running · ${frames.toLocaleString()} frames presented (${(frames/seconds).toFixed(1)}/s) · ${draws.toLocaleString()} GPU draws · ${s.threads} guest threads`,{frames,draws,slices:s.slices});
  }};
}


// Shows a pending XamShowMessageBoxUI as a page dialog (the console's system
// UI); the chosen button goes back to the title through r360_xam_dialog_answer.
let shownDialog=null;
export function showGuestDialog(bootstrap,doc=globalThis.document){
  const e=bootstrap?.exports;
  if(!doc||typeof e?.r360_xam_dialog_pending!=='function')return false;
  if(!(e.r360_xam_dialog_pending()>>>0)){if(shownDialog){shownDialog.remove();shownDialog=null;}return false;}
  if(shownDialog)return true;
  const str=w=>new TextDecoder().decode(new Uint8Array(e.memory.buffer,e.r360_xam_dialog_string_ptr(w)>>>0,e.r360_xam_dialog_string_len(w)>>>0).slice());
  const count=e.r360_xam_dialog_button_count()>>>0,focused=e.r360_xam_dialog_active_button()>>>0;
  const box=doc.createElement('div');
  box.setAttribute('role','dialog');box.setAttribute('aria-modal','true');
  box.style.cssText='position:fixed;inset:0;display:flex;align-items:center;justify-content:center;background:rgba(0,0,0,.55);z-index:9999;padding:16px';
  const panel=doc.createElement('div');
  panel.style.cssText='max-width:520px;width:100%;background:#1d1f24;color:#f2f2f2;border-radius:10px;padding:20px;font:15px/1.45 system-ui,sans-serif;box-shadow:0 10px 40px rgba(0,0,0,.5)';
  const title=doc.createElement('h2');title.textContent=str(0)||'Message';title.style.cssText='margin:0 0 8px;font-size:18px';
  const text=doc.createElement('p');text.textContent=str(1);text.style.cssText='margin:0 0 16px;white-space:pre-wrap';
  const row=doc.createElement('div');row.style.cssText='display:flex;flex-wrap:wrap;gap:8px;justify-content:flex-end';
  let focus=null;
  for(let i=0;i<count;i++){
    const b=doc.createElement('button');b.type='button';b.textContent=str(2+i);
    b.style.cssText='padding:8px 14px;border-radius:6px;border:1px solid #5a5f6b;background:'+(i===focused?'#2f6f3e':'#2a2d34')+';color:inherit;font:inherit;cursor:pointer';
    b.addEventListener('click',()=>{e.r360_xam_dialog_answer(i);box.remove();shownDialog=null;});
    if(i===focused)focus=b;
    row.append(b);
  }
  panel.append(title,text,row);box.append(panel);doc.body.append(box);
  shownDialog=box;focus?.focus();
  return true;
}

// XInput gamepad bits (XINPUT_GAMEPAD_*) for the Render360 controller keys.
const XINPUT_BUTTONS={UP:0x1,DOWN:0x2,LEFT:0x4,RIGHT:0x8,START:0x10,BACK:0x20,LS:0x40,RS:0x80,LB:0x100,RB:0x200,A:0x1000,B:0x2000,X:0x4000,Y:0x8000};

// Writes globalThis.render360GuestInput (runtime/game-input.js) into the
// native XInput state: touch, keyboard, mouse and the first gamepad are user
// 0, `pads` the gamepads of users 1 to 3.
let extraPads=0;
export function pushGuestControllerState(bootstrap,input=globalThis.render360GuestInput){
  const set=bootstrap?.exports?.r360_input_set_gamepad;
  if(typeof set!=='function')return false;
  const push=(user,pad)=>{
    const keys=pad?.keys??new Set();
    let buttons=0;
    for(const key of keys)buttons|=XINPUT_BUTTONS[key]??0;
    const trigger=(value,key)=>Math.max(0,Math.min(255,Math.round((Number(value)||0)*255)))||(keys.has(key)?0xFF:0);
    const triggers=trigger(pad?.lt,'LT')|(trigger(pad?.rt,'RT')<<8);
    const axis=v=>Math.max(-32768,Math.min(32767,Math.round((Number(v)||0)*32767)))&0xFFFF;
    // Browser gamepad Y points down; XInput Y points up.
    const left=axis(pad?.lx)|(axis(-(pad?.ly||0))<<16);
    const right=axis(pad?.rx)|(axis(-(pad?.ry||0))<<16);
    set(user,1,buttons,triggers,left>>>0,right>>>0);
  };
  push(0,input);
  const pads=(input?.pads||[]).slice(0,3);
  pads.forEach((pad,i)=>push(i+1,pad));
  for(let i=pads.length;i<extraPads;i++)set(i+1,0,0,0,0,0);
  extraPads=pads.length;
  return true;
}
