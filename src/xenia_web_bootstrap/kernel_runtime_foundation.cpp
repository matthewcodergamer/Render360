#include <array>
#include <cstdint>
#include <iterator>
#include <map>
#include <utility>
#include <vector>

#include "kernel_xboxkrnl_services.h"
#include "sparse_guest_memory.h"

#if defined(__wasm__)
#define R360_WASM_EXPORT(name) __attribute__((used, export_name(name)))
#else
#define R360_WASM_EXPORT(name)
#endif

namespace render360::xenia_web {
namespace {

constexpr uint32_t kModuleXboxkrnl = 1;
constexpr uint32_t kModuleXam = 2;
constexpr uint32_t kStatusIdle = 0;
constexpr uint32_t kStatusSuccess = 1;
constexpr uint32_t kStatusUnsupported = 2;
constexpr uint32_t kStatusInvalid = 3;
constexpr uint32_t kStatusTerminal = 4;
constexpr uint32_t kStatusWouldBlock = 5;
constexpr uint32_t kTlsOutOfIndexesValue = 0xFFFFFFFFu;
// Match Xenia KernelState process types used by KeGet/SetCurrentProcessType.
constexpr uint32_t kXProcTypeIdle = 0;
constexpr uint32_t kXProcTypeUser = 1;
constexpr uint32_t kXProcTypeSystem = 2;
constexpr uint32_t kTlsOutOfIndexes = 0xFFFFFFFFu;
constexpr uint32_t kMaxThreads = 64;
constexpr uint32_t kMaxTlsSlots = 64;
constexpr uint32_t kGuestTickFrequency = 50000000u;
constexpr uint32_t kGuestPageSize = 4096u;
constexpr uint32_t kGuestLargePageSize = 65536u;
// Match Xenia's guest virtual-memory split while keeping automatic allocations
// away from Render360's PCR/TLS and browser thread-stack arenas. The normal
// 4 KiB virtual heap occupies the low 1 GiB. Large-page allocations start in
// Xenia's 0x40000000 64 KiB virtual range, capped below the 0x50000000 PCR.
constexpr uint32_t kGuestVirtual4kBase = 0x10000000u;
constexpr uint32_t kGuestVirtual4kEnd = 0x40000000u;
constexpr uint32_t kGuestVirtual64kBase = 0x40000000u;
constexpr uint32_t kGuestVirtual64kEnd = 0x50000000u;
constexpr uint32_t kXMemCommit = 0x00001000u;
constexpr uint32_t kXMemReserve = 0x00002000u;
constexpr uint32_t kXMemDecommit = 0x00004000u;
constexpr uint32_t kXMemRelease = 0x00008000u;
constexpr uint32_t kXMemReset = 0x00080000u;
constexpr uint32_t kXMemTopDown = 0x00100000u;
constexpr uint32_t kXMemNoZero = 0x00800000u;
constexpr uint32_t kXMemLargePages = 0x20000000u;
constexpr uint32_t kXStatusSuccess = 0x00000000u;
constexpr uint32_t kXStatusUnsuccessful = 0xC0000001u;
constexpr uint32_t kXStatusInvalidParameter = 0xC000000Du;
constexpr uint32_t kXStatusNoMemory = 0xC0000017u;
constexpr uint32_t kXStatusMemoryNotAllocated = 0xC00000A0u;
constexpr uint32_t kXStatusAccessDenied = 0xC0000022u;
// Browser guest stacks live in a dedicated 512 MiB sparse virtual arena below
// the normal 0x82000000 retail XEX image region. Each thread owns an 8 MiB
// slot, with the first page intentionally left unmapped as a downward-growing
// stack guard. Mapping is fail-closed: if a title already occupies a slot,
// thread creation fails rather than overwriting guest memory.
constexpr uint32_t kGuestStackArenaBase = 0x60000000u;
constexpr uint32_t kGuestStackSlotStride = 0x00800000u;
constexpr uint32_t kGuestStackGuardBytes = kGuestPageSize;
constexpr uint32_t kGuestStackDefaultBytes = 0x00040000u;  // 256 KiB.
constexpr uint32_t kGuestStackTopReserve = 0x100u;
// The loader maps the primary thread's stack at 0x70000000 (up to 15 MiB, so
// two slots); MmCreateKernelStack owns 0x78000000 and up.
constexpr uint32_t kBrowserMainThreadReservedSlot = 32u;
constexpr uint32_t kKernelStackFirstSlot = 48u;
constexpr bool IsReservedStackSlot(uint32_t index) {
  return index == kBrowserMainThreadReservedSlot ||
         index == kBrowserMainThreadReservedSlot + 1u || index >= kKernelStackFirstSlot;
}
constexpr uint32_t kGuestStackMaxBytes =
    kGuestStackSlotStride - 2u * kGuestStackGuardBytes;

enum ThreadState : uint32_t {
  kThreadInvalid = 0,
  kThreadReady = 1,
  kThreadRunning = 2,
  kThreadSuspended = 3,
  kThreadTerminated = 4,
};

struct GuestThread {
  bool used = false;
  bool stack_mapped = false;
  uint16_t generation = 0;
  ThreadState state = kThreadInvalid;
  uint32_t entry = 0;
  uint32_t context = 0;
  uint32_t stack_size = 0;
  uint32_t stack_base = 0;
  uint32_t stack_top = 0;
  uint32_t flags = 0;
  uint32_t suspend_count = 0;
  uint32_t exit_code = 0;
  // Xbox guest objects (Xenia XThread): KPCR for r13, KTHREAD, the second
  // argument passed to an XapiThreadStartup trampoline and the thread id.
  uint32_t pcr = 0;
  uint32_t kthread = 0;
  uint32_t arg1 = 0;
  uint32_t thread_id = 0;
  // The primary title thread runs on a stack mapped by the browser loader and
  // is driven by the synchronous PPC probe, not by the cooperative scheduler.
  bool external = false;
  std::array<uint32_t, kMaxTlsSlots> tls{};
};

struct GuestVirtualAllocation {
  bool used = false;
  bool committed = false;
  uint32_t base = 0;
  uint32_t size = 0;
  uint32_t page_size = kGuestPageSize;
  uint32_t protection = 0;
};

std::array<GuestThread, kMaxThreads> g_threads{};
std::array<bool, kMaxTlsSlots> g_tls_allocated{};
// Reservations by base address. They never overlap, so neighbours answer
// every range question.
std::map<uint32_t, GuestVirtualAllocation>& VirtualAllocations() {
  static std::map<uint32_t, GuestVirtualAllocation> allocations;
  return allocations;
}
uint32_t g_current_thread = 0;
uint32_t g_scheduler_cursor = 0;
uint32_t g_runtime_status = kStatusIdle;
uint32_t g_service_status = kStatusIdle;
uint32_t g_service_calls = 0;
uint32_t g_last_module = 0;
uint32_t g_last_ordinal = 0;
// A normal retail title begins in the user process, matching Xenia KernelState.
uint32_t g_process_type = kXProcTypeUser;

uint32_t MakeHandle(uint32_t index, uint16_t generation) {
  return 0x36000000u | (uint32_t(generation) << 8) | (index + 1u);
}

bool DecodeHandle(uint32_t handle, uint32_t* index_out) {
  if ((handle & 0xFF000000u) != 0x36000000u) return false;
  const uint32_t low = handle & 0xFFu;
  if (low == 0 || low > kMaxThreads) return false;
  const uint32_t index = low - 1u;
  const uint16_t generation = uint16_t((handle >> 8) & 0xFFFFu);
  const auto& thread = g_threads[index];
  if (!thread.used || thread.generation != generation) return false;
  if (index_out) *index_out = index;
  return true;
}

GuestThread* LookupThread(uint32_t handle, bool allow_terminated = false) {
  uint32_t index = 0;
  if (!DecodeHandle(handle, &index)) return nullptr;
  auto& thread = g_threads[index];
  if (!allow_terminated && thread.state == kThreadTerminated) return nullptr;
  return &thread;
}

uint32_t ThreadHandleByIndex(uint32_t index) {
  if (index >= kMaxThreads || !g_threads[index].used) return 0;
  return MakeHandle(index, g_threads[index].generation);
}

void ReleaseThreadStack(GuestThread& thread) {
  if (thread.external) {
    // The loader owns an external thread's stack mapping.
    thread.stack_mapped = false;
    return;
  }
  if (thread.stack_mapped && thread.stack_base && thread.stack_size) {
    const uint32_t pages = thread.stack_size / kGuestPageSize;
    // Sparse memory may already have been reset independently. An absent old
    // mapping is harmless here; a subsequent allocation/map clears that fault.
    UnmapSparseGuestMemory(thread.stack_base, pages);
  }
  thread.stack_mapped = false;
}

bool AllocateThreadStack(uint32_t thread_index, uint32_t stack_size,
                         uint32_t* stack_base_out,
                         uint32_t* stack_top_out) {
  if (thread_index >= kMaxThreads || !stack_size ||
      stack_size > kGuestStackMaxBytes ||
      (stack_size & (kGuestPageSize - 1u))) {
    return false;
  }
  const uint64_t slot64 = uint64_t(kGuestStackArenaBase) +
                          uint64_t(thread_index) * kGuestStackSlotStride;
  const uint64_t base64 = slot64 + kGuestStackGuardBytes;
  const uint64_t end64 = base64 + stack_size;
  const uint64_t upper_guard_end64 = end64 + kGuestStackGuardBytes;
  if (upper_guard_end64 > uint64_t(UINT32_MAX) + 1u ||
      upper_guard_end64 > slot64 + kGuestStackSlotStride) {
    return false;
  }
  const uint32_t stack_base = static_cast<uint32_t>(base64);
  const uint32_t page_count = stack_size / kGuestPageSize;
  const uint32_t backing = AllocateSparseGuestBacking(page_count);
  if (!backing ||
      !MapSparseGuestMemory(stack_base, page_count, backing, 0,
                            kGuestRead | kGuestWrite)) {
    return false;
  }
  uint32_t stack_top = static_cast<uint32_t>(end64) - kGuestStackTopReserve;
  stack_top &= ~0xFu;
  if (stack_top <= stack_base) {
    UnmapSparseGuestMemory(stack_base, page_count);
    return false;
  }
  if (stack_base_out) *stack_base_out = stack_base;
  if (stack_top_out) *stack_top_out = stack_top;
  return true;
}

void ReleaseVirtualAllocations() {
  for (auto& [base, allocation] : VirtualAllocations()) {
    if (allocation.used && allocation.committed && allocation.base && allocation.size) {
      for (uint32_t address = allocation.base;
           uint64_t(address) < uint64_t(allocation.base) + allocation.size;
           address += kGuestPageSize) {
        if (SparseGuestMemoryPageMapped(address)) {
          UnmapSparseGuestMemory(address, 1);
        }
      }
    }
  }
  VirtualAllocations().clear();
}

void ResetRuntime() {
  ReleaseVirtualAllocations();
  for (auto& thread : g_threads) {
    ReleaseThreadStack(thread);
    const uint16_t next_generation = uint16_t(thread.generation + 1u);
    thread = {};
    thread.generation = next_generation ? next_generation : 1u;
  }
  g_tls_allocated.fill(false);
  g_current_thread = 0;
  g_scheduler_cursor = 0;
  g_process_type = kXProcTypeUser;
  g_runtime_status = kStatusIdle;
}

uint32_t CreateThread(uint32_t entry, uint32_t context, uint32_t stack_size,
                      uint32_t flags) {
  if (!entry) {
    g_runtime_status = kStatusInvalid;
    return 0;
  }
  if (!stack_size) stack_size = kGuestStackDefaultBytes;
  const uint64_t aligned64 =
      (uint64_t(stack_size) + 0x3FFFu) & ~uint64_t(0x3FFFu);
  if (!aligned64 || aligned64 > kGuestStackMaxBytes) {
    g_runtime_status = kStatusInvalid;
    return 0;
  }
  stack_size = static_cast<uint32_t>(aligned64);
  for (uint32_t i = 0; i < kMaxThreads; ++i) {
    if (IsReservedStackSlot(i)) continue;
    auto& thread = g_threads[i];
    if (thread.used && thread.state != kThreadTerminated) continue;
    ReleaseThreadStack(thread);
    uint32_t stack_base = 0;
    uint32_t stack_top = 0;
    if (!AllocateThreadStack(i, stack_size, &stack_base, &stack_top)) {
      g_runtime_status = kStatusInvalid;
      return 0;
    }
    uint16_t generation = uint16_t(thread.generation + 1u);
    if (!generation) generation = 1;
    thread = {};
    thread.used = true;
    thread.stack_mapped = true;
    thread.generation = generation;
    thread.state = kThreadReady;
    thread.entry = entry;
    thread.context = context;
    thread.stack_size = stack_size;
    thread.stack_base = stack_base;
    thread.stack_top = stack_top;
    thread.flags = flags;
    const uint32_t handle = MakeHandle(i, generation);
    if (!g_current_thread) {
      g_current_thread = handle;
      thread.state = kThreadRunning;
      g_scheduler_cursor = i;
    }
    g_runtime_status = kStatusSuccess;
    return handle;
  }
  g_runtime_status = kStatusInvalid;
  return 0;
}

bool SetCurrentThread(uint32_t handle) {
  uint32_t new_index = 0;
  if (!DecodeHandle(handle, &new_index)) {
    g_runtime_status = kStatusInvalid;
    return false;
  }
  auto& next = g_threads[new_index];
  if (next.state == kThreadTerminated || next.suspend_count ||
      !next.stack_mapped) {
    g_runtime_status = kStatusInvalid;
    return false;
  }
  uint32_t old_index = 0;
  if (DecodeHandle(g_current_thread, &old_index)) {
    auto& old = g_threads[old_index];
    if (old.state == kThreadRunning) old.state = kThreadReady;
  }
  next.state = kThreadRunning;
  g_current_thread = handle;
  g_scheduler_cursor = new_index;
  g_runtime_status = kStatusSuccess;
  return true;
}

uint32_t SuspendThread(uint32_t handle) {
  auto* thread = LookupThread(handle);
  if (!thread || thread->suspend_count == 0xFFFFFFFFu) {
    g_runtime_status = kStatusInvalid;
    return 0xFFFFFFFFu;
  }
  const uint32_t previous = thread->suspend_count++;
  thread->state = kThreadSuspended;
  if (handle == g_current_thread) g_current_thread = 0;
  g_runtime_status = kStatusSuccess;
  return previous;
}

uint32_t ResumeThread(uint32_t handle) {
  auto* thread = LookupThread(handle);
  if (!thread || !thread->suspend_count || !thread->stack_mapped) {
    g_runtime_status = kStatusInvalid;
    return 0xFFFFFFFFu;
  }
  const uint32_t previous = thread->suspend_count--;
  if (!thread->suspend_count) thread->state = kThreadReady;
  g_runtime_status = kStatusSuccess;
  return previous;
}

bool TerminateThread(uint32_t handle, uint32_t exit_code) {
  auto* thread = LookupThread(handle);
  if (!thread) {
    g_runtime_status = kStatusInvalid;
    return false;
  }
  thread->state = kThreadTerminated;
  thread->exit_code = exit_code;
  thread->suspend_count = 0;
  ReleaseThreadStack(*thread);
  if (handle == g_current_thread) g_current_thread = 0;
  g_runtime_status = kStatusSuccess;
  return true;
}

uint32_t NextRunnable() {
  for (uint32_t step = 1; step <= kMaxThreads; ++step) {
    const uint32_t index = (g_scheduler_cursor + step) % kMaxThreads;
    auto& thread = g_threads[index];
    if (!thread.used || thread.state == kThreadTerminated ||
        thread.suspend_count || !thread.stack_mapped || thread.external) {
      continue;
    }
    const uint32_t handle = ThreadHandleByIndex(index);
    if (SetCurrentThread(handle)) return handle;
  }
  g_runtime_status = kStatusInvalid;
  return 0;
}

// Registers the loader-created primary thread in the reserved registry slot so
// kernel services (TLS, critical sections, waits) see a real current thread.
uint32_t RegisterExternalThread(uint32_t entry, uint32_t stack_base,
                                uint32_t stack_limit, uint32_t pcr,
                                uint32_t kthread, uint32_t thread_id) {
  if (!entry || !stack_base || stack_base <= stack_limit) {
    g_runtime_status = kStatusInvalid;
    return 0;
  }
  auto& thread = g_threads[kBrowserMainThreadReservedSlot];
  ReleaseThreadStack(thread);
  uint16_t generation = uint16_t(thread.generation + 1u);
  if (!generation) generation = 1;
  thread = {};
  thread.used = true;
  thread.external = true;
  thread.stack_mapped = true;
  thread.generation = generation;
  thread.state = kThreadRunning;
  thread.entry = entry;
  thread.stack_base = stack_limit;
  thread.stack_top = stack_base;
  thread.stack_size = stack_base - stack_limit;
  thread.pcr = pcr;
  thread.kthread = kthread;
  thread.thread_id = thread_id;
  const uint32_t handle = MakeHandle(kBrowserMainThreadReservedSlot, generation);
  uint32_t old_index = 0;
  if (DecodeHandle(g_current_thread, &old_index) &&
      g_threads[old_index].state == kThreadRunning) {
    g_threads[old_index].state = kThreadReady;
  }
  g_current_thread = handle;
  g_scheduler_cursor = kBrowserMainThreadReservedSlot;
  g_runtime_status = kStatusSuccess;
  return handle;
}

uint32_t TlsAlloc() {
  for (uint32_t i = 0; i < kMaxTlsSlots; ++i) {
    if (g_tls_allocated[i]) continue;
    g_tls_allocated[i] = true;
    for (auto& thread : g_threads) thread.tls[i] = 0;
    g_runtime_status = kStatusSuccess;
    return i;
  }
  g_runtime_status = kStatusInvalid;
  return kTlsOutOfIndexes;
}

bool TlsFree(uint32_t slot) {
  if (slot >= kMaxTlsSlots || !g_tls_allocated[slot]) {
    g_runtime_status = kStatusInvalid;
    return false;
  }
  g_tls_allocated[slot] = false;
  for (auto& thread : g_threads) thread.tls[slot] = 0;
  g_runtime_status = kStatusSuccess;
  return true;
}

bool TlsSet(uint32_t handle, uint32_t slot, uint32_t value) {
  auto* thread = LookupThread(handle);
  if (!thread || slot >= kMaxTlsSlots || !g_tls_allocated[slot]) {
    g_runtime_status = kStatusInvalid;
    return false;
  }
  thread->tls[slot] = value;
  g_runtime_status = kStatusSuccess;
  return true;
}

uint32_t TlsGet(uint32_t handle, uint32_t slot) {
  auto* thread = LookupThread(handle);
  if (!thread || slot >= kMaxTlsSlots || !g_tls_allocated[slot]) {
    g_runtime_status = kStatusInvalid;
    return 0;
  }
  g_runtime_status = kStatusSuccess;
  return thread->tls[slot];
}

bool ReadGuestBe32(uint32_t address, uint32_t* out) {
  if (!out) return false;
  uint8_t bytes[4] = {};
  if (!ReadSparseGuestMemory(address, bytes, sizeof(bytes))) return false;
  *out = (uint32_t(bytes[0]) << 24) | (uint32_t(bytes[1]) << 16) |
         (uint32_t(bytes[2]) << 8) | uint32_t(bytes[3]);
  return true;
}

bool WriteGuestBe32(uint32_t address, uint32_t value) {
  const uint8_t bytes[4] = {
      static_cast<uint8_t>(value >> 24),
      static_cast<uint8_t>(value >> 16),
      static_cast<uint8_t>(value >> 8),
      static_cast<uint8_t>(value),
  };
  return WriteSparseGuestMemory(address, bytes, sizeof(bytes));
}

bool RoundUpGuestSize(uint32_t value, uint32_t alignment, uint32_t* out) {
  if (!out || !value || !alignment || (alignment & (alignment - 1u))) return false;
  const uint64_t rounded =
      (uint64_t(value) + alignment - 1u) & ~(uint64_t(alignment) - 1u);
  if (!rounded || rounded > UINT32_MAX) return false;
  *out = static_cast<uint32_t>(rounded);
  return true;
}

bool VirtualRangesOverlap(uint32_t a_base, uint32_t a_size,
                          uint32_t b_base, uint32_t b_size) {
  const uint64_t a_end = uint64_t(a_base) + a_size;
  const uint64_t b_end = uint64_t(b_base) + b_size;
  return uint64_t(a_base) < b_end && uint64_t(b_base) < a_end;
}

// The reservation with the highest base below `end`, or null.
GuestVirtualAllocation* VirtualAllocationBelow(uint64_t end) {
  auto& allocations = VirtualAllocations();
  auto it = end > UINT32_MAX ? allocations.end() : allocations.lower_bound(uint32_t(end));
  return it == allocations.begin() ? nullptr : &std::prev(it)->second;
}

bool VirtualRangeAvailable(uint32_t base, uint32_t size) {
  if (!size || uint64_t(base) + size > (uint64_t{1} << 32)) return false;
  const auto* below = VirtualAllocationBelow(uint64_t(base) + size);
  return !below || !VirtualRangesOverlap(base, size, below->base, below->size);
}

GuestVirtualAllocation* FindVirtualAllocation(uint32_t base, uint32_t size) {
  auto it = VirtualAllocations().find(base);
  return it != VirtualAllocations().end() && it->second.size == size ? &it->second : nullptr;
}

GuestVirtualAllocation* FindVirtualAllocationAt(uint32_t address) {
  auto* below = VirtualAllocationBelow(uint64_t(address) + 1u);
  return below && uint64_t(address) < uint64_t(below->base) + below->size ? below : nullptr;
}

GuestVirtualAllocation* FindContainingVirtualAllocation(uint32_t base,
                                                        uint32_t size,
                                                        uint32_t page_size) {
  auto* allocation = FindVirtualAllocationAt(base);
  if (!allocation || allocation->page_size != page_size) return nullptr;
  return uint64_t(base) + size <= uint64_t(allocation->base) + allocation->size ? allocation
                                                                                 : nullptr;
}

// Xenia BaseHeap::AllocRange: the lowest (or, for X_MEM_TOP_DOWN, highest)
// free range. Released ranges are found again, so a title that allocates and
// frees for hours does not run out of address space.
uint32_t FindFreeVirtualRange(uint32_t low, uint32_t high, uint32_t size,
                              uint32_t page_size, bool top_down) {
  const uint32_t mask = ~(page_size - 1u);
  if (size > high - low) return 0;
  if (top_down) {
    uint32_t candidate = (high - size) & mask;
    while (candidate >= low) {
      const auto* below = VirtualAllocationBelow(uint64_t(candidate) + size);
      if (!below || uint64_t(below->base) + below->size <= candidate) return candidate;
      if (below->base < size) return 0;
      candidate = (below->base - size) & mask;
    }
    return 0;
  }
  uint64_t candidate = low;
  auto it = VirtualAllocations().lower_bound(low);
  if (it != VirtualAllocations().begin()) --it;
  for (; it != VirtualAllocations().end(); ++it) {
    const auto& allocation = it->second;
    const uint64_t end = uint64_t(allocation.base) + allocation.size;
    if (end <= candidate) continue;
    if (allocation.base >= candidate + size) break;
    candidate = (end + page_size - 1u) & uint64_t(mask);
  }
  return candidate + size <= high ? uint32_t(candidate) : 0u;
}

uint32_t SparseProtectionFromXPage(uint32_t protect) {
  uint32_t result = 0;
  if (protect & (0x02u | 0x04u | 0x08u | 0x20u | 0x40u | 0x80u)) {
    result |= kGuestRead;
  }
  if (protect & (0x04u | 0x08u | 0x40u | 0x80u)) result |= kGuestWrite;
  if (protect & (0x10u | 0x20u | 0x40u | 0x80u)) result |= kGuestExecute;
  return result;
}

bool CommitVirtualAllocationRange(GuestVirtualAllocation* allocation,
                                  uint32_t base, uint32_t size,
                                  uint32_t protection) {
  if (!allocation || !allocation->used || !size ||
      (base & (kGuestPageSize - 1u)) || (size & (kGuestPageSize - 1u))) {
    return false;
  }
  const uint64_t end = uint64_t(base) + size;
  const uint64_t allocation_end = uint64_t(allocation->base) + allocation->size;
  if (base < allocation->base || end > allocation_end) return false;

  std::vector<std::pair<uint32_t, uint32_t>> newly_mapped;
  uint32_t address = base;
  while (uint64_t(address) < end) {
    if (SparseGuestMemoryPageMapped(address)) {
      if (!ProtectSparseGuestMemory(address, 1, protection)) {
        for (auto it = newly_mapped.rbegin(); it != newly_mapped.rend(); ++it) {
          UnmapSparseGuestMemory(it->first, it->second);
        }
        return false;
      }
      address += kGuestPageSize;
      continue;
    }

    const uint32_t run_base = address;
    uint32_t run_pages = 0;
    while (uint64_t(address) < end && !SparseGuestMemoryPageMapped(address)) {
      ++run_pages;
      address += kGuestPageSize;
    }
    const uint32_t backing = AllocateSparseGuestBacking(run_pages);
    if (!backing || !MapSparseGuestMemory(run_base, run_pages, backing, 0,
                                          protection)) {
      for (auto it = newly_mapped.rbegin(); it != newly_mapped.rend(); ++it) {
        UnmapSparseGuestMemory(it->first, it->second);
      }
      return false;
    }
    newly_mapped.emplace_back(run_base, run_pages);
  }

  allocation->committed = true;
  allocation->protection = protection;
  return true;
}

bool VirtualAllocationHasMappedPages(const GuestVirtualAllocation& allocation) {
  for (uint32_t address = allocation.base;
       uint64_t(address) < uint64_t(allocation.base) + allocation.size;
       address += kGuestPageSize) {
    if (SparseGuestMemoryPageMapped(address)) return true;
  }
  return false;
}

bool UnmapMappedVirtualRange(uint32_t base, uint32_t size, bool* unmapped_any = nullptr) {
  bool any = false;
  const uint64_t end = uint64_t(base) + size;
  for (uint32_t address = base; uint64_t(address) < end;
       address += kGuestPageSize) {
    if (!SparseGuestMemoryPageMapped(address)) continue;
    if (!UnmapSparseGuestMemory(address, 1)) return false;
    any = true;
  }
  if (unmapped_any) *unmapped_any = any;
  return true;
}

uint32_t NtAllocateVirtualMemory(uint32_t base_addr_ptr,
                                 uint32_t region_size_ptr,
                                 uint32_t alloc_type, uint32_t protect_bits,
                                 uint32_t debug_memory) {
  uint32_t requested_base = 0, requested_size = 0;
  if (!base_addr_ptr || !region_size_ptr || debug_memory != 0 ||
      !ReadGuestBe32(base_addr_ptr, &requested_base) ||
      !ReadGuestBe32(region_size_ptr, &requested_size) || !requested_size) {
    return kXStatusInvalidParameter;
  }
  if (!(alloc_type & (kXMemCommit | kXMemReset | kXMemReserve)) ||
      ((alloc_type & kXMemReset) && (alloc_type & ~kXMemReset))) {
    return kXStatusInvalidParameter;
  }
  // Xenia's current MEM_RESET path is intentionally unimplemented. Keep the
  // browser service fail-closed instead of pretending that reset semantics ran.
  if (alloc_type & kXMemReset) return kXStatusInvalidParameter;

  // Match Xenia NtAllocateVirtualMemory: an explicit base address selects the
  // page size of the guest-virtual heap that owns it (v00000000 = 4 KiB,
  // v40000000 = 64 KiB) and ignores X_MEM_LARGE_PAGES. Only automatic
  // placement uses the flag. Committing a 4 KiB-flagged subrange of a
  // 64 KiB-page reservation is therefore valid, as on real hardware.
  uint32_t page_size = kGuestPageSize;
  if (requested_base) {
    if (requested_base < kGuestVirtual4kEnd) {
      page_size = kGuestPageSize;
    } else if (requested_base < 0x7F000000u) {
      page_size = kGuestLargePageSize;
    } else {
      // XEX, physical and unmapped heaps are not kGuestVirtual in Xenia.
      return kXStatusInvalidParameter;
    }
  } else if (alloc_type & kXMemLargePages) {
    page_size = kGuestLargePageSize;
  }
  // Xenia accepts the negated size some titles pass for RegionSize.
  if (int32_t(requested_size) < 0) {
    requested_size = uint32_t(-int32_t(requested_size));
  }
  uint32_t adjusted_size = 0;
  if (!RoundUpGuestSize(requested_size, page_size, &adjusted_size)) {
    return kXStatusInvalidParameter;
  }

  uint32_t base = requested_base ? requested_base & ~(page_size - 1u) : 0u;
  GuestVirtualAllocation* allocation = nullptr;
  bool created_reservation = false;
  if (base) {
    allocation = FindVirtualAllocation(base, adjusted_size);
    if (!allocation) {
      allocation = FindContainingVirtualAllocation(base, adjusted_size, page_size);
    }
    if (!allocation) {
      const uint32_t range_begin =
          page_size == kGuestLargePageSize ? kGuestVirtual64kBase : 0x00010000u;
      const uint32_t range_end =
          page_size == kGuestLargePageSize ? 0x7F000000u : kGuestVirtual4kEnd;
      if (base < range_begin || uint64_t(base) + adjusted_size > range_end ||
          !VirtualRangeAvailable(base, adjusted_size)) {
        return kXStatusNoMemory;
      }
      allocation = &VirtualAllocations()[base];
      *allocation = {true, false, base, adjusted_size, page_size, 0};
      created_reservation = true;
    }
    if (allocation->page_size != page_size) return kXStatusNoMemory;
  } else {
    const bool large = page_size == kGuestLargePageSize;
    base = FindFreeVirtualRange(large ? kGuestVirtual64kBase : kGuestVirtual4kBase,
                                large ? kGuestVirtual64kEnd : kGuestVirtual4kEnd,
                                adjusted_size, page_size, (alloc_type & kXMemTopDown) != 0);
    if (!base) return kXStatusNoMemory;
    allocation = &VirtualAllocations()[base];
    *allocation = {true, false, base, adjusted_size, page_size, 0};
    created_reservation = true;
  }

  if ((alloc_type & kXMemCommit) &&
      !CommitVirtualAllocationRange(allocation, base, adjusted_size,
                                    SparseProtectionFromXPage(protect_bits))) {
    if (created_reservation && !allocation->committed) VirtualAllocations().erase(allocation->base);
    return kXStatusNoMemory;
  }

  // Sparse backing pages are zero-created by AllocateSparseGuestBacking, which
  // matches Xenia's default committed-memory zeroing. X_MEM_NOZERO therefore
  // needs no extra work in this sparse implementation.
  (void)kXMemNoZero;
  if (!WriteGuestBe32(base_addr_ptr, base) ||
      !WriteGuestBe32(region_size_ptr, adjusted_size)) {
    return kXStatusInvalidParameter;
  }
  return kXStatusSuccess;
}

bool IsGuestVirtualHeapAddress(uint32_t address) {
  return (address >= 0x00010000u && address < kGuestVirtual4kEnd) ||
         (address >= kGuestVirtual64kBase && address < 0x80000000u);
}

// XDK PAGE_* flags for a sparse R/W/X protection, used for old_protect.
uint32_t XPageFromSparseProtection(uint32_t protection) {
  const bool read = protection & kGuestRead, write = protection & kGuestWrite,
             exec = protection & kGuestExecute;
  if (exec) return write ? 0x40u : (read ? 0x20u : 0x10u);
  if (write) return 0x04u;
  return read ? 0x02u : 0x01u;
}

// Xenia NtProtectVirtualMemory: guest-virtual heaps only, execute bits
// refused, base rounded down and size up to the owning heap's page size, and
// every page in the range must be committed. Unlike Xenia, old_protect is
// reported as XDK PAGE_* flags so a title can pass it straight back.
uint32_t NtProtectVirtualMemory(uint32_t base_addr_ptr,
                                uint32_t region_size_ptr,
                                uint32_t protect_bits, uint32_t old_protect_ptr,
                                uint32_t debug_memory) {
  uint32_t base = 0, size = 0;
  if (!base_addr_ptr || !region_size_ptr || debug_memory != 0 ||
      !ReadGuestBe32(base_addr_ptr, &base) ||
      !ReadGuestBe32(region_size_ptr, &size) || !size) {
    return kXStatusInvalidParameter;
  }
  if (protect_bits & (0x10u | 0x20u | 0x40u | 0x80u)) {
    return kXStatusAccessDenied;
  }
  if (base < kGuestVirtual4kBase || base >= 0x7F000000u) {
    return kXStatusInvalidParameter;
  }
  const uint32_t page_size =
      base < kGuestVirtual4kEnd ? kGuestPageSize : 0x10000u;
  const uint32_t adjusted_base = base & ~(page_size - 1u);
  const uint64_t adjusted_end64 =
      (uint64_t(base) + size + page_size - 1u) & ~uint64_t(page_size - 1u);
  if (adjusted_end64 > 0x7F000000u) return kXStatusInvalidParameter;
  const uint32_t adjusted_size =
      static_cast<uint32_t>(adjusted_end64 - adjusted_base);
  const uint32_t protection = SparseProtectionFromXPage(protect_bits);
  for (uint64_t address = adjusted_base; address < adjusted_end64;
       address += kGuestPageSize) {
    if (!SparseGuestMemoryPageMapped(static_cast<uint32_t>(address))) {
      return kXStatusAccessDenied;
    }
  }
  // Like Xenia's BaseHeap::Protect, old_protect is the first page's.
  uint32_t first_protection = 0;
  SparseGuestMemoryPageProtection(adjusted_base, &first_protection);
  for (uint64_t address = adjusted_base; address < adjusted_end64;
       address += kGuestPageSize) {
    if (!ProtectSparseGuestMemory(static_cast<uint32_t>(address), 1,
                                  protection)) {
      return kXStatusAccessDenied;
    }
  }
  for (auto& [allocation_base, allocation] : VirtualAllocations()) {
    if (allocation.used && allocation.base >= adjusted_base &&
        uint64_t(allocation.base) + allocation.size <= adjusted_end64) {
      allocation.protection = protection;
    }
  }
  if (!WriteGuestBe32(base_addr_ptr, adjusted_base) ||
      !WriteGuestBe32(region_size_ptr, adjusted_size)) {
    return kXStatusInvalidParameter;
  }
  if (old_protect_ptr &&
      !WriteGuestBe32(old_protect_ptr,
                      XPageFromSparseProtection(first_protection))) {
    return kXStatusInvalidParameter;
  }
  return kXStatusSuccess;
}

uint32_t NtFreeVirtualMemory(uint32_t base_addr_ptr,
                             uint32_t region_size_ptr, uint32_t free_type,
                             uint32_t debug_memory) {
  uint32_t base_addr_value = 0, region_size_value = 0;
  if (!base_addr_ptr || !region_size_ptr || debug_memory != 0 ||
      !ReadGuestBe32(base_addr_ptr, &base_addr_value) ||
      !ReadGuestBe32(region_size_ptr, &region_size_value)) {
    return kXStatusInvalidParameter;
  }
  if (!base_addr_value) return kXStatusMemoryNotAllocated;

  GuestVirtualAllocation* allocation = FindVirtualAllocationAt(base_addr_value);
  if (!allocation) {
    return IsGuestVirtualHeapAddress(base_addr_value)
               ? kXStatusUnsuccessful
               : kXStatusInvalidParameter;
  }

  if (free_type == kXMemDecommit) {
    uint32_t adjusted_size = 0;
    if (!region_size_value ||
        !RoundUpGuestSize(region_size_value, allocation->page_size,
                          &adjusted_size) ||
        base_addr_value < allocation->base ||
        uint64_t(base_addr_value) + adjusted_size >
            uint64_t(allocation->base) + allocation->size) {
      return kXStatusUnsuccessful;
    }
    bool unmapped_any = false;
    if (!UnmapMappedVirtualRange(base_addr_value, adjusted_size, &unmapped_any) ||
        !unmapped_any) {
      return kXStatusUnsuccessful;
    }
    allocation->committed = VirtualAllocationHasMappedPages(*allocation);
    if (!allocation->committed) allocation->protection = 0;
    if (!WriteGuestBe32(base_addr_ptr, base_addr_value) ||
        !WriteGuestBe32(region_size_ptr, adjusted_size)) {
      return kXStatusInvalidParameter;
    }
    return kXStatusSuccess;
  }

  // Match Xenia BaseHeap::Release: release must start at the reservation base,
  // and committed subranges are unmapped without requiring the untouched
  // reserved pages to have sparse backing.
  (void)kXMemRelease;
  if (base_addr_value != allocation->base) return kXStatusUnsuccessful;
  const uint32_t released_size = allocation->size;
  if (allocation->committed &&
      !UnmapMappedVirtualRange(allocation->base, allocation->size)) {
    return kXStatusUnsuccessful;
  }
  VirtualAllocations().erase(base_addr_value);
  if (!WriteGuestBe32(base_addr_ptr, base_addr_value) ||
      !WriteGuestBe32(region_size_ptr, released_size)) {
    return kXStatusInvalidParameter;
  }
  return kXStatusSuccess;
}

// Match UserModule::GetOptHeader used by upstream xboxkrnl!
// RtlImageXexHeaderField. XEX optional-header keys encode how their value is
// represented in the low byte: 0 returns the inline dword, 1 returns the guest
// address of the optional-header value cell, and every other value treats the
// stored dword as an offset from the guest XEX header base.
bool ReadXexOptionalHeaderField(uint32_t xex_header, uint32_t field,
                                uint32_t* out) {
  if (!out || !xex_header) return false;
  *out = 0;

  uint32_t magic = 0, header_size = 0, header_count = 0;
  if (!ReadGuestBe32(xex_header + 0x00u, &magic) ||
      !ReadGuestBe32(xex_header + 0x08u, &header_size) ||
      !ReadGuestBe32(xex_header + 0x14u, &header_count)) {
    return false;
  }
  if (magic != 0x58455832u || header_size < 0x18u ||
      header_count > (header_size - 0x18u) / 8u || header_count > 4096u) {
    return false;
  }

  for (uint32_t i = 0; i < header_count; ++i) {
    const uint64_t entry64 = uint64_t(xex_header) + 0x18u + uint64_t(i) * 8u;
    if (entry64 + 7u > UINT32_MAX) return false;
    const uint32_t entry = static_cast<uint32_t>(entry64);
    uint32_t key = 0, value = 0;
    if (!ReadGuestBe32(entry, &key) || !ReadGuestBe32(entry + 4u, &value)) {
      return false;
    }
    if (key != field) continue;

    switch (key & 0xFFu) {
      case 0x00u:
        *out = value;
        return true;
      case 0x01u:
        *out = entry + 4u;
        return true;
      default: {
        const uint64_t result64 = uint64_t(xex_header) + value;
        if (result64 > UINT32_MAX) return false;
        *out = static_cast<uint32_t>(result64);
        return true;
      }
    }
  }

  // Xenia returns a null guest pointer when the optional header is absent.
  return true;
}

uint32_t ExtendedService(uint32_t module, uint32_t ordinal, uint32_t r3,
                         uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7,
                         uint32_t r8, uint32_t r9, uint32_t r10) {
  const uint32_t args[8] = {r3, r4, r5, r6, r7, r8, r9, r10};
  uint32_t result = 0;
  const uint32_t status =
      DispatchExtendedKernelService(module, ordinal, args, &result);
  g_service_status = status == kKernelServiceIdle ? kStatusUnsupported : status;
  return result;
}

uint32_t ServiceCall(uint32_t module, uint32_t ordinal,
                     uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6,
                     uint32_t r7, uint32_t r8, uint32_t r9, uint32_t r10) {
  ++g_service_calls;
  g_last_module = module;
  g_last_ordinal = ordinal;
  g_service_status = kStatusSuccess;

  if (module == kModuleXboxkrnl) {
    switch (ordinal) {
      case 0x0066:  // KeGetCurrentProcessType
        // Xenia returns KernelState::process_type(); normal titles start USER.
        return g_process_type;
      case 0x0083:  // KeQueryPerformanceFrequency
        return kGuestTickFrequency;
      case 0x009A:  // KeSetCurrentProcessType
        // Xenia accepts X_PROCTYPE_IDLE/USER/SYSTEM (0..2). Keep malformed
        // guest input fail-closed rather than manufacturing a valid state.
        if (r3 > kXProcTypeSystem) {
          g_service_status = kStatusInvalid;
          return 0;
        }
        g_process_type = r3;
        return 0;
      case 0x00CC:  // NtAllocateVirtualMemory
        return NtAllocateVirtualMemory(r3, r4, r5, r6, r7);
      case 0x00DC:  // NtFreeVirtualMemory
        return NtFreeVirtualMemory(r3, r4, r5, r6);
      case 0x00E1:  // NtProtectVirtualMemory
        return NtProtectVirtualMemory(r3, r4, r5, r6, r7);
      case 0x012B: {  // RtlImageXexHeaderField
        uint32_t value = 0;
        if (!ReadXexOptionalHeaderField(r3, r4, &value)) {
          g_service_status = kStatusInvalid;
          return 0;
        }
        return value;
      }
      case 0x0132: {  // RtlLowerChar
        const uint32_t c = r3 & 0xFFu;
        return c >= 'A' && c <= 'Z' ? (c ^ 0x20u) : c;
      }
      case 0x014A: {  // RtlUpperChar
        const uint32_t c = r3 & 0xFFu;
        return c >= 'a' && c <= 'z' ? (c ^ 0x20u) : c;
      }
      case 0x0152: {  // KeTlsAlloc
        const uint32_t slot = TlsAlloc();
        if (g_runtime_status != kStatusSuccess) g_service_status = kStatusInvalid;
        return slot;
      }
      case 0x0153: {  // KeTlsFree
        // Xenia: X_TLS_OUT_OF_INDEXES returns FALSE without faulting.
        if (r3 == kTlsOutOfIndexesValue) return 0;
        const bool ok = TlsFree(r3);
        if (!ok) g_service_status = kStatusInvalid;
        return ok ? 1u : 0u;
      }
      case 0x0154: {  // KeTlsGetValue
        if (!g_current_thread) {
          g_service_status = kStatusInvalid;
          return 0;
        }
        // Xenia: xboxkrnl has no error branch; a bad slot reads zero.
        return TlsGet(g_current_thread, r3);
      }
      case 0x0155: {  // KeTlsSetValue
        if (!g_current_thread) {
          g_service_status = kStatusInvalid;
          return 0;
        }
        // Xenia: a bad slot returns FALSE rather than faulting.
        return TlsSet(g_current_thread, r3, r4) ? 1u : 0u;
      }
      default:
        return ExtendedService(module, ordinal, r3, r4, r5, r6, r7, r8, r9,
                               r10);
    }
  }

  if (module == kModuleXam) {
    switch (ordinal) {
      // XamNotifyCreateListener / XNotifyGetNext live in
      // kernel_xboxkrnl_services.cpp with Xenia's queued listener objects.
      case 0x028C:  // XNotifyPositionUI - ignored by Xenia.
      case 0x028D:  // XNotifyDelayUI - ignored by Xenia.
        return 0;
      case 0x03CD:  // XGetLanguage - XLanguage::kEnglish in Xenia default path.
        return 1u;
      default:
        return ExtendedService(module, ordinal, r3, r4, r5, r6, r7, r8, r9,
                               r10);
    }
  }

  g_service_status = kStatusUnsupported;
  return 0;
}

}  // namespace
}  // namespace render360::xenia_web

