// createStfsEntrySource (large coalesced reads) against extractStfsEntryBrowser
// (one block at a time) and against an independent model of the package layout,
// for contiguous and chained files that cross level-0, -1 and -2 hash tables.
import assert from 'node:assert/strict';
import {createStfsEntrySource,extractStfsEntryBrowser,readStfsEntryBytes} from './render360-stfs-browser-extractor.mjs';

const BLOCK=4096,HEADER=0x971A,BASE=0xA000,TOTAL=29100;
// Read-only package: one hash table before every 170 data blocks, one more
// before every 28900 (from block 170 on), one more from block 28900 on.
const physical=b=>BASE+BLOCK*(b+Math.floor(b/170)+1+(b>=170?Math.floor(b/28900)+1:0)+(b>=28900?1:0));
const tableOf=b=>physical(Math.floor(b/170)*170)-BLOCK;
const END=0xFFFFFF;

// Chained file: hops around the package so that no run is longer than 5 blocks.
const CHAINED=2000,chain=[];
{const used=new Set();let at=165;
  while(chain.length<CHAINED){for(let i=0;i<5&&chain.length<CHAINED;i++){const b=(at+i)%TOTAL;if(!used.has(b)){used.add(b);chain.push(b);}}at=(at+7919)%TOTAL;}}
const next=new Map(chain.map((b,i)=>[b,chain[i+1]??END]));

// The package is generated on demand; only what is asked for exists.
const dataAt=new Map(),tableAt=new Map();
for(let b=0;b<TOTAL;b++){dataAt.set(physical(b),b);tableAt.set(tableOf(b),Math.floor(b/170)*170);}
assert.equal(dataAt.size,TOTAL);
for(const offset of tableAt.keys())assert.ok(!dataAt.has(offset),'model: a hash table overlaps data');
const byteAt=(block,i)=>(block*31+i*7+(i>>8))&255;
let requests=0,requested=0;
const read=(start,end)=>{
  const out=new Uint8Array(end-start);
  for(let page=Math.floor(start/BLOCK)*BLOCK;page<end;page+=BLOCK){
    const bytes=new Uint8Array(BLOCK);
    if(dataAt.has(page)){const b=dataAt.get(page);for(let i=0;i<BLOCK;i++)bytes[i]=byteAt(b,i);}
    else if(tableAt.has(page)){
      const first=tableAt.get(page);
      for(let i=0;i<170;i++){const n=next.get(first+i)??END;bytes.set([0x80,n>>16&255,n>>8&255,n&255],i*24+20);}
    }
    const from=Math.max(page,start),to=Math.min(page+BLOCK,end);
    out.set(bytes.subarray(from-page,to-page),from-start);
  }
  return out;
};
const file={size:physical(TOTAL-1)+BLOCK,slice(a,b){requests++;requested+=b-a;return {arrayBuffer:async()=>read(a,Math.min(b,this.size)).buffer};}};
const stfs={headerSize:HEADER,descriptorFlags:1,totalBlockCount:TOTAL};
const model=(blocks,length)=>{const out=new Uint8Array(length);blocks.forEach((b,n)=>{for(let i=0;i<BLOCK&&n*BLOCK+i<length;i++)out[n*BLOCK+i]=byteAt(b,i);});return out;};
const same=(a,b,what)=>assert.ok(Buffer.compare(a,b)===0,`${what} differs`);

for(const [name,start,count,contiguous] of [['contiguous across level-0/1/2 tables',28700,400,true],['contiguous from block 0',0,700,true],['chained',chain[0],CHAINED,false]]){
  const length=count*BLOCK-1234;
  const entry={index:1,directory:false,contiguous,startBlock:start,length,validBlocks:count,allocatedBlocks:count};
  const expected=model(contiguous?Array.from({length:count},(_,i)=>start+i):chain,length);
  requests=requested=0;
  const old=await extractStfsEntryBrowser(file,{entry,stfs,captureLimit:length});
  same(old.captured,expected,`${name}: block extractor`);
  const before=requests;requests=0;
  same(await readStfsEntryBytes(file,{entry,stfs}),expected,`${name}: whole read`);
  console.log(`${name}: ${before} requests before, ${requests} now`);
  assert.ok(requests*2<before,`${name}: ${requests} requests are not fewer than ${before}`);
  const source=createStfsEntrySource(file,{entry,stfs});
  assert.equal(source.size,length);
  let seed=12345;const random=n=>{seed=(Math.imul(seed,1103515245)+12345)>>>0;return seed%n;};
  for(let i=0;i<60;i++){
    const at=random(length),n=1+random(Math.min(300000,length-at));
    same(await source.read(at,n),expected.subarray(at,at+n),`${name}: read ${at}+${n}`);
  }
  assert.equal((await source.read(length,0)).length,0);
  await assert.rejects(source.read(length-1,2),RangeError);
}
// Concurrent reads of a chained file share one walk of the chain.
{const entry={index:1,directory:false,contiguous:false,startBlock:chain[0],length:CHAINED*BLOCK,validBlocks:CHAINED,allocatedBlocks:CHAINED};
  const source=createStfsEntrySource(file,{entry,stfs}),expected=model(chain,CHAINED*BLOCK);
  const parts=await Promise.all([7e6,0,3e6,5e6].map(at=>source.read(at,100000)));
  [7e6,0,3e6,5e6].forEach((at,i)=>same(parts[i],expected.subarray(at,at+100000),`concurrent read ${at}`));}
// Damaged packages fail instead of returning wrong bytes.
{next.set(chain[10],END);
  const entry={index:1,directory:false,contiguous:false,startBlock:chain[0],length:100*BLOCK,validBlocks:100,allocatedBlocks:100};
  await assert.rejects(readStfsEntryBytes(file,{entry,stfs}),/chain ended early/);
  await assert.rejects(readStfsEntryBytes({...file,slice:()=>({arrayBuffer:async()=>new ArrayBuffer(3)})},{entry:{...entry,contiguous:true},stfs}),/Short STFS read/);
  assert.throws(()=>createStfsEntrySource(file,{entry:{...entry,length:9000,validBlocks:1},stfs}),/valid block count/);}
console.log('STFS_STREAMING_SOURCE=PASS');
