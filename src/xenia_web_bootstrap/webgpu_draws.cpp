// WebGPU backend draws: the per-draw part of Xenia's VulkanCommandProcessor
// (IssueDraw, UpdateSystemConstantValues, UpdateBindings) and
// VulkanPipelineCache (shader modifications, translation, pipeline state),
// recording into the command stream (webgpu_backend.h) instead of a Vulkan
// command buffer. Render targets follow Xenia's host render target path.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>

#include "webgpu_backend.h"
#include "webgpu_textures.h"
#include "xenos_soft_draw.h"
#include "xenos_soft_renderer.h"
#include "sparse_guest_memory.h"
#include "xenia/base/math.h"
#include "xenia/base/string_buffer.h"
#include "xenia/gpu/draw_util.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/spirv_shader.h"
#include "xenia/gpu/spirv_shader_translator.h"
#include "xenia/gpu/trace_writer.h"
#include "xenia/gpu/xenos.h"
#include "ppc_translation_probe_runtime.h"

namespace xe::gpu::shaders {
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_32bpp_1x2xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_32bpp_4xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_64bpp_1x2xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_fast_64bpp_4xmsaa_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_128bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_16bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_32bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_64bpp_cs.h"
#include "xenia/gpu/shaders/bytecode/vulkan_spirv/resolve_full_8bpp_cs.h"
}  // namespace xe::gpu::shaders

extern "C" uint32_t r360_kernel_gpu_address_to_virtual(uint32_t address);

