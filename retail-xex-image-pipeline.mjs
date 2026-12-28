// Render360 V36 unified retail XEX image preparation.
// Supports ordinary XEX compression kinds NONE(0), BASIC(1), NORMAL(2), with
// encryption NONE(0) or NORMAL AES(1). DELTA(3) remains a distinct patch-image
// feature and is intentionally rejected by the XEX decoder.

function findFileFormatInfo(header) {
  if (header.length < 0x18) throw new Error('XEX header too short');
  const count = header.readUInt32BE(0x14);
  let p = 0x18;
  for (let i = 0; i < count; i++, p += 8) {
    if (p + 8 > header.length) throw new Error('XEX optional-header table truncated');
    const key = header.readUInt32BE(p);
    const value = header.readUInt32BE(p + 4);
    if (key === 0x3ff) return value >>> 0;
  }
  throw new Error('XEX file-format info missing');
}

function normalizeDecryptedHeader(header) {
  const out = Buffer.from(header);
  const ffi = findFileFormatInfo(out);
  if (ffi + 8 > out.length) throw new Error('XEX file-format info out of range');
  out.writeUInt16BE(0, ffi + 4);
  return out;
}

function coreStage(core, bytes) {
  const e = core.exports;
  const ptr = e.r360_io_ptr() >>> 0;
  const cap = e.r360_io_capacity() >>> 0;
  if (bytes.length > cap) throw new Error('XEX core staging overflow');
  new Uint8Array(e.memory.buffer).set(bytes, ptr);
}

// Payload bytes staged at a time.
const stageBytes = core => Math.min(core.exports.r360_io_capacity() >>> 0, 1 << 20);

function bootstrapPick(bootstrap, name) {
  return bootstrap.exports[name] ?? bootstrap.exports[`_${name}`];
}

const XEX_DECODE_STATUS_NAMES = new Map([
  [0, 'idle'],
  [1, 'pass'],
  [100, 'too-small'],
  [101, 'bad-magic'],
  [102, 'header-range'],
  [103, 'security-info'],
  [104, 'optional-header'],
  [105, 'encryption'],
  [106, 'compression'],
  [107, 'page-descriptors'],
  [108, 'image-range'],
]);

function xexDecodeFailure(core, status, suppliedBytes) {
  const e = core.exports;
  const get = (name) => typeof e[name] === 'function' ? (e[name]() >>> 0) : 0;
  const hex = (v) => `0x${(v >>> 0).toString(16).toUpperCase().padStart(8, '0')}`;
  const name = XEX_DECODE_STATUS_NAMES.get(status) || 'unknown';
  return new Error(
    `XEX metadata decode failed status=${status}(${name}) ` +
    `bytes=${suppliedBytes} header=${get('r360_xex_decode_header_size')} ` +
    `security=${hex(get('r360_xex_decode_security_offset'))} ` +
    `optional=${get('r360_xex_decode_header_count')} ` +
    `pages=${get('r360_xex_decode_page_descriptor_count')} ` +
    `image=${hex(get('r360_xex_decode_image_base'))}+${hex(get('r360_xex_decode_image_size'))}`,
  );
}

function validateRequired(core, bootstrap) {
  const ce = core.exports;
  for (const n of [
    'memory','r360_io_ptr','r360_io_capacity','r360_xex_decode',
    'r360_xex_decode_status','r360_xex_decode_header_size',
    'r360_xex_decode_security_offset','r360_xex_decode_header_count',
    'r360_xex_decode_page_descriptor_count','r360_xex_decode_image_base',
    'r360_xex_decode_image_size','r360_xex_decode_encryption_type',
    'r360_xex_decode_compression_type','r360_xex_prepare_none_begin',
    'r360_xex_prepare_none_accept','r360_xex_prepare_basic_begin',
    'r360_xex_prepare_basic_accept_data','r360_xex_prepare_basic_consume_zero',
    'r360_xex_prepare_basic_data_remaining','r360_xex_prepare_basic_zero_remaining',
    'r360_xex_prepare_status','r360_xex_prepare_last_output_kind',
    'r360_xex_prepare_last_output_bytes','r360_xex_prepare_normal_frame_begin',
    'r360_xex_prepare_normal_frame_accept','r360_xex_prepare_normal_window_size'
  ]) if (!(n in ce)) throw new Error(`missing core retail pipeline export ${n}`);
  for (const n of [
    'memory','r360_xex_crypto_buffer','r360_xex_crypto_capacity','r360_xex_crypto_reset',
    'r360_xex_crypto_begin_session','r360_xex_crypto_decrypt_chunk',
    'r360_xex_crypto_bytes_done','r360_xex_crypto_status','r360_lzx_input_buffer',
    'r360_lzx_input_capacity','r360_lzx_output_buffer','r360_lzx_output_capacity',
    'r360_lzx_reset','r360_lzx_decompress','r360_lzx_output_size'
  ]) if (typeof bootstrapPick(bootstrap,n) !== 'function' && n !== 'memory') throw new Error(`missing bootstrap retail pipeline export ${n}`);
}

