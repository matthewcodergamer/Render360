// Render360 guest virtual file system bridge.
//
// Registers the title's disc or package contents with the native kernel VFS
// (kernel_xboxkrnl_services.cpp), which serves NtCreateFile/NtReadFile the way
// Xenia's VirtualFileSystem + DiscImageDevice/StfsContainerDevice do. Paths are
// relative to \Device\Cdrom0; the kernel maps game: and d: onto it.
//
// File bytes reach the kernel in one of two ways:
//   * attached into wasm memory up front (small files, or prefetched), or
//   * a host descriptor registered with the WASI host whose readSync() can
//     answer synchronously (Node title runner, FileReaderSync in a worker,
//     or a warm in-memory cache in the page).
// A read the host cannot answer synchronously makes that guest thread wait in
// place while the page reads the bytes (runWithGuestFibers `hostIo`), as a
// console thread waits for the disc drive. Only a core without that support
// (r360_fiber_set_host_io) stops at a "host I/O" boundary and is re-run.
import {createStfsEntrySource} from './render360-stfs-browser-extractor.mjs';

const pick=(bootstrap,name)=>bootstrap?.exports?.[name]??bootstrap?.exports?.[`_${name}`];
const FILE_ATTRIBUTE_READONLY=0x01;
const FILE_ATTRIBUTE_DIRECTORY=0x10;
const FILE_ATTRIBUTE_NORMAL=0x80;

export function hasGuestVfs(bootstrap){
  return ['r360_vfs_reset','r360_vfs_path_buffer','r360_vfs_register','r360_vfs_data_buffer'].every(n=>typeof pick(bootstrap,n)==='function');
}

/**
 * Register files with the native kernel VFS.
 * @param files [{path, size, directory?, hostFd?, hostOffset?, data?}]
 * @returns {{registered:number, attachedBytes:number, entries:Map<string,number>}}
 */