namespace render360::xenia_web {
namespace {

using xe::gpu::RegisterFile;
using xe::gpu::Shader;
using xe::gpu::SpirvShader;
using xe::gpu::SpirvShaderTranslator;
namespace reg = xe::gpu::reg;
namespace xenos = xe::gpu::xenos;
namespace draw_util = xe::gpu::draw_util;
using namespace xe::gpu;  // XE_GPU_REG_* register indices

uint32_t g_mode = 0;  // 0 off, 1 record draws

// Why draws were not recorded (r360_gpu_draw_stat).
enum DrawSkip : uint32_t {
  kSkipNoVertexShader = 1,
  kSkipTranslation,
  kSkipPrimitive,
  kSkipIndices,
  kSkipVertexFetch,
  kSkipCount,
};
uint32_t g_draws = 0, g_skips[kSkipCount] = {}, g_last_skip = 0;
bool Skip(DrawSkip reason) {
  ++g_skips[reason];
  g_last_skip = reason;
  return false;
}

RegisterFile& Regs() {
  static RegisterFile registers;
  return registers;
}

SpirvShaderTranslator& Translator() {
  static SpirvShaderTranslator* translator = [] {
    SpirvShaderTranslator::Features features(false);
    // One logical 512 MiB shared memory binding (see
    // xenos_spirv_translation_probe.cpp: WGSL has no arrays of unsized
    // storage structs).
    features.max_storage_buffer_range = 512u * 1024u * 1024u;
    // WebGPU texture views do not swizzle: the shaders apply the swizzle
    // from the system constants, as Xenia does without
    // imageViewFormatSwizzle.
    features.image_view_format_swizzle = false;
    return new SpirvShaderTranslator(features, false, false, false);
  }();
  return *translator;
}

// Analyzed shaders by type and ucode (Xenia's shader storage).
SpirvShader* GetShader(xenos::ShaderType type, const uint32_t* words, uint32_t dwords,
                       uint32_t hash) {
  static std::unordered_map<uint64_t, std::unique_ptr<SpirvShader>> shaders;
  if (!words || !dwords) return nullptr;
  const uint64_t key = (uint64_t(hash) << 32) ^ (uint64_t(dwords) << 1) ^ uint64_t(type);
  auto it = shaders.find(key);
  if (it != shaders.end()) return it->second.get();
  auto shader = std::make_unique<SpirvShader>(type, key, words, dwords, std::endian::native);
  xe::StringBuffer disassembly;
  shader->AnalyzeUcode(disassembly);
  SpirvShader* result = shader.get();
  shaders.emplace(key, std::move(shader));
  return result;
}

// Port of VulkanPipelineCache::GetCurrentVertexShaderModification (host
// vertex shader type kVertex).
SpirvShaderTranslator::Modification VertexShaderModification(const Shader& shader,
                                                              uint32_t interpolator_mask) {
  const RegisterFile& regs = Regs();
  SpirvShaderTranslator::Modification modification(
      Translator().GetDefaultVertexShaderModification(
          shader.GetDynamicAddressableRegisterCount(regs.Get<reg::SQ_PROGRAM_CNTL>().vs_num_reg),
          Shader::HostVertexShaderType::kVertex));
  modification.vertex.interpolator_mask = interpolator_mask;
  modification.vertex.output_point_parameters =
      uint32_t((shader.writes_point_size_edge_flag_kill_vertex() & 0b001) &&
               regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList);
  return modification;
}

// Port of VulkanPipelineCache::GetCurrentPixelShaderModification (host
// render targets path).
SpirvShaderTranslator::Modification PixelShaderModification(const Shader& shader,
                                                             uint32_t interpolator_mask,
                                                             uint32_t param_gen_pos) {
  const RegisterFile& regs = Regs();
  SpirvShaderTranslator::Modification modification(
      Translator().GetDefaultPixelShaderModification(
          shader.GetDynamicAddressableRegisterCount(regs.Get<reg::SQ_PROGRAM_CNTL>().ps_num_reg)));
  modification.pixel.interpolator_mask = interpolator_mask;
  modification.pixel.interpolators_centroid =
      interpolator_mask &
      ~xenos::GetInterpolatorSamplingPattern(regs.Get<reg::RB_SURFACE_INFO>().msaa_samples,
                                            regs.Get<reg::SQ_CONTEXT_MISC>().sc_sample_cntl,
                                            regs.Get<reg::SQ_INTERPOLATOR_CNTL>().sampling_pattern);
  if (param_gen_pos < xenos::kMaxInterpolators) {
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = param_gen_pos;
    modification.pixel.param_gen_point =
        uint32_t(regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList);
  } else {
    modification.pixel.param_gen_enable = 0;
    modification.pixel.param_gen_interpolator = 0;
    modification.pixel.param_gen_point = 0;
  }
  using DepthStencilMode = SpirvShaderTranslator::Modification::DepthStencilMode;
  if (shader.implicit_early_z_write_allowed() &&
      (!shader.writes_color_target(0) ||
       !draw_util::DoesCoverageDependOnAlpha(regs.Get<reg::RB_COLORCONTROL>()))) {
    modification.pixel.depth_stencil_mode = DepthStencilMode::kEarlyHint;
  } else {
    modification.pixel.depth_stencil_mode = DepthStencilMode::kNoModifiers;
  }
  return modification;
}

// Stream ids of translations already sent (0: none yet).
std::unordered_map<const Shader::Translation*, uint32_t>& ShaderIds() {
  static std::unordered_map<const Shader::Translation*, uint32_t> ids;
  return ids;
}
uint32_t g_next_shader_id = 1;

// Translates (once) and returns the stream id, sending the shader the first
// time; 0 on failure.
uint32_t ShaderId(SpirvShader& shader, uint64_t modification) {
  Shader::Translation* translation = shader.GetOrCreateTranslation(modification);
  if (!translation) return 0;
  auto& ids = ShaderIds();
  if (auto it = ids.find(translation); it != ids.end()) return it->second;
  if (!translation->is_translated() && !Translator().TranslateAnalyzedShader(*translation)) {
    ids.emplace(translation, 0u);
    return 0;
  }
  const auto& binary = translation->translated_binary();
  if (!translation->is_valid() || binary.size() < 20 || (binary.size() & 3)) {
    ids.emplace(translation, 0u);
    return 0;
  }
  const auto& textures = shader.GetTextureBindingsAfterTranslation();
  const auto& samplers = shader.GetSamplerBindingsAfterTranslation();
  const uint32_t spirv_words = uint32_t(binary.size() / 4);
  const uint32_t id = g_next_shader_id++;
  uint32_t* w = GpuStream().Begin(kGpuStreamShader,
                                  5 + uint32_t(textures.size() + samplers.size()) + spirv_words);
  *w++ = id;
  *w++ = shader.type() == xenos::ShaderType::kVertex ? 0u : 1u;
  *w++ = uint32_t(textures.size());
  *w++ = uint32_t(samplers.size());
  *w++ = spirv_words;
  for (const auto& t : textures) {
    *w++ = t.fetch_constant | (uint32_t(t.dimension) << 5) | (uint32_t(t.is_signed) << 7);
  }
  for (const auto& s : samplers) {
    *w++ = s.fetch_constant | (uint32_t(s.mag_filter) << 5) | (uint32_t(s.min_filter) << 7) |
           (uint32_t(s.mip_filter) << 9) | (uint32_t(s.aniso_filter) << 11);
  }
  std::memcpy(w, binary.data(), binary.size());
  ids.emplace(translation, id);
  return id;
}

// Pipelines already sent, by description.
struct PipelineKeyHash {
  size_t operator()(const std::vector<uint32_t>& v) const {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t x : v) h = (h ^ x) * 1099511628211ull;
    return size_t(h ^ (h >> 32));
  }
};
std::unordered_map<std::vector<uint32_t>, uint32_t, PipelineKeyHash> g_pipelines;
uint32_t PipelineId(const WebGpuPipelineDescription& description) {
  auto& pipelines = g_pipelines;
  static uint32_t next_id = 1;
  constexpr uint32_t kWords = sizeof(description) / 4;
  std::vector<uint32_t> key(kWords);
  std::memcpy(key.data(), &description, sizeof(description));
  if (auto it = pipelines.find(key); it != pipelines.end()) return it->second;
  const uint32_t id = next_id++;
  uint32_t* w = GpuStream().Begin(kGpuStreamPipeline, 1 + kWords);
  w[0] = id;
  std::memcpy(w + 1, &description, sizeof(description));
  pipelines.emplace(std::move(key), id);
  return id;
}

// Guest indices converted to host little-endian indices of the host
// primitive type (Xenia's PrimitiveProcessor converts fans, quads and
// endianness in the same way when the host cannot use them directly).
struct Indices {
  uint32_t host_topology = 3;  // see WebGpuPipelineDescription::topology
  std::vector<uint32_t> values;  // empty: packed, or non-indexed with vertex_count
  // 16-bit guest indices the host uses as they are, two in a word (the low
  // half first).
  std::vector<uint32_t> packed;
  uint32_t packed_count = 0;
  uint32_t vertex_count = 0;
  bool use_32bit = false;
  void Clear() { host_topology = 3; values.clear(); packed.clear(); packed_count = vertex_count = 0; use_32bit = false; }
  bool Indexed() const { return packed_count || !values.empty(); }
  uint32_t Count() const { return packed_count ? packed_count : values.empty() ? vertex_count : uint32_t(values.size()); }
};

// Guest words as they are in memory; a physical range that is one virtual
// span is one copy.
bool ReadGuestWordsRaw(uint32_t address, uint32_t* out, uint32_t count) {
  const uint32_t last = (count - 1u) * 4u, first_virtual = r360_kernel_gpu_address_to_virtual(address);
  if (address + last >= address && r360_kernel_gpu_address_to_virtual(address + last) == first_virtual + last) {
    return ReadSparseGuestMemory(first_virtual, out, last + 4u);
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (!ReadSparseGuestMemory(r360_kernel_gpu_address_to_virtual(address + i * 4u), out + i, 4)) return false;
  }
  return true;
}

// The draw's index buffer, `offset` added to every index. The GPU swaps whole
// 32-bit words, then takes the 16-bit half (as the software renderer's
// ReadIndex does); `words` gets the swapped words from index_base's on.
bool ReadGuestIndices(const XenosSoftDraw& draw, const reg::VGT_DRAW_INITIATOR& init, xenos::Endian endian,
                      std::vector<uint32_t>& words) {
  const uint32_t count = init.num_indices;
  if (!count) { words.clear(); return true; }
  if (count > draw.index_size) return false;
  const bool half = init.index_size == xenos::IndexFormat::kInt16;
  const uint32_t first = draw.index_base & ~3u;
  words.resize(half ? ((draw.index_base & 2u) / 2u + count + 1u) / 2u : count);
  // 32-bit indices are read from index_base itself, aligned or not.
  if (!ReadGuestWordsRaw(half ? first : draw.index_base, words.data(), uint32_t(words.size()))) return false;
  switch (endian) {
    case xenos::Endian::kNone: break;
    case xenos::Endian::k8in16:
      for (uint32_t& w : words) w = ((w & 0x00FF00FFu) << 8) | ((w >> 8) & 0x00FF00FFu);
      break;
    default:
      for (uint32_t& w : words) w = xenos::GpuSwap(w, endian);
  }
  return true;
}

// The host topology that draws the guest's indices as they are.
constexpr uint32_t kConvertedTopology = 0xFFFFFFFFu;
uint32_t HostTopology(xenos::PrimitiveType type) {
  switch (type) {
    case xenos::PrimitiveType::kPointList: return 0;
    case xenos::PrimitiveType::kLineList: return 1;
    case xenos::PrimitiveType::kLineStrip: return 2;
    case xenos::PrimitiveType::kTriangleList: return 3;
    case xenos::PrimitiveType::kTriangleStrip: return 4;
    default: return kConvertedTopology;
  }
}

bool BuildIndices(const XenosSoftDraw& draw, Indices& out) {
  const RegisterFile& regs = Regs();
  reg::VGT_DRAW_INITIATOR init;
  init.value = draw.draw_initiator;
  const uint32_t count = init.num_indices;
  const bool indexed = init.source_select == xenos::SourceSelect::kDMA;
  if (!indexed && init.source_select != xenos::SourceSelect::kAutoIndex) return false;
  const auto endian = xenos::Endian(regs[XE_GPU_REG_VGT_DMA_SIZE] >> 30);
  const uint32_t offset = regs[XE_GPU_REG_VGT_INDX_OFFSET];
  static std::vector<uint32_t> guest;
  if (indexed) {
    static std::vector<uint32_t> words;
    if (!ReadGuestIndices(draw, init, endian, words)) return false;
    const bool half = init.index_size == xenos::IndexFormat::kInt16;
    if (half && count && !(offset & 0xFFFFFFu) && !(draw.index_base & 2u)) {
      const uint32_t topology = HostTopology(init.prim_type);
      if (topology != kConvertedTopology) {
        out.host_topology = topology;
        if (count & 1u) words.back() &= 0xFFFFu;
        out.packed.swap(words);
        out.packed_count = count;
        return true;
      }
    }
    guest.resize(count);
    if (half) {
      const uint32_t skip = (draw.index_base & 2u) / 2u;
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t at = i + skip;
        guest[i] = (((words[at / 2u] >> ((at & 1u) * 16u)) & 0xFFFFu) + offset) & 0xFFFFFFu;
      }
    } else {
      for (uint32_t i = 0; i < count; ++i) guest[i] = ((words[i] & 0xFFFFFFu) + offset) & 0xFFFFFFu;
    }
  }
  auto index_at = [&](uint32_t i) { return indexed ? guest[i] : (i + offset) & 0xFFFFFFu; };
  auto& v = out.values;
  switch (init.prim_type) {
    case xenos::PrimitiveType::kPointList: out.host_topology = 0; break;
    case xenos::PrimitiveType::kLineList: out.host_topology = 1; break;
    case xenos::PrimitiveType::kLineStrip: out.host_topology = 2; break;
    case xenos::PrimitiveType::kTriangleList: out.host_topology = 3; break;
    case xenos::PrimitiveType::kTriangleStrip: out.host_topology = 4; break;
    case xenos::PrimitiveType::kTriangleFan:
      out.host_topology = 3;
      for (uint32_t i = 2; i < count; ++i) {
        v.push_back(index_at(0)); v.push_back(index_at(i - 1)); v.push_back(index_at(i));
      }
      break;
    case xenos::PrimitiveType::kQuadList:
      out.host_topology = 3;
      for (uint32_t i = 0; i + 3 < count; i += 4) {
        v.push_back(index_at(i)); v.push_back(index_at(i + 1)); v.push_back(index_at(i + 2));
        v.push_back(index_at(i)); v.push_back(index_at(i + 2)); v.push_back(index_at(i + 3));
      }
      break;
    case xenos::PrimitiveType::kLineLoop:
      out.host_topology = 2;
      for (uint32_t i = 0; i < count; ++i) v.push_back(index_at(i));
      if (count) v.push_back(index_at(0));
      break;
    default:
      return false;  // rectangle lists, polygons, patches: not yet
  }
  const bool converted = !v.empty() || init.prim_type == xenos::PrimitiveType::kTriangleFan ||
                         init.prim_type == xenos::PrimitiveType::kQuadList;
  if (!converted) {
    if (indexed || offset) {
      for (uint32_t i = 0; i < count; ++i) v.push_back(index_at(i));
    } else {
      out.vertex_count = count;
    }
  }
  for (uint32_t x : v) out.use_32bit |= x > 0xFFFFu;
  return true;
}