function decryptBody(bootstrap, encryptedSecurityKey, encryptedBody, useDevkitKey) {
  const pick = n => bootstrapPick(bootstrap,n);
  const mem = bootstrap.exports.memory;
  const heap = () => new Uint8Array(mem.buffer);
  const ptr = pick('r360_xex_crypto_buffer')() >>> 0;
  const cap = pick('r360_xex_crypto_capacity')() >>> 0;
  if (!encryptedSecurityKey || encryptedSecurityKey.length !== 16) throw new Error('encrypted XEX security key must be 16 bytes');
  if (!encryptedBody.length || encryptedBody.length > 0xffffffff || (encryptedBody.length & 15)) throw new Error('encrypted XEX body must be non-empty and AES-block aligned');
  pick('r360_xex_crypto_reset')();
  heap().set(encryptedSecurityKey, ptr);
  if ((pick('r360_xex_crypto_begin_session')(useDevkitKey ? 1 : 0) >>> 0) !== 1) throw new Error(`XEX session derivation failed ${pick('r360_xex_crypto_status')()>>>0}`);
  const out = Buffer.alloc(encryptedBody.length);
  let off = 0;
  while (off < encryptedBody.length) {
    let n = Math.min(cap, encryptedBody.length - off);
    n &= ~15;
    if (!n) throw new Error('XEX AES chunk accounting failed');
    heap().set(encryptedBody.subarray(off,off+n),ptr);
    if ((pick('r360_xex_crypto_decrypt_chunk')(n)>>>0)!==1) throw new Error(`XEX AES decrypt failed ${pick('r360_xex_crypto_status')()>>>0}`);
    out.set(heap().subarray(ptr,ptr+n),off);
    off += n;
  }
  if ((pick('r360_xex_crypto_bytes_done')()>>>0)!==encryptedBody.length) throw new Error('XEX AES byte accounting mismatch');
  return out;
}

function prepareNone(core, header, body) {
  const e=core.exports; coreStage(core,header);
  let st=e.r360_xex_prepare_none_begin(header.length,header.length+body.length)>>>0;
  if(st!==1) throw new Error(`NONE begin failed ${st}`);
  // The payload is stored as it is mapped: check its framing, no copy.
  let off=0;
  while(off<body.length){const n=Math.min(body.length-off,stageBytes(core));coreStage(core,body.subarray(off,off+n));st=e.r360_xex_prepare_none_accept(n)>>>0;off+=n;}
  if(st!==2) throw new Error(`NONE preparation failed ${st}`);
  return body;
}

function prepareBasic(core, header, body) {
  const e=core.exports; coreStage(core,header);
  let st=e.r360_xex_prepare_basic_begin(header.length,header.length+body.length)>>>0;
  if(st!==1) throw new Error(`BASIC begin failed ${st}`);
  const outputBytes=e.r360_xex_prepare_output_bytes?.()>>>0;
  const out=Buffer.alloc(outputBytes||0);let off=0,at=0,guard=0;  // zero runs stay zero
  while((e.r360_xex_prepare_status()>>>0)===1){
    if(++guard>100000) throw new Error('BASIC preparation loop runaway');
    const zero=e.r360_xex_prepare_basic_zero_remaining()>>>0;
    if(zero){const n=zero;st=e.r360_xex_prepare_basic_consume_zero(n)>>>0;const outn=e.r360_xex_prepare_last_output_bytes()>>>0;if(!outn||(e.r360_xex_prepare_last_output_kind()>>>0)!==2)throw new Error('BASIC zero event mismatch');at+=outn;continue;}
    const data=e.r360_xex_prepare_basic_data_remaining()>>>0;if(!data)throw new Error('BASIC state has no work');const n=Math.min(data,body.length-off,stageBytes(core));if(!n)throw new Error('BASIC encrypted source truncated');const chunk=body.subarray(off,off+n);coreStage(core,chunk);st=e.r360_xex_prepare_basic_accept_data(n)>>>0;const outn=e.r360_xex_prepare_last_output_bytes()>>>0;if(outn!==n||(e.r360_xex_prepare_last_output_kind()>>>0)!==1)throw new Error('BASIC data event mismatch');out.set(chunk,at);at+=n;off+=n;
  }
  if(st!==2||off!==body.length||at!==out.length) throw new Error(`BASIC preparation failed status=${st} source=${off}/${body.length} image=${at}/${out.length}`);
  return out;
}

