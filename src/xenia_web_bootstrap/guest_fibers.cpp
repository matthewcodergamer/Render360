#include "guest_fibers.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <vector>

#include "hir_correctness_executor.h"
#include "kernel_xboxkrnl_services.h"

#if defined(__wasm__)
// Binaryen Asyncify (applied by link-xenia-ppc-bootstrap.sh) turns these
// "asyncify" imports into calls to its own state machine.
extern "C" void r360_asyncify_start_unwind(void* data)
    __attribute__((import_module("asyncify"), import_name("start_unwind")));
extern "C" void r360_asyncify_stop_rewind()
    __attribute__((import_module("asyncify"), import_name("stop_rewind")));
extern "C" uintptr_t emscripten_stack_get_current(void);
extern "C" char __stack_low;
// The R360_FIBER_LOCAL section bounds (wasm-ld start/stop symbols).
extern "C" char __start_r360_fiber[];
extern "C" char __stop_r360_fiber[];
#define R360_FIBER_SWITCHING 1
#elif defined(R360_NATIVE)
// Native build (native/build-native.sh): every guest thread is a pthread, and
// a baton (one mutex + condition variable) lets exactly one of them run at a
// time, so scheduling stays cooperative and deterministic like the browser's.
// What the JS driver (render360-guest-fibers.mjs) does after an Asyncify
// unwind is done in place by the thread that leaves (NativeDriveSwitch), and
// a resumed thread re-enters the function it left from, exactly as an
// Asyncify rewind would. The R360_FIBER_LOCAL block is a Mach-O section that
// is swapped the same way as the wasm section.
#include <pthread.h>
#include <condition_variable>
#include <mutex>
extern "C" char __start_r360_fiber[] __asm("section$start$__DATA$r360_fiber");
extern "C" char __stop_r360_fiber[] __asm("section$end$__DATA$r360_fiber");
#define R360_FIBER_SWITCHING 1
#endif

extern "C" {
uint32_t r360_guest_thread_current();
uint32_t r360_kernel_thread_wait(uint32_t thread, uint32_t field);
uint32_t r360_guest_thread_kthread(uint32_t handle);
uint32_t r360_guest_thread_set_current(uint32_t handle);
uint32_t r360_guest_thread_state(uint32_t handle);
uint32_t r360_guest_thread_runnable_list(uint32_t* out, uint32_t capacity);
uint32_t r360_guest_thread_entry(uint32_t handle);
uint32_t r360_guest_thread_context(uint32_t handle);
uint32_t r360_guest_thread_stack_top(uint32_t handle);
uint32_t r360_guest_thread_pcr(uint32_t handle);
uint32_t r360_guest_thread_arg1(uint32_t handle);
uint32_t r360_ppc_probe_page_sparse_code(uint32_t target_address);
uint32_t r360_ppc_probe_translate_scanned_at(uint32_t address);
uint32_t r360_ppc_probe_correctness_status();
uint32_t r360_kernel_import_last_module();
uint32_t r360_kernel_import_last_ordinal();
}