// Port of VulkanCommandProcessor::UpdateSystemConstantValues for the host
// render targets path (no fragment shader interlock, no resolution scale).
void FillSystemConstants(SpirvShaderTranslator::SystemConstants& c, bool primitive_polygonal,
                         const draw_util::ViewportInfo& viewport_info, uint32_t used_texture_mask) {
  const RegisterFile& regs = Regs();
  std::memset(&c, 0, sizeof(c));
  auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  uint32_t flags = 0;
  if (pa_cl_vte_cntl.vtx_xy_fmt) flags |= SpirvShaderTranslator::kSysFlag_XYDividedByW;
  if (pa_cl_vte_cntl.vtx_z_fmt) flags |= SpirvShaderTranslator::kSysFlag_ZDividedByW;
  if (pa_cl_vte_cntl.vtx_w0_fmt) flags |= SpirvShaderTranslator::kSysFlag_WNotReciprocal;
  if (primitive_polygonal) flags |= SpirvShaderTranslator::kSysFlag_PrimitivePolygonal;
  if (draw_util::IsPrimitiveLine(regs)) flags |= SpirvShaderTranslator::kSysFlag_PrimitiveLine;
  flags |= uint32_t(rb_surface_info.msaa_samples) << SpirvShaderTranslator::kSysFlag_MsaaSamples_Shift;
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= SpirvShaderTranslator::kSysFlag_DepthFloat24;
  }
  const xenos::CompareFunction alpha_test_function =
      rb_colorcontrol.alpha_test_enable ? rb_colorcontrol.alpha_func : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_test_function) << SpirvShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
    if (color_info.color_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
      flags |= SpirvShaderTranslator::kSysFlag_ConvertColor0ToGamma << i;
    }
    int32_t color_exp_bias = color_info.color_exp_bias;
    // Host k_16_16 / k_16_16_16_16 render targets are normalized to -1..1 in
    // 32-unit range (Xenia's non-truncated fixed-point RG(BA)16).
    if (color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16 ||
        color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16) {
      color_exp_bias -= 5;
    }
    uint32_t bits = uint32_t(0x3F800000 + (color_exp_bias << 23));
    std::memcpy(&c.color_exp_bias[i], &bits, 4);
  }
  c.flags = flags;
  c.vertex_index_endian = xenos::Endian::kNone;
  c.vertex_base_index = 0;  // applied while building the host indices
  for (uint32_t i = 0; i < 3; ++i) {
    c.ndc_scale[i] = viewport_info.ndc_scale[i];
    c.ndc_offset[i] = viewport_info.ndc_offset[i];
  }
  if (regs.Get<reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList) {
    auto minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
    auto size = regs.Get<reg::PA_SU_POINT_SIZE>();
    c.point_vertex_diameter_min = float(minmax.min_size) * (2.0f / 16.0f);
    c.point_vertex_diameter_max = float(minmax.max_size) * (2.0f / 16.0f);
    c.point_constant_diameter[0] = float(size.width) * (2.0f / 16.0f);
    c.point_constant_diameter[1] = float(size.height) * (2.0f / 16.0f);
    c.point_screen_diameter_to_ndc_radius[0] = 1.0f / std::max(viewport_info.xy_extent[0], 1u);
    c.point_screen_diameter_to_ndc_radius[1] = 1.0f / std::max(viewport_info.xy_extent[1], 1u);
  }
  // Texture signedness / gamma and host swizzles (applied in the shader:
  // WebGPU views do not swizzle) from the texture cache.
  uint32_t textures_remaining = used_texture_mask, texture_index;
  while (xe::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining &= ~(1u << texture_index);
    c.texture_swizzled_signs[texture_index >> 2] |= uint32_t(WebGpuTextureSwizzledSigns(texture_index))
                                                    << (8 * (texture_index & 3));
    c.texture_swizzles[texture_index >> 1] |= WebGpuTextureHostSwizzle(texture_index)
                                              << (12 * (texture_index & 1));
  }
  c.alpha_test_reference = regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF);
}