function prepareNormal(core, bootstrap, header, body) {
  const e=core.exports;coreStage(core,header);
  let st=e.r360_xex_prepare_normal_frame_begin(header.length,header.length+body.length)>>>0;
  if(st>=100)throw new Error(`NORMAL begin failed ${st}`);
  const pick=n=>bootstrapPick(bootstrap,n),mem=bootstrap.exports.memory;
  const expected=e.r360_xex_decode_image_size()>>>0;
  // Strips the hashed-block framing straight into the LZX input buffer (the
  // compressed stream is never longer than the body), then decompresses.
  const reserve=pick('r360_lzx_reserve'),fits=body.length<=(pick('r360_lzx_input_capacity')()>>>0)&&expected<=(pick('r360_lzx_output_capacity')()>>>0);
  if(!expected||!(fits||(typeof reserve==='function'&&(reserve(body.length,expected)>>>0)===1)))throw new Error(`NORMAL LZX bounds: no room for ${body.length} compressed and ${expected} image bytes`);
  try{
    pick('r360_lzx_reset')();
    const input=pick('r360_lzx_input_buffer')()>>>0;
    let off=0,length=0;
    while(off<body.length&&st!==2&&st<100){
      const n=Math.min(body.length-off,stageBytes(core));
      coreStage(core,body.subarray(off,off+n));
      st=e.r360_xex_prepare_normal_frame_accept(n)>>>0;
      const outn=e.r360_xex_prepare_last_output_bytes()>>>0;
      if(outn){new Uint8Array(mem.buffer,input+length,outn).set(new Uint8Array(e.memory.buffer,e.r360_io_ptr()>>>0,outn));length+=outn;}
      off+=n;
    }
    if(st!==2)throw new Error(`NORMAL framing failed ${st}`);
    if(!length)throw new Error('NORMAL LZX bounds: empty stream');
    const ls=pick('r360_lzx_decompress')(length,expected,e.r360_xex_prepare_normal_window_size()>>>0)>>>0;
    if(ls!==0||(pick('r360_lzx_output_size')()>>>0)!==expected)throw new Error(`NORMAL LZX failed ${ls}`);
    const output=pick('r360_lzx_output_buffer')()>>>0;
    return Buffer.from(new Uint8Array(mem.buffer,output,expected));
  }finally{pick('r360_lzx_release')?.();}
}

export async function prepareRetailXexImage({core,bootstrap,header,body,encryptedSecurityKey=null,useDevkitKey=false}) {
  validateRequired(core,bootstrap);
  const h=Buffer.from(header);coreStage(core,h);
  const decodeStatus=core.exports.r360_xex_decode(h.length)>>>0;
  if(decodeStatus!==1)throw xexDecodeFailure(core,decodeStatus,h.length);
  const enc=core.exports.r360_xex_decode_encryption_type()>>>0;
  const comp=core.exports.r360_xex_decode_compression_type()>>>0;
  if(comp>2)throw new Error(`unsupported XEX patch/delta compression ${comp}`);
  let plainBody=body,effectiveHeader=h;
  if(enc===1){plainBody=decryptBody(bootstrap,encryptedSecurityKey,plainBody,useDevkitKey);effectiveHeader=normalizeDecryptedHeader(h);}else if(enc!==0){throw new Error(`unsupported XEX encryption ${enc}`);}
  if(comp===0)return prepareNone(core,effectiveHeader,plainBody);
  if(comp===1)return prepareBasic(core,effectiveHeader,plainBody);
  return prepareNormal(core,bootstrap,effectiveHeader,plainBody);
}
