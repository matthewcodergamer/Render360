// A guest thread that spins (db16cyc) while nothing else can run leaves the
// wait to the page (guest_fibers.cpp HostWaitsForGuest). It must leave once
// per wait, also when its time slice is over at the same moment: a second
// switch on top of an unfinished one corrupted the core.
//
// Usage: node test-guest-fiber-spin-wait.mjs [bootstrap.wasm]
import './test-node-wasi-safe.mjs';
import fs from 'node:fs';
import {WASI} from 'node:wasi';
import {installGuestJit} from './render360-guest-jit.mjs';
import {runWithGuestFibers} from './render360-guest-fibers.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const BASE=0x82010000;
const program=spins=>Uint8Array.from([
  0x3C600000|(spins>>>16),   // lis   r3, spins@h
  0x60630000|(spins&0xFFFF), // ori   r3, r3, spins@l
  0x7C6903A6,                // mtctr r3
  0x38600000,                // li    r3, 0
  0x7FFFFB78,                // 1: db16cyc
  0x38630001,                // addi  r3, r3, 1
  0x4200FFF8,                // bdnz  1b
  0x4E800020,                // blr
].flatMap(w=>[w>>>24,(w>>>16)&255,(w>>>8)&255,w&255]));
const module=await WebAssembly.compile(fs.readFileSync(wasmPath));

// Compiled code waits at each spin, the interpreter every 4096 instructions.
for(const {jit,spins} of [{jit:false,spins:200000},{jit:true,spins:1000}]){
  const code=program(spins);
  const wasi=new WASI({version:'preview1',args:[],env:{},preopens:{},returnOnExit:true});
  const imports=wasi.getImportObject(module);
  imports.env||={};imports.env.emscripten_notify_memory_growth=()=>{};
  const instance=await WebAssembly.instantiate(module,imports);
  wasi.initialize(instance);
  const e=instance.exports,bootstrap={exports:e};
  if(jit&&!installGuestJit(bootstrap,{mode:2}))throw new Error('guest JIT unavailable');
  e.r360_ppc_probe_reset();
  const buffer=e.r360_ppc_probe_input_buffer()>>>0;
  new Uint8Array(e.memory.buffer,buffer,code.length).set(code);
  if((e.r360_ppc_probe_load_at(BASE,buffer,code.length)>>>0)!==code.length)throw new Error('code load failed');
  e.r360_ppc_probe_set_execute_on_translate(1);
  e.r360_ppc_probe_set_initial_lr(0xBCBCBCBCn);
  let slices=0,idleUs=0;
  const take=e.r360_fiber_take_idle_us;
  const counted={exports:{...e,r360_fiber_take_idle_us:()=>{const us=take()>>>0;idleUs+=us;return us;}}};
  const {result,fibers}=await runWithGuestFibers(counted,()=>e.r360_ppc_probe_translate_scanned_at(BASE)>>>0,{sliceMs:1,onSlice:()=>{++slices;}});
  const label=jit?'compiled':'interpreted';
  if(!result||(e.r360_ppc_probe_correctness_status()>>>0)!==3)throw new Error(`${label}: the spinning thread did not return`);
  const text=(offset,s)=>{const b=new TextEncoder().encode(`${s}\0`);new Uint8Array(e.memory.buffer,buffer+offset,b.length).set(b);return buffer+offset;};
  if(!(e.r360_ppc_probe_compare_register(text(0,'r3'),text(64,String(spins)))>>>0))throw new Error(`${label}: wrong loop count after ${fibers.switches} switches`);
  if(!idleUs)throw new Error(`${label}: the wait was never left to the page (${slices} slices)`);
  console.log(`GUEST_FIBER_SPIN_WAIT ${label} slices=${slices} idle_ms=${(idleUs/1000).toFixed(1)} PASS`);
}