// Float constants used by the shader, packed in register order (Xenia's
// UpdateBindings tight packing).
void PackFloatConstants(const Shader& shader, bool pixel, std::vector<uint32_t>& out) {
  const RegisterFile& regs = Regs();
  const auto& map = shader.constant_register_map();
  out.clear();
  const uint32_t base = XE_GPU_REG_SHADER_CONSTANT_000_X + (pixel ? 256u * 4u : 0u);
  for (uint32_t i = 0; i < 4; ++i) {
    uint64_t bits = map.float_bitmap[i];
    uint32_t index;
    while (xe::bit_scan_forward(bits, &index)) {
      bits &= ~(uint64_t(1) << index);
      const uint32_t reg_index = base + (((i << 6) + index) << 2);
      const size_t at = out.size();
      out.resize(at + 4);
      std::memcpy(&out[at], &regs[reg_index], 16);
    }
  }
  if (out.empty()) out.assign(4, 0u);
}

// The render targets the draw writes (host render targets path), as Xenia's
// RenderTargetCache::Update selects them.
WebGpuRenderTargetsKey RenderTargets(uint32_t normalized_color_mask, bool depth_enabled) {
  const RegisterFile& regs = Regs();
  WebGpuRenderTargetsKey key{};
  auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  key.surface_pitch = surface.surface_pitch;
  key.msaa_samples = uint32_t(surface.msaa_samples);
  for (uint32_t i = 0; i < 4; ++i) {
    auto info = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
    const bool used = (normalized_color_mask >> (i * 4)) & 0xF;
    key.color_base[i] = used ? info.color_base : 0xFFFFFFFFu;
    key.color_format[i] = used ? uint32_t(info.color_format) : 0u;
  }
  auto depth = regs.Get<reg::RB_DEPTH_INFO>();
  key.depth_base = depth_enabled ? depth.depth_base : 0xFFFFFFFFu;
  key.depth_format = depth_enabled ? uint32_t(depth.depth_format) : 0u;
  return key;
}

constexpr uint32_t kNoTarget = 0xFFFFFFFFu;

// Whether the targets include all of the draw's.
bool TargetsInclude(const WebGpuRenderTargetsKey& targets, const WebGpuRenderTargetsKey& draw) {
  if (targets.surface_pitch != draw.surface_pitch || targets.msaa_samples != draw.msaa_samples) return false;
  for (uint32_t i = 0; i < 4; ++i) {
    if (draw.color_base[i] != kNoTarget &&
        (targets.color_base[i] != draw.color_base[i] || targets.color_format[i] != draw.color_format[i])) {
      return false;
    }
  }
  return draw.depth_base == kNoTarget ||
         (targets.depth_base == draw.depth_base && targets.depth_format == draw.depth_format);
}

// The first pixel row that is not in EDRAM, or belongs to another of the
// targets (Xenia RenderTargetCache::Update: a target ends where the next one
// begins).
uint32_t TargetRows(const WebGpuRenderTargetsKey& targets) {
  constexpr uint32_t kMaxRows = 2560;  // Xenia's largest render target height
  struct Used { uint32_t base; bool is_64bpp; } used[5];
  uint32_t count = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    if (targets.color_base[i] == kNoTarget) continue;
    used[count++] = {targets.color_base[i], xenos::IsColorRenderTargetFormat64bpp(
                                                xenos::ColorRenderTargetFormat(targets.color_format[i]))};
  }
  if (targets.depth_base != kNoTarget) used[count++] = {targets.depth_base, false};
  const uint32_t tile_height = targets.msaa_samples >= uint32_t(xenos::MsaaSamples::k2X)
                                   ? xenos::kEdramTileHeightSamples / 2 : xenos::kEdramTileHeightSamples;
  uint32_t rows = kMaxRows;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t room = xenos::kEdramTileCount;
    for (uint32_t j = 0; j < count; ++j) {
      const uint32_t distance = (used[j].base - used[i].base) & (xenos::kEdramTileCount - 1);
      if (distance) room = std::min(room, distance);
    }
    const uint32_t pitch_tiles = std::max(
        1u, xenos::GetSurfacePitchTiles(targets.surface_pitch, xenos::MsaaSamples(targets.msaa_samples),
                                        used[i].is_64bpp));
    rows = std::min(rows, (room + pitch_tiles - 1) / pitch_tiles * tile_height);
  }
  return std::max(rows, tile_height);
}

WebGpuRenderTargetsKey g_bound_targets{};
bool g_targets_bound = false;
// Target sets with both color and depth bound lately, newest first.
std::vector<WebGpuRenderTargetsKey> g_recent_targets;
// Host target height per surface pitch and MSAA mode, only growing: all of a
// pass's targets are of one size, and a depth target cannot be regrown with
// its contents.
std::unordered_map<uint32_t, uint32_t> g_target_heights;

// Binds the render targets of a draw that reaches down to `bottom`, and
// returns those bound. Draws using some of the bound targets keep them all:
// games switch depth testing on and off within a scene, and every new set
// ends the render pass.
const WebGpuRenderTargetsKey& BindTargets(const WebGpuRenderTargetsKey& draw, uint32_t bottom) {
  WebGpuRenderTargetsKey targets = draw;
  // Not when the draw reaches EDRAM that is another target's in the set.
  bottom = std::min(bottom, TargetRows(draw));
  auto fits = [&](const WebGpuRenderTargetsKey& set) {
    return TargetsInclude(set, draw) && bottom <= TargetRows(set);
  };
  if (g_targets_bound && fits(g_bound_targets)) {
    targets = g_bound_targets;
  } else {
    // A set used lately, if the registers still point at its other targets.
    const WebGpuRenderTargetsKey registers = RenderTargets(0xFFFF, true);
    for (const WebGpuRenderTargetsKey& recent : g_recent_targets) {
      if (!fits(recent) || !TargetsInclude(registers, recent)) continue;
      targets = recent;
      break;
    }
  }
  uint32_t& height = g_target_heights[draw.surface_pitch << 2 | draw.msaa_samples];
  if (bottom > height) {
    // Common heights, so that slightly different scissors do not regrow it.
    height = bottom;
    for (uint32_t common : {256u, 480u, 512u, 576u, 640u, 720u, 768u, 1024u, 1080u, 1440u, 2048u, 2560u}) {
      if (common >= bottom) { height = common; break; }
    }
  }
  targets.height = height;
  if (!g_targets_bound || std::memcmp(&targets, &g_bound_targets, sizeof(targets)) != 0) {
    uint32_t* w = GpuStream().Begin(kGpuStreamRenderTargets, sizeof(targets) / 4);
    std::memcpy(w, &targets, sizeof(targets));
    g_bound_targets = targets;
    g_targets_bound = true;
    targets.height = 0;
    bool color = false;
    for (uint32_t base : targets.color_base) color |= base != kNoTarget;
    if (color && targets.depth_base != kNoTarget) {
      auto known = std::find_if(g_recent_targets.begin(), g_recent_targets.end(), [&](const auto& t) {
        return !std::memcmp(&t, &targets, sizeof(targets));
      });
      if (known != g_recent_targets.end()) g_recent_targets.erase(known);
      else if (g_recent_targets.size() >= 8) g_recent_targets.pop_back();
      g_recent_targets.insert(g_recent_targets.begin(), targets);
    }
  }
  return g_bound_targets;
}

