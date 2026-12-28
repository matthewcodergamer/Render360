import {mountXdvdfs} from './render360-xdvdfs.mjs';
import {createTitleImage,handoffDefaultXex} from './render360-title-controller.mjs';
import {hasGuestAsyncIo,prepareIsoGuestVfs,runWithGuestVfsRetries} from './render360-guest-vfs.mjs';

const be32=(b,o)=>((b[o]<<24)|(b[o+1]<<16)|(b[o+2]<<8)|b[o+3])>>>0;
const pick=(bootstrap,name)=>bootstrap?.exports?.[name]??bootstrap?.exports?.[`_${name}`];
export function extractXex2EncryptedImageKey(xex){
  if(xex.length<0x18||String.fromCharCode(...xex.subarray(0,4))!=='XEX2')throw new Error('disc default.xex is not XEX2');
  const headerSize=be32(xex,8),securityOffset=be32(xex,0x10);
  if(headerSize<0x18||headerSize>xex.length)throw new Error('disc XEX header size out of bounds');
  if(!securityOffset||securityOffset>headerSize-0x160)throw new Error('disc XEX2 security info is too small for AES key');
  return xex.slice(securityOffset+0x150,securityOffset+0x160);
}

export async function handoffXboxIso({core,bootstrap,isoSource,encryptedSecurityKey=null,useDevkitKey=false,entryBytes=8,scanEntryFunction=false,implementedKernelExports={},initialGprs={},maxDefaultXexBytes=256*1024*1024,vfsHost=null,executeDuringTranslation=true,executeHirCompatibilityFallback=true,guestRun={}}){
  const volume=await mountXdvdfs(isoSource);
  const defaultNode=await volume.stat('/default.xex');
  if(defaultNode.isDirectory)throw new Error('XDVDFS default.xex is a directory');
  if(defaultNode.size<0x18)throw new Error('XDVDFS default.xex is too small');
  if(defaultNode.size>maxDefaultXexBytes)throw new Error(`default.xex exceeds bounded title staging limit ${defaultNode.size}/${maxDefaultXexBytes}`);
  let defaultXex=await volume.readDefaultXex({maxBytes:maxDefaultXexBytes});
  const securityKey=encryptedSecurityKey??extractXex2EncryptedImageKey(defaultXex);
  // Expose the disc to the native kernel file system (game:/d:/\Device\Cdrom0).
  let guestVfs=null;
  try{guestVfs=await prepareIsoGuestVfs({bootstrap,host:vfsHost,volume,file:isoSource});}
  catch(error){guestVfs={available:false,error:error?.message||String(error),fetchPending:async()=>false};}

  const setExecute=pick(bootstrap,'r360_ppc_probe_set_execute_on_translate');
  const getExecute=pick(bootstrap,'r360_ppc_probe_execute_on_translate');
  const callableCountFn=pick(bootstrap,'r360_wasm_backend_call_function_count');
  let previousExecute=1;
  let translationOnly=false;
  if(!executeDuringTranslation){
    if(typeof setExecute!=='function'||typeof getExecute!=='function')throw new Error('browser bootstrap does not support side-effect-free PPC translation mode');
    previousExecute=getExecute()>>>0;
    if((setExecute(0)>>>0)!==0)throw new Error('could not enter side-effect-free PPC translation mode');
    translationOnly=true;
  }

  // guestRun: browser time slicing for the continuous run (render360-guest-fibers.mjs).
  const hostIo=guestVfs?.fetchPending??null;
  // The executable is only needed again when the boot has to be repeated:
  // release it (tens of megabytes) before the title starts running.
  const image=createTitleImage(defaultXex,{reusable:!hasGuestAsyncIo(bootstrap)});
  defaultXex=null;
  const handoffArgs={core,bootstrap,image,encryptedSecurityKey:securityKey,useDevkitKey,entryBytes,scanEntryFunction,implementedKernelExports,initialGprs,hostIo,...guestRun};
  let handoff;
  try{
    handoff=await handoffDefaultXex({...handoffArgs,keepImage:translationOnly&&executeHirCompatibilityFallback});
  }finally{
    if(translationOnly)setExecute(previousExecute?1:0);
  }

  let compatibilityExecution=null;
  if(translationOnly){
    if((handoff.executionStatus>>>0)!==4)throw new Error(`title translation unexpectedly executed guest PPC (status ${handoff.executionStatus>>>0})`);
    const callableFunctionCount=typeof callableCountFn==='function'?(callableCountFn()>>>0):(handoff.translatedFunctionCount>>>0);
    console.info(`[Render360] PPC translation-only entry 0x${(handoff.entry>>>0).toString(16)} produced ${callableFunctionCount} callable WASM functions`);
    if(!callableFunctionCount&&executeHirCompatibilityFallback){
      if(typeof setExecute!=='function'||typeof getExecute!=='function')throw new Error('browser bootstrap cannot enable HIR compatibility execution');
      const beforeFallback=getExecute()>>>0;
      if((setExecute(1)>>>0)!==1)throw new Error('could not enable HIR compatibility execution');
      const translatedOnly={
        entry:handoff.entry>>>0,
        hir:handoff.hir>>>0,
        handoffBytes:handoff.handoffBytes>>>0,
        executionStatus:handoff.executionStatus>>>0,
        executionInstructions:handoff.executionInstructions>>>0,
        translatedFunctionCount:handoff.translatedFunctionCount>>>0,
      };
      console.info(`[Render360] Generated WASM entry unavailable; executing native HIR compatibility path for 0x${(handoff.entry>>>0).toString(16)}`);
      try{
        handoff=await runWithGuestVfsRetries(
          ()=>handoffDefaultXex({...handoffArgs,prepareMainThreadContext:true}),
          {bootstrap,fetchPending:guestVfs?.fetchPending??(async()=>false)},
        );
      }finally{
        setExecute(beforeFallback?1:0);
      }
      compatibilityExecution={
        used:true,
        reason:'generated-wasm-entry-unavailable',
        entry:handoff.entry>>>0,
        translatedOnly,
        executionStatus:handoff.executionStatus>>>0,
        executionInstructions:handoff.executionInstructions>>>0,
        runtimeBoundary:handoff.runtimeBoundary,
        reachedKernelBlocker:handoff.reachedKernelBlocker??null,
      };
      console.info(`[Render360] Native HIR compatibility result status=${compatibilityExecution.executionStatus} instructions=${compatibilityExecution.executionInstructions} boundary=${compatibilityExecution.runtimeBoundary}`);
      handoff={...handoff,entryExecutedDuringTranslation:true,compatibilityExecution};
    }else{
      image.release();
      handoff={...handoff,runtimeBoundary:'translation-only',entryExecutedDuringTranslation:false,compatibilityExecution:null};
    }
  }else{
    handoff={...handoff,entryExecutedDuringTranslation:true,compatibilityExecution:null};
  }
  const guestVfsSummary=guestVfs?{available:guestVfs.available!==false,registered:guestVfs.registered??0,eagerBytes:guestVfs.eagerBytes??0,synchronousReads:!!guestVfs.synchronousReads,error:guestVfs.error??null}:null;
  return {...handoff,guestVfs:guestVfsSummary,inputKind:'xdvdfs',discLayout:volume.layout,discPartitionOffset:volume.partitionOffset,defaultXexBytes:defaultNode.size,securityKeySource:encryptedSecurityKey?'caller':'xex2-security-info',xdvdfsReads:volume.telemetry.reads,xdvdfsBytesRead:volume.telemetry.bytes,xdvdfsMaxRead:volume.telemetry.maxRead};
}