namespace render360::xenia_web {
uint64_t GuestNextInterruptNs();  // kernel_xboxkrnl_services.cpp
namespace {

// Xenia Processor::Execute's return sentinel: a guest thread's entry function
// returns to it.
constexpr uint64_t kThreadReturnSentinel = 0xBCBCBCBCull;
constexpr uint32_t kFiberCStackBytes = 2u * 1024u * 1024u;
constexpr uint32_t kFiberAsyncifyBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxFibers = 64;
// Xenia runs every guest thread on its own host thread, so they all advance
// together. The fibers share one host thread: a guest thread that never
// blocks (a frame loop polling a loader thread's progress) is preempted at a
// guest call boundary after this many HIR instructions when another guest
// thread can run.
constexpr uint64_t kPreemptQuantum = 2000000ull;

enum FiberState : uint32_t {
  kFiberNew = 0,      // created by the title, never run
  kFiberRunning = 1,
  kFiberReady = 2,    // yielded voluntarily
  kFiberBlocked = 3,  // yielded from a failed wait
  kFiberDone = 4,
};

struct Fiber {
  uint32_t thread = 0;  // native guest thread handle
  FiberState state = kFiberNew;
  uint64_t progress_mark = 0;
  std::vector<uint8_t> locals;
  uint8_t* c_stack = nullptr;    // null for the title's primary thread
  uint8_t* asyncify = nullptr;   // {current, end} header followed by data
  uintptr_t sp = 0;
  uint32_t resumes = 0;       // diagnostics: times scheduled
  uint32_t leave_kind = 0;    // diagnostics: 1 blocked, 2 yield, 3 preempt, 4 host
  uint32_t leave_call = 0;    // diagnostics: module<<16|ordinal of the last kernel call
  uint32_t leave_counts[5] = {};
  uint32_t leave_pc = 0;      // diagnostics: guest address when it left
  uint64_t instructions = 0;  // diagnostics: HIR instructions run
  uint64_t vruntime = 0;      // fair-share clock (instructions, clamped on wake)
  // Guest-clock deadline (GuestClockNanoseconds) of a timed wait or sleep;
  // 0 = none. A blocked fiber is runnable again once it passes.
  uint64_t wake_ns = 0;
  // Sleep(0) calls in a row with little work between them.
  uint32_t yield_streak = 0;
  uint64_t yield_mark = 0;
};

std::vector<Fiber> g_fibers;  // [0] = the title's primary thread
std::vector<uint8_t> g_pristine_locals;
uint32_t g_current = 0;
uint32_t g_target = 0;
bool g_enabled = false;
bool g_switch_pending = false;
bool g_rewinding = false;
bool g_force_fail = false;
uint64_t g_progress = 0;
uint32_t g_switches = 0;
uintptr_t g_stack_low = 0;
bool g_in_interrupt = false;
uint64_t g_host_slice_deadline_ms = 0;  // 0 = no browser time slicing
bool g_host_yield = false;
uint32_t g_host_yields = 0;
uint32_t g_host_idle_us = 0;
uint64_t g_idle_from_ns = 0;  // when the wait the host is doing began
// db16cyc spin hints (guest_fibers.h).
uint32_t g_spin_hint = 0, g_spin_yield = 1, g_spin_streak = 0, g_spin_yields = 0;
// The running guest thread left because it needs file bytes the host reads
// asynchronously (GuestFiberHostIoWait); g_host_io_ready is the host's answer.
bool g_host_io_enabled = false;
bool g_host_io_pending = false;
bool g_host_io_ready = false;
uint32_t g_host_io_waits = 0;
uint32_t g_threads_started = 0;
uint64_t g_quantum_start = 0;
uint64_t g_run_start = 0;
uint32_t g_preemptions = 0;

uint64_t HostMillis() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000ull + uint64_t(ts.tv_nsec) / 1000000ull;
}

size_t LocalsSize() {
#if defined(R360_FIBER_SWITCHING)
  return size_t(__stop_r360_fiber - __start_r360_fiber);
#else
  return 0;
#endif
}
void SaveLocals(Fiber& fiber) {
#if defined(R360_FIBER_SWITCHING)
  fiber.locals.assign(__start_r360_fiber, __stop_r360_fiber);
#endif
}
void RestoreLocals(const Fiber& fiber) {
#if defined(R360_FIBER_SWITCHING)
  const auto& image = fiber.locals.empty() ? g_pristine_locals : fiber.locals;
  if (image.size() == LocalsSize()) {
    std::memcpy(__start_r360_fiber, image.data(), image.size());
  }
#endif
}

void ReleaseFibers() {
  for (auto& fiber : g_fibers) {
    std::free(fiber.c_stack);
    std::free(fiber.asyncify);
  }
  g_fibers.clear();
}

bool Eligible(const Fiber& fiber) {
  switch (fiber.state) {
    case kFiberNew:
    case kFiberReady:
      return true;
    case kFiberBlocked:
      return fiber.progress_mark != g_progress ||
             (fiber.wake_ns && GuestClockNanoseconds() >= fiber.wake_ns);
    default:
      return false;
  }
}

// Adds fibers for guest threads the title created since the last switch and
// retires fibers whose thread was terminated or suspended meanwhile.
void SyncFibersWithThreads() {
  uint32_t handles[kMaxFibers] = {};
  const uint32_t count = r360_guest_thread_runnable_list(handles, kMaxFibers);
  for (size_t i = 1; i < g_fibers.size(); ++i) {
    bool runnable = false;
    for (uint32_t k = 0; k < count; ++k) runnable |= handles[k] == g_fibers[i].thread;
    if (!runnable && g_fibers[i].state != kFiberRunning) {
      // A suspended thread keeps its fiber; a terminated one is done.
      constexpr uint32_t kThreadTerminated = 4;
      const uint32_t thread_state = r360_guest_thread_state(g_fibers[i].thread);
      if (g_fibers[i].state == kFiberNew || !thread_state || thread_state == kThreadTerminated) {
        g_fibers[i].state = kFiberDone;
      }
    }
  }
  for (uint32_t k = 0; k < count; ++k) {
    bool known = false;
    for (const auto& fiber : g_fibers) known |= fiber.thread == handles[k];
    if (known) continue;
    // A new thread takes over a finished one's fiber with its stack and
    // Asyncify buffer: streaming titles start threads for as long as they run.
    // Not the current one: the finishing thread is still on that stack.
    size_t slot = 1;
    while (slot < g_fibers.size() && (g_fibers[slot].state != kFiberDone || slot == g_current)) {
      ++slot;
    }
    if (slot == g_fibers.size()) {
      if (slot >= kMaxFibers) return;
      g_fibers.emplace_back();
    }
    Fiber fresh;
    fresh.thread = handles[k];
    fresh.c_stack = g_fibers[slot].c_stack;
    fresh.asyncify = g_fibers[slot].asyncify;
    g_fibers[slot] = std::move(fresh);
  }
}

bool ThreadRunnable(uint32_t handle) {
  uint32_t handles[kMaxFibers] = {};
  const uint32_t count = r360_guest_thread_runnable_list(handles, kMaxFibers);
  for (uint32_t k = 0; k < count; ++k) {
    if (handles[k] == handle) return true;
  }
  return false;
}

// Fair-share choice of the next fiber that can make progress: the one that
// has run the fewest instructions (ties in round-robin order after `from`).
// Xenia gives every guest thread its own host thread, so a thread that wakes
// from a wait runs at once instead of after every other runnable thread's
// quantum; least-run-first approximates that on one host thread. A fiber's
// count is raised to within one quantum of the leaving fiber's when it is
// picked, so a long sleeper does not monopolise the host afterwards.
bool PickTarget(uint32_t from, uint32_t* target, bool preempting = false) {
  SyncFibersWithThreads();
  const uint32_t n = uint32_t(g_fibers.size());
  // The running fiber's count includes its current run.
  const uint64_t from_count =
      from >= n ? 0
                : g_fibers[from].vruntime +
                      (from == g_current ? HIRTotalInstructions() - g_run_start : 0);
  // Bounded lag (as CFS bounds it): a thread that has run far more than the
  // others is passed over for at most kMaxLag instructions of theirs. On the
  // console every thread runs on its own hardware thread, so a busy thread is
  // never starved by an idle-looping one (Banjo-Tooie's main thread waited
  // ~50B instructions for a lock while a timer thread spun Sleep(0)).
  constexpr uint64_t kMaxLag = 8ull * kPreemptQuantum;
  bool any = false;
  uint64_t min_count = 0;
  for (uint32_t index = 0; index < n; ++index) {
    if (index == from) continue;
    const Fiber& fiber = g_fibers[index];
    if (!Eligible(fiber) || (index != 0 && !ThreadRunnable(fiber.thread))) continue;
    if (!any || fiber.vruntime < min_count) min_count = fiber.vruntime;
    any = true;
  }
  if (any && from < n && from_count < min_count) min_count = from_count;
  bool found = false;
  uint32_t best = 0;
  for (uint32_t step = 1; step <= n; ++step) {
    const uint32_t index = (from + step) % n;
    if (index == from) continue;
    Fiber& fiber = g_fibers[index];
    if (!Eligible(fiber)) continue;
    if (index != 0 && !ThreadRunnable(fiber.thread)) continue;
    if (fiber.vruntime > min_count + kMaxLag) fiber.vruntime = min_count + kMaxLag;
    if (!found || fiber.vruntime < g_fibers[best].vruntime) best = index;
    found = true;
  }
  if (!found) return false;
  // A preempted fiber keeps running while it is still the least-run one.
  if (preempting && g_fibers[best].vruntime >= from_count) return false;
  if (from < n) {
    const uint64_t floor = from_count > kPreemptQuantum ? from_count - kPreemptQuantum : 0;
    if (g_fibers[best].vruntime < floor) g_fibers[best].vruntime = floor;
  }
  *target = best;
  return true;
}

bool EnsureFiberMemory(Fiber& fiber, bool needs_stack) {
#if defined(R360_NATIVE)
  // Each native fiber is a pthread with its own stack; no Asyncify buffer.
  (void)fiber;
  (void)needs_stack;
  return true;
#endif
  if (!fiber.asyncify) {
    fiber.asyncify = static_cast<uint8_t*>(std::malloc(kFiberAsyncifyBytes));
    if (!fiber.asyncify) return false;
  }
  if (needs_stack && !fiber.c_stack) {
    fiber.c_stack = static_cast<uint8_t*>(std::malloc(kFiberCStackBytes));
    if (!fiber.c_stack) return false;
  }
  return true;
}

void ArmAsyncifyBuffer(Fiber& fiber) {
  auto* header = reinterpret_cast<uint32_t*>(fiber.asyncify);
  header[0] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fiber.asyncify + 8));
  header[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fiber.asyncify + kFiberAsyncifyBytes));
}

