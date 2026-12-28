// Builds small, original Xbox 360 titles for tests: a PPC program with real
// xboxkrnl imports inside an encrypted retail-style XEX2, optionally LZX
// ("normal") compressed as most disc games are, on an XDVDFS disc image.
// Works in Node and in the browser (no Node built-ins). No game data.
import {XBOXKRNL_EXPORTS} from '../../render360-kernel-export-names.mjs';

export const IMAGE_BASE=0x82000000;
const PAGE=0x10000,SECTOR=2048;
const RETAIL_KEY=new Uint8Array([0x20,0xB1,0x85,0xA5,0x9D,0x28,0xFD,0xC3,0x40,0x58,0x3F,0xBB,0x08,0x96,0xBF,0x91]);
const le16=(a,o,v)=>{a[o]=v&255;a[o+1]=(v>>>8)&255;};
const le32=(a,o,v)=>{le16(a,o,v&0xffff);le16(a,o+2,v>>>16);};
const be16=(a,o,v)=>{a[o]=(v>>>8)&255;a[o+1]=v&255;};
const be32=(a,o,v)=>{be16(a,o,v>>>16);be16(a,o+2,v&0xffff);};
const ascii=(a,o,s)=>{for(let i=0;i<s.length;i++)a[o+i]=s.charCodeAt(i);};
const concat=parts=>{const out=new Uint8Array(parts.reduce((n,p)=>n+p.length,0));let o=0;for(const p of parts){out.set(p,o);o+=p.length;}return out;};

async function aesCbc(key,data){
  const k=await crypto.subtle.importKey('raw',key,'AES-CBC',false,['encrypt']);
  // WebCrypto always adds a padding block; XEX bodies have none.
  return new Uint8Array(await crypto.subtle.encrypt({name:'AES-CBC',iv:new Uint8Array(16)},k,data)).slice(0,data.length);
}
const sha1=async data=>new Uint8Array(await crypto.subtle.digest('SHA-1',data));

/** Minimal PPC assembler: enough for loops, memory access and kernel calls. */
export class PpcProgram{
  constructor(){this.words=[];this.labels=new Map();this.fixups=[];this.imports=[];}
  emit(w){this.words.push(w>>>0);return this;}
  label(name){this.labels.set(name,this.words.length);return this;}
  li(d,v){return this.emit(0x38000000|(d<<21)|(v&0xffff));}
  addi(d,a,v){return this.emit(0x38000000|(d<<21)|(a<<16)|(v&0xffff));}
  addis(d,a,v){return this.emit(0x3C000000|(d<<21)|(a<<16)|(v&0xffff));}
  li32(d,v){this.emit(0x3C000000|(d<<21)|((v>>>16)&0xffff));return this.emit(0x60000000|(d<<21)|(d<<16)|(v&0xffff));}
  mr(d,s){return this.emit(0x7C000378|(s<<21)|(d<<16)|(s<<11));}
  add(d,a,b){return this.emit(0x7C000214|(d<<21)|(a<<16)|(b<<11));}
  stw(s,off,a){return this.emit(0x90000000|(s<<21)|(a<<16)|(off&0xffff));}
  lwz(d,off,a){return this.emit(0x80000000|(d<<21)|(a<<16)|(off&0xffff));}
  cmplw(a,b){return this.emit(0x7C000040|(a<<16)|(b<<11));}
  cmplwi(a,v){return this.emit(0x28000000|(a<<16)|(v&0xffff));}
  branch(base,name){this.fixups.push([this.words.length,name,base]);return this.emit(base);}
  b(name){return this.branch(0x48000000,name);}
  blt(name){return this.branch(0x41800000,name);}
  bne(name){return this.branch(0x40820000,name);}
  beq(name){return this.branch(0x41820000,name);}
  blr(){return this.emit(0x4E800020);}
  /** Address of a label in the loaded image. */
  la(d,name){this.fixups.push([this.words.length,name,'hi']);this.emit(0x3C000000|(d<<21));this.fixups.push([this.words.length,name,'lo']);return this.emit(0x60000000|(d<<21)|(d<<16));}
  /** Calls an xboxkrnl export by name through its import thunk (r3.. set by the caller). */
  call(name){
    let slot=this.imports.indexOf(name);if(slot<0)slot=this.imports.push(name)-1;
    const thunk=IMAGE_BASE+0x1000+slot*8+4;
    this.li32(11,thunk);this.emit(0x7D6903A6);return this.emit(0x4E800421);
  }
  finish(codeAddress){
    for(const [at,name,kind] of this.fixups){
      if(!this.labels.has(name))throw new Error(`undefined label ${name}`);
      const target=codeAddress+this.labels.get(name)*4,delta=(this.labels.get(name)-at)*4;
      if(kind==='hi')this.words[at]|=target>>>16;
      else if(kind==='lo')this.words[at]|=target&0xffff;
      else this.words[at]=(kind|((kind&~1)===0x48000000?delta&0x03FFFFFC:delta&0xFFFC))>>>0;
    }
    return this.words;
  }
}

