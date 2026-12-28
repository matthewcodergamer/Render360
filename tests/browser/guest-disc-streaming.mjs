// Boots a synthetic disc title in the page through the real ISO launch path
// (Render360Core -> XDVDFS -> XEX -> guest) that streams a large file, as open
// world games do, and reports what it cost: how often the boot was restarted,
// how many bytes were read from the disc, time and memory.
import {Render360Core} from '../../wasm-core.js';
import {handoffXboxIsoBrowser,loadRender360Bootstrap} from '../../render360-browser-title-runtime.mjs';
import {browserGuestRunOptions} from '../../render360-guest-fibers.mjs';
import {buildSyntheticXex,buildXisoParts,streamingData,streamingFileParts,streamingFileSum,streamingProgram,threadChurnProgram,computeProgram} from '../support/synthetic-title.mjs';

// A locally built core has no published metadata: describe it here.
export async function loadBootstrap(url){
  if(!url)return loadRender360Bootstrap();
  const bytes=new Uint8Array(await (await fetch(url)).arrayBuffer());
  const sha256=[...new Uint8Array(await crypto.subtle.digest('SHA-256',bytes))].map(v=>v.toString(16).padStart(2,'0')).join('');
  const release=(await (await fetch('/xenia_ppc_bootstrap.meta.json')).json()).release;
  const metadata={release,sourceCommit:'0'.repeat(40),sourceRun:'0',sha256,bytes:bytes.byteLength};
  return loadRender360Bootstrap({url,fetchImpl:async u=>u===url?new Response(bytes):new Response(JSON.stringify(metadata))});
}

export default async function({title='stream',mebibytes=20,threads=10,outer=2000,calls=false,compression='none',dataPages=18,extraImports=0,bootstrapUrl=null}={}){
  const bootstrap=await loadBootstrap(bootstrapUrl);
  const core=new Render360Core('/render360_xenia_core.wasm');await core.init();
  const stream=title==='stream';
  const program=stream?streamingProgram({count:mebibytes,blockBytes:1<<20}):title==='compute'?computeProgram({outer,calls}):threadChurnProgram({count:threads});
  const xex=await buildSyntheticXex(program,{dataPages,compression,extraImports,fillData:stream?streamingData('big.bin'):null});
  const files={'default.xex':[xex]};const minstr=()=>bootstrap.exports.r360_hir_total_instructions_millions?.()>>>0,m0=minstr();if(stream)files['big.bin']=streamingFileParts(mebibytes);
  const file=new File(buildXisoParts(files),'synthetic.iso');
  let readBytes=0,reads=0,boots=0;const marks=[];
  const slice=Blob.prototype.slice;
  Blob.prototype.slice=function(a=0,b=this.size,...r){if(this===file){readBytes+=b-a;reads++;}return slice.call(this,a,b,...r);};
  const started=performance.now();const progress=[];
  const guestRun=browserGuestRunOptions({bootstrap,onProgress:m=>progress.push(m)});
  const info=console.info;console.info=(...a)=>{marks.push([Math.round(performance.now()-started),String(a[0]).slice(0,60)]);info(...a);};
  let out;
  try{
    const {result}=await handoffXboxIsoBrowser({core,file,bootstrap,entryBytes:65536,guestRun});
    boots=1+(result.guestVfsFetched?.length||0);
    out={boundary:result.runtimeBoundary,exit:result.kernelBoundary?.export??null,code:result.kernelBoundary?.code??null,wait:result.kernelBoundary?.reason??null};
  }catch(error){out={error:error?.message||String(error)};}
  finally{Blob.prototype.slice=slice;console.info=info;}
  return {guestMinstr:minstr()-m0,mips:Math.round((minstr()-m0)*1000/(performance.now()-started)),xexMiB:Math.round(xex.length/104857.6)/10,marks,...out,expected:stream?streamingFileSum(mebibytes):threads*(threads+1)/2,ms:Math.round(performance.now()-started),boots,reads,readMiB:Math.round(readBytes/1048576),wasmMiB:Math.round(bootstrap.exports.memory.buffer.byteLength/1048576)};
}
