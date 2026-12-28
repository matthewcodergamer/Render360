// Boots original synthetic Xbox 360 titles (tests/support/synthetic-title.mjs:
// no game data) from an ISO through the page's own launch path, covering what
// big disc games need: large and LZX-compressed executables, hundreds of
// imports, streaming files much larger than the disc cache, many short-lived
// threads, and a guest thread whose start routine is itself the hot loop.
import fs from 'node:fs';
import {Blob as NodeBlob,File as NodeFile} from 'node:buffer';
import {createHash} from 'node:crypto';
import {Render360Core} from './wasm-core.js';
import {handoffXboxIsoBrowser,loadRender360Bootstrap} from './render360-browser-title-runtime.mjs';
import {browserGuestRunOptions} from './render360-guest-fibers.mjs';
import * as synthetic from './tests/support/synthetic-title.mjs';

const wasmPath=process.argv[2]||'build/xenia-ppc-bootstrap/xenia_ppc_bootstrap.wasm';
const bytes=fs.readFileSync(wasmPath);
const metadata={release:JSON.parse(fs.readFileSync('xenia_ppc_bootstrap.meta.json')).release,sourceCommit:'0'.repeat(40),sourceRun:'0',sha256:createHash('sha256').update(bytes).digest('hex'),bytes:bytes.length};
const expect=(cond,message)=>{if(!cond)throw new Error(message);};
const quiet=()=>{};
for(const name of ['info','debug'])console[name]=quiet;

async function boot(name,program,{files={},xex={},maxMs=60000}={}){
  const image=await synthetic.buildSyntheticXex(program,xex);
  const iso=new (globalThis.File??NodeFile)(synthetic.buildXisoParts({'default.xex':[image],...files}),'synthetic.iso');
  const bootstrap=await loadRender360Bootstrap({url:'core',metadataUrl:'meta',onStdout:quiet,onStderr:quiet,
    fetchImpl:async url=>new Response(url==='core'?bytes:JSON.stringify(metadata))});
  const core=new Render360Core('file:///package-core-not-served');await core.init();  // embedded copy
  const started=performance.now();
  const guestRun=browserGuestRunOptions({bootstrap});
  const {result}=await handoffXboxIsoBrowser({core,file:iso,bootstrap,entryBytes:65536,guestRun});
  const ms=Math.round(performance.now()-started);
  const boundary=result.kernelBoundary??{};
  expect(boundary.export==='HalReturnToFirmware',`${name}: stopped at ${result.runtimeBoundary} ${boundary.export??''} ${boundary.reason??''}`);
  expect(ms<maxMs,`${name}: took ${ms} ms`);
  const memory=bootstrap.exports.memory.buffer.byteLength/1048576;
  console.log(`${name}: exit ${boundary.code>>>0}, ${ms} ms, ${Math.round(image.length/104857.6)/10} MiB executable, ${memory} MiB core memory`);
  return {code:boundary.code>>>0,ms,memory,restarts:result.guestVfsFetched?.length||0,bootstrap};
}
const {streamingProgram,streamingData,streamingFileParts,streamingFileSum,threadChurnProgram,computeProgram}=synthetic;
const stream=async(name,count,xex={})=>{
  const run=await boot(name,streamingProgram({count,blockBytes:1<<20}),{files:{'big.bin':streamingFileParts(count)},xex:{dataPages:18,fillData:streamingData('big.bin'),...xex}});
  expect(run.code===streamingFileSum(count),`${name}: read the wrong bytes (${run.code} != ${streamingFileSum(count)})`);
  return run;
};

// 1. A file larger than the disc cache streams in one boot; it used to restart
//    the whole boot for every part not yet read, then give up.
const big=await stream('stream 160 MiB',160);
expect(big.restarts===0,`streaming restarted the boot ${big.restarts} times`);
expect(big.memory<=64,`streaming grew core memory to ${big.memory} MiB`);
// 2. LZX-compressed executable (most retail discs): a 256 KiB limit refused it.
await stream('LZX executable',4,{compression:'normal',dataPages:200});
// 3. 32 MiB image in 520 pages with 500 more imports: both tables were 256 long.
await stream('32 MiB LZX executable, 500 imports',4,{compression:'normal',dataPages:515,extraImports:500});
// 4. 100 threads, one after another: creation used to stop for good at 31.
{const run=await boot('100 guest threads',threadChurnProgram({count:100}));
  expect(run.code===5050,`threads: sum ${run.code}`);
  expect(run.memory<=192,`finished threads keep their stacks: ${run.memory} MiB`);}
// 5. The primary thread's own loop runs compiled code, not the interpreter.
{const run=await boot('hot loop in a start routine',computeProgram({outer:40}));
  let word=0,sum=0;for(let o=0;o<40;o++)for(let i=0;i<60000;i++){word=(word+i)>>>0;sum=(sum+word)>>>0;}
  expect(run.code===sum,`hot loop: wrong result ${run.code} != ${sum}`);
  expect(run.bootstrap.exports.r360_jit_osr_entries()>>>0,'the loop stayed in the interpreter');}
console.log('SYNTHETIC_TITLE_BOOT=PASS');
process.exit(0);
