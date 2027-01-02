// Two things a game's C runtime does that nested host calls have to get right:
//  - longjmp: `blr` back into a function several frames up (libjpeg's error
//    handler in Limbo's image loader);
//  - call chains deeper than the return-address table used to be (64 frames,
//    Limbo's physics callbacks): past it the code after each call ran twice.
//
// Usage: node test-guest-longjmp-deep-calls.mjs [bootstrap.wasm]
import './test-node-wasi-safe.mjs';
import fs from 'node:fs';
import {WASI} from 'node:wasi';
import {installGuestJit} from './render360-guest-jit.mjs';
import {runWithGuestFibers} from './render360-guest-fibers.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const BASE=0x82010000,STACK=0x70000000,STACK_BYTES=0xC000,READ=1,WRITE=2;

// The few PowerPC instructions the programs use.
const d=(op,rt,ra,imm)=>((op<<26)|(rt<<21)|(ra<<16)|(imm&0xFFFF))>>>0;
const addi=(rt,ra,imm)=>d(14,rt,ra,imm),li=(rt,imm)=>addi(rt,0,imm);
const lwz=(rt,off,ra)=>d(32,rt,ra,off),stw=(rs,off,ra)=>d(36,rs,ra,off),stwu=(rs,off,ra)=>d(37,rs,ra,off);
const cmpwi=(ra,imm)=>d(11,0,ra,imm);
const add=(rt,ra,rb)=>((31<<26)|(rt<<21)|(ra<<16)|(rb<<11)|(266<<1))>>>0;
const mr=(ra,rs)=>((31<<26)|(rs<<21)|(ra<<16)|(rs<<11)|(444<<1))>>>0;
const mflr=rt=>(0x7C0802A6|(rt<<21))>>>0,mtlr=rs=>(0x7C0803A6|(rs<<21))>>>0;
const blr=0x4E800020;
const branch=(word,label)=>({word,label});
const b=l=>branch(0x48000000,l),bl=l=>branch(0x48000001,l),beq=l=>branch(0x41820000,l),bne=l=>branch(0x40820000,l);

function assemble(source){
  const labels=new Map(),words=[];
  for(const item of source){if(typeof item==='string')labels.set(item,words.length);else words.push(item);}
  return words.map((item,i)=>{
    if(typeof item==='number')return item;
    const disp=(labels.get(item.label)-i)*4,mask=(item.word>>>26)===18?0x03FFFFFC:0xFFFC;
    return (item.word|(disp&mask))>>>0;
  });
}
const prologue=[mflr(12),stw(12,-8,1),stwu(1,-0x60,1)];
const epilogue=[addi(1,1,0x60),lwz(12,-8,1),mtlr(12),blr];

// F calls setjmp, then G -> H, and H longjmps back into F.
const longjmp=assemble([
  ...prologue,li(30,0),li(31,200),
  'loop',bl('F'),add(30,30,3),addi(31,31,-1),cmpwi(31,0),bne('loop'),
  mr(3,30),...epilogue,
  'F',...prologue,addi(4,1,0x20),bl('setjmp'),cmpwi(3,0),bne('resumed'),
  bl('G'),li(3,-1),b('done'),
  'resumed',addi(3,3,100),
  'done',...epilogue,
  'setjmp',mflr(11),stw(11,0,4),stw(1,4,4),li(3,0),blr,
  'G',...prologue,bl('H'),li(3,-2),...epilogue,
  'H',...prologue,lwz(11,0,4),lwz(1,4,4),mtlr(11),li(3,1),blr,
]);
// 300 nested calls; r29 counts how often the code after a call runs.
const deep=assemble([
  ...prologue,li(29,0),li(3,300),bl('R'),
  d(7,3,3,1000),add(3,3,29),...epilogue,   // mulli r3, r3, 1000
  'R',...prologue,cmpwi(3,0),beq('bottom'),addi(3,3,-1),bl('R'),addi(29,29,1),addi(3,3,1),b('out'),
  'bottom',li(3,0),
  'out',...epilogue,
]);

const module=await WebAssembly.compile(fs.readFileSync(wasmPath));
for(const [name,words,expected] of [['longjmp',longjmp,200*101],['deep-calls',deep,300*1000+300]]){
  for(const jit of [false,true]){
    const label=`${name} ${jit?'compiled':'interpreted'}`;
    const code=Uint8Array.from(words.flatMap(w=>[w>>>24,(w>>>16)&255,(w>>>8)&255,w&255]));
    const wasi=new WASI({version:'preview1',args:[],env:{},preopens:{},returnOnExit:true});
    const imports=wasi.getImportObject(module);
    imports.env||={};imports.env.emscripten_notify_memory_growth=()=>{};
    const instance=await WebAssembly.instantiate(module,imports);
    wasi.initialize(instance);
    const e=instance.exports,bootstrap={exports:e};
    if(jit&&!installGuestJit(bootstrap,{mode:2}))throw new Error('guest JIT unavailable');
    e.r360_ppc_probe_reset();
    const buffer=e.r360_ppc_probe_input_buffer()>>>0;
    // A guest stack below r1.
    const pages=STACK_BYTES/4096,backing=e.r360_sparse_guest_memory_alloc(pages)>>>0;
    if(!(e.r360_sparse_guest_memory_map(STACK,pages,backing,0,READ|WRITE)>>>0))throw new Error('stack mapping failed');
    e.r360_ppc_probe_set_initial_gpr(1,BigInt(STACK+STACK_BYTES-0x100));
    new Uint8Array(e.memory.buffer,buffer,code.length).set(code);
    if((e.r360_ppc_probe_load_at(BASE,buffer,code.length)>>>0)!==code.length)throw new Error('code load failed');
    e.r360_ppc_probe_set_execute_on_translate(1);
    e.r360_ppc_probe_set_initial_lr(0xBCBCBCBCn);
    const {result}=await runWithGuestFibers(bootstrap,()=>e.r360_ppc_probe_translate_scanned_at(BASE)>>>0);
    const status=e.r360_ppc_probe_correctness_status()>>>0;
    if(!result||status!==3)throw new Error(`${label}: did not return (status ${status})`);
    const text=(offset,s)=>{const t=new TextEncoder().encode(`${s}\0`);new Uint8Array(e.memory.buffer,buffer+offset,t.length).set(t);return buffer+offset;};
    if(!(e.r360_ppc_probe_compare_register(text(0,'r3'),text(64,String(expected)))>>>0))throw new Error(`${label}: wrong r3, expected ${expected}`);
    console.log(`GUEST_CONTROL_FLOW ${label} r3=${expected} PASS`);
  }
}