function ordinal(name){for(const [o,info] of XBOXKRNL_EXPORTS)if(info.name===name)return o;throw new Error(`unknown xboxkrnl export ${name}`);}

// LZX stream of uncompressed blocks (first bit: no E8 translation), as a
// valid encoder may produce: enough to exercise the real decoder at any size.
function lzxStored(payload){
  const parts=[];const BLOCK=0xF000;  // fits a 64 KiB window and its framing
  let first=true;
  for(let o=0;o<payload.length;o+=BLOCK){
    const chunk=payload.subarray(o,Math.min(payload.length,o+BLOCK));
    let bits=(first?'0':'')+'011'+chunk.length.toString(2).padStart(24,'0');first=false;
    while(bits.length%16)bits+='0';
    const head=[];for(let i=0;i<bits.length;i+=16){const w=parseInt(bits.slice(i,i+16),2);head.push(w&255,w>>>8);}
    parts.push(new Uint8Array([...head,1,0,0,0,1,0,0,0,1,0,0,0]),chunk);
    if(chunk.length&1)parts.push(new Uint8Array(1));
  }
  return concat(parts);
}
// XEX "normal" framing: hashed blocks of 16-bit length-prefixed LZX chunks.
async function normalBlocks(stream){
  const CHUNK=0x7FFE,PER_BLOCK=32;const blocks=[];
  for(let o=0;o<stream.length;){
    const parts=[];
    for(let i=0;i<PER_BLOCK&&o<stream.length;i++){const c=stream.subarray(o,Math.min(stream.length,o+CHUNK));o+=c.length;const h=new Uint8Array(2);be16(h,0,c.length);parts.push(h,c);}
    parts.push(new Uint8Array(2));
    let body=concat(parts);const total=24+body.length,pad=(16-total%16)%16;
    if(pad)body=concat([body,new Uint8Array(pad)]);
    blocks.push(body);
  }
  // Each block starts with the next block's size and SHA-1: link backwards.
  let next=new Uint8Array(24);const out=new Array(blocks.length);
  for(let i=blocks.length-1;i>=0;i--){out[i]=concat([next,blocks[i]]);next=new Uint8Array(24);be32(next,0,out[i].length);next.set(await sha1(out[i]),4);}
  return {body:concat(out),firstSize:out[0].length,firstHash:next.slice(4)};
}

/**
 * @param program PpcProgram, entered at its first word
 * @param dataPages 64 KiB read/write pages after the code page (IMAGE_BASE+0x10000)
 * @param compression 'none' | 'normal'
 * @param extraImports unused kernel imports to register (import-table size tests)
 */
