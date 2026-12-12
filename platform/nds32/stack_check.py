#!/usr/bin/env python3
"""The control processor's stack check (OpenGP5 1.1), run by build.sh after linking.

The stack is 4 KB (start/app.ld), shared by the main loop and every interrupt (they nest: a line with a higher
priority interrupts one with a lower). A test reverb overflowed it at start-up and stopped. So the build stops when:
  - a function needs more than FUNC_MAX bytes (the compiler's own count, -fstack-usage; "dynamic" frames, from
    alloca or variable-length arrays, are refused too: their size is unknown), or
  - the worst case no longer fits: the deepest chain of calls from main(), plus the deepest chain of each interrupt
    handler (each may land on top of the others), plus what the interrupt entry saves (start/vectors.S) for each.
The chains come from the linked program's disassembly (direct calls and tail jumps). Calls through a pointer can't
be followed there; the one that matters is the firmware's on_block (the audio link's callback, run inside the link's
interrupt), so the deepest of the functions nothing calls directly is counted on top of that interrupt.

usage: stack_check.py <out dir with *.su and app.dis>
"""
import re, sys
from pathlib import Path

import os
FUNC_MAX = int(os.environ.get("GP5_STACK_FUNC_MAX_TEST", 1024))   # (tests only)
STRICT = os.environ.get("GP5_STACK_STRICT", "1") != "0"   # 0: a firmware written before 1.1, FUNC_MAX only warns
STACK = 4096
IRQ_ENTRY = 8 + 16 + 44 + 16 + 8 + 8 + 64     # vectors.S: r0-r1, r2-r5, r15..lp, loop regs, ipc/ipsw, align, fp regs
# The interrupt handlers (start/irq.c's table) and the priorities they run at: one chain per level can nest.
IRQS = {"SystickInterrupt": 0, "UART0_Interrupt": 2, "Timer2Interrupt": 1, "gp5_link_irq": 3, "gp5_usb_irq": 1,
        "gp5_bt_irq": 1, "gp5_ble_irq": 1}


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else ".")
    frame, bad, largest = {}, [], ("", 0)
    for su in out.glob("*.su"):
        for line in su.read_text().splitlines():
            where, size, kind = line.rsplit("\t", 2)
            fn, size = where.rsplit(":", 1)[-1], int(size)
            frame[fn] = max(frame.get(fn, 0), size)
            if size > largest[1]: largest = (fn, size)
            if size > FUNC_MAX or "dynamic" in kind: bad.append(f"{fn}: {size} bytes ({kind}) in {su.stem}.c")
    if bad:
        msg = (f"control-processor stack: these functions need more than {FUNC_MAX} bytes of the 4 KB stack (move big "
               "arrays to static memory):\n  " + "\n  ".join(bad))
        if STRICT: sys.exit(msg)
        print("warning: " + msg + "\n  (an error for firmwares written for platform 1.1 or later)")

    calls, cur, called = {}, None, set()
    for line in (out / "app.dis").read_text().splitlines():
        m = re.match(r"^[0-9a-f]+ <([^>]+)>:$", line)
        if m: cur = m.group(1); calls.setdefault(cur, set()); continue
        m = re.search(r"\s(?:jal|j|j8|jal\.\w+)\s+[0-9a-f]+ <([^>+]+)>", line)
        if m and cur and m.group(1) != cur:
            calls[cur].add(m.group(1)); called.add(m.group(1))

    def size(f):                      # the disassembly says "f.constprop.0" where -fstack-usage says "f.constprop"
        return frame.get(f, frame.get(re.sub(r"\.\d+$", "", f), 0))

    memo = {}
    def deep(f, path=()):
        if f in memo: return memo[f]
        if f in path: return (0, [f + " (recursion)"])
        best = (0, [])
        for g in calls.get(f, ()):
            r = deep(g, path + (f,))
            if r[0] > best[0]: best = r
        memo[f] = (size(f) + best[0], [f] + best[1])
        return memo[f]

    # callbacks: functions with a frame that nothing calls directly (on_block, fw_* hooks, handlers through tables)
    roots = [f for f in calls if f not in called and f not in IRQS and f not in ("main", "_start", "gp5_reset")]
    cb = max((deep(f) for f in roots), default=(0, []))
    m = deep("main")
    total, parts = m[0], [f"main {m[0]} ({' > '.join(m[1][:6])})"]
    levels = {}
    for h, lv in IRQS.items():
        if h in calls:
            d = deep(h)[0] + IRQ_ENTRY + (cb[0] if h == "gp5_link_irq" else 0)
            levels[lv] = max(levels.get(lv, 0), d)
    parts.append(f"the audio link's callback {cb[0]} ({' > '.join(cb[1][:4])}), in the interrupt at priority 3")
    for lv in sorted(levels):
        total += levels[lv]; parts.append(f"interrupts at priority {lv}: {levels[lv]}")
    if total > STACK:
        sys.exit(f"control-processor stack: the worst case needs {total} bytes, more than the {STACK}: " + "; ".join(parts))
    print(f"control-processor stack: every function within {FUNC_MAX} bytes (largest: {largest[0]}, {largest[1]}); "
          f"worst case {total} of {STACK} bytes: " + "; ".join(parts))


def ram_check(out):
    """The flash driver's code runs from RAM while the flash is busy (hal/flash.c): nothing in it may fetch from the
    flash. So no ex9.it (it executes an entry of a table that lives in the flash) and no jump or call to an address
    outside RAM (ifcall into RAM, as the linker's compaction sometimes makes, is fine)."""
    mp = out / "app.map"
    m = mp.exists() and re.search(r"^ \.ramfunc\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)", mp.read_text(), re.M)
    if not m: return
    lo, hi = int(m.group(1), 16), int(m.group(1), 16) + int(m.group(2), 16)
    bad = []
    for line in (out / "app.dis").read_text().splitlines():
        a = re.match(r"^\s*([0-9a-f]+):", line)
        if not a or not lo <= int(a.group(1), 16) < hi: continue
        if "ex9.it" in line: bad.append(line.strip())
        t = re.search(r"\s(?:j|jal|j8|ifcall9|ifcall|b\w*)\s+(?:\$\w+,\s*)*([0-9a-f]+) <", line)
        if t and not 0x20000000 <= int(t.group(1), 16) < 0x20100000: bad.append(line.strip())
    if bad:
        sys.exit("the flash driver's RAM code reaches into the flash (it would stop the processor during a write):\n  "
                 + "\n  ".join(bad))
    print(f"flash driver: {hi - lo} bytes of RAM code, nothing in it reaches the flash")


if __name__ == "__main__":
    main()
    ram_check(Path(sys.argv[1] if len(sys.argv) > 1 else "."))