extern "C" {

void r360_kernel_runtime_reset() {
  render360::xenia_web::ResetRuntime();
}

uint32_t r360_guest_thread_create(uint32_t entry, uint32_t context,
                                  uint32_t stack_size, uint32_t flags) {
  return render360::xenia_web::CreateThread(entry, context, stack_size, flags);
}
uint32_t r360_guest_thread_current() {
  return render360::xenia_web::g_current_thread;
}
uint32_t r360_guest_thread_set_current(uint32_t handle) {
  return render360::xenia_web::SetCurrentThread(handle) ? 1u : 0u;
}
uint32_t r360_guest_thread_suspend(uint32_t handle) {
  return render360::xenia_web::SuspendThread(handle);
}
uint32_t r360_guest_thread_resume(uint32_t handle) {
  return render360::xenia_web::ResumeThread(handle);
}
uint32_t r360_guest_thread_terminate(uint32_t handle, uint32_t exit_code) {
  return render360::xenia_web::TerminateThread(handle, exit_code) ? 1u : 0u;
}
// Handles of title-created guest threads that may run now (not the loader's
// primary thread, not suspended, not terminated), in registry order. Used by
// the HIR fiber scheduler (guest_fibers.cpp).
uint32_t r360_guest_thread_runnable_list(uint32_t* out, uint32_t capacity) {
  using namespace render360::xenia_web;
  uint32_t count = 0;
  for (uint32_t index = 0; index < kMaxThreads && count < capacity; ++index) {
    const auto& thread = g_threads[index];
    if (!thread.used || thread.state == kThreadTerminated ||
        thread.suspend_count || !thread.stack_mapped || thread.external) {
      continue;
    }
    out[count++] = ThreadHandleByIndex(index);
  }
  return count;
}
uint32_t r360_guest_thread_next_runnable() {
  return render360::xenia_web::NextRunnable();
}
uint32_t r360_guest_thread_state(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? uint32_t(thread->state) : 0u;
}
uint32_t r360_guest_thread_exit_code(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->exit_code : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_entry")
uint32_t r360_guest_thread_entry(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->entry : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_context")
uint32_t r360_guest_thread_context(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->context : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_flags")
uint32_t r360_guest_thread_flags(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->flags : 0u;
}
uint32_t r360_guest_thread_stack_size(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->stack_size : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_stack_base")
uint32_t r360_guest_thread_stack_base(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->stack_base : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_stack_top")
uint32_t r360_guest_thread_stack_top(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->stack_top : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_stack_mapped")
uint32_t r360_guest_thread_stack_mapped(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread && thread->stack_mapped ? 1u : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_set_guest_objects")
uint32_t r360_guest_thread_set_guest_objects(uint32_t handle, uint32_t pcr,
                                             uint32_t kthread, uint32_t arg1,
                                             uint32_t thread_id) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  if (!thread) return 0;
  thread->pcr = pcr;
  thread->kthread = kthread;
  thread->arg1 = arg1;
  thread->thread_id = thread_id;
  return 1;
}
R360_WASM_EXPORT("r360_guest_thread_pcr")
uint32_t r360_guest_thread_pcr(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->pcr : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_kthread")
uint32_t r360_guest_thread_kthread(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->kthread : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_arg1")
uint32_t r360_guest_thread_arg1(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->arg1 : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_id")
uint32_t r360_guest_thread_id(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread ? thread->thread_id : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_external")
uint32_t r360_guest_thread_external(uint32_t handle) {
  auto* thread = render360::xenia_web::LookupThread(handle, true);
  return thread && thread->external ? 1u : 0u;
}
R360_WASM_EXPORT("r360_guest_thread_find_by_kthread")
uint32_t r360_guest_thread_find_by_kthread(uint32_t kthread) {
  if (!kthread) return 0;
  // A finished thread's KTHREAD block may belong to a newer thread by now.
  uint32_t finished = 0;
  for (uint32_t i = 0; i < render360::xenia_web::kMaxThreads; ++i) {
    const auto& thread = render360::xenia_web::g_threads[i];
    if (!thread.used || thread.kthread != kthread) continue;
    const uint32_t handle = render360::xenia_web::ThreadHandleByIndex(i);
    if (thread.state != render360::xenia_web::kThreadTerminated) return handle;
    if (!finished) finished = handle;
  }
  return finished;
}
R360_WASM_EXPORT("r360_guest_thread_register_external")
uint32_t r360_guest_thread_register_external(uint32_t entry,
                                             uint32_t stack_base,
                                             uint32_t stack_limit,
                                             uint32_t pcr, uint32_t kthread,
                                             uint32_t thread_id) {
  return render360::xenia_web::RegisterExternalThread(
      entry, stack_base, stack_limit, pcr, kthread, thread_id);
}
uint32_t r360_guest_runtime_status() {
  return render360::xenia_web::g_runtime_status;
}

uint32_t r360_guest_tls_alloc() { return render360::xenia_web::TlsAlloc(); }
uint32_t r360_guest_tls_free(uint32_t slot) {
  return render360::xenia_web::TlsFree(slot) ? 1u : 0u;
}
uint32_t r360_guest_tls_set(uint32_t handle, uint32_t slot, uint32_t value) {
  return render360::xenia_web::TlsSet(handle, slot, value) ? 1u : 0u;
}
uint32_t r360_guest_tls_get(uint32_t handle, uint32_t slot) {
  return render360::xenia_web::TlsGet(handle, slot);
}

void r360_kernel_service_reset() {
  render360::xenia_web::g_service_status = render360::xenia_web::kStatusIdle;
  render360::xenia_web::g_service_calls = 0;
  render360::xenia_web::g_last_module = 0;
  render360::xenia_web::g_last_ordinal = 0;
}
uint32_t r360_kernel_service_call(uint32_t module, uint32_t ordinal,
                                  uint32_t r3, uint32_t r4, uint32_t r5,
                                  uint32_t r6, uint32_t r7, uint32_t r8,
                                  uint32_t r9, uint32_t r10) {
  return render360::xenia_web::ServiceCall(module, ordinal, r3, r4, r5, r6,
                                           r7, r8, r9, r10);
}
uint32_t r360_kernel_service_status() {
  return render360::xenia_web::g_service_status;
}
uint32_t r360_kernel_service_calls() {
  return render360::xenia_web::g_service_calls;
}
uint32_t r360_kernel_service_last_module() {
  return render360::xenia_web::g_last_module;
}
uint32_t r360_kernel_service_last_ordinal() {
  return render360::xenia_web::g_last_ordinal;
}

}  // extern "C"