export async function buildSyntheticXex(program,{dataPages=2,compression='none',extraImports=0,fillData=null}={}){
  const codeRva=0x4000,pages=1+dataPages,imageSize=pages*PAGE;
  const image=new Uint8Array(imageSize),nt=0x80,opt=nt+24,sh=opt+224;
  const words=program.finish(IMAGE_BASE+codeRva);
  if(codeRva+words.length*4>PAGE)throw new Error('synthetic program too large');
  ascii(image,0,'MZ');le32(image,0x3c,nt);le32(image,nt,0x4550);le16(image,nt+4,0x01F2);le16(image,nt+6,2);le16(image,nt+20,224);le16(image,nt+22,0x0102);
  le16(image,opt,0x10B);le32(image,opt+16,codeRva);le32(image,opt+28,IMAGE_BASE);le32(image,opt+32,0x1000);le32(image,opt+36,0x200);le32(image,opt+56,imageSize);le32(image,opt+60,0x400);le16(image,opt+68,14);
  ascii(image,sh,'.text');le32(image,sh+8,PAGE-0x1000);le32(image,sh+12,0x1000);le32(image,sh+16,PAGE-0x1000);le32(image,sh+20,0x1000);le32(image,sh+36,0x60000020);
  ascii(image,sh+40,'.data');le32(image,sh+48,imageSize-PAGE);le32(image,sh+52,PAGE);le32(image,sh+56,imageSize-PAGE);le32(image,sh+60,PAGE);le32(image,sh+76,0xC0000040|0);
  words.forEach((w,i)=>be32(image,codeRva+i*4,w));
  if(fillData)fillData(image.subarray(PAGE));
  const names=[...program.imports];
  const records=names.map(ordinal);
  // Unused imports: distinct real ordinals first, then repeats are avoided by address.
  const all=[...XBOXKRNL_EXPORTS].filter(([,i])=>i.kind!=='variable').map(([o])=>o);
  for(let i=0;i<extraImports;i++)records.push(all[i%all.length]);
  if(0x1000+records.length*8>codeRva)throw new Error('too many synthetic imports');
  records.forEach((o,i)=>{be32(image,0x1000+i*8,o);be32(image,0x1004+i*8,0x01000000|o);});

  let body=image,normal=null;
  if(compression==='normal'){normal=await normalBlocks(lzxStored(image));body=normal.body;}
  const impBytes=28+0x28+records.length*8;
  const sec=0x120,secSize=0x184+pages*0x18,ffi=(sec+secSize+15)&~15,exec=ffi+0x30,imp=exec+0x20,headerSize=(imp+impBytes+0x7ff)&~0x7ff;
  const h=new Uint8Array(headerSize);
  ascii(h,0,'XEX2');be32(h,4,1);be32(h,8,headerSize);be32(h,0x10,sec);be32(h,0x14,5);
  [[0x3ff,ffi],[0x10100,IMAGE_BASE+codeRva],[0x10201,IMAGE_BASE],[0x103ff,imp],[0x40006,exec]].forEach(([k,v],i)=>{be32(h,0x18+i*8,k);be32(h,0x1c+i*8,v);});
  be32(h,ffi,normal?36:8);be16(h,ffi+4,1);be16(h,ffi+6,normal?2:0);
  if(normal){be32(h,ffi+8,0x10000);be32(h,ffi+12,normal.firstSize);h.set(normal.firstHash,ffi+16);}
  be32(h,exec,0xAABBCCDD);be32(h,exec+0x0c,0xFFED0360);
  be32(h,imp,impBytes);be32(h,imp+4,16);be32(h,imp+8,1);ascii(h,imp+12,'xboxkrnl.exe');
  const lib=imp+28;be32(h,lib,0x28+records.length*8);be32(h,lib+0x18,1);be32(h,lib+0x1c,0x10000);be32(h,lib+0x20,0x10000);be16(h,lib+0x26,records.length*2);
  records.forEach((_,i)=>{be32(h,lib+0x28+i*8,IMAGE_BASE+0x1000+i*8);be32(h,lib+0x2c+i*8,IMAGE_BASE+0x1004+i*8);});
  be32(h,sec,secSize);be32(h,sec+4,imageSize);be32(h,sec+0x110,IMAGE_BASE);be32(h,sec+0x178,0xffffffff);be32(h,sec+0x17c,0x08000000);be32(h,sec+0x180,pages);
  for(let i=0;i<pages;i++)be32(h,sec+0x184+i*0x18,0x10|(i?2:1));
  const session=Uint8Array.from({length:16},(_,i)=>(0x5D+i*13)&255);
  h.set(await aesCbc(RETAIL_KEY,session),sec+0x150);
  return concat([h,await aesCbc(session,body)]);
}

/** XDVDFS (XISO) disc: header parts plus each file's own parts, never copied. */
export function buildXisoParts(files){
  const names=Object.keys(files).sort((a,b)=>a.toLowerCase()<b.toLowerCase()?-1:1);
  const size=f=>f.reduce((n,p)=>n+(p.length??p.size),0);
  const table=new Uint8Array(SECTOR).fill(0xff);let at=0,sector=64;const entries=[];
  for(const name of names){
    const parts=files[name],bytes=size(parts),len=14+name.length;
    entries.push({at,sector,parts,bytes});
    table.fill(0,at,at+14);le32(table,at+4,sector);le32(table,at+8,bytes);table[at+12]=0x80;table[at+13]=name.length;ascii(table,at+14,name);
    sector+=Math.ceil(bytes/SECTOR);at+=(len+3)&~3;
  }
  // A right-leaning tree in name order is a valid XDVDFS directory.
  entries.forEach((e,i)=>{if(entries[i+1])le16(table,e.at+2,entries[i+1].at/4);});
  const head=new Uint8Array(64*SECTOR);
  ascii(head,32*SECTOR,'MICROSOFT*XBOX*MEDIA');le32(head,32*SECTOR+0x14,33);le32(head,32*SECTOR+0x18,SECTOR);ascii(head,32*SECTOR+0x7ec,'MICROSOFT*XBOX*MEDIA');
  head.set(table,33*SECTOR);
  const parts=[head];
  for(const e of entries){parts.push(...e.parts);const pad=(SECTOR-e.bytes%SECTOR)%SECTOR;if(pad)parts.push(new Uint8Array(pad));}
  return parts;
}