#if defined(R360_NATIVE)
// --- Native baton (see the comment at the top of this file) ---------------
inline void r360_asyncify_stop_rewind() {}
}  // namespace
}  // namespace render360::xenia_web
extern "C" uint32_t r360_fiber_prepare();
extern "C" uint32_t r360_fiber_entry();
namespace render360::xenia_web {
namespace {
// Guest call chains live on the host stack (the browser gives each fiber its
// own C stack); native frames are larger, so give every guest thread plenty.
// Pages are only committed when touched.
constexpr size_t kNativeFiberStackBytes = 64u * 1024u * 1024u;
std::mutex g_native_mutex;
std::condition_variable g_native_cv;
uint32_t g_native_baton = 0;        // fiber index allowed to run
uint64_t g_native_generation = 0;   // one per title run
bool g_native_run_done = false;
uint32_t g_native_run_result = 0;
uint32_t g_native_run_stopped = 0;
uint32_t g_native_slice_ms = 0;
uint32_t (*g_native_on_slice)(void*) = nullptr;
void* g_native_slice_user = nullptr;

// Blocks until fiber `index` holds the baton in run `generation`. A thread
// left behind when a run ends never wakes again (its generation is over).
void NativeWaitForBaton(uint32_t index, uint64_t generation) {
  std::unique_lock<std::mutex> lock(g_native_mutex);
  g_native_cv.wait(lock, [&] {
    return g_native_generation == generation && g_native_baton == index && !g_native_run_done;
  });
}

void NativeEndRun(uint32_t result, uint32_t stopped) {
  std::lock_guard<std::mutex> lock(g_native_mutex);
  g_native_run_done = true;
  g_native_run_result = result;
  g_native_run_stopped = stopped;
  g_native_baton = UINT32_MAX;
  g_native_cv.notify_all();
}

void NativePassBaton(uint32_t index) {
  std::lock_guard<std::mutex> lock(g_native_mutex);
  g_native_baton = index;
  g_native_cv.notify_all();
}

struct NativeThreadStart {
  uint32_t index;
  uint64_t generation;
  uint32_t (*primary)(void*);
  void* user;
};

bool NativeSpawn(NativeThreadStart* start, void* (*body)(void*)) {
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, kNativeFiberStackBytes);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  const bool ok = pthread_create(&thread, &attr, body, start) == 0;
  pthread_attr_destroy(&attr);
  return ok;
}

void NativeDriveSwitch();

// Root of a title-created guest thread (the JS driver's r360_fiber_entry call).
void* NativeFiberThreadMain(void* raw) {
  auto* start = static_cast<NativeThreadStart*>(raw);
  const uint32_t index = start->index;
  const uint64_t generation = start->generation;
  delete start;
  pthread_setname_np("r360-guest");
  NativeWaitForBaton(index, generation);
  const uint32_t result = r360_fiber_entry();
  // As in the JS driver: a title thread that finished queued the next fiber;
  // one that stopped on a blocker ends the run.
  if (g_current == 0 || !g_switch_pending) {
    NativeEndRun(result, 0);
    return nullptr;
  }
  NativeDriveSwitch();
  return nullptr;
}

// The JS driver's step after an unwind: prepare the switch target and start
// (fresh fiber: a new thread) or resume it (pass the baton).
void NativeDriveSwitch() {
  const uint32_t kind = r360_fiber_prepare();
  if (kind == 0) {
    std::fprintf(stderr, "R360_FIBER_STOP native: switch without a target\n");
    NativeEndRun(0, 2);
    return;
  }
  const uint32_t next = g_current;
  if (kind == 1) {
    {
      std::lock_guard<std::mutex> lock(g_native_mutex);
      g_native_baton = next;
    }
    auto* start = new NativeThreadStart{next, g_native_generation, nullptr, nullptr};
    if (!NativeSpawn(start, NativeFiberThreadMain)) {
      delete start;
      std::fprintf(stderr, "R360_FIBER_STOP native: pthread_create failed\n");
      NativeEndRun(0, 2);
    }
    return;
  }
  NativePassBaton(next);
}

// Called by the running guest thread when it leaves (SwitchTo): gives the
// host its slice callback if a host yield is due, hands over, and waits until
// it is scheduled again. Returns with this fiber's state restored.
void NativeLeave() {
  const uint32_t me = g_current;
  const uint64_t generation = g_native_generation;
  if (g_host_yield) {
    g_host_yield = false;
    if (g_native_on_slice && g_native_on_slice(g_native_slice_user)) {
      // The host stopped the run. This thread is abandoned mid-call.
      NativeEndRun(0, 1);
      NativeWaitForBaton(me, generation);
      return;
    }
    if (g_native_slice_ms) g_host_slice_deadline_ms = HostMillis() + g_native_slice_ms;
  }
  NativeDriveSwitch();
  NativeWaitForBaton(me, generation);
}

void* NativePrimaryThreadMain(void* raw) {
  auto* start = static_cast<NativeThreadStart*>(raw);
  const uint64_t generation = start->generation;
  uint32_t (*primary)(void*) = start->primary;
  void* user = start->user;
  delete start;
  pthread_setname_np("r360-guest-primary");
  NativeWaitForBaton(0, generation);
  const uint32_t result = primary(user);
  NativeEndRun(result, 0);
  return nullptr;
}
#endif

// Leaves the current fiber for `target`: snapshot its state and unwind the
// wasm stack back to the JS driver, which then starts or rewinds the target.
void SwitchTo(uint32_t target, FiberState leaving_state, uint32_t kind) {
#if defined(__wasm__)
  // A second switch while the first still unwinds would corrupt both: a
  // caller that cannot unwind carried on after the first.
  if (g_switch_pending) __builtin_trap();
  Fiber& current = g_fibers[g_current];
  current.leave_kind = kind;
  if (kind < 5) ++current.leave_counts[kind];
  current.leave_pc = HIRLastSourceAddress();
  current.leave_call = (r360_kernel_import_last_module() << 16) |
                       (r360_kernel_import_last_ordinal() & 0xFFFFu);
  current.instructions += HIRTotalInstructions() - g_run_start;
  current.vruntime += HIRTotalInstructions() - g_run_start;
  current.state = leaving_state;
  current.progress_mark = g_progress;
  SaveLocals(current);
  current.sp = emscripten_stack_get_current();
  ArmAsyncifyBuffer(current);
  g_target = target;
  g_switch_pending = true;
  ++g_switches;
  r360_asyncify_start_unwind(current.asyncify);
#elif defined(R360_NATIVE)
  Fiber& current = g_fibers[g_current];
  current.leave_kind = kind;
  if (kind < 5) ++current.leave_counts[kind];
  current.leave_pc = HIRLastSourceAddress();
  current.leave_call = (r360_kernel_import_last_module() << 16) |
                       (r360_kernel_import_last_ordinal() & 0xFFFFu);
  current.instructions += HIRTotalInstructions() - g_run_start;
  current.vruntime += HIRTotalInstructions() - g_run_start;
  current.state = leaving_state;
  current.progress_mark = g_progress;
  SaveLocals(current);
  g_target = target;
  g_switch_pending = true;
  ++g_switches;
  NativeLeave();
#else
  (void)target;
  (void)leaving_state;
  (void)kind;
#endif
}

}  // namespace

