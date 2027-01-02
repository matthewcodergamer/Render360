#!/usr/bin/env python3
"""longjmp support for the HIR executor overlay (applied after the hot-path overlay).

Guest calls run as nested host calls. The CRT's longjmp restores r1 and LR and
returns with `blr` into the function that called setjmp, several frames up.
Treating that as a normal call left longjmp's host frame alive: after the
resumed code returned, execution fell off the end of longjmp (Limbo's image
loader, libjpeg's error_exit, on its first boot logo).

A `blr` that is not the expected return *and* whose r1 is above the r1 this
frame was called with is a non-local return. The host frames unwind to the one
whose r1 matches (the setjmp caller), and the resume address runs there in
place of that function, so no host stack is left behind.
"""
from pathlib import Path

path = Path(__file__).resolve().parent / 'build/xenia-web-overlay/render360/hir_correctness_executor_vmx.cpp'
s = path.read_text()
marker = 'R360_NONLOCAL_RETURN_OVERLAY'


def replace(old, new, count, label):
    global s
    if s.count(old) != count:
        raise SystemExit(f'prepare-hir-nonlocal-return-overlay: {label}: expected {count}, found {s.count(old)}')
    s = s.replace(old, new)


if marker not in s:
    # Return addresses are tracked per guest frame. 64 frames was not enough
    # (Limbo's physics callbacks go deeper): past the limit every `blr` looked
    # like a jump, and the code after each call ran twice.
    replace('constexpr uint32_t kR360MaxGuestCallDepth = 64;\n',
            'constexpr uint32_t kR360MaxGuestCallDepth = 1024;\n', 1, 'depth')
    replace('    g_expected_guest_return_valid{};\n',
            '    g_expected_guest_return_valid{};\n'
            '// ' + marker + ': r1 of the caller when each frame was called, and the\n'
            '// non-local return being unwound (prepare-hir-nonlocal-return-overlay.py).\n'
            'R360_FIBER_LOCAL std::array<uint32_t, kR360MaxGuestCallDepth> g_frame_call_r1{};\n'
            'R360_FIBER_LOCAL bool g_nonlocal_pending = false;\n'
            'R360_FIBER_LOCAL uint32_t g_nonlocal_depth = 0;\n'
            'R360_FIBER_LOCAL uint32_t g_nonlocal_target = 0;\n', 1, 'state')

    replace('  g_expected_guest_return_valid[g_execution_depth] = valid;\n',
            '  g_expected_guest_return_valid[g_execution_depth] = valid;\n'
            '  g_frame_call_r1[g_execution_depth] =\n'
            '      g_active_context ? uint32_t(g_active_context->r[1]) : 0u;\n', 1, 'call r1')

    # Called after every callee returns. 0: carry on; 1: this frame is over;
    # -1: the resume target could not run.
    replace('bool ExecuteIndirect(uint64_t target, uint32_t flags, bool* reached_return,\n',
            'int R360FinishNonLocalReturn() {\n'
            '  if (!g_nonlocal_pending) return 0;\n'
            '  if (g_execution_depth > g_nonlocal_depth) return 1;  // still unwinding\n'
            '  g_nonlocal_pending = false;\n'
            '  // The setjmp caller: its remainder replaces it (a tail call).\n'
            '  return ResolveAddressCallWithNestedFailure(g_nonlocal_target,\n'
            '                                             xe::cpu::hir::CALL_TAIL)\n'
            '             ? 1\n'
            '             : -1;\n'
            '}\n\n'
            '// True when a `blr` that is not this frame\'s return is a longjmp.\n'
            'bool R360BeginNonLocalReturn(uint32_t target) {\n'
            '  if (g_execution_depth < 2 || g_execution_depth > kR360MaxGuestCallDepth ||\n'
            '      !g_active_context) {\n'
            '    return false;\n'
            '  }\n'
            '  const uint32_t r1 = uint32_t(g_active_context->r[1]);\n'
            '  const uint32_t frame = g_execution_depth - 1u;\n'
            '  if (!target || r1 <= g_frame_call_r1[frame]) return false;\n'
            '  // The shallowest frame that made its call with this r1.\n'
            '  for (uint32_t depth = 1; depth <= frame; ++depth) {\n'
            '    if (g_frame_call_r1[depth] != r1) continue;\n'
            '    g_nonlocal_pending = true;\n'
            '    g_nonlocal_depth = depth;\n'
            '    g_nonlocal_target = target;\n'
            '    return true;\n'
            '  }\n'
            '  return false;\n'
            '}\n\n'
            'bool ExecuteIndirect(uint64_t target, uint32_t flags, bool* reached_return,\n', 1, 'helpers')

    replace('        (have_expected && guest_target == expected_target)) {\n'
            '      *reached_return = true;\n'
            '      *block_terminated = true;\n'
            '      return true;\n'
            '    }\n'
            '  }\n',
            '        (have_expected && guest_target == expected_target)) {\n'
            '      *reached_return = true;\n'
            '      *block_terminated = true;\n'
            '      return true;\n'
            '    }\n'
            '    if (have_expected && R360BeginNonLocalReturn(guest_target)) {\n'
            '      *reached_return = true;\n'
            '      *block_terminated = true;\n'
            '      return true;\n'
            '    }\n'
            '  }\n', 1, 'detect')

    replace('  if (!ResolveAddressCallWithNestedFailure(static_cast<uint32_t>(target), flags)) {\n'
            '    return false;\n'
            '  }\n'
            '  if (flags & xe::cpu::hir::CALL_TAIL) {\n',
            '  if (!ResolveAddressCallWithNestedFailure(static_cast<uint32_t>(target), flags)) {\n'
            '    return false;\n'
            '  }\n'
            '  if (const int unwound = R360FinishNonLocalReturn()) {\n'
            '    if (unwound < 0) return false;\n'
            '    *reached_return = true;\n'
            '    *block_terminated = true;\n'
            '    return true;\n'
            '  }\n'
            '  if (flags & xe::cpu::hir::CALL_TAIL) {\n', 1, 'indirect')

    # Direct calls in the interpreter.
    lines = s.split('\n')
    out = []
    sites = 0
    for line in lines:
        out.append(line)
        if line.strip() == 'supported = call_resolved;':
            pad = line[:len(line) - len(line.lstrip())]
            sites += 1
            out += [pad + 'if (supported) {',
                    pad + '  if (const int unwound = R360FinishNonLocalReturn()) {',
                    pad + '    supported = unwound > 0;',
                    pad + '    reached_return = block_terminated = unwound > 0;',
                    pad + '    break;',
                    pad + '  }',
                    pad + '}']
    if sites != 4:
        raise SystemExit(f'prepare-hir-nonlocal-return-overlay: direct calls: expected 4, found {sites}')
    s = '\n'.join(out)
    path.write_text(s)
