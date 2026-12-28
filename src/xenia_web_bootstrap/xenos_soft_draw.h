#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

// The software Xenos backend's draw interface, without Xenia headers, for the
// command processor (xenos_gpu_foundation.cpp builds standalone in CI).
namespace render360::xenia_web {

constexpr uint32_t kXenosRegisterBlock = 64;

// One PM4 DRAW_INDX / DRAW_INDX_2 handed to the software Xenos renderer.
struct XenosSoftDraw {
  const uint32_t* registers = nullptr;  // the command processor register file
  uint32_t register_count = 0;
  // Per kXenosRegisterBlock registers: a number that changes when a draw
  // follows a write to any of them (null: unknown).
  const uint32_t* register_versions = nullptr;
  uint32_t draw_initiator = 0;          // VGT_DRAW_INITIATOR
  uint32_t index_base = 0;              // DMA index buffer (GPU address)
  uint32_t index_size = 0;              // DMA index buffer size in indices
  const uint32_t* vertex_shader = nullptr;
  uint32_t vertex_shader_dwords = 0;
  uint32_t vertex_shader_hash = 0;
  const uint32_t* pixel_shader = nullptr;
  uint32_t pixel_shader_dwords = 0;
  uint32_t pixel_shader_hash = 0;
};

// A renderer's copy of the register file, brought up to date for each draw
// with only the blocks written since the last one: a draw changes a few
// dozen of the 20 K registers.
class XenosRegisterCopy {
 public:
  void Update(uint32_t* values, uint32_t capacity, const XenosSoftDraw& draw) {
    const uint32_t count = draw.register_count < capacity ? draw.register_count : capacity;
    if (!draw.register_versions) {
      std::memcpy(values, draw.registers, size_t(count) * 4u);
      seen_.clear();
      return;
    }
    const uint32_t blocks = (count + kXenosRegisterBlock - 1u) / kXenosRegisterBlock;
    if (seen_.size() != blocks) seen_.assign(blocks, ~0u);
    for (uint32_t b = 0; b < blocks; ++b) {
      if (seen_[b] == draw.register_versions[b]) continue;
      seen_[b] = draw.register_versions[b];
      const uint32_t first = b * kXenosRegisterBlock, left = count - first;
      std::memcpy(values + first, draw.registers + first, size_t(left < kXenosRegisterBlock ? left : kXenosRegisterBlock) * 4u);
    }
  }

 private:
  std::vector<uint32_t> seen_;
};

// Software Xenos backend (CPU, like a Xenia GPU backend but without a host
// GPU): rasterizes RB_MODECONTROL color/depth draws into a modelled 10 MiB
// EDRAM with Xenia's ShaderInterpreter running the vertex and pixel shaders,
// and performs RB_MODECONTROL copy draws (resolves and clears) from EDRAM to
// guest memory using Xenia's draw_util::GetResolveInfo. Returns false when the
// draw uses something not implemented yet (counted, never faked).
bool RenderXenosDraw(const XenosSoftDraw& draw);

void ResetXenosSoftRenderer();

}  // namespace render360::xenia_web