bool GuestFibersActive() { return g_enabled; }

void GuestFiberNoteProgress() { ++g_progress; }

uint64_t GuestFiberYieldBackoffNs() {
  if (!g_enabled || g_in_interrupt || !g_spin_yield || g_current >= g_fibers.size()) return 0;
  constexpr uint64_t kLittleWork = 20000;  // instructions
  constexpr uint32_t kPlainYields = 8;
  Fiber& fiber = g_fibers[g_current];
  const uint64_t run = fiber.instructions + HIRTotalInstructions() - g_run_start;
  fiber.yield_streak = run - fiber.yield_mark < kLittleWork ? fiber.yield_streak + 1u : 0u;
  fiber.yield_mark = run;
  if (fiber.yield_streak < kPlainYields) return 0;
  const uint32_t doublings = fiber.yield_streak - kPlainYields;
  return doublings >= 4u ? 1000000ull : 62500ull << doublings;
}

uintptr_t GuestFiberStackLow() {
#if defined(__wasm__)
  return g_stack_low ? g_stack_low : reinterpret_cast<uintptr_t>(&__stack_low);
#elif defined(R360_NATIVE)
  pthread_t self = pthread_self();
  return reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(self)) - pthread_get_stacksize_np(self);
#else
  return 0;
#endif
}

bool GuestFiberYield(bool blocked) {
#if defined(R360_FIBER_SWITCHING)
  if (g_rewinding) {
    // Resumed: the driver restored this fiber's state and rewound into here.
    g_rewinding = false;
    r360_asyncify_stop_rewind();
    if (g_force_fail) {
      g_force_fail = false;
      return false;
    }
    return true;
  }
  if (!g_enabled || g_in_interrupt || g_current >= g_fibers.size()) return false;
  uint32_t target = 0;
  if (!PickTarget(g_current, &target)) return false;
  Fiber& next = g_fibers[target];
  if (!EnsureFiberMemory(g_fibers[g_current], false) ||
      !EnsureFiberMemory(next, target != 0)) {
    return false;
  }
  SwitchTo(target, blocked ? kFiberBlocked : kFiberReady, blocked ? 1u : 2u);
#if defined(R360_NATIVE)
  return GuestFiberYield(blocked);  // resumed: re-enter as a rewind would
#endif
  return false;  // unwinding; the value is not observed
#else
  (void)blocked;
  return false;
#endif
}

bool GuestInterruptActive() { return g_in_interrupt; }

// Scheduler state for diagnostics (r360_jit_diag).
void GuestFiberDiagnostic(char* out, size_t size) {
  uint32_t ready = 0, blocked = 0;
  for (const auto& f : g_fibers) {
    if (f.state == kFiberReady) ++ready;
    if (f.state == kFiberBlocked) ++blocked;
  }
  int n = std::snprintf(out, size, "fibers=%u current=%u ready=%u blocked=%u clock_ms=%llu |",
                        uint32_t(g_fibers.size()), g_current, ready, blocked,
                        (unsigned long long)(GuestClockNanoseconds() / 1000000ull));
  // Per fiber: state, last kernel call (module<<16|ordinal), wake deadline,
  // guest PC when it left.
  for (size_t i = 0; i < g_fibers.size() && n > 0 && size_t(n) < size; ++i) {
    const Fiber& f = g_fibers[i];
    // Kernel wait record: object, reason, caller.
    n += std::snprintf(out + n, size - size_t(n), " %u:kt=%08x:%u/%llu/obj=%08x/r=%u/lr=%08x", uint32_t(i),
                       r360_guest_thread_kthread(f.thread),
                       uint32_t(f.state), (unsigned long long)(f.wake_ns / 1000000ull),
                       r360_kernel_thread_wait(f.thread, 1), r360_kernel_thread_wait(f.thread, 4),
                       r360_kernel_thread_wait(f.thread, 5));
  }
}

// Xenia blocks a sleeping or timed-waiting XThread on a host wait until its
// deadline; here the fiber blocks with a guest-clock deadline and another
// fiber runs. Returns true when resumed (the caller re-checks its condition),
// false when no other fiber can run now (the caller idles: GuestFiberIdle).
bool GuestFiberSleepUntil(uint64_t deadline_ns) {
#if defined(R360_FIBER_SWITCHING)
  if (g_rewinding) {
    g_rewinding = false;
    r360_asyncify_stop_rewind();
    if (g_force_fail) {
      g_force_fail = false;
      return false;
    }
    if (g_current < g_fibers.size()) g_fibers[g_current].wake_ns = 0;
    return true;
  }
  if (!g_enabled || g_in_interrupt || g_current >= g_fibers.size()) return false;
  g_fibers[g_current].wake_ns = deadline_ns;
  uint32_t target = 0;
  if (!PickTarget(g_current, &target) || !EnsureFiberMemory(g_fibers[g_current], false) ||
      !EnsureFiberMemory(g_fibers[target], target != 0)) {
    g_fibers[g_current].wake_ns = 0;
    return false;
  }
  SwitchTo(target, kFiberBlocked, 1u);
#if defined(R360_NATIVE)
  return GuestFiberSleepUntil(deadline_ns);  // resumed
#endif
  return false;  // unwinding; the value is not observed
#else
  (void)deadline_ns;
  return false;
#endif
}