export function registerGuestVfs(bootstrap,files,{reset=true}={}){
  if(!hasGuestVfs(bootstrap))return {available:false,registered:0,attachedBytes:0,entries:new Map()};
  if(reset)pick(bootstrap,'r360_vfs_reset')();
  const memory=bootstrap.exports.memory;
  const pathBuffer=pick(bootstrap,'r360_vfs_path_buffer')()>>>0;
  const register=pick(bootstrap,'r360_vfs_register');
  const encoder=new TextEncoder();
  const entries=new Map();
  let attachedBytes=0;
  for(const file of files){
    const path=String(file.path).replace(/\//g,'\\').replace(/^\\+/,'');
    if(!path)continue;
    const bytes=encoder.encode(path);
    if(bytes.length>=1024)throw new Error(`guest path too long for VFS: ${path}`);
    new Uint8Array(memory.buffer,pathBuffer,bytes.length).set(bytes);
    const size=file.directory?0:Number(file.size||0);
    const attributes=file.directory?(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_READONLY):(FILE_ATTRIBUTE_NORMAL|FILE_ATTRIBUTE_READONLY);
    const hostOffset=Number(file.hostOffset||0);
    const id=register(bytes.length,size>>>0,Math.floor(size/2**32)>>>0,attributes,(file.hostFd||0)>>>0,hostOffset>>>0,Math.floor(hostOffset/2**32)>>>0)>>>0;
    if(!id)throw new Error(`native VFS rejected ${path}`);
    entries.set(path.toLowerCase(),id);
    if(file.data&&!file.directory){attachGuestVfsData(bootstrap,id,file.data);attachedBytes+=file.data.byteLength;}
  }
  return {available:true,registered:entries.size,attachedBytes,entries};
}

export function attachGuestVfsData(bootstrap,id,data){
  const bytes=data instanceof Uint8Array?data:new Uint8Array(data);
  const ptr=pick(bootstrap,'r360_vfs_data_buffer')(id>>>0)>>>0;
  if(!ptr)throw new Error(`native VFS could not allocate ${bytes.byteLength} bytes for entry ${id}`);
  if(bytes.byteLength)new Uint8Array(bootstrap.exports.memory.buffer,ptr,bytes.byteLength).set(bytes);
}

/** The file a host-I/O boundary is waiting for, or null. */
export function pendingGuestVfsRead(bootstrap){
  const entry=pick(bootstrap,'r360_vfs_host_io_entry')?.()>>>0;
  if(!entry)return null;
  const length=pick(bootstrap,'r360_vfs_entry_path')(entry)>>>0;
  const pathBuffer=pick(bootstrap,'r360_vfs_path_buffer')()>>>0;
  const path=new TextDecoder().decode(new Uint8Array(bootstrap.exports.memory.buffer,pathBuffer,length));
  return {entry,path,offset:pick(bootstrap,'r360_vfs_host_io_offset')()>>>0,length:pick(bootstrap,'r360_vfs_host_io_length')()>>>0,hostErrno:pick(bootstrap,'r360_vfs_host_io_errno')()>>>0};
}

/** Recursively list an XDVDFS volume as VFS files with absolute image offsets. */
export async function listXdvdfsVfsFiles(volume){
  const files=[];
  const walk=async(dir,prefix)=>{
    const entries=await volume.list(dir);
    for(const entry of entries){
      const path=prefix?`${prefix}\\${entry.name}`:entry.name;
      if(entry.isDirectory){
        files.push({path,directory:true});
        await walk(`${dir==='/'?'':dir}/${entry.name}`,path);
      }else{
        files.push({path,size:entry.size,imageOffset:volume.partitionOffset+entry.startSector*2048});
      }
    }
  };
  await walk('/','');
  return files;
}

/** List a mounted STFS package (wasm-core mountStfs result) as VFS files. */
export function listStfsVfsFiles(mount){
  const entries=Array.isArray(mount?.entries)?mount.entries:[];
  const byIndex=new Map(entries.map(e=>[e.index,e]));
  const pathOf=(entry,depth=0)=>{
    if(depth>64)throw new Error('STFS directory chain too deep');
    const parent=byIndex.get(entry.parentIndex);
    return parent&&parent!==entry?`${pathOf(parent,depth+1)}\\${entry.name}`:entry.name;
  };
  return entries.map(entry=>({path:pathOf(entry),directory:!!entry.directory,size:entry.directory?0:entry.length>>>0,stfsIndex:entry.index}));
}

const KIB=1024,MIB=1024*1024;
const MIN_WINDOW=512*KIB,MAX_WINDOW=8*MIB;

/** Phones and tablets: the browser ends a page that uses too much memory. */
export function isMobileBrowser(nav=globalThis.navigator){
  return /iphone|ipad|ipod|android|mobile/i.test(nav?.userAgent||'')||(nav?.platform==='MacIntel'&&nav?.maxTouchPoints>1);
}

/** Host memory for recently read disc data: less on phones and tablets. */
export function guestDiscCacheBytes(nav=globalThis.navigator){
  return (isMobileBrowser(nav)?24:64)*MIB;
}

/**
 * Smaller caches of translated code and GPU textures on phones and tablets.
 * Both are recreated on demand, so a smaller limit costs time, not
 * correctness; desktops keep the core's own limits (192 MB and 384/768 MB).
 */
export function applyMemoryLimits(bootstrap,nav=globalThis.navigator){
  if(!isMobileBrowser(nav))return false;
  bootstrap?.exports?.r360_hir_cache_set_budget_mb?.(96);
  bootstrap?.exports?.r360_gpu_texture_set_limits_mb?.(128,256);
  return true;
}

/**
 * Least-recently-used cache of file ranges shared by the readers of one title.
 * readSync() answers from it (a read may be answered in part: the kernel asks
 * again for the rest); ensure() fills it asynchronously. A stream of
 * sequential reads doubles its window up to 8 MiB and is read ahead while the
 * guest is still using the previous window, so it rarely waits; scattered
 * reads stay small.
 */
export function createStreamingCache({maxBytes=guestDiscCacheBytes(),maxExtents=512}={}){
  const extents=new Set();  // {source, start, end, bytes, window, ahead}
  const stats={waits:0,reads:0,readBytes:0,readAheads:0,evictions:0};
  let cachedBytes=0;
  const touch=x=>{extents.delete(x);extents.add(x);};  // Set order = age
  const find=(source,offset)=>{for(const x of extents)if(x.source===source&&offset>=x.start&&offset<x.end)return x;return null;};
  const evict=keep=>{
    for(const x of extents){
      if(cachedBytes<=maxBytes&&extents.size<=maxExtents)return;
      if(x===keep||x.pending)continue;
      extents.delete(x);cachedBytes-=x.end-x.start;stats.evictions++;
    }
  };
  // Starts reading [start, end) and resolves to its extent. The extent is
  // registered at once, so a second request for it waits instead of rereading.
  const load=(source,start,end,window)=>{
    const x={source,start,end,bytes:null,window,ahead:false,pending:null};
    extents.add(x);cachedBytes+=end-start;stats.reads++;stats.readBytes+=end-start;
    x.pending=source.read(start,end-start).then(bytes=>{
      if(bytes.byteLength!==end-start)throw new Error(`short read ${bytes.byteLength}/${end-start} at ${start}`);
      x.bytes=bytes;x.pending=null;evict(x);return x;
    }).catch(error=>{x.pending=null;if(extents.delete(x))cachedBytes-=end-start;throw error;});
    x.pending.catch(()=>{});  // read-ahead failures surface on the real read
    return x.pending;
  };
  // A window starts at `start`, inside the file, and stops at cached data.
  const windowEnd=(source,start,window,limit)=>{
    let end=Math.min(start+window,limit);
    for(const x of extents)if(x.source===source&&x.start>start&&x.start<end)end=x.start;
    return end;
  };
  return {
    stats,
    get cachedBytes(){return cachedBytes;},
    clear(){extents.clear();cachedBytes=0;},
    reader(source){
      const limitOf=()=>source.size;
      return {
        synchronous:false,
        readSync(offset,length){
          const x=find(source,offset);
          if(!x?.bytes)return null;
          touch(x);
          const end=Math.min(offset+length,x.end);
          if(x.window>MIN_WINDOW&&!x.ahead&&end-x.start>(x.end-x.start)/2){
            x.ahead=true;
            const limit=x.limit??limitOf();
            if(x.end<limit&&!find(source,x.end)){
              const window=Math.min(x.window*2,MAX_WINDOW),stop=windowEnd(source,x.end,window,limit);
              stats.readAheads++;
              load(source,x.end,stop,window).then(next=>{next.limit=limit;},()=>{});
            }
          }
          return x.bytes.subarray(offset-x.start,end-x.start);
        },
        // Makes bytes at `offset` readable (whole: all `length` of them).
        // `limit`: end of the file the range belongs to.
        async ensure(offset,length,{limit=limitOf(),whole=false}={}){
          stats.waits++;
          const end=whole?Math.min(offset+length,limit):Math.min(offset+1,limit);
          let at=offset;
          while(at<end){
            const cached=find(source,at);
            if(cached){
              // Still being read ahead: wait for it; if that failed, read it here.
              if(cached.pending)await cached.pending.catch(()=>{});
              if(cached.bytes)at=cached.end;
              continue;
            }
            const before=find(source,at-1);
            const window=before&&at===before.end?Math.min(before.window*2,MAX_WINDOW):MIN_WINDOW;
            const wanted=Math.min(Math.max(window,offset+length-at),MAX_WINDOW);
            const x=await load(source,at,windowEnd(source,at,wanted,limit),Math.max(window,Math.min(wanted,MAX_WINDOW)));
            x.limit=limit;at=x.end;
          }
        },
      };
    },
  };
}

const blobSource=blob=>({size:Number(blob.size),read:async(offset,length)=>new Uint8Array(await blob.slice(offset,offset+length).arrayBuffer())});

/**
 * Reader over a Blob/File for the WASI host. In a worker it reads through
 * FileReaderSync; on the page it serves ranges from the streaming cache that
 * ensure() fills asynchronously and otherwise reports "not yet".
 */
export function createBlobHostReader(blob,{maxCacheBytes=guestDiscCacheBytes(),cache=null}={}){
  if(typeof FileReaderSync==='function'){
    const syncReader=new FileReaderSync();
    return {synchronous:true,cachedBytes:0,async ensure(){},
      readSync:(offset,length)=>new Uint8Array(syncReader.readAsArrayBuffer(blob.slice(offset,offset+length)))};
  }
  const store=cache??createStreamingCache({maxBytes:maxCacheBytes});
  return Object.defineProperty(store.reader(blobSource(blob)),'cachedBytes',{get:()=>store.cachedBytes});
}

/** The core can wait in place for asynchronous file reads. */
export function hasGuestAsyncIo(bootstrap){
  return ['r360_fiber_set_host_io','r360_fiber_take_host_io','r360_fiber_complete_host_io'].every(n=>typeof pick(bootstrap,n)==='function');
}

/**
 * Re-run a title handoff while it stops only because a game file is not yet
 * readable synchronously. fetchPending(pending) must make that file readable
 * (attach it or warm the host cache) and resolve true, or false to stop.
 * Title boots are deterministic, so a re-run reaches the same read again.
 */
export async function runWithGuestVfsRetries(runOnce,{bootstrap,fetchPending,maxRetries=128,onRetry=null}={}){
  let result=await runOnce();
  const fetched=[];
  for(let attempt=1;attempt<=maxRetries;attempt++){
    if(result?.kernelBoundary?.kind!=='guest-wait-blocked'||result.kernelBoundary.waitReason!==4)break;
    const pending=pendingGuestVfsRead(bootstrap);
    if(!pending||!(await fetchPending(pending)))break;
    fetched.push(pending.path);
    onRetry?.(pending,attempt);
    result=await runOnce();
  }
  if(result&&typeof result==='object')result.guestVfsFetched=fetched;
  return result;
}

// ---------------------------------------------------------------------------
// Launch-flow helpers used by the browser bridges.

const EAGER_FILE_LIMIT=512*1024;
const EAGER_TOTAL_LIMIT=24*1024*1024;
const MAX_ON_DEMAND_FILE=256*1024*1024;

/** A bare default.xex launch: the executable is the only disc file. */
export function prepareXexGuestVfs({bootstrap,defaultXex,file=null,host=null}){
  if(file&&host?.registerHostFile&&hasGuestAsyncIo(bootstrap)){
    // Read on demand from the player's file instead of keeping a copy.
    host.releaseHostFiles?.();
    const reader=createBlobHostReader(file),hostFd=host.registerHostFile(reader);
    const registration=registerGuestVfs(bootstrap,[{path:'default.xex',size:file.size,hostFd}]);
    return {...registration,source:'xex',asyncReads:true,fetchPending:async pending=>{await reader.ensure(pending.offset,pending.length);return true;}};
  }
  const registration=registerGuestVfs(bootstrap,[{path:'default.xex',size:defaultXex.byteLength,data:defaultXex}]);
  return {...registration,source:'xex',fetchPending:async()=>false};
}

/**
 * STFS/LIVE/PIRS/CON package. Files are read out of the package as the title
 * asks for them, through the block map of each entry. With a core that cannot
 * wait for them, small files are extracted up front and everything else the
 * first time the title reads it (followed by a re-run of the boot).
 */
export async function prepareStfsGuestVfs({core,bootstrap,host=null,file,mount,defaultXex=null,onProgress=null,eagerFileLimit=EAGER_FILE_LIMIT,eagerTotalLimit=EAGER_TOTAL_LIMIT}){
  const files=listStfsVfsFiles(mount);
  const byPath=new Map(files.map(f=>[f.path.toLowerCase(),f]));
  if(host?.registerHostFile&&hasGuestAsyncIo(bootstrap)&&typeof FileReaderSync!=='function'){
    host.releaseHostFiles?.();
    const cache=createStreamingCache();
    const entries=new Map(mount.entries.map(e=>[e.index,e]));
    for(const f of files){
      if(f.directory)continue;
      f.reader=cache.reader(createStfsEntrySource(file,{entry:entries.get(f.stfsIndex),stfs:mount.stfs}));
      f.hostFd=host.registerHostFile(f.reader);
    }
    const registration=registerGuestVfs(bootstrap,files);
    return {...registration,source:'stfs',eagerBytes:0,asyncReads:true,cache,fetchPending:async pending=>{
      const f=byPath.get(pending.path);
      if(!f?.reader)return false;
      await f.reader.ensure(pending.offset,pending.length);
      return true;
    }};
  }
  let eagerBytes=0;
  for(const f of files){
    if(f.directory)continue;
    if(defaultXex&&f.path.toLowerCase()==='default.xex'){f.data=defaultXex;continue;}
    if(f.size>eagerFileLimit||eagerBytes+f.size>eagerTotalLimit)continue;
    const extracted=await core.extractStfsEntry(file,f.stfsIndex,{captureLimit:Math.max(1,f.size)});
    if(extracted.complete&&extracted.fullyCaptured){f.data=extracted.captured;eagerBytes+=f.size;onProgress?.({path:f.path,bytes:eagerBytes});}
  }
  const registration=registerGuestVfs(bootstrap,files);
  const fetchPending=async pending=>{
    const f=byPath.get(pending.path);
    if(!f||f.directory||f.size>MAX_ON_DEMAND_FILE)return false;
    const extracted=await core.extractStfsEntry(file,f.stfsIndex,{captureLimit:Math.max(1,f.size),maxRequests:1<<20});
    if(!extracted.complete||!extracted.fullyCaptured)return false;
    attachGuestVfsData(bootstrap,pending.entry,extracted.captured);
    return true;
  };
  return {...registration,source:'stfs',eagerBytes,fetchPending};
}

/**
 * XDVDFS disc image: every file is a contiguous extent of the image, served
 * through one host descriptor. Small files are warmed into the reader cache.
 */
export async function prepareIsoGuestVfs({bootstrap,host,volume,file,eagerFileLimit=EAGER_FILE_LIMIT,eagerTotalLimit=EAGER_TOTAL_LIMIT}){
  const listed=await listXdvdfsVfsFiles(volume);
  const asyncReads=hasGuestAsyncIo(bootstrap);
  host?.releaseHostFiles?.();
  // Without asynchronous reads a title boot repeats its reads from the start,
  // so everything it has read must stay cached.
  const cache=createStreamingCache(asyncReads?{}:{maxBytes:256*MIB});
  const reader=createBlobHostReader(file,{cache});
  const hostFd=host?.registerHostFile?host.registerHostFile(reader):0;
  const byPath=new Map();
  let eagerBytes=0;
  const files=listed.map(f=>{
    if(f.directory)return f;
    byPath.set(f.path.toLowerCase(),f);
    return {...f,hostFd,hostOffset:f.imageOffset};
  });
  if(hostFd&&!reader.synchronous&&!asyncReads){
    for(const f of byPath.values()){
      if(f.size>eagerFileLimit||eagerBytes+f.size>eagerTotalLimit)continue;
      await reader.ensure(f.imageOffset,f.size,{limit:f.imageOffset+f.size,whole:true});eagerBytes+=f.size;
    }
  }
  const registration=registerGuestVfs(bootstrap,files);
  const fetchPending=async pending=>{
    const f=byPath.get(pending.path);
    if(!f||!hostFd)return false;
    const start=Math.min(pending.offset,f.size),length=Math.min(f.size-start,pending.length);
    if(length<=0)return false;
    // Only the requested range plus read-ahead, never the whole large file.
    await reader.ensure(f.imageOffset+start,asyncReads?length:Math.min(f.size-start,Math.max(length,8*MIB)),{limit:f.imageOffset+f.size,whole:!asyncReads});
    return true;
  };
  return {...registration,source:'xdvdfs',hostFd,eagerBytes,cache,asyncReads,synchronousReads:reader.synchronous,fetchPending};
}