// Xenia's resolve copy shaders, sent once as load shaders 64 + index.
bool g_resolve_shader_sent[size_t(draw_util::ResolveCopyShaderIndex::kCount)] = {};
void SendResolveShader(draw_util::ResolveCopyShaderIndex index) {
  if (g_resolve_shader_sent[size_t(index)]) return;
  g_resolve_shader_sent[size_t(index)] = true;
  static const std::pair<const uint32_t*, size_t> kShaders[] = {
      {shaders::resolve_fast_32bpp_1x2xmsaa_cs, sizeof(shaders::resolve_fast_32bpp_1x2xmsaa_cs)},
      {shaders::resolve_fast_32bpp_4xmsaa_cs, sizeof(shaders::resolve_fast_32bpp_4xmsaa_cs)},
      {shaders::resolve_fast_64bpp_1x2xmsaa_cs, sizeof(shaders::resolve_fast_64bpp_1x2xmsaa_cs)},
      {shaders::resolve_fast_64bpp_4xmsaa_cs, sizeof(shaders::resolve_fast_64bpp_4xmsaa_cs)},
      {shaders::resolve_full_8bpp_cs, sizeof(shaders::resolve_full_8bpp_cs)},
      {shaders::resolve_full_16bpp_cs, sizeof(shaders::resolve_full_16bpp_cs)},
      {shaders::resolve_full_32bpp_cs, sizeof(shaders::resolve_full_32bpp_cs)},
      {shaders::resolve_full_64bpp_cs, sizeof(shaders::resolve_full_64bpp_cs)},
      {shaders::resolve_full_128bpp_cs, sizeof(shaders::resolve_full_128bpp_cs)},
  };
  const auto& shader = kShaders[size_t(index)];
  uint32_t* w = GpuStream().Begin(kGpuStreamLoadShader, 2 + uint32_t(shader.second / 4));
  w[0] = 64u + uint32_t(index);
  w[1] = uint32_t(shader.second / 4);
  std::memcpy(w + 2, shader.first, shader.second);
}

// VulkanRenderTargetCache::Resolve for the host render targets path: dump
// the render targets owning the source span into the EDRAM buffer, run
// Xenia's resolve copy shader into shared memory, then clear.
uint32_t g_resolves = 0, g_resolve_failures = 0;
void Resolve() {
  const RegisterFile& regs = Regs();
  xe::Memory* memory = ActiveProbeMemory();
  if (!memory) {
    ++g_resolve_failures;
    return;
  }
  // GetResolveInfo reads guest memory only through the sparse memory
  // overlay; its trace writer is never used (as in xenos_soft_renderer.cpp).
  alignas(TraceWriter) static uint8_t trace_storage[sizeof(TraceWriter)] = {};
  auto& trace_writer = *reinterpret_cast<TraceWriter*>(trace_storage);
  draw_util::ResolveInfo info;
  if (!draw_util::GetResolveInfo(regs, *memory, trace_writer, 1, 1, false, false, info)) {
    ++g_resolve_failures;
    return;
  }
  if (getenv("R360_RESOLVE_LOG")) {
    static uint32_t logged = 0;
    if (logged++ < 3)
      std::fprintf(stderr, "R360_RESOLVE_WGPU dest_base_reg=0x%08X adjusted=0x%08X extent=0x%08X+%u dest_off=%u,%u edram_off=%u,%u size=%ux%u\n",
                   regs[XE_GPU_REG_RB_COPY_DEST_BASE], info.copy_dest_base, info.copy_dest_extent_start,
                   info.copy_dest_extent_length, info.copy_dest_coordinate_info.offset_x_div_8 * 8u,
                   info.copy_dest_coordinate_info.offset_y_div_8 * 8u, info.coordinate_info.edram_offset_x_div_8 * 8u,
                   info.coordinate_info.edram_offset_y_div_8 * 8u, info.coordinate_info.width_div_8 * 8u,
                   info.height_div_8 * 8u);
  }
  if (!info.coordinate_info.width_div_8 || !info.height_div_8) return;
  ++g_resolves;
  if (g_mode & 2) {
    const auto window = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
    const draw_util::ResolveEdramInfo& e = info.IsCopyingDepth() ? info.depth_edram_info : info.color_edram_info;
    std::fprintf(stderr,
                 "R360_XENOS_WGPU_RESOLVE base=%u pitch=%u msaa=%u fmt=%u off=%u,%u size=%ux%u "
                 "dest=0x%08X dest_off=%u,%u dest_pitch=%u window=%d,%d window_enable=%u\n",
                 e.base_tiles, e.pitch_tiles, uint32_t(e.msaa_samples), e.format,
                 info.coordinate_info.edram_offset_x_div_8 * 8u, info.coordinate_info.edram_offset_y_div_8 * 8u,
                 info.coordinate_info.width_div_8 * 8u, info.height_div_8 * 8u, info.copy_dest_base,
                 info.copy_dest_coordinate_info.offset_x_div_8 * 8u, info.copy_dest_coordinate_info.offset_y_div_8 * 8u,
                 info.copy_dest_coordinate_info.pitch_aligned_div_32 * 32u, int(window.window_x_offset),
                 int(window.window_y_offset), uint32_t(regs.Get<reg::PA_SU_SC_MODE_CNTL>().vtx_window_offset_enable));
  }
  if (info.copy_dest_extent_length) {
    uint32_t dump_base, dump_row_length_used, dump_rows, dump_pitch;
    info.GetCopyEdramTileSpan(dump_base, dump_row_length_used, dump_rows, dump_pitch);
    uint32_t* w = GpuStream().Begin(kGpuStreamEdramDump, 4);
    w[0] = dump_base;
    w[1] = dump_row_length_used;
    w[2] = dump_rows;
    w[3] = dump_pitch;
    draw_util::ResolveCopyShaderConstants constants;
    uint32_t group_count_x, group_count_y;
    const draw_util::ResolveCopyShaderIndex copy_shader =
        info.GetCopyShader(1, 1, constants, group_count_x, group_count_y);
    if (copy_shader != draw_util::ResolveCopyShaderIndex::kUnknown &&
        GpuSharedMemory().RequestRange(info.copy_dest_extent_start, info.copy_dest_extent_length)) {
      SendResolveShader(copy_shader);
      // Storage bindings start at 256-byte multiples in WebGPU.
      const uint32_t binding_offset = info.copy_dest_base & ~255u;
      const uint32_t binding_size =
          xe::align(info.copy_dest_extent_start - binding_offset + info.copy_dest_extent_length, 16u);
      constants.dest_base -= binding_offset;
      static_assert(sizeof(constants) == 20, "ResolveCopyShaderConstants layout");
      w = GpuStream().Begin(kGpuStreamResolve, 10);
      w[0] = uint32_t(copy_shader);
      std::memcpy(w + 1, &constants, sizeof(constants));
      w[6] = group_count_x;
      w[7] = group_count_y;
      w[8] = binding_offset;
      w[9] = binding_size;
      GpuSharedMemory().RangeWrittenByGpu(info.copy_dest_extent_start, info.copy_dest_extent_length);
      WebGpuTexturesMarkRangeResolved(info.copy_dest_extent_start, info.copy_dest_extent_length);
    }
  }
  auto clear = [&](bool depth, const draw_util::ResolveEdramInfo& edram, uint32_t lo, uint32_t hi) {
    uint32_t* w = GpuStream().Begin(kGpuStreamClear, 11);
    w[0] = depth;
    w[1] = edram.base_tiles;
    w[2] = edram.pitch_tiles;
    w[3] = uint32_t(edram.msaa_samples);
    w[4] = edram.format;
    w[5] = info.coordinate_info.edram_offset_x_div_8 * 8u;
    w[6] = info.coordinate_info.edram_offset_y_div_8 * 8u;
    w[7] = info.coordinate_info.width_div_8 * 8u;
    w[8] = info.height_div_8 * 8u;
    w[9] = lo;
    w[10] = hi;
  };
  if (info.IsClearingDepth()) clear(true, info.depth_edram_info, info.rb_depth_clear, 0);
  if (info.IsClearingColor()) {
    clear(false, info.color_edram_info, info.rb_color_clear, info.rb_color_clear_lo);
  }
}

