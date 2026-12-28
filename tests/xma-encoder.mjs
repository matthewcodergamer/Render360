// A minimal XMA encoder for the decoder's tests: it turns samples the test
// generates into the packets the Xbox 360's audio hardware reads, so no title's
// data is needed. One 512-coefficient block per frame, flat scale factors.
const VEC1_CODES=[26,3,23,16,12,9,5,0,13,10,9,12,15,2,4,7,11,15,28,6,16,21,28,34,59,14,25,35,52,54,58,71,8,10,30,49,55,80,83,107,111,140,232,234,235,22,62,63,108,137,138,163,164,212,221,236,238,282,466,36,37,46,39,194,192,218,219,273,324,278,330,325,440,427,474,478,475,479,566,567,934,935,77,76,94,95,387,386,390,545,391,544,558,559,662,852,663,853,882,883];
const VEC1_BITS=[7,6,5,5,5,5,5,5,4,4,4,4,4,5,5,5,5,5,5,6,6,6,6,6,6,7,7,7,7,7,7,7,8,8,8,8,8,8,8,8,8,8,8,8,8,9,9,9,9,9,9,9,9,9,9,9,9,9,9,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,10,11,11,11,11,11,11,11,11,11,11,11,11,11,11,11,11,11,11];
const CRITICAL=[100,200,300,400,510,630,770,920,1080,1270,1480,1720,2000,2320,2700,3150,3700,4400,5300,6400,7700,9500,12000,15500,20675,28575,41375,63875];
export const FRAME=512,PACKET_BYTES=2048,PACKET_BITS=PACKET_BYTES*8;

class Bits{
  constructor(){this.b=[];}
  put(value,count){for(let i=count-1;i>=0;i--)this.b.push((value>>>i)&1);}
}
function scaleBands(rate){
  let last=0,bands=0;
  for(const f of CRITICAL.slice(0,28)){
    const at=(Math.floor(FRAME*2*f/rate)+2)&~3;
    if(at>last){last=at;bands++;}
    if(at>=FRAME)break;
  }
  return bands;
}
// Forward MDCT with the sine window the decoder uses.
function analyse(samples,frame,coefficients){
  const N=FRAME,out=new Float64Array(coefficients);
  for(let k=0;k<coefficients;k++){
    let sum=0;
    for(let n=0;n<2*N;n++){
      const i=frame*N+n-N/2-N/2; // the decoder is one frame behind
      const x=i>=0&&i<samples.length?samples[i]:0;
      if(x)sum+=x*Math.sin(Math.PI*(n+.5)/(2*N))*Math.cos(Math.PI/N*(n+.5+N/2)*(k+.5));
    }
    out[k]=sum;
  }
  return out;
}
// `channels`: arrays of samples in [-1, 1]. Returns one bit string per frame,
// without its last bit (whether another frame follows in the packet).
export function encodeFrames(channels,rate,{coefficients=64,scale=.35}={}){
  const frames=Math.ceil(channels[0].length/FRAME)+1,bands=scaleBands(rate),out=[];
  for(let f=0;f<frames;f++){
    const w=new Bits();
    w.put(0,15);w.put(1,1);w.put(0,1);              // length, one block of 512
    if(channels.length>1)w.put(0,1);                // no post-processing
    w.put(0,8);w.put(0,1);                          // gain, no skipped samples
    w.put(0,1);w.put(0,1);                          // no extra header, reserved
    if(channels.length>1){w.put(0,1);w.put(2,2);}   // channels coded separately
    for(const _ of channels)w.put(1,1);             // has coefficients
    w.put(1,1);for(const _ of channels)w.put(coefficients/4,8);
    w.put(0,6);                                     // quantizer step
    if(channels.length>1){w.put(0,3);w.put(0,channels.length);}
    for(const _ of channels){w.put(0,2);for(let b=0;b<bands;b++)w.put(1,1);}
    for(const samples of channels){
      const c=analyse(samples,f,coefficients);
      w.put(0,1);
      for(let i=0;i<coefficients;i+=4){
        const q=[0,1,2,3].map(n=>Math.max(-99,Math.min(99,Math.round(c[i+n]*scale))));
        w.put(0,1);                                 // escape to pairs ...
        for(let p=0;p<4;p+=2){w.put(1,3);for(let n=p;n<p+2;n++)w.put(VEC1_CODES[Math.abs(q[n])],VEC1_BITS[Math.abs(q[n])]);} // ... to values
        for(const v of q)if(v)w.put(v>0?1:0,1);
      }
      w.put(43,7);                                  // no more coefficients
    }
    const length=w.b.length+1;
    for(let i=0;i<15;i++)w.b[i]=(length>>(14-i))&1;
    out.push(w.b);
  }
  return out;
}
// Frames follow each other across packets; a packet's header says where the
// first frame that begins in it is, and how many packets of other streams
// (`interleave`, filled with junk) come before this stream's next one.
export function packFrames(frames,{interleave=0}={}){
  const packets=[];let bits=null,first=-1;
  const starts=[];
  const open=()=>{bits=[];first=-1;};
  const close=()=>{
    while(bits.length<PACKET_BITS-32)bits.push(1);
    const p=new Uint8Array(PACKET_BYTES),at=first<0?0x7FFF:first;
    p[0]=(1<<2)|(at>>13);p[1]=(at>>5)&255;p[2]=(at&31)<<3;p[3]=interleave;
    for(let i=0;i<bits.length;i++)if(bits[i])p[4+(i>>3)]|=128>>(i&7);
    packets.push(p);
    for(let i=0;i<interleave;i++)packets.push(new Uint8Array(PACKET_BYTES).fill(0xA5));
  };
  open();
  for(let f=0;f<frames.length;f++){
    const room=PACKET_BITS-32-bits.length;
    // The last bit: does another frame begin in the packet this one ends in?
    const last=f===frames.length-1,length=frames[f].length+1;
    const endsAt=(bits.length+length-1)%(PACKET_BITS-32)+1,whole=length<=room;
    const follows=!last&&endsAt<PACKET_BITS-32&&(whole||true);
    if(first<0)first=bits.length;
    starts.push(packets.length*PACKET_BITS+32+bits.length);
    const all=[...frames[f],follows?1:0];
    for(let i=0;i<all.length;){
      const n=Math.min(all.length-i,PACKET_BITS-32-bits.length);
      for(let j=0;j<n;j++)bits.push(all[i+j]);
      i+=n;
      if(bits.length===PACKET_BITS-32&&(i<all.length||!last)){close();open();}
    }
  }
  if(bits.length)close();
  return {packets,starts};
}
