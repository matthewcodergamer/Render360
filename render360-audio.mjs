// Plays the sound the title renders. The core mixes it into a 48 kHz stereo
// ring (src/xenia_web_bootstrap/xma_decoder.cpp, r360_audio_*); each host
// slice copies what is new to an AudioWorklet, which plays on its own thread
// and so keeps going while the page's thread runs the guest.
//
// Browsers only start sound from a tap, click or key press: call
// unlockTitleAudio() in the handler that starts the title. Later presses try
// again (iOS suspends the context when a call comes in or the page is left).

// Seconds of sound kept ahead: the delay, and the longest stall that cannot
// be heard. `guest` is the part the title renders early, in 5.3 ms frames.
export const AUDIO_LATENCY={
  low:{guest:10,start:.04,target:.055},
  balanced:{guest:18,start:.07,target:.095},
  safe:{guest:36,start:.14,target:.19},
};

// The worklet. It is self-contained source text so that the page, tests and
// the script-processor fallback run the same player.
export function createAudioPlayer(outputRate,{start=.07,target=.095}={}){
  const RATE=48000,CAP=48000; // one second
  const ring=new Float32Array(CAP*2);
  let write=0,read=0,position=0,playing=false,gain=0,smooth=0,underruns=0,skipped=0,lastL=0,lastR=0;
  const level=()=>write-read-position;
  return {
    configure(o){if(o.start)start=o.start;if(o.target)target=o.target;},
    push(samples){
      const n=samples.length>>1;
      for(let i=0;i<n;i++){const at=((write+i)%CAP)*2;ring[at]=samples[i*2];ring[at+1]=samples[i*2+1];}
      write+=n;
      // Far behind (the page was stopped for a while): skip to the present.
      const most=Math.min(CAP-2048,RATE*(target*2+.15));
      if(level()>most){const drop=Math.floor(level()-RATE*target);read+=drop;skipped+=drop;gain=0;}
    },
    clear(){read=write;position=0;playing=false;gain=0;smooth=0;},
    stats:()=>({level:level()/RATE,underruns,skipped,playing}),
    render(left,right){
      const count=left.length;
      if(!playing&&level()>=RATE*start){playing=true;smooth=level();}
      // The title's clock and the sound card's differ slightly: play up to
      // half a percent faster or slower to stay near the target delay.
      smooth+=(level()-smooth)*.02;
      const drift=Math.max(-.005,Math.min(.005,(smooth/(RATE*target)-1)*.01));
      const exact=outputRate===RATE&&Math.abs(drift)<.0015&&position===0;
      const step=exact?1:RATE/outputRate*(1+drift);
      for(let i=0;i<count;i++){
        if(playing&&level()<step+1){playing=false;underruns++;}
        if(playing){
          const a=(read%CAP)*2,b=((read+1)%CAP)*2,t=position;
          lastL=ring[a]+(ring[b]-ring[a])*t;lastR=ring[a+1]+(ring[b+1]-ring[a+1])*t;
          position+=step;const whole=Math.floor(position);read+=whole;position-=whole;
          if(exact)position=0;
          if(gain<1)gain=Math.min(1,gain+1/128);
        }else if(gain>0)gain=Math.max(0,gain-1/128); // fade, do not click
        left[i]=lastL*gain;right[i]=lastR*gain;
      }
    },
  };
}
const workletSource=()=>`const createAudioPlayer=${createAudioPlayer.toString()};
registerProcessor('render360-audio',class extends AudioWorkletProcessor{
  constructor(o){super();this.player=createAudioPlayer(sampleRate,o.processorOptions||{});this.blocks=0;
    this.port.onmessage=({data})=>{if(data instanceof Float32Array)this.player.push(data);else if(data==='clear')this.player.clear();else this.player.configure(data);};}
  process(_,[out]){this.player.render(out[0],out[1]||out[0]);if(++this.blocks%64===0)this.port.postMessage(this.player.stats());return true;}
});`;

let context=null,node=null,opening=null,settings={enabled:true,latency:'balanced',volume:1},output=null,lastStats=null,listening=false;

