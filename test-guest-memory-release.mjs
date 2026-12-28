// Guest memory a title frees goes back to the host, and pages it never touched
// cost nothing. Streaming titles allocate and free for as long as they run:
// before, every freed block stayed in wasm memory until the browser gave up.
import fs from 'node:fs';
import {createRender360BrowserImports,attachRender360BrowserInstance} from './render360-browser-wasi.mjs';
import {XBOXKRNL_EXPORTS} from './render360-kernel-export-names.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const module=await WebAssembly.compile(fs.readFileSync(wasmPath));
const host=createRender360BrowserImports({onStdout:()=>{},onStderr:()=>{}});
const instance=attachRender360BrowserInstance(host,await WebAssembly.instantiate(module,host.imports));
const e=instance.exports;
const expect=(cond,message)=>{if(!cond)throw new Error(message);};
const ordinals=new Map([...XBOXKRNL_EXPORTS].map(([o,i])=>[i.name,o]));
const k=(name,...args)=>e.r360_kernel_service_call(1,ordinals.get(name),...[...args,0,0,0,0,0,0,0,0].slice(0,8))>>>0;
const memoryMiB=()=>e.memory.buffer.byteLength/1048576;
const committedKiB=()=>e.r360_sparse_guest_memory_committed_kb?.()>>>0;
const w32=(a,v)=>e.r360_sparse_guest_memory_write_u32_be(a>>>0,v>>>0);
const r32=a=>[0,1,2,3].reduce((n,i)=>(n*256+(e.r360_sparse_guest_memory_read_u8((a+i)>>>0)>>>0)),0);
const reset=()=>{e.r360_sparse_guest_memory_reset();e.r360_kernel_runtime_reset();e.r360_kernel_services_reset();
  const b=e.r360_sparse_guest_memory_alloc(1);expect(e.r360_sparse_guest_memory_map(P,1,b,0,3)>>>0,'parameter page');};
const P=0x51000000,MIB=1<<20;
const fill=(base,size,step=4096)=>{for(let o=0;o<size;o+=step)w32(base+o,0xA5A5A5A5);};
const allocVirtual=(size,type=0x3000)=>{w32(P,0);w32(P+4,size);const s=k('NtAllocateVirtualMemory',P,P+4,type,4,0);return {status:s,base:r32(P)>>>0};};
const freeVirtual=base=>{w32(P,base);w32(P+4,0);return k('NtFreeVirtualMemory',P,P+4,0x8000,0);};
const report=[];

// 1. Virtual memory: 4 MiB, 200 times over (800 MiB in total).
reset();let before=memoryMiB();
for(let i=0;i<200;i++){
  const a=allocVirtual(4*MIB);expect(a.status===0,`virtual allocation ${i} failed 0x${a.status.toString(16)}`);
  expect(r32(a.base+123*4096)===0,'new memory is not zero');
  fill(a.base,4*MIB);expect(freeVirtual(a.base)===0,'free failed');
}
report.push(`virtual churn: wasm memory +${memoryMiB()-before} MiB`);
expect(memoryMiB()-before<=16,`freed virtual memory leaks: +${memoryMiB()-before} MiB`);

// 2. The same with 64 KiB pages: the address range must be reused as well.
for(let i=0;i<300;i++){const a=allocVirtual(4*MIB,0x20003000);expect(a.status===0,`large-page allocation ${i}: address space ran out (0x${a.status.toString(16)})`);w32(a.base,1);freeVirtual(a.base);}

// 3. Physical memory: 8 MiB, 100 times over.
reset();before=memoryMiB();
for(let i=0;i<100;i++){
  const a=k('MmAllocatePhysicalMemoryEx',0,8*MIB,0x20000004,0,0xFFFFFFFF,0);expect(a,`physical allocation ${i} failed`);
  expect(r32(a+5*MIB)===0,'reused physical memory is not zero');
  fill(a,8*MIB);k('MmFreePhysicalMemory',0,a);
}
report.push(`physical churn: wasm memory +${memoryMiB()-before} MiB`);
expect(memoryMiB()-before<=24&&committedKiB()<1024,`freed physical memory leaks: +${memoryMiB()-before} MiB, ${committedKiB()} KiB committed`);

// 4. A title that reserves most of the console's memory up front and uses a
// little of it pays for what it uses.
reset();before=memoryMiB();
const big=k('MmAllocatePhysicalMemoryEx',0,384*MIB,0x20000004,0,0xFFFFFFFF,0);expect(big,'384 MiB physical allocation failed');
fill(big,16*MIB);
report.push(`384 MiB reserved, 16 MiB used: ${Math.round(committedKiB()/1024)} MiB committed, wasm memory +${memoryMiB()-before} MiB`);
expect(committedKiB()<=17*1024,'untouched pages use host memory');
// Views of the same physical page (vC0000000) see writes made through vA0000000.
w32(big+300*MIB,0x12345678);
expect(r32(big+300*MIB+0x20000000)===0x12345678,'physical views disagree after the first write');
w32(big+300*MIB+0x20000000+8,0x9ABCDEF0);
expect(r32(big+300*MIB+8)===0x9ABCDEF0,'physical views disagree after a write through the other view');

// 5. Many live physical blocks: placement must not rescan every block per step.
reset();const started=performance.now();const blocks=[];
for(let i=0;i<6000;i++){const a=k('MmAllocatePhysicalMemoryEx',0,4096,4,0,0xFFFFFFFF,0);expect(a,`small physical allocation ${i}`);blocks.push(a);}
const ms=performance.now()-started;
expect(new Set(blocks).size===blocks.length,'physical blocks overlap');
report.push(`6000 small physical blocks in ${Math.round(ms)} ms`);
expect(ms<4000,`physical placement is too slow: ${Math.round(ms)} ms`);

// 6. Partial decommit frees the untouched part only.
reset();const region=allocVirtual(4*MIB);fill(region.base,4*MIB);const full=committedKiB();
w32(P,region.base+MIB);w32(P+4,2*MIB);expect(k('NtFreeVirtualMemory',P,P+4,0x4000,0)===0,'decommit');
expect(full-committedKiB()===2048,`decommit returned ${full-committedKiB()} KiB of 2048`);
expect(r32(region.base)===0xA5A5A5A5&&r32(region.base+3*MIB)===0xA5A5A5A5,'decommit touched its neighbours');

for(const line of report)console.log(line);
console.log('GUEST_MEMORY_RELEASE=PASS');