// Data page layout shared by the programs below.
const DATA=IMAGE_BASE+PAGE,ATTRS=0x00,NAME=0x10,TEXT=0x40,HANDLE=0x100,IOSB=0x110,OFFSET=0x120,ARG=0x130;

/**
 * Opens game:\<file> and reads `count` blocks of `blockBytes`, `stride` bytes
 * apart, summing the first word of each. Exits through
 * HalReturnToFirmware(sum) so the host can check every byte arrived.
 */
export function streamingProgram({count,blockBytes,stride=blockBytes}){
  const p=new PpcProgram();
  p.li32(31,DATA).addi(3,31,HANDLE).li32(4,0x80100000).mr(5,31).addi(6,31,IOSB).li(7,1).li(8,0x60).call('NtOpenFile');
  p.li(30,0).li(29,0).li(28,0).li32(27,count).li32(26,stride).li32(25,blockBytes).addis(24,31,1);
  p.label('loop');
  p.li(0,0).stw(0,OFFSET,31).stw(29,OFFSET+4,31);
  p.lwz(3,HANDLE,31).li(4,0).li(5,0).li(6,0).addi(7,31,IOSB).mr(8,24).mr(9,25).addi(10,31,OFFSET).call('NtReadFile');
  p.cmplwi(3,0).bne('fail');
  p.lwz(12,IOSB+4,31).cmplw(12,25).bne('fail');
  p.lwz(12,0,24).add(30,30,12).add(29,29,26).addi(28,28,1).cmplw(28,27).blt('loop');
  p.mr(3,30).call('HalReturnToFirmware').blr();
  p.label('fail').li32(3,0x0BAD0000).call('HalReturnToFirmware').blr();
  return p;
}
export function streamingData(fileName){
  const path=`game:\\${fileName}`;
  return data=>{
    be32(data,ATTRS,0xFFFFFFFD);be32(data,ATTRS+4,DATA+NAME);be32(data,ATTRS+8,0x40);
    be16(data,NAME,path.length);be16(data,NAME+2,path.length+1);be32(data,NAME+4,DATA+TEXT);ascii(data,TEXT,path);
  };
}

/** A file of `mebibytes` 1 MiB parts; the first word of each part is its index * 7 + 1. */
export function streamingFileParts(mebibytes){
  return Array.from({length:mebibytes},(_,i)=>{const part=new Uint8Array(1<<20);be32(part,0,i*7+1);part[part.length-1]=i&255;return part;});
}
export const streamingFileSum=mebibytes=>{let s=0;for(let i=0;i<mebibytes;i++)s=(s+i*7+1)>>>0;return s;};

/**
 * Creates `count` guest threads one after another (each adds its number to a
 * counter and returns), waiting for and closing each, as streaming engines
 * do. Exits with the counter.
 */
export function threadChurnProgram({count}){
  const p=new PpcProgram();
  p.li32(31,DATA).li(28,0).li32(27,count).li(0,0).stw(0,ARG,31);
  p.label('loop');
  p.addi(3,31,HANDLE).li32(4,0x10000).li(5,0).li(6,0).la(7,'worker').addi(8,28,1).li(9,0).call('ExCreateThread');
  p.cmplwi(3,0).bne('fail');
  p.lwz(3,HANDLE,31).li(4,1).li(5,0).li(6,0).call('NtWaitForSingleObjectEx');
  p.lwz(3,HANDLE,31).call('NtClose');
  p.addi(28,28,1).cmplw(28,27).blt('loop');
  p.lwz(3,ARG,31).call('HalReturnToFirmware').blr();
  p.label('fail').li32(3,0x0BAD0000).call('HalReturnToFirmware').blr();
  p.label('worker').li32(12,DATA).lwz(10,ARG,12).add(10,10,3).stw(10,ARG,12).li(3,0).blr();
  return p;
}
/**
 * CPU work: `outer` x 60000 iterations of loads, stores and arithmetic, with a
 * guest function call every `callEvery` iterations (0: none).
 */
export function computeProgram({outer,calls=false}){
  const p=new PpcProgram();
  p.li32(31,DATA).li(28,0).li32(27,outer).li(30,0);
  p.label('outer').li(29,0).li32(26,60000);
  p.label('inner');
  p.lwz(12,ARG,31).add(12,12,29).stw(12,ARG,31).add(30,30,12);
  if(calls)p.mr(3,30).branch(0x48000001,'leaf');
  p.addi(29,29,1).cmplw(29,26).blt('inner');
  p.addi(28,28,1).cmplw(28,27).blt('outer');
  p.mr(3,30).call('HalReturnToFirmware').blr();
  p.label('leaf').addi(3,3,7).add(30,30,3).blr();
  return p;
}
export {DATA as SYNTHETIC_DATA};