// The last draw's constant blocks (WebGpuDrawHeader order), as the stream's
// consumer has them.
constexpr uint32_t kConstantBlocks = 5;
std::vector<uint32_t> g_last_constants[kConstantBlocks];

}  // namespace

bool WebGpuBackendEnabled() { return g_mode != 0; }

void WebGpuSwap(const uint32_t* fetch_constant) {
  if (!g_mode) return;
  uint32_t swizzle;
  const uint32_t texture = WebGpuSwapTexture(fetch_constant, &swizzle);
  uint32_t* w = GpuStream().Begin(kGpuStreamSwap, 8);
  std::memcpy(w, fetch_constant, 6 * sizeof(uint32_t));
  w[6] = texture;
  w[7] = swizzle;
  WebGpuTexturesEndFrame();
  GpuSharedMemory().EndFrame();
}

bool WebGpuIssueDraw(const XenosSoftDraw& draw) {
  if (!g_mode) return false;
  RegisterFile& regs = Regs();
  static XenosRegisterCopy register_copy;
  register_copy.Update(regs.values, RegisterFile::kRegisterCount, draw);
  const auto edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode == xenos::EdramMode::kCopy) {
    Resolve();
    return true;
  }
  if (edram_mode != xenos::EdramMode::kColorDepth && edram_mode != xenos::EdramMode::kDepthOnly) {
    return true;
  }

  SpirvShader* vertex_shader =
      GetShader(xenos::ShaderType::kVertex, draw.vertex_shader, draw.vertex_shader_dwords,
                draw.vertex_shader_hash);
  if (!vertex_shader || !vertex_shader->is_ucode_analyzed()) return Skip(kSkipNoVertexShader);
  SpirvShader* pixel_shader = nullptr;
  if (edram_mode == xenos::EdramMode::kColorDepth && draw.pixel_shader) {
    pixel_shader = GetShader(xenos::ShaderType::kPixel, draw.pixel_shader, draw.pixel_shader_dwords,
                             draw.pixel_shader_hash);
    if (pixel_shader && !pixel_shader->is_ucode_analyzed()) return Skip(kSkipTranslation);
  }
  const bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  if (!draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal)) return true;

  uint32_t param_gen_pos = UINT32_MAX;
  const uint32_t interpolator_mask =
      pixel_shader ? vertex_shader->writes_interpolators() &
                         pixel_shader->GetInterpolatorInputMask(regs.Get<reg::SQ_PROGRAM_CNTL>(),
                                                                regs.Get<reg::SQ_CONTEXT_MISC>(),
                                                                param_gen_pos)
                   : 0u;
  const uint32_t vs_id =
      ShaderId(*vertex_shader, VertexShaderModification(*vertex_shader, interpolator_mask).value);
  if (!vs_id) return Skip(kSkipTranslation);
  uint32_t ps_id = 0;
  if (pixel_shader) {
    ps_id = ShaderId(*pixel_shader,
                     PixelShaderModification(*pixel_shader, interpolator_mask, param_gen_pos).value);
    if (!ps_id) return Skip(kSkipTranslation);
  }

  // Rectangle lists: WebGPU has no geometry shaders (Xenia's Vulkan backend
  // expands them in one), so the guest vertex shader runs on the CPU and the
  // host draws the shaded vertices with a pass-through vertex shader
  // (pipeline vertex shader id kPassthroughVertexShader | interpolator count).
  reg::VGT_DRAW_INITIATOR draw_init;
  draw_init.value = draw.draw_initiator;
  const bool rectangle_list = draw_init.prim_type == xenos::PrimitiveType::kRectangleList;
  const uint32_t interpolator_count = uint32_t(xe::bit_count(interpolator_mask));
  std::vector<float> shaded;
  uint32_t shaded_count = 0;
  static Indices indices;  // keeps its buffers from draw to draw
  indices.Clear();
  if (rectangle_list) {
    if (!ShadeXenosVertices(draw, shaded, &shaded_count)) return Skip(kSkipPrimitive);
    if (shaded_count < 3) return true;
    indices.host_topology = 3;
  } else if (!BuildIndices(draw, indices)) {
    return Skip(kSkipPrimitive);
  }

  // Pipeline state (VulkanPipelineCache::GetCurrentStateDescription).
  const reg::RB_DEPTHCONTROL depth_control = draw_util::GetNormalizedDepthControl(regs);
  const uint32_t color_mask =
      pixel_shader ? draw_util::GetNormalizedColorMask(regs, pixel_shader->writes_color_targets()) : 0u;
  WebGpuPipelineDescription description{};
  description.vertex_shader = rectangle_list ? (kPassthroughVertexShader | interpolator_count) : vs_id;
  description.pixel_shader = ps_id;
  description.topology = indices.host_topology;
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  if (primitive_polygonal) {
    description.cull_mode = pa_su_sc_mode_cntl.cull_front ? 1u : (pa_su_sc_mode_cntl.cull_back ? 2u : 0u);
    if (pa_su_sc_mode_cntl.cull_front && pa_su_sc_mode_cntl.cull_back) return true;  // nothing drawn
  }
  description.front_face_cw = pa_su_sc_mode_cntl.face ? 1u : 0u;
  const bool depth_used = depth_control.z_enable || depth_control.stencil_enable;
  description.depth_compare =
      depth_control.z_enable ? uint32_t(depth_control.zfunc) : uint32_t(xenos::CompareFunction::kAlways);
  description.depth_write = depth_control.z_enable && depth_control.z_write_enable;
  if (depth_control.stencil_enable) {
    description.stencil = depth_control.value & 0xFFFFFF81u;
    description.stencil_masks = regs[XE_GPU_REG_RB_STENCILREFMASK] & 0xFFFF00u;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t mask = (color_mask >> (i * 4)) & 0xF;
    if (!mask) continue;
    description.color_write_masks |= mask << (i * 4);
    description.blend_control[i] = regs[reg::RB_BLENDCONTROL::rt_register_indices[i]] & 0x1FFF1FFFu;
  }
  description.msaa_samples = uint32_t(regs.Get<reg::RB_SURFACE_INFO>().msaa_samples);
  if (depth_used && primitive_polygonal && !rectangle_list) {
    // As Xenia's VulkanCommandProcessor sets its dynamic depth bias.
    float scale, offset;
    draw_util::GetPreferredFacePolygonOffset(regs, true, scale, offset);
    offset *= regs.Get<reg::RB_DEPTH_INFO>().depth_format == xenos::DepthRenderTargetFormat::kD24S8
                  ? draw_util::kD3D10PolygonOffsetFactorUnorm24
                  : draw_util::kD3D10PolygonOffsetFactorFloat24;
    scale *= xenos::kPolygonOffsetScaleSubpixelUnit;
    constexpr float kMaxBias = float(1 << 24);
    if (std::isfinite(offset)) description.depth_bias = int32_t(std::lround(std::clamp(offset, -kMaxBias, kMaxBias)));
    if (std::isfinite(scale)) description.depth_bias_slope = scale;
  }

  // Viewport and scissor in render target pixels (origin top-left, no
  // resolution scale). WebGPU clip space has Y up like Direct3D 12, so the
  // NDC transform is D3D12CommandProcessor's (origin_bottom_left).
  auto surface = regs.Get<reg::RB_SURFACE_INFO>();
  const uint32_t pitch = std::max<uint32_t>(surface.surface_pitch, 1u);
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);

  // Render targets: a new set ends the current render pass. The pipeline has
  // the formats of all of them.
  const WebGpuRenderTargetsKey& targets =
      BindTargets(RenderTargets(color_mask, depth_used), scissor.offset[1] + scissor.extent[1]);
  for (uint32_t i = 0; i < 4; ++i) {
    description.color_formats[i] = targets.color_base[i] != kNoTarget ? targets.color_format[i] + 1u : 0u;
  }
  description.depth_format = targets.depth_base != kNoTarget ? targets.depth_format + 1u : 0u;

  // Cropped to the targets: a viewport must not reach outside of them.
  draw_util::ViewportInfo viewport_info;
  draw_util::GetHostViewportInfo(regs, 1, 1, true, pitch, targets.height, false, depth_control,
                                 false, false, pixel_shader && pixel_shader->writes_depth(),
                                 viewport_info);

  // Vertex data the shader fetches from shared memory.
  for (const auto& binding : vertex_shader->vertex_bindings()) {
    if (rectangle_list) break;  // fetched by the CPU vertex shader
    const xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(binding.fetch_constant);
    if (fetch.type != xenos::FetchConstantType::kVertex) return Skip(kSkipVertexFetch);
    if (!GpuSharedMemory().RequestRange(fetch.address << 2, fetch.size << 2)) {
      return Skip(kSkipVertexFetch);
    }
  }

  // Textures (VulkanCommandProcessor::IssueDraw requests them before
  // updating the constants and bindings).
  const uint32_t used_texture_mask =
      (rectangle_list ? 0u : vertex_shader->GetUsedTextureMaskAfterTranslation()) |
      (pixel_shader ? pixel_shader->GetUsedTextureMaskAfterTranslation() : 0u);
  WebGpuRequestTextures(regs, used_texture_mask);
  static std::vector<uint32_t> binding_words;
  binding_words.clear();
  for (const SpirvShader* shader : {vertex_shader, pixel_shader}) {
    if (!shader || (rectangle_list && shader == vertex_shader)) continue;
    for (const auto& t : shader->GetTextureBindingsAfterTranslation()) {
      binding_words.push_back(WebGpuTextureForBinding(t));
    }
    for (const auto& s : shader->GetSamplerBindingsAfterTranslation()) {
      binding_words.push_back(WebGpuSamplerParameters(regs, s));
    }
  }

  // Constants.
  SpirvShaderTranslator::SystemConstants system{};
  FillSystemConstants(system, primitive_polygonal, viewport_info, used_texture_mask);
  static std::vector<uint32_t> float_vertex, float_pixel;
  PackFloatConstants(*vertex_shader, false, float_vertex);
  if (pixel_shader) PackFloatConstants(*pixel_shader, true, float_pixel);
  else float_pixel.assign(4, 0u);
  // Bool (8 dwords) and loop (32 dwords) constants, then the 32 texture /
  // vertex fetch constants (6 dwords each), as Xenia uploads them.
  constexpr uint32_t kBoolLoopWords = 8 + 32, kFetchWords = 32 * 6;

  // Rectangle list: host clip-space vertices (CompleteVertexOrTessEvalShaderInMain's
  // W / XY / Z conventions and NDC transform), then per rectangle the fourth
  // corner v1 + v2 - v0 of the right-angle corner v0 (Xenia's primitive
  // processor), as two triangles. Per host vertex: position, interpolators.
  std::vector<float> host_vertices;
  if (rectangle_list) {
    const uint32_t floats_per_vertex = 4 + 4 * interpolator_count;
    auto to_host = [&](uint32_t v, float* o) {
      const float* g = &shaded[size_t(v) * 68];
      float w = (system.flags & SpirvShaderTranslator::kSysFlag_WNotReciprocal) ? g[3] : 1.0f / g[3];
      float xyz[3] = {g[0], g[1], g[2]};
      if (system.flags & SpirvShaderTranslator::kSysFlag_XYDividedByW) { xyz[0] *= w; xyz[1] *= w; }
      if (system.flags & SpirvShaderTranslator::kSysFlag_ZDividedByW) xyz[2] *= w;
      for (int k = 0; k < 3; ++k) o[k] = xyz[k] * system.ndc_scale[k] + system.ndc_offset[k] * w;
      o[3] = w;
      uint32_t slot = 0, remaining = interpolator_mask, index;
      while (xe::bit_scan_forward(remaining, &index)) {
        remaining &= ~(1u << index);
        std::memcpy(o + 4 + 4 * slot++, g + 4 + 4 * index, 16);
      }
    };
    std::vector<float> corner(size_t(floats_per_vertex) * 4);
    for (uint32_t i = 0; i + 2 < shaded_count; i += 3) {
      float* c[4] = {&corner[0], &corner[floats_per_vertex], &corner[2 * floats_per_vertex],
                     &corner[3 * floats_per_vertex]};
      for (uint32_t k = 0; k < 3; ++k) to_host(i + k, c[k]);
      auto sx = [&](const float* v) { return v[0] / v[3]; };
      auto sy = [&](const float* v) { return v[1] / v[3]; };
      auto len2 = [&](const float* a, const float* b) {
        const float dx = sx(a) - sx(b), dy = sy(a) - sy(b);
        return dx * dx + dy * dy;
      };
      // v0 is the right-angle corner: opposite the longest edge.
      const float ab = len2(c[0], c[1]), bc = len2(c[1], c[2]), ca = len2(c[2], c[0]);
      const float *p0 = c[0], *p1 = c[1], *p2 = c[2];
      if (bc >= ab && bc >= ca) { p0 = c[0]; p1 = c[1]; p2 = c[2]; }
      else if (ca >= ab && ca >= bc) { p0 = c[1]; p1 = c[2]; p2 = c[0]; }
      else { p0 = c[2]; p1 = c[0]; p2 = c[1]; }
      const float* p3 = c[3];
      for (uint32_t k = 0; k < floats_per_vertex; ++k) c[3][k] = p1[k] + p2[k] - p0[k];
      for (const float* v : {p0, p1, p2, p1, p3, p2}) host_vertices.insert(host_vertices.end(), v, v + floats_per_vertex);
    }
    indices.vertex_count = uint32_t(host_vertices.size() / floats_per_vertex);
    if (!indices.vertex_count) return true;
  }

  const uint32_t index_words =
      indices.packed_count    ? uint32_t(indices.packed.size())
      : indices.values.empty() ? 0u
                             : (indices.use_32bit ? uint32_t(indices.values.size())
                                                  : uint32_t((indices.values.size() + 1) / 2));
  const std::pair<const void*, uint32_t> constant_blocks[kConstantBlocks] = {
      {&system, uint32_t(sizeof(system) / 4)},
      {float_vertex.data(), uint32_t(float_vertex.size())},
      {float_pixel.data(), uint32_t(float_pixel.size())},
      {&regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031], kBoolLoopWords},
      {&regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0], kFetchWords}};
  uint32_t constant_words[kConstantBlocks];
  uint32_t payload = sizeof(WebGpuDrawHeader) / 4 + uint32_t(binding_words.size()) + index_words +
                     uint32_t(host_vertices.size());
  for (uint32_t i = 0; i < kConstantBlocks; ++i) {
    const auto& [data, words] = constant_blocks[i];
    std::vector<uint32_t>& last = g_last_constants[i];
    if (last.size() == words && !std::memcmp(last.data(), data, words * 4)) {
      constant_words[i] = words | kSameConstants;
      continue;
    }
    last.assign(static_cast<const uint32_t*>(data), static_cast<const uint32_t*>(data) + words);
    constant_words[i] = words;
    payload += words;
  }
  const uint32_t pipeline_id = PipelineId(description);
  if ((g_mode & 2) && g_draws < 4000 && (g_draws % 50) == 0) {
    const auto window = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
    std::fprintf(stderr, "R360_XENOS_WGPU_DRAW n=%u viewport=%u,%u %ux%u scissor=%u,%u %ux%u window=%d,%d enable=%u\n",
                 g_draws, viewport_info.xy_offset[0], viewport_info.xy_offset[1], viewport_info.xy_extent[0],
                 viewport_info.xy_extent[1], scissor.offset[0], scissor.offset[1], scissor.extent[0], scissor.extent[1],
                 int(window.window_x_offset), int(window.window_y_offset),
                 uint32_t(pa_su_sc_mode_cntl.vtx_window_offset_enable));
  }
  uint32_t* w = GpuStream().Begin(kGpuStreamDraw, payload);
  WebGpuDrawHeader header{};
  header.pipeline = pipeline_id;
  header.viewport[0] = viewport_info.xy_offset[0];
  header.viewport[1] = viewport_info.xy_offset[1];
  header.viewport[2] = viewport_info.xy_extent[0];
  header.viewport[3] = viewport_info.xy_extent[1];
  header.depth_range[0] = viewport_info.z_min;
  header.depth_range[1] = viewport_info.z_max;
  header.scissor[0] = scissor.offset[0];
  header.scissor[1] = scissor.offset[1];
  header.scissor[2] = scissor.extent[0];
  header.scissor[3] = scissor.extent[1];
  header.stencil_reference = regs.Get<reg::RB_STENCILREFMASK>().stencilref;
  header.blend_constant[0] = regs.Get<float>(XE_GPU_REG_RB_BLEND_RED);
  header.blend_constant[1] = regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN);
  header.blend_constant[2] = regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE);
  header.blend_constant[3] = regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA);
  header.system_constant_words = constant_words[0];
  header.float_vertex_words = constant_words[1];
  header.float_pixel_words = constant_words[2];
  header.bool_loop_words = constant_words[3];
  header.fetch_words = constant_words[4];
  header.index_format = !indices.Indexed() ? 0u : (indices.use_32bit ? 2u : 1u);
  header.vertex_count = indices.Count();
  header.vertex_texture_mask = rectangle_list ? 0u : vertex_shader->GetUsedTextureMaskAfterTranslation();
  header.pixel_texture_mask = pixel_shader ? pixel_shader->GetUsedTextureMaskAfterTranslation() : 0u;
  header.binding_words = uint32_t(binding_words.size());
  std::memcpy(w, &header, sizeof(header));
  w += sizeof(header) / 4;
  for (uint32_t i = 0; i < kConstantBlocks; ++i) {
    if (constant_words[i] & kSameConstants) continue;
    std::memcpy(w, constant_blocks[i].first, constant_words[i] * 4);
    w += constant_words[i];
  }
  std::memcpy(w, binding_words.data(), binding_words.size() * 4);
  w += binding_words.size();
  if (index_words) {
    if (indices.packed_count) {
      std::memcpy(w, indices.packed.data(), indices.packed.size() * 4);
    } else if (indices.use_32bit) {
      std::memcpy(w, indices.values.data(), indices.values.size() * 4);
    } else {
      auto* h = reinterpret_cast<uint16_t*>(w);
      for (size_t i = 0; i < indices.values.size(); ++i) h[i] = uint16_t(indices.values[i]);
      if (indices.values.size() & 1) h[indices.values.size()] = 0;
    }
    w += index_words;
  }
  // Pass-through draws: the host vertices follow (vertex_count x (4 + 4 x
  // interpolator count) floats).
  if (!host_vertices.empty()) std::memcpy(w, host_vertices.data(), host_vertices.size() * 4);
  ++g_draws;
  return true;
}

}  // namespace render360::xenia_web