// Whether to spend the next `ns` in the browser driver: the run is sliced and
// the guest clock is the host's. If true the caller must call SwitchTo itself
// and return. The switch may not be made in here: Asyncify instruments a
// function that only calls SwitchTo, and its result is then 0 while unwinding,
// so the caller (not instrumented: it calls stop_rewind) would carry on.
// False for waits not worth two stack switches.
bool HostWaitsForGuest(uint64_t ns) {
#if defined(R360_FIBER_SWITCHING) && !defined(R360_NATIVE)
  constexpr uint64_t kMinHostWaitNs = 250000ull;
  if (ns < kMinHostWaitNs || !g_host_slice_deadline_ms || GuestClockIsDeterministic() ||
      !EnsureFiberMemory(g_fibers[g_current], false)) {
    return false;
  }
  g_host_yield = true;
  g_host_idle_us = uint32_t(ns / 1000u);
  ++g_host_yields;
  return true;
#else
  (void)ns;
  return false;
#endif
}

// Nothing else can run before `deadline_ns`: the CPU idles. The guest clock
// moves on (deterministic clock: skipped ahead; host clock: waited out) in
// steps no longer than a vblank period, delivering the interrupts that fall
// in between (their handlers may wake a thread). Returns false if idling is
// not possible here.
// Guest time spent idle (nothing runnable): the emulator was ahead of the
// guest's real-time needs (render360-perf-overlay.mjs headroom).
uint64_t g_idle_ns = 0;
bool GuestFiberIdle(uint64_t deadline_ns) {
#if defined(R360_FIBER_SWITCHING)
  if (g_rewinding) {
    // Resumed: after the host waited (below), or after a switch that the
    // interrupt delivery made.
    g_rewinding = false;
    g_force_fail = false;
    r360_asyncify_stop_rewind();
    if (g_idle_from_ns) {
      const uint64_t resumed = GuestClockNanoseconds();
      if (resumed > g_idle_from_ns) g_idle_ns += resumed - g_idle_from_ns;
      g_idle_from_ns = 0;
      DeliverGuestInterruptsNow();
    }
    return true;
  }
#endif
  if (!g_enabled || g_in_interrupt) return false;
  const uint64_t now = GuestClockNanoseconds();
  if (now >= deadline_ns) return true;
  uint64_t until = deadline_ns;
  // Another sleeper may be due earlier.
  for (const auto& fiber : g_fibers) {
    if (fiber.state == kFiberBlocked && fiber.wake_ns && fiber.wake_ns < until) until = fiber.wake_ns;
  }
  const uint64_t interrupt = GuestNextInterruptNs();
  if (interrupt <= now) {
    DeliverGuestInterruptsNow();
    return true;
  }
  if (interrupt < until) until = interrupt;
  constexpr uint64_t kMaxIdleStepNs = 4000000ull;  // 4 ms
  if (until > now + kMaxIdleStepNs) until = now + kMaxIdleStepNs;
  if (until <= now) return true;
  // In the page, the wait is the page's: it can paint, or rest.
  if (HostWaitsForGuest(until - now)) {
    g_idle_from_ns = now;
    SwitchTo(g_current, kFiberReady, 4u);
    return true;  // unwinding; the value is not observed
  }
  if (!GuestClockIdleUntil(until)) return false;
  g_idle_ns += until - now;
  DeliverGuestInterruptsNow();
  return true;
}

// Verbose runtime tracing from an instruction count on (r360_trace_verbose_from):
// checked here because a stuck guest may never return to the host to turn it on.
uint64_t g_trace_from_instructions = 0;

constexpr uint32_t kSpinPollsBeforeIdle = 4;
constexpr uint64_t kMaxSpinIdleNs = 1000000ull;
void GuestSpinHint() { g_spin_hint = 1; }
uint32_t GuestSpinHintFlagAddress() { return uint32_t(reinterpret_cast<uintptr_t>(&g_spin_hint)); }

void GuestFiberHostYieldIfDue() {
  if (g_trace_from_instructions && HIRTotalInstructions() >= g_trace_from_instructions) {
    g_trace_from_instructions = 0;
    g_r360_verbose_trace = true;
  }
#if defined(R360_FIBER_SWITCHING)
  if (g_rewinding) {
    // Resumed after the page got its turn.
    g_rewinding = false;
    g_force_fail = false;
    r360_asyncify_stop_rewind();
    return;
  }
  if (g_enabled && !g_in_interrupt && g_fibers.size() > 1 &&
      g_current < g_fibers.size() &&
      HIRTotalInstructions() - g_quantum_start >= kPreemptQuantum) {
    g_quantum_start = HIRTotalInstructions();
    uint32_t target = 0;
    if (PickTarget(g_current, &target, true) &&
        EnsureFiberMemory(g_fibers[g_current], false) &&
        EnsureFiberMemory(g_fibers[target], target != 0)) {
      ++g_preemptions;
      SwitchTo(target, kFiberReady, 3u);
#if defined(R360_NATIVE)
      GuestFiberHostYieldIfDue();  // resumed
#endif
      return;
    }
  }
  if (g_spin_hint) {
    g_spin_hint = 0;
    if (g_spin_yield && g_enabled && !g_in_interrupt && g_current < g_fibers.size()) {
      uint32_t target = 0;
      if (g_fibers.size() > 1 && PickTarget(g_current, &target) &&
          EnsureFiberMemory(g_fibers[g_current], false) &&
          EnsureFiberMemory(g_fibers[target], target != 0)) {
        g_spin_streak = 0;
        ++g_spin_yields;
        SwitchTo(target, kFiberReady, 2u);
#if defined(R360_NATIVE)
        GuestFiberHostYieldIfDue();  // resumed
#endif
        return;
      }
      // Every other thread is blocked. The first few times just poll (the GPU
      // makes progress at polls), then let time pass up to the next event.
      if (++g_spin_streak > kSpinPollsBeforeIdle) {
        const uint64_t now = GuestClockNanoseconds();
        uint64_t until = now + kMaxSpinIdleNs;
        const uint64_t interrupt = GuestNextInterruptNs();
        if (interrupt < until) until = interrupt;
        for (const auto& fiber : g_fibers) {
          if (fiber.state == kFiberBlocked && fiber.wake_ns && fiber.wake_ns < until) until = fiber.wake_ns;
        }
        if (until > now) {
          g_idle_ns += until - now;
          // In the page, the wait is the page's: it can paint, or rest.
          if (HostWaitsForGuest(until - now)) {
            SwitchTo(g_current, kFiberReady, 4u);
            return;
          }
          GuestClockIdleUntil(until);
        }
      }
    }
  } else {
    g_spin_streak = 0;
  }
  R360_VERBOSE_TRACE("R360_HOST_YIELD_CHECK fiber=%u interrupt=%u deadline=%llu now=%llu\n",
                     g_current, g_in_interrupt ? 1u : 0u,
                     (unsigned long long)g_host_slice_deadline_ms, (unsigned long long)HostMillis());
  if (!g_enabled || g_in_interrupt || !g_host_slice_deadline_ms ||
      g_current >= g_fibers.size() || HostMillis() < g_host_slice_deadline_ms) {
    return;
  }
  if (!EnsureFiberMemory(g_fibers[g_current], false)) return;
  g_host_yield = true;
  ++g_host_yields;
  SwitchTo(g_current, kFiberReady, 4u);
#if defined(R360_NATIVE)
  GuestFiberHostYieldIfDue();  // resumed after the host's turn
#endif
#endif
}

