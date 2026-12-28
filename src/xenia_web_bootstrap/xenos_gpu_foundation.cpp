#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "sparse_guest_memory.h"
#include "xenos_soft_draw.h"

// Kernel physical-allocation map (Xenia Memory::TranslatePhysical) and the
// debug watchpoint. Weak identity/no-op defaults keep the standalone Xenos
// build linkable; the full core's kernel and executor define them.
extern "C" __attribute__((weak)) uint32_t r360_kernel_gpu_address_to_virtual(uint32_t address) { return address; }
extern "C" __attribute__((weak)) uint32_t r360_debug_watch_address() { return 0; }
// The software renderer lives in the full core (xenos_soft_renderer.cpp); the
// standalone Xenos foundation keeps its bounded bring-up raster.
namespace render360::xenia_web {
__attribute__((weak)) bool RenderXenosDraw(const XenosSoftDraw&) { return false; }
// The WebGPU backend (webgpu_draws.cpp) records the swap's front buffer.
__attribute__((weak)) void WebGpuSwap(const uint32_t*) {}
}

namespace render360::xenia_web {
namespace {

constexpr uint32_t kStatusIdle = 0;
constexpr uint32_t kStatusSuccess = 1;
constexpr uint32_t kStatusUnsupported = 2;
constexpr uint32_t kStatusInvalid = 3;
// WAIT_REG_MEM did not match: the command processor stalls at that packet
// (Xenia's CP thread blocks there) and resumes at it on the next submit.
constexpr uint32_t kStatusWaiting = 4;
constexpr uint32_t kPm4WaitRegMem = 0x3C;
constexpr uint32_t kRegisterCount = 0x5003;  // Xenia RegisterFile::kRegisterCount
// Holds a whole pending primary-ring backlog: while the command processor
// waits (WAIT_REG_MEM on a vblank-released swap), D3D keeps filling its
// ring (8192 words for Banjo-Tooie), and the drain resubmits all of it.
constexpr uint32_t kRingCapacity = 65536;
constexpr uint32_t kMaxIndirectDepth = 8;
constexpr uint32_t kShaderWordCapacity = 8192;
constexpr uint32_t kFrameWidth = 64;
constexpr uint32_t kFrameHeight = 64;
constexpr uint32_t kFrameBytes = kFrameWidth * kFrameHeight * 4;
constexpr uint32_t kEdramTiles = 2048;
constexpr uint32_t kTileWidth = 80;
constexpr uint32_t kTileHeight = 16;

constexpr uint32_t kRegRbSurfaceInfo = 0x2000;
constexpr uint32_t kRegRbColorInfo = 0x2001;
constexpr uint32_t kRegRbColorMask = 0x2104;
constexpr uint32_t kRegVgtEventInitiator = 0x21F9;

constexpr uint32_t kPm4Nop = 0x10;
constexpr uint32_t kPm4RegRmw = 0x21;
constexpr uint32_t kPm4DrawIndx = 0x22;
constexpr uint32_t kPm4WaitForIdle = 0x26;
constexpr uint32_t kPm4ImLoad = 0x27;
constexpr uint32_t kPm4ImLoadImmediate = 0x2B;
constexpr uint32_t kPm4SetConstant = 0x2D;
constexpr uint32_t kPm4LoadAluConstant = 0x2F;
constexpr uint32_t kPm4DrawIndx2 = 0x36;
constexpr uint32_t kPm4IndirectBufferPfd = 0x37;
constexpr uint32_t kPm4InvalidateState = 0x3B;
constexpr uint32_t kPm4MemWrite = 0x3D;
constexpr uint32_t kPm4RegToMem = 0x3E;
constexpr uint32_t kPm4IndirectBuffer = 0x3F;
constexpr uint32_t kPm4CondWrite = 0x45;
constexpr uint32_t kPm4EventWrite = 0x46;
constexpr uint32_t kPm4MeInit = 0x48;
constexpr uint32_t kPm4SetBinMask = 0x50;
constexpr uint32_t kPm4SetBinSelect = 0x51;
constexpr uint32_t kPm4Interrupt = 0x54;
constexpr uint32_t kPm4SetConstant2 = 0x55;
constexpr uint32_t kPm4SetShaderConstants = 0x56;
constexpr uint32_t kPm4EventWriteShd = 0x58;
constexpr uint32_t kPm4EventWriteExt = 0x5A;
constexpr uint32_t kPm4EventWriteZpd = 0x5B;
constexpr uint32_t kPm4VizQuery = 0x23;
constexpr uint32_t kPm4ContextUpdate = 0x5E;
constexpr uint32_t kPm4SetBinMaskLo = 0x60;
constexpr uint32_t kPm4SetBinMaskHi = 0x61;
constexpr uint32_t kPm4SetBinSelectLo = 0x62;
constexpr uint32_t kPm4SetBinSelectHi = 0x63;
constexpr uint32_t kPm4XeSwap = 0x64;
constexpr uint32_t kSwapSignature = 0x50415753u;

constexpr uint32_t kShaderVertex = 0;
constexpr uint32_t kShaderPixel = 1;
constexpr uint32_t kShaderSourceNone = 0;
constexpr uint32_t kShaderSourceGuestMemory = 1;
constexpr uint32_t kShaderSourceImmediate = 2;
constexpr uint32_t kFrameProvSwap = 1u << 0;
constexpr uint32_t kFrameProvVertexShader = 1u << 1;
constexpr uint32_t kFrameProvPixelShader = 1u << 2;
constexpr uint32_t kFrameProvFetchResources = 1u << 3;
constexpr uint32_t kFrameProvBoundedRaster = 1u << 4;

struct ShaderCapture {
  std::array<uint32_t, kShaderWordCapacity> words{};
  uint32_t dword_count = 0;
  uint32_t guest_address = 0;
  uint32_t hash = 0;
  uint32_t source = kShaderSourceNone;
};

std::array<uint32_t, kRegisterCount> g_regs{};
// XenosSoftDraw::register_versions: the number of the last draw before each
// block's last write.
std::array<uint32_t, (kRegisterCount + kXenosRegisterBlock - 1u) / kXenosRegisterBlock> g_register_versions{};
uint32_t g_register_version = 1;
std::array<uint32_t, kRingCapacity> g_ring{};
std::array<uint32_t, kFrameWidth * kFrameHeight> g_edram_linear{};
std::array<uint8_t, kFrameBytes> g_frame{};
ShaderCapture g_vertex_shader{};
ShaderCapture g_pixel_shader{};
uint32_t g_status = kStatusIdle;
// Stall point per indirect-buffer depth (header index of the WAIT_REG_MEM,
// then of each enclosing INDIRECT_BUFFER) and the armed resume position.
std::array<uint32_t, 16> g_stall_offset{};
uint32_t g_stall_levels = 0;
std::array<uint32_t, 16> g_resume_offset{};
uint32_t g_resume_levels = 0;
uint32_t g_resume_next = 0;
uint32_t g_waits = 0;
// Fetch constant 0 as it was at the last XE_SWAP (Xenia IssueSwap reads the
// frontbuffer fetch when the swap executes; later draws reuse the slot).
std::array<uint32_t, 6> g_swap_fetch{};
uint32_t g_ring_words = 0;
uint32_t g_packets = 0;
uint32_t g_register_writes = 0;
uint32_t g_draws = 0;
uint32_t g_presents = 0;
uint32_t g_swaps = 0;
uint32_t g_indirect_buffers = 0;
uint32_t g_shader_loads = 0;
uint32_t g_memory_writes = 0;
uint32_t g_interrupts = 0;
uint32_t g_last_interrupt_mask = 0;
uint32_t g_last_opcode = 0;
uint32_t g_current_header = 0, g_current_header_index = 0, g_current_depth = 0;
uint32_t g_last_fault_word = 0;
uint32_t g_last_fault_depth = 0;
uint32_t g_last_invalidate_mask = 0;
uint32_t g_frame_generation = 0;
uint32_t g_frame_hash = 0;
uint32_t g_frontbuffer_ptr = 0;
uint32_t g_frontbuffer_width = 0;
uint32_t g_frontbuffer_height = 0;
uint64_t g_bin_mask = 0xFFFFFFFFull;
uint64_t g_bin_select = 0xFFFFFFFFull;

uint32_t ByteSwap32(uint32_t v) {
  return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
         ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}
uint32_t GpuSwap32(uint32_t v, uint32_t endian) {
  switch (endian & 3u) {
    case 0: return v;
    case 1: return ((v & 0x00FF00FFu) << 8) | ((v & 0xFF00FF00u) >> 8);
    case 2: return ByteSwap32(v);
    case 3: return (v << 16) | (v >> 16);
  }
  return v;
}
uint32_t HashWords(const uint32_t* words, uint32_t count) {
  uint32_t h = 2166136261u;
  for (uint32_t i = 0; i < count; ++i) for (int s = 24; s >= 0; s -= 8) {
    h ^= (words[i] >> s) & 0xFFu; h *= 16777619u;
  }
  return h;
}
uint32_t HashFrame() {
  uint32_t h = 2166136261u;
  for (uint8_t b : g_frame) { h ^= b; h *= 16777619u; }
  return h;
}
bool ReadGuestWordBE(uint32_t address, uint32_t* out) {
  if (!out || address > 0xFFFFFFFCu) return false;
  address = r360_kernel_gpu_address_to_virtual(address);
  uint8_t b[4] = {};
  if (!ReadSparseGuestMemory(address, b, 4)) return false;
  *out = (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) |
         (uint32_t(b[2]) << 8) | uint32_t(b[3]);
  return true;
}
bool WriteGuestGpuWord(uint32_t encoded_address, uint32_t value) {
  const uint32_t endian = encoded_address & 3u;
  const uint32_t address =
      r360_kernel_gpu_address_to_virtual(encoded_address & ~3u);
  if (address > 0xFFFFFFFCu) return false;
  const uint32_t v = GpuSwap32(value, endian);
  const uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
  if (!WriteSparseGuestMemory(address, b, 4)) return false;
  if (const uint32_t watch = r360_debug_watch_address(); watch && watch - address < 4u) {
    std::fprintf(stderr, "R360_WATCH gpu address=0x%08X value=0x%08X header=0x%08X index=%u depth=%u\n", address, value, g_current_header, g_current_header_index, g_current_depth);
  }
  ++g_memory_writes;
  return true;
}
// Reads `count` big-endian words starting at GPU address `address`. One
// physical range maps to one contiguous virtual span, so the translation is
// done once and the words are copied in bulk (indirect buffers are read on
// every command-processor pass).
bool ReadGuestWordsBE(uint32_t address, uint32_t* out, uint32_t count) {
  if (!count) return true;
  const uint64_t last = uint64_t(address) + uint64_t(count - 1u) * 4u;
  if (!out || last > 0xFFFFFFFCull) return false;
  const uint32_t first_virtual = r360_kernel_gpu_address_to_virtual(address);
  const uint32_t last_virtual = r360_kernel_gpu_address_to_virtual(uint32_t(last));
  if (uint64_t(last_virtual) != uint64_t(first_virtual) + uint64_t(count - 1u) * 4u) {
    for (uint32_t q = 0; q < count; ++q) {
      if (!ReadGuestWordBE(address + q * 4u, &out[q])) return false;
    }
    return true;
  }
  if (!ReadSparseGuestMemory(first_virtual, out, count * 4u)) return false;
  for (uint32_t q = 0; q < count; ++q) out[q] = __builtin_bswap32(out[q]);
  return true;
}
bool ReadGuestGpuWord(uint32_t encoded_address, uint32_t* out) {
  uint32_t be = 0;
  if (!out || !ReadGuestWordBE(encoded_address & ~3u, &be)) return false;
  *out = GpuSwap32(ByteSwap32(be), encoded_address & 3u);
  return true;
}
// The WAIT_REG_MEM packet the command processor is stalled on
// (wait_info, address/register, reference, mask).
std::array<uint32_t, 4> g_stall_wait{};
bool CompareWait(uint32_t info, uint32_t value, uint32_t ref, uint32_t mask);
bool CompareWait(uint32_t info, uint32_t value, uint32_t ref, uint32_t mask) {
  value &= mask;
  switch (info & 7u) {
    case 0: return false; case 1: return value < ref; case 2: return value <= ref;
    case 3: return value == ref; case 4: return value != ref; case 5: return value >= ref;
    case 6: return value > ref; case 7: return true;
  }
  return false;
}
void SetFault(uint32_t word, uint32_t depth, uint32_t status) {
  g_last_fault_word = word; g_last_fault_depth = depth; g_status = status;
}
void ClearFrame(uint32_t rgba) { g_edram_linear.fill(rgba); }
void RasterTriangle(uint32_t rgba) {
  for (uint32_t y = 8; y < 56; ++y) {
    const uint32_t half = (y - 8) / 2;
    const uint32_t x0 = 32 > half ? 32 - half : 0;
    const uint32_t x1 = 32 + half;
    for (uint32_t x = x0; x <= x1 && x < kFrameWidth; ++x)
      g_edram_linear[y * kFrameWidth + x] = rgba;
  }
}
void ResolveEdramToFrame() {
  for (uint32_t i = 0; i < kFrameWidth * kFrameHeight; ++i) {
    const uint32_t c = g_edram_linear[i];
    g_frame[i * 4] = uint8_t(c >> 24); g_frame[i * 4 + 1] = uint8_t(c >> 16);
    g_frame[i * 4 + 2] = uint8_t(c >> 8); g_frame[i * 4 + 3] = uint8_t(c);
  }
  g_frame_hash = HashFrame(); ++g_frame_generation; ++g_presents;
}
bool WriteGuestGpuWord(uint32_t encoded_address, uint32_t value);
constexpr uint32_t kRegScratchUmsk = 0x01DC, kRegScratchAddr = 0x01DD;
constexpr uint32_t kRegScratchReg0 = 0x0578, kRegScratchReg7 = 0x057F;
constexpr uint32_t kRegCoherStatusHost = 0x0A31;
// Xenia CommandProcessor::WriteRegister side effects.
bool WriteRegister(uint32_t index, uint32_t value) {
  if (index >= g_regs.size()) { g_status = kStatusInvalid; return false; }
  g_regs[index] = value; ++g_register_writes;
  g_register_versions[index / kXenosRegisterBlock] = g_register_version;
  if (index >= kRegScratchReg0 && index <= kRegScratchReg7) {
    // Scratch register write-back (D3D fences): copy to memory when enabled.
    const uint32_t scratch = index - kRegScratchReg0;
    if ((1u << scratch) & g_regs[kRegScratchUmsk]) {
      // Big-endian store, as xe::store_and_swap (endian field 2 = 8in32).
      WriteGuestGpuWord(((g_regs[kRegScratchAddr] + scratch * 4u) & ~3u) | 2u, value);
    }
  } else if (index == kRegCoherStatusHost) {
    // Dirty: the next WAIT_REG_MEM on it synchronizes memory.
    g_regs[index] |= 0x80000000u;
  }
  return true;
}
// `count` registers from `index`, which are in range.
bool WriteRegisters(uint32_t index, const uint32_t* values, uint32_t count) {
  if (!count) return true;
  const uint32_t end = index + count;
  if ((index <= kRegScratchReg7 && end > kRegScratchReg0) ||
      (index <= kRegCoherStatusHost && end > kRegCoherStatusHost)) {
    for (uint32_t n = 0; n < count; ++n) if (!WriteRegister(index + n, values[n])) return false;
    return true;
  }
  std::memcpy(&g_regs[index], values, count * sizeof(uint32_t));
  g_register_writes += count;
  for (uint32_t b = index / kXenosRegisterBlock; b <= (end - 1u) / kXenosRegisterBlock; ++b) g_register_versions[b] = g_register_version;
  return true;
}
// Xenia CommandProcessor::MakeCoherent.
void MakeCoherent() {
  if (!(g_regs[kRegCoherStatusHost] & 0x80000000u)) return;
  g_regs[kRegCoherStatusHost] = 0;
  g_register_versions[kRegCoherStatusHost / kXenosRegisterBlock] = g_register_version;
}
ShaderCapture* ShaderForType(uint32_t type) {
  return type == kShaderVertex ? &g_vertex_shader : type == kShaderPixel ? &g_pixel_shader : nullptr;
}
void ResetShaderCapture(ShaderCapture* s) {
  if (!s) return; s->dword_count = s->guest_address = s->hash = 0; s->source = kShaderSourceNone;
}
bool CaptureShader(uint32_t type, uint32_t address, const uint32_t* words,
                   uint32_t count, uint32_t source) {
  ShaderCapture* s = ShaderForType(type);
  if (!s || !words || !count || count > kShaderWordCapacity) {
    g_status = count > kShaderWordCapacity ? kStatusUnsupported : kStatusInvalid; return false;
  }
  std::memcpy(s->words.data(), words, count * sizeof(uint32_t));
  s->dword_count = count; s->guest_address = address; s->hash = HashWords(words, count);
  s->source = source; ++g_shader_loads; return true;
}
bool CaptureShaderFromGuest(uint32_t type, uint32_t address, uint32_t count) {
  if (!count || count > kShaderWordCapacity) {
    g_status = count > kShaderWordCapacity ? kStatusUnsupported : kStatusInvalid; return false;
  }
  ShaderCapture* s = ShaderForType(type);
  if (!s) { std::fprintf(stderr, "R360_XENOS_IM_LOAD bad type=%u address=0x%08X dwords=%u\n", type, address, count); g_status = kStatusInvalid; return false; }
  for (uint32_t i = 0; i < count; ++i) {
    const uint64_t a = uint64_t(address) + uint64_t(i) * 4u;
    if (a > 0xFFFFFFFCull || !ReadGuestWordBE(uint32_t(a), &s->words[i])) {
      std::fprintf(stderr, "R360_XENOS_IM_LOAD unreadable type=%u address=0x%08X (guest 0x%08X) dwords=%u\n", type, address, r360_kernel_gpu_address_to_virtual(uint32_t(a)), count);
      g_status = kStatusInvalid; return false;
    }
  }
  s->dword_count = count; s->guest_address = address; s->hash = HashWords(s->words.data(), count);
  s->source = kShaderSourceGuestMemory; ++g_shader_loads; return true;
}
bool HasFetchResources() {
  for (uint32_t i = 0x4800; i < 0x48C0; ++i) if (g_regs[i]) return true;
  return false;
}
uint32_t FrameProvenance() {
  uint32_t p = 0;
  if (g_swaps) p |= kFrameProvSwap;
  if (g_vertex_shader.dword_count) p |= kFrameProvVertexShader;
  if (g_pixel_shader.dword_count) p |= kFrameProvPixelShader;
  if (HasFetchResources()) p |= kFrameProvFetchResources;
  if (g_draws) p |= kFrameProvBoundedRaster;
  return p;
}
uint32_t g_draw_log_remaining = 0;
uint32_t g_trace_ibs = 0;
bool g_frame_provenance_rendered = false;
bool ExecuteDraw(uint32_t opcode, const uint32_t* payload, uint32_t count) {
  if (!count) { g_status = kStatusInvalid; return false; }
  if (g_draw_log_remaining) {
    --g_draw_log_remaining;
    const auto r = [](uint32_t i) { return g_regs[i]; };
    std::fprintf(stderr, "R360_DRAW op=0x%02X n=%u p0=0x%08X p1=0x%08X p2=0x%08X mode=0x%X surf=0x%X color=0x%X depth=0x%X\n",
                 opcode, count, payload[0], count > 1 ? payload[1] : 0u, count > 2 ? payload[2] : 0u,
                 r(0x2208), r(0x2000), r(0x2001), r(0x2002));
    std::fprintf(stderr, "R360_DRAW2 copyctl=0x%X dest=0x%X pitch=0x%X info=0x%X cclear=0x%X dclear=0x%X mask=0x%X vte=0x%X\n",
                 r(0x2318), r(0x2319), r(0x231A), r(0x231B), r(0x231E), r(0x231D), r(0x2104), r(0x2206));
    std::fprintf(stderr, "R360_DRAW3 vs=%u/0x%X ps=%u/0x%X fetch0=0x%X,0x%X win_off=0x%X scissor=0x%X-0x%X sc_mode=0x%X\n",
                 g_vertex_shader.dword_count, g_vertex_shader.hash, g_pixel_shader.dword_count, g_pixel_shader.hash,
                 r(0x4800), r(0x4801), r(0x2080), r(0x2081), r(0x2082), r(0x2205));
  }
  // Xenia CommandProcessor::ExecutePacketType3Draw: DRAW_INDX carries a viz
  // query token first; then VGT_DRAW_INITIATOR and, for DMA indices,
  // VGT_DMA_BASE and VGT_DMA_SIZE, all written to the register file.
  uint32_t at = opcode == kPm4DrawIndx ? 1u : 0u;
  if (at >= count) { g_status = kStatusInvalid; return false; }
  const uint32_t initiator = payload[at++];
  const uint32_t primitive = initiator & 0x3Fu;
  if (!primitive || primitive > 0x16u) { g_status = kStatusUnsupported; return false; }
  WriteRegister(0x21FCu, initiator);  // VGT_DRAW_INITIATOR
  uint32_t index_base = 0, index_count = 0;
  // A DMA draw without its index-buffer words (minimal synthetic streams)
  // cannot be shaded; it keeps the bounded placeholder raster below.
  bool renderable = true;
  if (((initiator >> 6) & 3u) == 0u && at + 2u > count) {
    renderable = false;
  } else if (((initiator >> 6) & 3u) == 0u) {  // SourceSelect::kDMA
    WriteRegister(0x21FAu, payload[at]);      // VGT_DMA_BASE
    WriteRegister(0x21FBu, payload[at + 1]);  // VGT_DMA_SIZE
    const uint32_t index_bytes = (initiator & (1u << 11)) ? 4u : 2u;
    index_base = payload[at] & ~(index_bytes - 1u);
    index_count = payload[at + 1] & 0xFFFFFFu;
  }
  XenosSoftDraw draw;
  draw.registers = g_regs.data();
  draw.register_count = kRegisterCount;
  draw.register_versions = g_register_versions.data();
  ++g_register_version;
  draw.draw_initiator = initiator;
  draw.index_base = index_base;
  draw.index_size = index_count;
  draw.vertex_shader = g_vertex_shader.words.data();
  draw.vertex_shader_dwords = g_vertex_shader.dword_count;
  draw.vertex_shader_hash = g_vertex_shader.hash;
  draw.pixel_shader = g_pixel_shader.words.data();
  draw.pixel_shader_dwords = g_pixel_shader.dword_count;
  draw.pixel_shader_hash = g_pixel_shader.hash;
  if (renderable && RenderXenosDraw(draw)) {
    ++g_draws; g_last_opcode = opcode; g_frame_provenance_rendered = true; return true;
  }
  const uint32_t seed = g_regs[kRegRbColorInfo] ^
      (g_regs[kRegRbColorMask] ? g_regs[kRegRbColorMask] : 0xFu) ^ initiator;
  const uint32_t rgba = ((0x40u + (seed & 0x7Fu)) << 24) |
      ((0x40u + ((seed >> 7) & 0x7Fu)) << 16) |
      ((0x40u + ((seed >> 14) & 0x7Fu)) << 8) | 0xFFu;
  RasterTriangle(rgba); ++g_draws; g_last_opcode = opcode; return true;
}
bool ExecuteSwap(const uint32_t* payload, uint32_t count) {
  if (count < 4u || payload[0] != kSwapSignature) {
    g_status = count < 4u ? kStatusInvalid : kStatusUnsupported; return false;
  }
  if (!payload[2] || !payload[3] || payload[2] > 8192u || payload[3] > 8192u) {
    g_status = kStatusInvalid; return false;
  }
  g_frontbuffer_ptr = payload[1]; g_frontbuffer_width = payload[2];
  g_frontbuffer_height = payload[3]; ++g_swaps; ResolveEdramToFrame(); return true;
}
bool WriteConstantGroup(uint32_t offset_type, const uint32_t* values, uint32_t count) {
  uint32_t index = offset_type & 0x7FFu;
  switch ((offset_type >> 16) & 0xFFu) {
    case 0: index += 0x4000u; break; case 1: index += 0x4800u; break;
    case 2: index += 0x4900u; break; case 3: index += 0x4908u; break;
    case 4: index += 0x2000u; break; default: g_status = kStatusUnsupported; return false;
  }
  if (index >= kRegisterCount || count > kRegisterCount - index) { g_status = kStatusInvalid; return false; }
  return WriteRegisters(index, values, count);
}

bool ExecuteBuffer(const uint32_t* words, uint32_t word_count, uint32_t depth) {
  if (!words || depth > kMaxIndirectDepth) { SetFault(0, depth, kStatusInvalid); return false; }
  uint32_t i = 0;
  if (g_resume_next < g_resume_levels && depth == g_resume_next) {
    i = g_resume_offset[depth];
    if (++g_resume_next >= g_resume_levels) g_resume_levels = g_resume_next = 0;
  }
  while (i < word_count) {
    const uint32_t header_index = i, header = words[i++];
    g_current_header = header; g_current_header_index = header_index; g_current_depth = depth;
    if (!header) { ++g_packets; continue; }
    const uint32_t type = header >> 30; ++g_packets;
    if (type == 0) {
      const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u, base = header & 0x7FFFu;
      const bool one = ((header >> 15) & 1u) != 0;
      if (count > word_count - i || base >= kRegisterCount || (!one && count > kRegisterCount - base)) {
        std::fprintf(stderr, "R360_XENOS_FAULT type0 header=0x%08X base=0x%04X count=%u remaining=%u\n", header, base, count, word_count - i);
        SetFault(header_index, depth, kStatusInvalid); return false;
      }
      if (!one) {
        WriteRegisters(base, words + i, count);
        i += count; continue;
      }
      for (uint32_t n = 0; n < count; ++n) if (!WriteRegister(base, words[i + n])) {
        SetFault(header_index, depth, kStatusInvalid); return false;
      }
      i += count; continue;
    }
    if (type == 1) {
      if (word_count - i < 2u || !WriteRegister(header & 0x7FFu, words[i]) ||
          !WriteRegister((header >> 11) & 0x7FFu, words[i + 1])) {
        SetFault(header_index, depth, kStatusInvalid); return false;
      }
      i += 2; continue;
    }
    if (type == 2) continue;
    if (type != 3) { SetFault(header_index, depth, kStatusUnsupported); return false; }
    const uint32_t count = ((header >> 16) & 0x3FFFu) + 1u, opcode = (header >> 8) & 0x7Fu;
    if (count > word_count - i) { SetFault(header_index, depth, kStatusInvalid); return false; }
    // CommandProcessor::ExecutePacketType3: bit 0 predicates the packet on the
    // tiling bin (SET_BIN_MASK/SELECT); predicated swaps are always skipped.
    // Predicated tiling replays one IB per bin, so a packet meant for a single
    // bin must not run in every pass.
    if ((header & 1u) && (!(g_bin_select & g_bin_mask) || opcode == kPm4XeSwap)) {
      i += count; continue;
    }
    const uint32_t* p = words + i; g_last_opcode = opcode; bool handled = true;
    switch (opcode) {
      case kPm4Nop: case kPm4MeInit: case kPm4WaitForIdle: break;
      case kPm4DrawIndx: case kPm4DrawIndx2: handled = ExecuteDraw(opcode, p, count); break;
      case kPm4XeSwap:
        for (uint32_t w = 0; w < 6u; ++w) g_swap_fetch[w] = g_regs[0x4800u + w];
        WebGpuSwap(g_swap_fetch.data());
        handled = ExecuteSwap(p, count); break;
      case kPm4RegRmw: {
        if (count != 3u) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t info = p[0], target = info & 0x1FFFu;
        if (target >= kRegisterCount) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t ai = p[1] & 0x1FFFu, oi = p[2] & 0x1FFFu;
        if (((info >> 31) & 1u) && ai >= kRegisterCount) { handled = false; g_status = kStatusInvalid; break; }
        if (((info >> 30) & 1u) && oi >= kRegisterCount) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t av = ((info >> 31) & 1u) ? g_regs[ai] : p[1];
        const uint32_t ov = ((info >> 30) & 1u) ? g_regs[oi] : p[2];
        handled = WriteRegister(target, (g_regs[target] & av) | ov); break;
      }
      case kPm4RegToMem:
        if (count != 2u || p[0] >= kRegisterCount) { handled = false; g_status = kStatusInvalid; }
        else if (!(handled = WriteGuestGpuWord(p[1], g_regs[p[0]]))) g_status = kStatusInvalid;
        break;
      case kPm4MemWrite: {
        if (count < 2u) { handled = false; g_status = kStatusInvalid; break; }
        if (g_trace_ibs) std::fprintf(stderr, "R360_XENOS_MEMWRITE depth=%u at=%u addr=0x%08X value=0x%X n=%u\n", depth, header_index, p[0], p[1], count - 1u);
        uint32_t address = p[0];
        for (uint32_t n = 1; n < count && handled; ++n) {
          handled = WriteGuestGpuWord(address, p[n]);
          address = (address & 3u) | ((address & ~3u) + 4u);
        }
        if (!handled) g_status = kStatusInvalid; break;
      }
      case kPm4WaitRegMem: {
        if (g_trace_ibs) std::fprintf(stderr, "R360_XENOS_WAIT depth=%u at=%u addr=0x%08X ref=0x%X\n", depth, header_index, p[1], p[2]);
        // (wait_info, poll address/register, reference, mask, wait)
        if (count != 5u) { handled = false; g_status = kStatusInvalid; break; }
        uint32_t value = 0;
        if (p[0] & 0x10u) handled = ReadGuestGpuWord(p[1], &value);
        else if (p[1] >= kRegisterCount) handled = false;
        else {
          if (p[1] == kRegCoherStatusHost) MakeCoherent();
          value = g_regs[p[1]];
        }
        if (!handled) { g_status = kStatusInvalid; break; }
        if (!CompareWait(p[0], value, p[2], p[3])) {
          ++g_waits;
          for (uint32_t q = 0; q < 4u; ++q) g_stall_wait[q] = p[q];
          g_stall_offset[depth] = header_index;
          g_stall_levels = depth + 1u;
          g_status = kStatusWaiting;
          return false;
        }
        break;
      }
      case kPm4CondWrite: {
        if (count != 6u) { handled = false; g_status = kStatusInvalid; break; }
        uint32_t value = 0;
        if (p[0] & 0x10u) handled = ReadGuestGpuWord(p[1], &value);
        else if (p[1] >= kRegisterCount) handled = false;
        else value = g_regs[p[1]];
        if (!handled) { g_status = kStatusInvalid; break; }
        if (CompareWait(p[0], value, p[2], p[3])) {
          handled = (p[0] & 0x100u) ? WriteGuestGpuWord(p[4], p[5]) : WriteRegister(p[4], p[5]);
          if (!handled) g_status = kStatusInvalid;
        }
        break;
      }
      case kPm4EventWrite:
        if (!count) { handled = false; g_status = kStatusInvalid; }
        else handled = WriteRegister(kRegVgtEventInitiator, p[0] & 0x3Fu);  // extra dwords skipped, as Xenia does
        break;
      case kPm4EventWriteShd:
        if (g_trace_ibs && count == 3u) std::fprintf(stderr, "R360_XENOS_SHD depth=%u at=%u addr=0x%08X value=0x%X counter=%u\n", depth, header_index, p[1], p[2], p[0] >> 31);
        if (count != 3u) { handled = false; g_status = kStatusInvalid; }
        else { handled = WriteRegister(kRegVgtEventInitiator, p[0] & 0x3Fu) &&
                         WriteGuestGpuWord(p[1], (p[0] >> 31) ? g_presents : p[2]); if (!handled) g_status = kStatusInvalid; }
        break;
      case kPm4EventWriteExt: {
        // CommandProcessor::ExecutePacketType3_EVENT_WRITE_EXT: screen extents
        // of the preceding draws, reported as the whole 8192x8192 surface
        // (six 16-bit values, 8-in-16 swapped).
        if (count < 2u) { handled = false; g_status = kStatusInvalid; break; }
        handled = WriteRegister(kRegVgtEventInitiator, p[0] & 0x3Fu);
        const uint32_t address = p[1] & ~3u;
        const uint16_t extents[6] = {0, 8192u >> 3, 0, 8192u >> 3, 0, 1};
        for (uint32_t n = 0; n < 3 && handled; ++n) {
          handled = WriteGuestGpuWord(address + n * 4u | 1u,
                                      (uint32_t(extents[n * 2 + 1]) << 16) | extents[n * 2]);
        }
        if (!handled) g_status = kStatusInvalid;
        break;
      }
      case kPm4EventWriteZpd: {
        // ExecutePacketType3_EVENT_WRITE_ZPD: occlusion queries. D3D marks a
        // finished query with 0xFFFFFEED in both halves of the ZPass (or older
        // ZFail) counts; Xenia then reports query_occlusion_fake_sample_count
        // (default 1000) passed samples.
        if (count != 1u) { handled = false; g_status = kStatusInvalid; break; }
        handled = WriteRegister(kRegVgtEventInitiator, p[0] & 0x3Fu);
        const uint32_t counts = g_regs[0x2325u];  // RB_SAMPLE_COUNT_ADDR
        uint32_t c[8] = {};
        for (uint32_t n = 0; n < 8 && handled; ++n) handled = ReadGuestGpuWord(counts + n * 4u, &c[n]);
        if (!handled) { g_status = kStatusInvalid; break; }
        constexpr uint32_t kQueryFinished = 0xEDFEFFFFu;  // byte_swap(0xFFFFFEED), LE fields
        const bool finished = (c[4] == kQueryFinished && c[5] == kQueryFinished) ||
                              (c[2] == kQueryFinished && c[3] == kQueryFinished);
        for (uint32_t n = 0; n < 8 && handled; ++n) {
          const uint32_t value = finished && (n == 0 || n == 4) ? 1000u : 0u;
          handled = WriteGuestGpuWord(counts + n * 4u, value);
        }
        if (!handled) g_status = kStatusInvalid;
        break;
      }
      case kPm4VizQuery: {
        // ExecutePacketType3_VIZ_QUERY: every query reports visible.
        if (count != 1u) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t id = p[0] & 0x3Fu;
        handled = WriteRegister(kRegVgtEventInitiator, (p[0] & 0x100u) ? 8u : 7u);
        if (handled && (p[0] & 0x100u)) {
          const uint32_t reg = id < 32u ? 0x0C44u : 0x0C45u;  // PA_SC_VIZ_QUERY_STATUS_0/1
          handled = WriteRegister(reg, g_regs[reg] | (1u << (id & 31u)));
        }
        break;
      }
      case kPm4Interrupt:
        if (count != 1u) { handled = false; g_status = kStatusInvalid; }
        else { ++g_interrupts; g_last_interrupt_mask = p[0] & 0x3Fu; }
        break;
      case kPm4SetConstant:
        handled = count && WriteConstantGroup(p[0], p + 1, count - 1u); if (!handled && g_status == kStatusIdle) g_status = kStatusInvalid; break;
      case kPm4SetConstant2: case kPm4SetShaderConstants: {
        if (!count) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t index = p[0] & 0xFFFFu, n = count - 1u;
        if (index >= kRegisterCount || n > kRegisterCount - index) { handled = false; g_status = kStatusInvalid; break; }
        handled = WriteRegisters(index, p + 1, n);
        break;
      }
      case kPm4LoadAluConstant: {
        if (count < 3u) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t address = p[0] & 0x3FFFFFFFu, offset_type = p[1], n = p[2] & 0xFFFu;
        if (!n || n > kRegisterCount) { handled = false; g_status = kStatusInvalid; break; }
        static uint32_t loaded[0x1000];  // the 12-bit size field's range
        if (!ReadGuestWordsBE(address, loaded, n)) { handled = false; g_status = kStatusInvalid; }
        if (handled) handled = WriteConstantGroup(offset_type, loaded, n); break;
      }
      case kPm4ImLoad: {
        if (count < 2u) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t type = p[0] & 3u, address = p[0] & ~3u, start = p[1] >> 16, n = p[1] & 0xFFFFu;
        if (start) { handled = false; g_status = kStatusUnsupported; }
        else handled = CaptureShaderFromGuest(type, address, n); break;
      }
      case kPm4ImLoadImmediate: {
        if (count < 2u) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t start = p[1] >> 16, n = p[1] & 0xFFFFu;
        if (start || n > count - 2u) { handled = false; g_status = start ? kStatusUnsupported : kStatusInvalid; }
        else handled = CaptureShader(p[0], 0, p + 2, n, kShaderSourceImmediate); break;
      }
      case kPm4IndirectBuffer: case kPm4IndirectBufferPfd: {
        if (count < 2u || depth >= kMaxIndirectDepth) { handled = false; g_status = kStatusInvalid; break; }
        const uint32_t address = p[0] & ~3u, n = p[1] & 0xFFFFFu;
        // D3D command buffers are far larger than the primary ring copy;
        // Xenia reads them in place (up to the 20-bit IB size field).
        if (!n) { handled = false; g_status = kStatusInvalid; break; }
        std::vector<uint32_t> ib(n);
        if (!ReadGuestWordsBE(address, ib.data(), n)) { handled = false; g_status = kStatusInvalid; }
        if (handled) {
          ++g_indirect_buffers;
          if (g_trace_ibs) {
            std::fprintf(stderr, "R360_XENOS_IB depth=%u at=%u address=0x%08X words=%u resume=%u/%u virtual=0x%08X\n",
                         depth, header_index, address, n, g_resume_next, g_resume_levels,
                         r360_kernel_gpu_address_to_virtual(address));
          }
          handled = ExecuteBuffer(ib.data(), n, depth + 1u);
          if (!handled && g_status == kStatusWaiting) {
            g_stall_offset[depth] = header_index;
            return false;
          }
        }
        break;
      }
      case kPm4InvalidateState:
        if (!count) { handled = false; g_status = kStatusInvalid; } else g_last_invalidate_mask = p[0]; break;
      case kPm4ContextUpdate:
        if (count != 1u || p[0]) { handled = false; g_status = kStatusUnsupported; } break;
      case kPm4SetBinMaskLo:
        if (count != 1u) { handled = false; g_status = kStatusInvalid; } else g_bin_mask = (g_bin_mask & 0xFFFFFFFF00000000ull) | p[0]; break;
      case kPm4SetBinMaskHi:
        if (count != 1u) { handled = false; g_status = kStatusInvalid; } else g_bin_mask = (g_bin_mask & 0xFFFFFFFFull) | (uint64_t(p[0]) << 32); break;
      case kPm4SetBinSelectLo:
        if (count != 1u) { handled = false; g_status = kStatusInvalid; } else g_bin_select = (g_bin_select & 0xFFFFFFFF00000000ull) | p[0]; break;
      case kPm4SetBinSelectHi:
        if (count != 1u) { handled = false; g_status = kStatusInvalid; } else g_bin_select = (g_bin_select & 0xFFFFFFFFull) | (uint64_t(p[0]) << 32); break;
      case kPm4SetBinMask:
        if (count != 2u) { handled = false; g_status = kStatusInvalid; } else g_bin_mask = (uint64_t(p[0]) << 32) | p[1]; break;
      case kPm4SetBinSelect:
        if (count != 2u) { handled = false; g_status = kStatusInvalid; } else g_bin_select = (uint64_t(p[0]) << 32) | p[1]; break;
      default: handled = false; g_status = kStatusUnsupported; break;
    }
    if (!handled) {
      std::fprintf(stderr, "R360_XENOS_FAULT kind=type3 opcode=0x%02X count=%u word=%u depth=%u status=%u p0=0x%08X p1=0x%08X\n",
                   (header >> 8) & 0x7Fu, count, header_index, depth, g_status,
                   count > 0 ? p[0] : 0u, count > 1 ? p[1] : 0u);
      if (g_last_fault_depth < depth || g_status == kStatusIdle) g_last_fault_depth = depth;
      if (g_last_fault_depth == depth) g_last_fault_word = header_index;
      if (g_status == kStatusIdle) g_status = kStatusUnsupported;
      return false;
    }
    i += count;
  }
  return true;
}
bool Execute() {
  g_stall_levels = 0;
  if (!ExecuteBuffer(g_ring.data(), g_ring_words, 0)) return false;
  g_status = kStatusSuccess;
  return true;
}
void Reset() {
  g_regs.fill(0); g_register_versions.fill(g_register_version); g_ring.fill(0); g_frame.fill(0);
  ResetShaderCapture(&g_vertex_shader); ResetShaderCapture(&g_pixel_shader);
  ClearFrame(0x101018FFu); g_status = kStatusIdle;
  g_ring_words = g_packets = g_register_writes = g_draws = g_presents = 0;
  g_swaps = g_indirect_buffers = g_shader_loads = g_memory_writes = 0;
  g_interrupts = g_last_interrupt_mask = 0;
  g_last_opcode = g_last_fault_word = g_last_fault_depth = g_last_invalidate_mask = 0;
  g_frame_generation = g_frame_hash = 0;
  g_frontbuffer_ptr = g_frontbuffer_width = g_frontbuffer_height = 0;
  g_bin_mask = g_bin_select = 0xFFFFFFFFull;
  g_stall_levels = g_resume_levels = g_resume_next = g_waits = 0;
  g_swap_fetch.fill(0);
}
uint32_t EdramTileAddress(uint32_t base, uint32_t pitch, uint32_t x, uint32_t y) {
  if (!pitch) return 0xFFFFFFFFu;
  return (base + (y / kTileHeight) * ((pitch + kTileWidth - 1u) / kTileWidth) + x / kTileWidth) % kEdramTiles;
}
const ShaderCapture* ShaderForExport(uint32_t type) {
  return type == kShaderVertex ? &g_vertex_shader : type == kShaderPixel ? &g_pixel_shader : nullptr;
}
}  // namespace
}  // namespace render360::xenia_web