namespace rx = render360::xenia_web;

extern "C" {
// 0 off, 1 record draws for the WebGPU backend.
__attribute__((used, export_name("r360_gpu_set_mode")))
uint32_t r360_gpu_set_mode(uint32_t mode) {
  // A new mode starts a new stream consumer: everything sent once (shaders,
  // pipelines, textures, load and resolve shaders, shared memory) is sent
  // again.
  rx::g_mode = mode;
  rx::g_targets_bound = false;
  rx::g_recent_targets.clear();
  rx::g_target_heights.clear();
  for (auto& block : rx::g_last_constants) block.clear();
  rx::ShaderIds().clear();
  rx::g_pipelines.clear();
  for (bool& sent : rx::g_resolve_shader_sent) sent = false;
  rx::WebGpuTexturesReset();
  rx::GpuSharedMemory().ClearCache();
  rx::GpuStream().Reset();
  return mode;
}
// 0 draws recorded, 1..5 skips by reason (see DrawSkip), 6 last skip reason,
// 7 resolves, 8 resolve failures.
__attribute__((used, export_name("r360_gpu_draw_stat")))
uint32_t r360_gpu_draw_stat(uint32_t index) {
  if (index == 0) return rx::g_draws;
  if (index < rx::kSkipCount) return rx::g_skips[index];
  if (index == 7) return rx::g_resolves;
  if (index == 8) return rx::g_resolve_failures;
  return rx::g_last_skip;
}
}  // extern "C"