// The kernel needs file bytes that the host can only read asynchronously (a
// File in the page). Unwinds to the host, which reads them and answers with
// r360_fiber_complete_host_io, and resumes here: true when the bytes are there
// now, false when they cannot be had (or the host has no asynchronous reads,
// where the caller stops at its would-block boundary as before).
bool GuestFiberHostIoWait() {
#if defined(__wasm__)
  if (g_rewinding) {
    g_rewinding = false;
    g_force_fail = false;
    r360_asyncify_stop_rewind();
    const bool ready = g_host_io_ready;
    g_host_io_ready = false;
    return ready;
  }
  if (!g_enabled || !g_host_io_enabled || g_in_interrupt || g_current >= g_fibers.size() ||
      !EnsureFiberMemory(g_fibers[g_current], false)) {
    return false;
  }
  g_host_io_pending = true;
  g_host_io_ready = false;
  ++g_host_io_waits;
  SwitchTo(g_current, kFiberReady, 4u);
#endif
  return false;  // unwinding; the value is not observed
}

bool RunGuestInterrupt(uint32_t address, uint32_t r3, uint32_t r4,
                       uint32_t stack_top, uint32_t pcr) {
#if defined(R360_FIBER_SWITCHING)
  if (!g_enabled || g_in_interrupt || g_pristine_locals.size() != LocalsSize() ||
      !address || !stack_top) {
    return false;
  }
  g_in_interrupt = true;
  std::vector<uint8_t> interrupted(__start_r360_fiber, __stop_r360_fiber);
  std::memcpy(__start_r360_fiber, g_pristine_locals.data(), g_pristine_locals.size());
  ResetHIRCorrectnessInitialState();
  ClearHIRCorrectnessInitialRegisterStrings();
  SetHIRCorrectnessInitialGPR(1, stack_top);
  SetHIRCorrectnessInitialGPR(3, r3);
  SetHIRCorrectnessInitialGPR(4, r4);
  SetHIRCorrectnessInitialGPR(13, pcr);
  SetHIRCorrectnessInitialLR(kThreadReturnSentinel);
  bool ok = false;
  if (r360_ppc_probe_page_sparse_code(address)) {
    ok = r360_ppc_probe_translate_scanned_at(address) != 0 &&
         r360_ppc_probe_correctness_status() == 3u;
  }
  std::memcpy(__start_r360_fiber, interrupted.data(), interrupted.size());
  g_in_interrupt = false;
  return ok;
#else
  (void)address; (void)r3; (void)r4; (void)stack_top; (void)pcr;
  return false;
#endif
}

}  // namespace render360::xenia_web

namespace rx = render360::xenia_web;

