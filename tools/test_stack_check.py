#!/usr/bin/env python3
"""Tests of the stack checks (OpenGP5 1.1) on made-up compiler output: platform/nds32/stack_check.py (control processor:
-fstack-usage files + the disassembly) and platform/dsp/build.py's stack_check (DSP: -fstack-usage + -fcallgraph-info).
No compilers needed.   python3 tools/test_stack_check.py"""
import subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "platform" / "dsp"))
import build as dsp                                       # platform/dsp/build.py


def nds32(su, dis):
    with tempfile.TemporaryDirectory() as d:
        for name, text in su.items(): (Path(d) / name).write_text(text)
        (Path(d) / "app.dis").write_text(dis)
        r = subprocess.run([sys.executable, str(ROOT / "platform/nds32/stack_check.py"), d], capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr


DIS = """
00010000 <main>:
   10000:	49 00 00 00 	jal 10100 <loop>
00010100 <loop>:
   10100:	49 00 00 00 	jal 10200 <draw.constprop.0>
00010200 <draw.constprop.0>:
   10200:	dd 9e       	ret5 $lp
00010300 <gp5_link_irq>:
   10300:	dd 21       	jral5 $r1
00010400 <on_block>:
   10400:	49 00 00 00 	jal 10500 <conv>
00010500 <conv>:
   10500:	dd 9e       	ret5 $lp
00010600 <SystickInterrupt>:
   10600:	dd 9e       	ret5 $lp
"""


def su(**sizes):
    return {"a.su": "".join(f"a.c:1:1:{f}\t{n}\t{'dynamic' if f == 'vla' else 'static'}\n" for f, n in sizes.items())}


def main():
    # fits: main > loop > draw (the .constprop name matched), link irq + on_block > conv, the tick
    rc, out = nds32(su(main=100, loop=200, **{"draw.constprop": 300}, gp5_link_irq=100, on_block=200, conv=500,
                       SystickInterrupt=50), DIS)
    assert rc == 0, out
    assert "worst case" in out and "main 600" in out and "callback 700" in out, out
    # one function over 1 KB
    rc, out = nds32(su(main=100, conv=1500), DIS)
    assert rc and "conv: 1500 bytes" in out, out
    # a variable-length array: refused
    rc, out = nds32(su(main=100, vla=64), DIS)
    assert rc and "dynamic" in out, out
    # each under 1 KB, the sum over 4 KB: main 3x1000, the link's chain 1,800 on top
    rc, out = nds32(su(main=1000, loop=1000, **{"draw.constprop": 1000}, gp5_link_irq=800, on_block=1000, conv=800), DIS)
    assert rc and "worst case needs" in out, out
    print("ok  control processor: per function, variable frames, the worst case, constprop names")

    # the flash driver's RAM code: ifcall within RAM passes; ex9.it or a call into the flash stops the build
    MAP = " .ramfunc       0x20004000      0x40 ./flash.o\n"
    RAM = "\n20004000 <cmd>:\n20004000:\tf9 3d       \tifcall9 20004030 <cmd+0x30>\n"
    def ram(extra):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "a.su").write_text("a.c:1:1:main\t100\tstatic\n")
            (Path(d) / "app.dis").write_text(DIS + RAM + extra); (Path(d) / "app.map").write_text(MAP)
            r = subprocess.run([sys.executable, str(ROOT / "platform/nds32/stack_check.py"), d], capture_output=True, text=True)
            return r.returncode, r.stdout + r.stderr
    rc, out = ram("")
    assert rc == 0 and "nothing in it reaches the flash" in out, out
    rc, out = ram("20004010:\tea 87       \tex9.it #135\t\t!sethi $r0,#0x40030\n")
    assert rc and "ex9.it" in out, out
    rc, out = ram("20004012:\t49 00 00 00 \tjal 10100 <loop>\n")
    assert rc and "jal 10100" in out, out
    print("ok  flash driver's RAM code: ex9 and calls into the flash refused")

    # DSP: the per-function limit and the deepest chain from the call graph
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        (d / "r.su").write_text("r.c:1:1:audio_poll\t900\tstatic\nr.c:2:1:fw_process\t600\tstatic\n")
        (d / "r.ci").write_text('graph: { title: "r.c"\n'
                                'node: { title: "audio_poll" label: "audio_poll\\nr.c:1:1\\n900 bytes (static)\\n0 dynamic objects" }\n'
                                'node: { title: "fw_process" label: "fw_process\\nr.c:2:1\\n600 bytes (static)\\n0 dynamic objects" }\n'
                                'edge: { sourcename: "audio_poll" targetname: "fw_process" label: "r.c:1:2" }\n}\n')
        depth, chain = dsp.chain_depth(d)
        assert depth == 1500 and chain == ["audio_poll", "fw_process"], (depth, chain)
        dsp.stack_check(d)                                # passes
        (d / "r.su").write_text("r.c:1:1:audio_poll\t900\tstatic\nr.c:2:1:fw_process\t1100\tstatic\n")
        try: dsp.stack_check(d); raise AssertionError("1,100 bytes passed")
        except SystemExit as e: assert "fw_process 1100" in str(e), e
    print("ok  DSP: per function and the deepest chain")
    print("ALL OK")


if __name__ == "__main__":
    main()
