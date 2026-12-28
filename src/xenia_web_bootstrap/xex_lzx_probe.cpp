#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "xenia/cpu/lzx.h"

namespace {
constexpr uint32_t kInputCapacity = 64 * 1024;
constexpr uint32_t kOutputCapacity = 256 * 1024;
constexpr uint32_t kMaxCapacity = 256u * 1024u * 1024u;
// Small streams use these. Retail executables are tens of megabytes:
// r360_lzx_reserve switches to heap buffers of the right size, and
// r360_lzx_release gives them back once the image has been read.
alignas(16) uint8_t small_input[kInputCapacity] = {};
alignas(16) uint8_t small_output[kOutputCapacity] = {};
uint8_t* input_buffer = small_input;
uint8_t* output_buffer = small_output;
uint32_t input_capacity = kInputCapacity;
uint32_t output_capacity = kOutputCapacity;
uint32_t last_status = 0xFFFFFFFFu;
uint32_t last_output_size = 0;
}

extern "C" {

__attribute__((used, visibility("default"))) uint8_t* r360_lzx_input_buffer() {
  return input_buffer;
}
__attribute__((used, visibility("default"))) uint32_t r360_lzx_input_capacity() {
  return input_capacity;
}
__attribute__((used, visibility("default"))) uint8_t* r360_lzx_output_buffer() {
  return output_buffer;
}
__attribute__((used, visibility("default"))) uint32_t r360_lzx_output_capacity() {
  return output_capacity;
}
__attribute__((used, visibility("default"))) uint32_t r360_lzx_status() {
  return last_status;
}
__attribute__((used, visibility("default"))) uint32_t r360_lzx_output_size() {
  return last_output_size;
}

__attribute__((used, visibility("default"))) void r360_lzx_release() {
  if (input_buffer != small_input) std::free(input_buffer);
  if (output_buffer != small_output) std::free(output_buffer);
  input_buffer = small_input;
  output_buffer = small_output;
  input_capacity = kInputCapacity;
  output_capacity = kOutputCapacity;
}

// Makes room for a stream of input_size bytes and its output_size bytes of
// output. The buffers may move: read their addresses again afterwards.
__attribute__((used, visibility("default"))) uint32_t r360_lzx_reserve(
    uint32_t input_size, uint32_t output_size) {
  if (input_size > kMaxCapacity || output_size > kMaxCapacity) return 0;
  if (input_size <= input_capacity && output_size <= output_capacity) return 1;
  r360_lzx_release();
  if (input_size > input_capacity) {
    auto* buffer = static_cast<uint8_t*>(std::malloc(input_size));
    if (!buffer) return 0;
    input_buffer = buffer;
    input_capacity = input_size;
  }
  if (output_size > output_capacity) {
    auto* buffer = static_cast<uint8_t*>(std::malloc(output_size));
    if (!buffer) {
      r360_lzx_release();
      return 0;
    }
    output_buffer = buffer;
    output_capacity = output_size;
  }
  return 1;
}

__attribute__((used, visibility("default"))) void r360_lzx_reset() {
  if (input_buffer == small_input) std::memset(small_input, 0, sizeof(small_input));
  if (output_buffer == small_output) std::memset(small_output, 0, sizeof(small_output));
  last_status = 0xFFFFFFFFu;
  last_output_size = 0;
}

__attribute__((used, visibility("default"))) uint32_t r360_lzx_decompress(
    uint32_t input_size, uint32_t output_size, uint32_t window_size) {
  if (!input_size || input_size > input_capacity || !output_size ||
      output_size > output_capacity) {
    last_status = 0xFFFFFFFEu;
    last_output_size = 0;
    return last_status;
  }
  // Xenia's lzx_decompress validates the LZX window and delegates to its
  // vendored libmspack decoder. Keep this probe intentionally thin so CI is
  // exercising upstream semantics rather than a Render360 replacement.
  std::memset(output_buffer, 0xCD, output_size);
  const int result = lzx_decompress(input_buffer, input_size, output_buffer,
                                    output_size, window_size, nullptr, 0);
  last_status = static_cast<uint32_t>(result);
  last_output_size = result == 0 ? output_size : 0;
  return last_status;
}

}  // extern "C"
