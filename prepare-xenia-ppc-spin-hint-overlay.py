#!/usr/bin/env python3
"""Generate the Xenia ppc_emit_alu overlay: keep the db16cyc spin hint.

`or r31,r31,r31` (db16cyc) tells the console's core that this hardware thread
is only waiting, so its other thread can have the core. The Xbox 360 D3D
library runs it in every wait for the GPU, as do most titles' own spin locks.
Xenia drops it: there each guest thread has its own host thread. Render360
runs all guest threads on one, where a spinning thread uses the time of the
thread it waits for (Banjo-Tooie's loader got half of the CPU).

The hint travels as a CACHE_CONTROL with its own type (kSpinHintCacheControl,
guest_fibers.h): that opcode is volatile, so the optimization passes keep it.
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / "upstream" / "xenia" / "src/xenia/cpu/ppc/ppc_emit_alu.cc"
DEST = ROOT / "build" / "xenia-web-overlay" / "xenia/cpu/ppc/ppc_emit_alu.cc"

if not SOURCE.exists():
    raise SystemExit("Run ./fetch-xenia.sh first; upstream ppc_emit_alu.cc is missing")
text = SOURCE.read_text(errors="strict")
anchor = """  if (i.X.RT == i.X.RB && i.X.RT == i.X.RA && !i.X.Rc) {
    // Sometimes used as no-op.
    f.Nop();
    return 0;
  }
"""
if text.count(anchor) != 1:
    raise SystemExit("PPC spin hint overlay: orx no-op anchor changed")
text = text.replace(anchor, """  if (i.X.RT == i.X.RB && i.X.RT == i.X.RA && !i.X.Rc) {
    if (i.X.RT == 31) {
      f.CacheControl(f.LoadConstantUint64(0), 0,
                     static_cast<CacheControlType>(0xDB16));
      return 0;
    }
    // Sometimes used as no-op.
    f.Nop();
    return 0;
  }
""")
DEST.parent.mkdir(parents=True, exist_ok=True)
DEST.write_text(text)
print(f"Generated PPC ALU overlay: {DEST}")