function readSettings(){
  const s=globalThis.render360AudioSettings;
  if(s)settings={...settings,...s};
  return settings;
}
async function openOutput(){
  const latency=AUDIO_LATENCY[settings.latency]||AUDIO_LATENCY.balanced;
  output=context.createGain();output.gain.value=settings.volume;output.connect(context.destination);
  if(context.audioWorklet&&typeof AudioWorkletNode==='function'){
    try{
      const url=URL.createObjectURL(new Blob([workletSource()],{type:'text/javascript'}));
      try{await context.audioWorklet.addModule(url);}finally{URL.revokeObjectURL(url);}
      const worklet=new AudioWorkletNode(context,'render360-audio',{numberOfInputs:0,outputChannelCount:[2],processorOptions:latency});
      worklet.port.onmessage=({data})=>{lastStats=data;};
      worklet.connect(output);
      node={push:s=>worklet.port.postMessage(s,[s.buffer]),clear:()=>worklet.port.postMessage('clear'),configure:o=>worklet.port.postMessage(o),kind:'worklet'};
      return;
    }catch(error){console.warn('[Render360] audio worklet unavailable:',error?.message||error);}
  }
  const player=createAudioPlayer(context.sampleRate,latency),script=context.createScriptProcessor(1024,0,2);
  script.onaudioprocess=({outputBuffer:b})=>{player.render(b.getChannelData(0),b.getChannelData(1));lastStats=player.stats();};
  script.connect(output);
  node={push:s=>player.push(s),clear:()=>player.clear(),configure:o=>player.configure(o),kind:'script'};
}

// Call from a tap, click or key press.
export function unlockTitleAudio(){
  readSettings();
  const Context=globalThis.AudioContext||globalThis.webkitAudioContext;
  if(!Context||!settings.enabled)return false;
  // Sound of a game, not of a web page: play with the ring switch off.
  try{if(navigator.audioSession)navigator.audioSession.type='playback';}catch{}
  if(!context||context.state==='closed'){
    try{context=new Context({latencyHint:'interactive',sampleRate:48000});}
    catch{try{context=new Context();}catch{return false;}}
    node=null;opening=openOutput().catch(error=>console.warn('[Render360] sound is unavailable:',error));
  }
  if(context.state!=='running'&&!paused)context.resume?.().catch?.(()=>{});
  if(!listening&&globalThis.addEventListener){
    listening=true;
    for(const type of ['pointerdown','touchend','keydown'])addEventListener(type,()=>{if(context&&context.state!=='running'&&!paused&&settings.enabled)context.resume?.().catch?.(()=>{});},{capture:true,passive:true});
  }
  return true;
}
let paused=false;
export function pauseTitleAudio(on){
  paused=!!on;
  if(!context)return;
  if(paused){node?.clear();context.suspend?.().catch?.(()=>{});}
  else context.resume?.().catch?.(()=>{});
}
// Applies {enabled, latency, volume 0..1}.
export function configureTitleAudio(next){
  settings={...settings,...next};
  if(output)output.gain.value=settings.enabled?settings.volume:0;
  node?.configure(AUDIO_LATENCY[settings.latency]||AUDIO_LATENCY.balanced);
}
export function titleAudioStats(){return {state:context?.state??'none',kind:node?.kind??null,...lastStats};}

// Connects a title run to the output; `pump` after every slice.
export function createTitleAudio(bootstrap){
  const e=bootstrap?.exports;
  if(typeof e?.r360_audio_written!=='function')return {pump(){},stop(){},available:false};
  readSettings();
  const capacity=e.r360_audio_ring_frames()>>>0;
  let read=e.r360_audio_written()>>>0,total=0;
  const latency=()=>AUDIO_LATENCY[settings.latency]||AUDIO_LATENCY.balanced;
  e.r360_audio_set_queue_frames?.(latency().guest);
  node?.clear();
  let applied=settings.latency;
  return {
    available:true,
    get samples(){return total;},
    pump(){
      const written=e.r360_audio_written()>>>0;
      let count=(written-read)>>>0;
      if(!count)return 0;
      if(applied!==settings.latency){applied=settings.latency;e.r360_audio_set_queue_frames?.(latency().guest);}
      if(count>capacity)count=capacity;
      const from=(written-count)>>>0;read=written;total+=count;
      if(!node||paused||!settings.enabled||context?.state!=='running')return count;
      const ring=new Float32Array(e.memory.buffer,e.r360_audio_ring()>>>0,capacity*2),out=new Float32Array(count*2);
      const at=from%capacity,first=Math.min(count,capacity-at);
      out.set(ring.subarray(at*2,(at+first)*2));
      if(first<count)out.set(ring.subarray(0,(count-first)*2),first*2);
      node.push(out);
      return count;
    },
    stop(){node?.clear();},
  };
}