extern "C" {
void r360_xenos_reset(){render360::xenia_web::Reset();}
uintptr_t r360_xenos_ring_buffer(){return (reinterpret_cast<uintptr_t>(render360::xenia_web::g_ring.data()));}
uint32_t r360_xenos_ring_capacity(){return render360::xenia_web::kRingCapacity;}
uint32_t r360_xenos_submit(uint32_t n){if(n>render360::xenia_web::kRingCapacity){render360::xenia_web::g_status=render360::xenia_web::kStatusInvalid;return 0;}render360::xenia_web::g_ring_words=n;return render360::xenia_web::Execute()?1u:0u;}
uint32_t r360_xenos_status(){return render360::xenia_web::g_status;}
// After a WAIT_REG_MEM stall: ring words consumed before the stalled packet.
// 1 when the WAIT_REG_MEM the command processor stalled on would now pass:
// resuming before that only re-reads the same packets (Xenia's
// command-processor thread polls the same condition).
uint32_t r360_xenos_stall_ready(){namespace rx=render360::xenia_web;if(!rx::g_stall_levels)return 1;const auto& w=rx::g_stall_wait;uint32_t value=0;if(w[0]&0x10u){if(!rx::ReadGuestGpuWord(w[1],&value))return 1;}else{if(w[1]>=rx::kRegisterCount)return 1;if(w[1]==rx::kRegCoherStatusHost)rx::MakeCoherent();value=rx::g_regs[w[1]];}return rx::CompareWait(w[0],value,w[2],w[3])?1u:0u;}
// 0/1 set the CP trace; 2 queries it.
uint32_t r360_xenos_trace_ibs(uint32_t on){if(on<2)render360::xenia_web::g_trace_ibs=on;return render360::xenia_web::g_trace_ibs;}
uint32_t r360_xenos_stall_wait(uint32_t i){return i<4u?render360::xenia_web::g_stall_wait[i]:render360::xenia_web::g_stall_levels;}
uint32_t r360_xenos_stall_ring_offset(){return render360::xenia_web::g_stall_levels?render360::xenia_web::g_stall_offset[0]:0u;}
// Arms the next submit to re-enter the stalled indirect buffers where they stopped.
uint32_t r360_xenos_arm_resume(){namespace rx=render360::xenia_web;if(!rx::g_stall_levels)return 0;rx::g_resume_offset=rx::g_stall_offset;rx::g_resume_offset[0]=0;rx::g_resume_levels=rx::g_stall_levels;rx::g_resume_next=0;return rx::g_resume_levels;}
uint32_t r360_xenos_waits(){return render360::xenia_web::g_waits;}
uint32_t r360_xenos_packets(){return render360::xenia_web::g_packets;}
uint32_t r360_xenos_register_writes(){return render360::xenia_web::g_register_writes;}
uint32_t r360_xenos_draws(){return render360::xenia_web::g_draws;}
uint32_t r360_xenos_presents(){return render360::xenia_web::g_presents;}
uint32_t r360_xenos_swaps(){return render360::xenia_web::g_swaps;}
uint32_t r360_xenos_indirect_buffers(){return render360::xenia_web::g_indirect_buffers;}
uint32_t r360_xenos_shader_loads(){return render360::xenia_web::g_shader_loads;}
uint32_t r360_xenos_memory_writes(){return render360::xenia_web::g_memory_writes;}
uint32_t r360_xenos_interrupts(){return render360::xenia_web::g_interrupts;}
uint32_t r360_xenos_last_interrupt_mask(){return render360::xenia_web::g_last_interrupt_mask;}
uint32_t r360_xenos_last_opcode(){return render360::xenia_web::g_last_opcode;}
uint32_t r360_xenos_last_fault_word(){return render360::xenia_web::g_last_fault_word;}
uint32_t r360_xenos_last_fault_depth(){return render360::xenia_web::g_last_fault_depth;}
uint32_t r360_xenos_last_invalidate_mask(){return render360::xenia_web::g_last_invalidate_mask;}
uint32_t r360_xenos_frontbuffer_ptr(){return render360::xenia_web::g_frontbuffer_ptr;}
uint32_t r360_xenos_frontbuffer_width(){return render360::xenia_web::g_frontbuffer_width;}
uint32_t r360_xenos_frontbuffer_height(){return render360::xenia_web::g_frontbuffer_height;}
uint32_t r360_xenos_frame_provenance(){return render360::xenia_web::FrameProvenance();}
uint32_t r360_xenos_real_title_frame_ready(){const uint32_t need=render360::xenia_web::kFrameProvSwap|render360::xenia_web::kFrameProvVertexShader|render360::xenia_web::kFrameProvPixelShader|render360::xenia_web::kFrameProvFetchResources;const uint32_t p=render360::xenia_web::FrameProvenance();return((p&need)==need&&!(p&render360::xenia_web::kFrameProvBoundedRaster))?1u:0u;}
uint32_t r360_xenos_register(uint32_t i){return i<render360::xenia_web::g_regs.size()?render360::xenia_web::g_regs[i]:0u;}
uint32_t r360_xenos_set_register(uint32_t i,uint32_t v){if(i>=render360::xenia_web::g_regs.size())return 0;render360::xenia_web::g_regs[i]=v;render360::xenia_web::g_register_versions[i/render360::xenia_web::kXenosRegisterBlock]=render360::xenia_web::g_register_version;return 1;}
uintptr_t r360_xenos_shader_buffer(uint32_t t){const auto*s=render360::xenia_web::ShaderForExport(t);return s?(reinterpret_cast<uintptr_t>(s->words.data())):0u;}
uint32_t r360_xenos_shader_dwords(uint32_t t){const auto*s=render360::xenia_web::ShaderForExport(t);return s?s->dword_count:0u;}
uint32_t r360_xenos_shader_hash(uint32_t t){const auto*s=render360::xenia_web::ShaderForExport(t);return s?s->hash:0u;}
uint32_t r360_xenos_shader_guest_address(uint32_t t){const auto*s=render360::xenia_web::ShaderForExport(t);return s?s->guest_address:0u;}
uint32_t r360_xenos_shader_source(uint32_t t){const auto*s=render360::xenia_web::ShaderForExport(t);return s?s->source:0u;}
uint32_t r360_xenos_debug_draws(uint32_t n){render360::xenia_web::g_draw_log_remaining=n;return n;}
uint32_t r360_xenos_swap_fetch_word(uint32_t w){return w<6u?render360::xenia_web::g_swap_fetch[w]:0u;}
uint32_t r360_xenos_fetch_constant_word(uint32_t g,uint32_t w){if(w>=6u)return 0u;const uint64_t i=0x4800ull+uint64_t(g)*6u+w;return i<render360::xenia_web::g_regs.size()?render360::xenia_web::g_regs[uint32_t(i)]:0u;}
uint32_t r360_xenos_edram_tile_address(uint32_t b,uint32_t p,uint32_t x,uint32_t y){return render360::xenia_web::EdramTileAddress(b,p,x,y);}
uintptr_t r360_xenos_frame_buffer(){return (reinterpret_cast<uintptr_t>(render360::xenia_web::g_frame.data()));}
uint32_t r360_xenos_frame_size(){return render360::xenia_web::kFrameBytes;}
uint32_t r360_xenos_frame_width(){return render360::xenia_web::kFrameWidth;}
uint32_t r360_xenos_frame_height(){return render360::xenia_web::kFrameHeight;}
uint32_t r360_xenos_frame_generation(){return render360::xenia_web::g_frame_generation;}
uint32_t r360_xenos_frame_hash(){return render360::xenia_web::g_frame_hash;}
}
