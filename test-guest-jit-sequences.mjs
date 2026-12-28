// Short random programs, compiled and interpreted, must leave the same
// registers and memory. What one instruction at a time (test-guest-jit-differential)
// does not reach:
//
// Memory. The guest JIT looks a page up once for several accesses at fixed distances
// from one base register (hir_wasm_jit.cpp PlanWindows). Loads and stores
// around page edges must also stop at the same faults: next to a neighbouring
// page, one mapped elsewhere, a read-only one, a missing one, and in pages that
// get their memory from the first store, also through a second register.
//
// Singles. Values known to be singles stay in f32 locals (IsNarrow): chains of
// single and double arithmetic on ordinary, huge, tiny and invalid numbers.
//
// Usage: node test-guest-jit-sequences.mjs [bootstrap.wasm] [programs]
import './test-node-wasi-safe.mjs';
import fs from 'node:fs';
import {WASI} from 'node:wasi';
import {installGuestJit} from './render360-guest-jit.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const programs=Number(process.argv[3]||400),PAGE=4096,CODE=0x82010000,DATA=0x40000000,OUT=0x50000000;
const module=await WebAssembly.compile(fs.readFileSync(wasmPath));
async function start(jit){
  const wasi=new WASI({version:'preview1',args:[],env:{},preopens:{},returnOnExit:true});
  const imports=wasi.getImportObject(module);
  imports.env||={};imports.env.emscripten_notify_memory_growth=()=>{};
  const instance=await WebAssembly.instantiate(module,imports);wasi.initialize(instance);
  if(jit&&!installGuestJit({exports:instance.exports},{mode:2}))throw new Error('guest JIT unavailable');
  return instance.exports;
}
let seed=0x1234567;const random=n=>{seed=Math.imul(seed^(seed>>>15),0x2C1B3C6D)+0x9E3779B9|0;return ((seed^(seed>>>13))>>>0)%n;};
// The data pages: [backing page, protection] each, null for a missing page.
const LAYOUTS=[
  {name:'neighbours',pages:[[0,3],[1,3],[2,3],[3,3]]},
  {name:'apart',pages:[[0,3],[2,3],[5,3],[1,3]]},
  {name:'the same page twice',pages:[[0,3],[1,3],[1,3],[2,3]]},
  {name:'read-only',pages:[[0,3],[1,1],[2,3],[3,3]]},
  {name:'missing',pages:[[0,3],[1,3],null,[3,3]]},
  {name:'never written',pages:[[0,3],[1,3],[2,3],[3,3]],fresh:true}, // the first store gives them memory
];
const D=(op,rt,ra,d)=>(op<<26|rt<<21|ra<<16|(d&0xFFFF))>>>0;
const LOADS=[[32,4],[34,1],[40,2],[42,2],[48,4,'f'],[50,8,'f'],[58,8]],STORES=[[36,4],[38,1],[44,2],[52,4,'f'],[54,8,'f'],[62,8]];
function program(){
  const words=[],base=DATA+(1+random(2))*PAGE+random(2*140)-140,reach=[1500,96,24][random(3)],split=random(2)===0,delta=random(5)*4;
  words.push(D(15,3,0,OUT>>>16));
  // Two bases in the same pages, read from memory: the compiler cannot relate them.
  words.push(D(32,4,3,0x80),D(32,31,3,0x84));
  // Registers 5-12 and f1-f8 hold recognisable values.
  for(let r=5;r<13;++r)words.push(D(15,r,0,random(65536)),D(24,r,r,random(65536)));
  for(let f=1;f<9;++f)words.push(D(50,f,3,f*8));
  // Split: loads through one base, stores through the other.
  const count=2+random(14);
  for(let n=0;n<count;++n){
    const store=random(5)<2,second=split?store:random(3)===0,[op,size,kind]=(store?STORES:LOADS)[random(store?STORES.length:LOADS.length)];
    let offset=random(reach)-(reach>>1);if(size===8&&op!==50&&op!==54)offset&=~3;
    words.push(D(op,kind?1+random(8):5+random(8),second?31:4,second?offset-delta:offset));
    if(random(12)===0)words.push(D(14,4,4,random(64)-32));      // the base moves
    if(random(12)===0)words.push(D(36,4,3,0x200),D(32,5,3,0x200)); // another base between
  }
  for(let r=4;r<13;++r)words.push(D(62,r,3,0x100+r*8));
  for(let f=1;f<9;++f)words.push(D(54,f,3,0x180+f*8));
  words.push(0x38600001,0x4E800020);  // li r3,1; blr
  return {words,bases:[base,base+delta]};
}
const A=(op,xo,d,a,b,c=0)=>(op<<26|d<<21|a<<16|b<<11|c<<6|xo<<1)>>>0;
const SPECIAL=[0,0x80000000,0x3F800000,0xBF800000,1,0x80000001,0x007FFFFF,0x00800000,0x7F7FFFFF,0xFF7FFFFF,0x7F800000,0xFF800000,0x7FC00000,0x3F800001,0x33800000,0x4B800001];
const single=()=>{const k=random(8);return k===0?SPECIAL[random(SPECIAL.length)]:k<3?(random(2)*0x80000000+random(0x7F800000))>>>0:(random(2)*0x80000000+(0x3C+random(8)<<24)+random(1<<24))>>>0;};
function floats(){
  const words=[D(15,3,0,OUT>>>16)],f=()=>1+random(8);
  for(let r=1;r<9;++r)words.push(random(5)?D(48,r,3,r*4):D(50,r,3,r*8));  // lfs, some lfd
  const count=4+random(20);
  for(let n=0;n<count;++n){
    const k=random(20);
    if(k<8)words.push([A(59,21,f(),f(),f()),A(59,20,f(),f(),f()),A(59,25,f(),f(),0,f()),A(59,18,f(),f(),f())][k&3]);  // fadds fsubs fmuls fdivs
    else if(k<11)words.push(A(59,28+random(4),f(),f(),f(),f()));                                                        // fmsubs fmadds fnmsubs fnmadds
    else if(k<14)words.push(A(63,[40,72,264,136][random(4)],f(),0,f()));                                                // fneg fmr fabs fnabs
    else if(k===14)words.push(A(63,23,f(),f(),f(),f()));                                                                // fsel
    else if(k===15)words.push(A(63,12,f(),0,f()));                                                                      // frsp
    else if(k===16)words.push(A(63,random(2)?21:20,f(),f(),f()));                                                       // fadd fsub
    else if(k===17)words.push(A(63,0,random(8)<<2,f(),f()));                                                            // fcmpu
    else words.push(random(2)?D(52,f(),3,0x40+random(8)*4):D(48,f(),3,4+random(16)*4));                                 // stfs lfs
  }
  words.push(0x7CA00026,D(36,5,3,0x100));  // mfcr r5; stw
  for(let r=1;r<9;++r)words.push(D(54,r,3,0x180+r*8));
  words.push(0x38600001,0x4E800020);
  return {words,bases:[],input:Array.from({length:24},single)};
}
// Which NaN comes out is not defined for WebAssembly.
const isNan=(high,low,double)=>double?(high&0x7FF00000)===0x7FF00000&&!!((high&0xFFFFF)|low):(high&0x7F800000)===0x7F800000&&!!(high&0x7FFFFF);
function canonical(out){
  for(let a=0x40;a<0x60;a+=4)if(isNan(out[2+a/4],0,false))out[2+a/4]=0x7FC00000;
  for(let a=0x188;a<0x1C8;a+=8)if(isNan(out[2+a/4],out[3+a/4],true)){out[2+a/4]=0x7FF80000;out[3+a/4]=0;}
  return out;
}
function run(e,layout,{words,bases,input},fill){
  e.r360_ppc_probe_reset();e.r360_sparse_guest_memory_reset();
  const map=(address,pages)=>{const id=e.r360_sparse_guest_memory_alloc(8)>>>0;pages.forEach((p,i)=>{if(p&&!e.r360_sparse_guest_memory_map(address+i*PAGE>>>0,1,id,p[0],p[1]))throw new Error('map failed');});return id;};
  // Filled through a writable view of the same backing.
  const data=map(DATA,layout.pages);e.r360_sparse_guest_memory_map(0x60000000,8,data,0,3);map(OUT,[[0,3]]);
  if(!layout.fresh)for(let a=0;a<6*PAGE;a+=4)e.r360_sparse_guest_memory_write_u32_be(0x60000000+a,fill(a));
  for(let a=0;a<128;a+=4)e.r360_sparse_guest_memory_write_u32_be(OUT+a,(0x3FF00000+(a*0x1357913))>>>0);
  input?.forEach((v,i)=>e.r360_sparse_guest_memory_write_u32_be(OUT+i*4,v));
  bases.forEach((b,i)=>e.r360_sparse_guest_memory_write_u32_be(OUT+0x80+i*4,b));
  const buffer=e.r360_ppc_probe_input_buffer()>>>0;
  new Uint8Array(e.memory.buffer).set(words.flatMap(w=>[w>>>24,(w>>>16)&255,(w>>>8)&255,w&255]),buffer);
  if((e.r360_ppc_probe_load_at(CODE,buffer,words.length*4)>>>0)!==words.length*4)throw new Error('code load failed');
  e.r360_ppc_probe_set_execute_on_translate(1);e.r360_ppc_probe_set_initial_lr(0xBCBCBCBCn);
  const hir=e.r360_ppc_probe_translate_scanned_at(CODE)>>>0,status=e.r360_ppc_probe_correctness_status()>>>0;
  const out=[hir?1:0,status];
  const read=address=>{if(!e.r360_sparse_guest_memory_read_u32_be(address>>>0,buffer))throw new Error(`cannot read 0x${address.toString(16)}`);return new Uint32Array(e.memory.buffer,buffer,1)[0];};
  for(let a=0;a<0x1C8;a+=4)out.push(read(OUT+a));
  for(let a=0;a<6*PAGE;a+=4)out.push(read(0x60000000+a));
  return out;
}
const reference=await start(false),compiled=await start(true);
const text=words=>words.map(w=>w.toString(16).padStart(8,'0')).join(' ');
function compare(name,layout,code,fill,after=x=>x){
  const want=after(run(reference,layout,code,fill)),got=after(run(compiled,layout,code,fill)),at=want.findIndex((v,i)=>v!==got[i]);
  if(at>=0)throw new Error(`${name}: word ${at} is 0x${got[at].toString(16)}, expected 0x${want[at].toString(16)}\n${text(code.words)}\n${text(code.input||code.bases)}`);
  return want[1]===3;
}
let faults=0;
for(let n=0;n<programs;++n){
  const layout=LAYOUTS[n%LAYOUTS.length],salt=random(1<<30);
  if(!compare(`memory ${n} (${layout.name})`,layout,program(),a=>(Math.imul(a+salt,0x9E3779B1)>>>0)&0x7F7FFFFF))++faults;
}
for(let n=0;n<programs;++n)if(!compare(`singles ${n}`,{pages:[],fresh:true},floats(),()=>0,canonical))throw new Error(`singles ${n} did not finish`);
const functions=compiled.r360_jit_stat(0)>>>0;
if(functions<2*programs||!faults||faults>programs/2)throw new Error(`${functions} compiled functions, ${faults} faults in ${programs} memory programs`);
console.log(`GUEST_JIT_SEQUENCES memory=${programs} (${faults} faults) singles=${programs} PASS`);