extern "C" {

// enable=1 starts fiber scheduling for a title run (the caller is about to
// enter the primary thread); enable=0 ends it and frees fiber memory.
uint32_t r360_fiber_reset(uint32_t enable) {
  rx::ReleaseFibers();
  rx::g_current = 0;
  rx::g_target = 0;
  rx::g_switch_pending = false;
  rx::g_rewinding = false;
  rx::g_force_fail = false;
  rx::g_progress = 0;
  rx::g_switches = 0;
  rx::g_stack_low = 0;
  rx::g_host_slice_deadline_ms = 0;
  rx::g_host_yield = false;
  rx::g_host_yields = 0;
  rx::g_host_idle_us = 0;
  rx::g_spin_hint = rx::g_spin_streak = rx::g_spin_yields = 0;
  rx::g_host_io_enabled = false;
  rx::g_host_io_pending = false;
  rx::g_host_io_ready = false;
  rx::g_host_io_waits = 0;
  rx::g_threads_started = 0;
  rx::g_quantum_start = rx::g_run_start = rx::HIRTotalInstructions();
  rx::g_preemptions = 0;
  rx::g_enabled = enable != 0;
  if (!rx::g_enabled) return 0;
#if defined(R360_FIBER_SWITCHING)
  rx::g_pristine_locals.assign(__start_r360_fiber, __stop_r360_fiber);
#endif
  rx::Fiber primary;
  primary.thread = r360_guest_thread_current();
  primary.state = rx::kFiberRunning;
  rx::g_fibers.push_back(std::move(primary));
  return uint32_t(rx::LocalsSize());
}

uint32_t r360_fiber_current() { return rx::g_current; }
uint32_t r360_fiber_count() { return uint32_t(rx::g_fibers.size()); }
uint32_t r360_fiber_switches() { return rx::g_switches; }
uint32_t r360_fiber_switch_pending() { return rx::g_switch_pending ? 1u : 0u; }
// Browser time slice: the running guest thread unwinds to the driver after
// `milliseconds` of host time (0 disables slicing).
uint32_t r360_fiber_set_host_slice(uint32_t milliseconds) {
  rx::g_host_slice_deadline_ms = milliseconds ? rx::HostMillis() + milliseconds : 0;
  return milliseconds;
}
__attribute__((used, export_name("r360_trace_verbose_from")))
uint32_t r360_trace_verbose_from(uint32_t millions) {
  rx::g_trace_from_instructions = uint64_t(millions) * 1000000ull;
  return millions;
}
// 1 when the last unwind was a host time-slice yield (consumed by this call).
uint32_t r360_fiber_take_host_yield() {
  const bool yielded = rx::g_host_yield;
  rx::g_host_yield = false;
  return yielded ? 1u : 0u;
}
uint32_t r360_fiber_host_yields() { return rx::g_host_yields; }
// Microseconds the guest has nothing to do for (consumed by this call; 0: it
// left only because its time slice was over).
__attribute__((used, export_name("r360_fiber_take_idle_us")))
uint32_t r360_fiber_take_idle_us() {
  const uint32_t us = rx::g_host_idle_us;
  rx::g_host_idle_us = 0;
  return us;
}
// Honour db16cyc spin hints (default 1; 0 for comparing runs).
__attribute__((used, export_name("r360_fiber_set_spin_yield")))
uint32_t r360_fiber_set_spin_yield(uint32_t on) { return rx::g_spin_yield = on != 0; }
__attribute__((used, export_name("r360_fiber_spin_yields")))
uint32_t r360_fiber_spin_yields() { return rx::g_spin_yields; }
// The driver can read files for the guest asynchronously (GuestFiberHostIoWait).
uint32_t r360_fiber_set_host_io(uint32_t enable) {
  rx::g_host_io_enabled = enable != 0;
  return enable;
}
// 1 when the last unwind waits for the file bytes r360_vfs_host_io_* name
// (consumed by this call); answer with r360_fiber_complete_host_io.
uint32_t r360_fiber_take_host_io() {
  const bool pending = rx::g_host_io_pending;
  rx::g_host_io_pending = false;
  return pending ? 1u : 0u;
}
uint32_t r360_fiber_complete_host_io(uint32_t ready) {
  rx::g_host_io_ready = ready != 0;
  return ready;
}
uint32_t r360_fiber_host_io_waits() { return rx::g_host_io_waits; }
uint32_t r360_fiber_threads_started() { return rx::g_threads_started; }
uint32_t r360_fiber_preemptions() { return rx::g_preemptions; }
__attribute__((used, export_name("r360_fiber_idle_ms")))
double r360_fiber_idle_ms() { return double(rx::g_idle_ns) / 1e6; }
// Guest JIT frames (hir_wasm_jit.cpp) save their locals in the current
// fiber's Asyncify buffer like Binaryen-instrumented functions: pushed on
// unwind (after their callees), popped on rewind (before them).
__attribute__((used, export_name("r360_jit_h_spill_alloc")))
uint32_t r360_jit_h_spill_alloc(uint32_t bytes) {
  if (rx::g_current >= rx::g_fibers.size() || !rx::g_fibers[rx::g_current].asyncify) abort();
  auto* header = reinterpret_cast<uint32_t*>(rx::g_fibers[rx::g_current].asyncify);
  const uint32_t at = header[0];
  if (uint64_t(at) + bytes > header[1]) abort();
  header[0] = at + bytes;
  return at;
}
__attribute__((used, export_name("r360_jit_h_spill_pop")))
uint32_t r360_jit_h_spill_pop(uint32_t bytes) {
  if (rx::g_current >= rx::g_fibers.size() || !rx::g_fibers[rx::g_current].asyncify) abort();
  auto* header = reinterpret_cast<uint32_t*>(rx::g_fibers[rx::g_current].asyncify);
  header[0] -= bytes;
  return header[0];
}
uint32_t r360_fiber_leave(uint32_t index, uint32_t field) {
  if (index >= rx::g_fibers.size()) return 0;
  if (field >= 2 && field < 7) return rx::g_fibers[index].leave_counts[field - 2];
  if (field == 7) return rx::g_fibers[index].leave_pc;
  return field ? rx::g_fibers[index].leave_call : rx::g_fibers[index].leave_kind;
}
uint32_t r360_fiber_resumes(uint32_t index) {
  return index < rx::g_fibers.size() ? rx::g_fibers[index].resumes : 0u;
}
// Millions of HIR instructions the fiber has run (excluding its current run).
uint32_t r360_fiber_instructions_millions(uint32_t index) {
  return index < rx::g_fibers.size() ? uint32_t(rx::g_fibers[index].instructions / 1000000ull) : 0u;
}
uint32_t r360_fiber_thread(uint32_t index) {
  return index < rx::g_fibers.size() ? rx::g_fibers[index].thread : 0u;
}
uint32_t r360_fiber_state(uint32_t index) {
  return index < rx::g_fibers.size() ? uint32_t(rx::g_fibers[index].state) : 0xFFFFFFFFu;
}

// Applies the pending switch after the driver stopped the unwind. Returns 1
// when the target starts fresh (call r360_fiber_entry), 2 when it must be
// rewound (asyncify_start_rewind(r360_fiber_asyncify_data()) and re-enter its
// root), 0 when nothing is pending.
uint32_t r360_fiber_prepare() {
  if (!rx::g_switch_pending || rx::g_target >= rx::g_fibers.size()) return 0;
  rx::g_switch_pending = false;
  // A host time-slice yield resumes the same fiber: its preemption quantum
  // keeps running (otherwise browser slices shorter than the quantum would
  // stop it from ever being preempted).
  const bool same_fiber = rx::g_current == rx::g_target;
  rx::g_current = rx::g_target;
  rx::Fiber& fiber = rx::g_fibers[rx::g_current];
  const bool fresh = fiber.state == rx::kFiberNew;
  rx::RestoreLocals(fiber);
  if (fiber.thread) r360_guest_thread_set_current(fiber.thread);
  rx::g_stack_low = fiber.c_stack ? reinterpret_cast<uintptr_t>(fiber.c_stack) : 0;
  fiber.state = rx::kFiberRunning;
  ++fiber.resumes;
  rx::g_run_start = rx::HIRTotalInstructions();
  if (!same_fiber) rx::g_quantum_start = rx::g_run_start;
  rx::g_rewinding = !fresh;
  return fresh ? 1u : 2u;
}

// Stack pointer the driver installs (_emscripten_stack_restore) before it
// enters the current fiber.
uint32_t r360_fiber_stack_pointer() {
  if (rx::g_current >= rx::g_fibers.size()) return 0;
  const rx::Fiber& fiber = rx::g_fibers[rx::g_current];
  if (!rx::g_rewinding && fiber.c_stack) {
    return uint32_t(reinterpret_cast<uintptr_t>(fiber.c_stack) + rx::kFiberCStackBytes) & ~15u;
  }
  return uint32_t(fiber.sp);
}

uint32_t r360_fiber_asyncify_data() {
  if (rx::g_current >= rx::g_fibers.size()) return 0;
  return uint32_t(reinterpret_cast<uintptr_t>(rx::g_fibers[rx::g_current].asyncify));
}

// Root of a title-created guest thread: runs its entry function through the
// same scanned-translation path as the title entry. When the thread finishes
// the next fiber is queued; a thread that stopped on a blocker ends the run.
uint32_t r360_fiber_entry() {
  if (rx::g_current == 0 || rx::g_current >= rx::g_fibers.size()) return 0;
  const uint32_t handle = rx::g_fibers[rx::g_current].thread;
  const uint32_t entry = r360_guest_thread_entry(handle);
  ++rx::g_threads_started;
  std::fprintf(stderr, "R360_FIBER_START fiber=%u thread=0x%08X entry=0x%08X minstr=%llu\n", rx::g_current,
               handle, entry, static_cast<unsigned long long>(rx::HIRTotalInstructions() / 1000000ull));
  rx::ResetHIRCorrectnessInitialState();
  rx::ClearHIRCorrectnessInitialRegisterStrings();
  rx::SetHIRCorrectnessInitialGPR(1, r360_guest_thread_stack_top(handle));
  rx::SetHIRCorrectnessInitialGPR(3, r360_guest_thread_context(handle));
  rx::SetHIRCorrectnessInitialGPR(4, r360_guest_thread_arg1(handle));
  rx::SetHIRCorrectnessInitialGPR(13, r360_guest_thread_pcr(handle));
  rx::SetHIRCorrectnessInitialLR(rx::kThreadReturnSentinel);
  uint32_t hir = 0;
  if (r360_ppc_probe_page_sparse_code(entry)) {
    hir = r360_ppc_probe_translate_scanned_at(entry);
  }
  rx::Fiber& fiber = rx::g_fibers[rx::g_current];
  // Status 3: the entry returned to the sentinel (the thread exited).
  const bool returned = hir && r360_ppc_probe_correctness_status() == 3u;
  const bool exited = rx::FinishGuestThreadFiber(
      handle, returned, uint32_t(rx::GetHIRCorrectnessLastGPR(3)));
  if (!exited) {
    // Stopped on a blocker: end the run.
    std::fprintf(stderr, "R360_FIBER_STOP fiber=%u thread=0x%08X hir=%u status=%u returned=%u\n",
                 rx::g_current, handle, hir, r360_ppc_probe_correctness_status(), returned ? 1u : 0u);
    return hir ? hir : 1u;
  }
  fiber.state = rx::kFiberDone;
  rx::GuestFiberNoteProgress();
  uint32_t target = 0;
  if (!rx::PickTarget(rx::g_current, &target)) {
    // Nothing else can run: resume the primary thread so its pending wait
    // reports the deadlock through the normal would-block path.
    target = 0;
    rx::g_force_fail = rx::g_fibers[0].state == rx::kFiberBlocked ||
                       rx::g_fibers[0].state == rx::kFiberReady;
    if (!rx::g_force_fail) {
      std::fprintf(stderr, "R360_FIBER_STOP no-target fiber=%u primary_state=%u\n", rx::g_current,
                   uint32_t(rx::g_fibers[0].state));
      return hir ? hir : 1u;
    }
  }
  // A thread that exits can hand over to one that never ran: like every other
  // switch, this one needs the target's stack and Asyncify buffer.
  if (!rx::EnsureFiberMemory(rx::g_fibers[target], target != 0)) {
    std::fprintf(stderr, "R360_FIBER_STOP no-memory fiber=%u target=%u\n", rx::g_current, target);
    return hir ? hir : 1u;
  }
  rx::g_target = target;
  rx::g_switch_pending = true;
  ++rx::g_switches;
  return hir ? hir : 1u;
}

#if defined(R360_NATIVE)
// Native equivalent of runWithGuestFibers (render360-guest-fibers.mjs): runs
// `primary` (enters the title's primary thread) with guest-thread scheduling
// and returns its result, or the root result of the title thread the run
// ended on. slice_ms > 0 calls on_slice about every slice_ms of host time on
// the running guest thread (frames, input, telemetry); a nonzero return stops
// the run (*stopped = 1). Threads of a stopped run are abandoned, so the host
// should end the process before booting another title.
uint32_t r360_native_run_with_fibers(uint32_t (*primary)(void*), void* user, uint32_t slice_ms,
                                     uint32_t (*on_slice)(void*), void* slice_user,
                                     uint32_t* stopped) {
  r360_fiber_reset(1);
  uint64_t generation;
  {
    std::lock_guard<std::mutex> lock(rx::g_native_mutex);
    generation = ++rx::g_native_generation;
    rx::g_native_baton = 0;
    rx::g_native_run_done = false;
    rx::g_native_run_result = 0;
    rx::g_native_run_stopped = 0;
  }
  rx::g_native_slice_ms = on_slice ? slice_ms : 0;
  rx::g_native_on_slice = on_slice;
  rx::g_native_slice_user = slice_user;
  r360_fiber_set_host_slice(rx::g_native_slice_ms);
  auto* start = new rx::NativeThreadStart{0, generation, primary, user};
  if (!rx::NativeSpawn(start, rx::NativePrimaryThreadMain)) {
    delete start;
    r360_fiber_reset(0);
    if (stopped) *stopped = 2;
    return 0;
  }
  uint32_t result;
  {
    std::unique_lock<std::mutex> lock(rx::g_native_mutex);
    rx::g_native_cv.wait(lock, [] { return rx::g_native_run_done; });
    result = rx::g_native_run_result;
    if (stopped) *stopped = rx::g_native_run_stopped;
  }
  r360_fiber_set_host_slice(0);
  rx::g_native_on_slice = nullptr;
  // Fiber bookkeeping stays readable (r360_fiber_*) until the next reset.
  return result;
}
uint32_t r360_native_fiber_finish() { return r360_fiber_reset(0); }
#endif

}  // extern "C"
