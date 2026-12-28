// The title sound player (render360-audio.mjs): smooth output from the core's
// ring at the sound card's rate, short fades instead of clicks when the title
// falls behind, bounded delay, and pause.
import {AUDIO_LATENCY,createAudioPlayer} from './render360-audio.mjs';

const expect=(cond,message)=>{if(!cond)throw new Error(message);};
const RATE=48000,HZ=440;
const tone=(from,count)=>{const s=new Float32Array(count*2);for(let i=0;i<count;i++)s[i*2]=s[i*2+1]=Math.sin((from+i)*2*Math.PI*HZ/RATE)*.5;return s;};
// Largest step between neighbouring samples: a 440 Hz tone at half scale
// moves 0.029 per 48 kHz sample; a click is a jump.
const maxStep=x=>{let m=0;for(let i=1;i<x.length;i++)m=Math.max(m,Math.abs(x[i]-x[i-1]));return m;};

for(const rate of [48000,44100]){
  const player=createAudioPlayer(rate,AUDIO_LATENCY.balanced),out=[];
  let sent=0;
  // The title delivers 256 frames at a time, in bursts of a 60 Hz page frame.
  for(let block=0,time=0;time<4;block++){
    time=block*128/rate;
    while(sent/RATE<Math.ceil(time*60)/60+.09){player.push(tone(sent,256));sent+=256;}
    const l=new Float32Array(128),r=new Float32Array(128);player.render(l,r);out.push(...l);
  }
  const stats=player.stats(),steady=out.slice(rate);
  expect(stats.underruns===0&&stats.skipped===0,`${rate} Hz: ${JSON.stringify(stats)}`);
  expect(maxStep(out)<.04,`${rate} Hz: a click of ${maxStep(out).toFixed(3)}`);
  let crossings=0;for(let i=1;i<steady.length;i++)if(steady[i-1]<0&&steady[i]>=0)crossings++;
  const hz=crossings/(steady.length/rate);
  expect(Math.abs(hz-HZ)<4,`${rate} Hz: the tone came out at ${hz.toFixed(1)} Hz`);
  expect(stats.level>.03&&stats.level<.16,`${rate} Hz: ${(stats.level*1000).toFixed(0)} ms behind`);
}
console.log('TITLE_AUDIO_SMOOTH=PASS');

{
  // The title stops delivering, then comes back.
  const player=createAudioPlayer(RATE,AUDIO_LATENCY.balanced),out=[];
  const render=n=>{for(let i=0;i<n;i++){const l=new Float32Array(128);player.render(l,new Float32Array(128));out.push(...l);}};
  player.push(tone(0,5000));render(80);
  expect(player.stats().underruns===1,`underruns ${player.stats().underruns}`);
  expect(out.slice(-128).every(v=>v===0),'silence after the sound ran out');
  player.push(tone(9000,6000));render(30);
  expect(maxStep(out)<.05,`no click at the gap: ${maxStep(out).toFixed(3)}`);
  // A long stall delivers a second at once: the delay does not stay.
  player.push(tone(0,24000));player.push(tone(24000,16000));
  expect(player.stats().level<.4&&player.stats().skipped>0,`delay after a stall: ${player.stats().level}`);
  player.clear();render(4);expect(player.stats().level===0&&!player.stats().playing,'pause empties the player');
}
console.log('TITLE_AUDIO_GAPS=PASS');

{
  // From the core's ring to the output, across the ring's end.
  const played=[];let script=null;
  globalThis.AudioContext=class{constructor(){this.state='running';this.sampleRate=48000;this.destination={};}
    createGain(){return {gain:{value:1},connect(){}};}
    createScriptProcessor(){return script={connect(){}};}
    resume(){this.state='running';return Promise.resolve();}suspend(){this.state='suspended';return Promise.resolve();}};
  globalThis.addEventListener??=()=>{};
  const audio=await import('./render360-audio.mjs?fresh');
  expect(audio.unlockTitleAudio(),'a tap opens the output');await new Promise(r=>setTimeout(r,5));
  const FRAMES=1024,memory=new WebAssembly.Memory({initial:1}),ring=new Float32Array(memory.buffer,64,FRAMES*2);let written=0,queue=0;
  const run=audio.createTitleAudio({exports:{memory,r360_audio_ring:()=>64,r360_audio_ring_frames:()=>FRAMES,r360_audio_written:()=>written>>>0,r360_audio_set_queue_frames:n=>{queue=n;}}});
  expect(run.available&&queue===AUDIO_LATENCY.balanced.guest,'the title renders ahead as set');
  const block=()=>{const l=new Float32Array(1024),r=new Float32Array(1024);script.onaudioprocess({outputBuffer:{getChannelData:c=>c?r:l}});played.push(...l);};
  for(let slice=0;slice<120;slice++){
    const s=tone(written,800);for(let i=0;i<800;i++){const at=((written+i)%FRAMES)*2;ring[at]=s[i*2];ring[at+1]=s[i*2+1];}
    written+=800;run.pump();
    if(slice>12)while(played.length<(slice-12)*800)block();
  }
  expect(maxStep(played)<.04&&played.some(v=>v>.4),`ring to output: step ${maxStep(played).toFixed(3)}`);
  expect(run.samples===written,'every frame was taken once');
  // Paused: nothing queues up to play on return.
  audio.pauseTitleAudio(true);written+=900;run.pump();audio.pauseTitleAudio(false);
  expect(audio.titleAudioStats().state==='running','sound returns after a pause');
}
console.log('TITLE_AUDIO=PASS');
