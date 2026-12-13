#!/usr/bin/env python3
"""
Build the from-scratch DSP "hello" firmware into an HTFW image.

  build.py <out_htfw> [--src hello.c|sniff.c]                  an image holding only section 0x63
  build.py <base_htfw> <out_htfw> [--src ...]                    base image with section 0x63 replaced
  build.py <out_raw> --gp50-raw --src responder.c --firmware passthrough    GP-50 emulator section

Section 0x63 (DSP region c = DSP flash 0x4000..0x10348) is:
  [0x400-byte header: ffffffff ffffffff "V106" 0x4400 + zeros; the DSP resident reads word 3 = where the
   vector table is]  [our image linked at 0x4400: vector table + code]  [0xFF padding to 0xc348 bytes]
The length is the stock section's (0xc348). No stock image is needed: the header is written here.
"""
import os, re, shutil, subprocess, sys, tempfile, struct
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import gp5tool

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
HTFW = ROOT / "tools" / "htfw.py"
SEC = "section_00_type_0x63.bin"
SEC_LEN = 0xC348
GP50_SEC_LEN = SEC_LEN     # the whole DSP program region; the stock GP-50 section is 0xB874
HDR_LEN = 0x400
VTOR = 0x4400
CFLAGS = ["-mcpu=cortex-m4", "-mthumb", "-mfloat-abi=hard", "-mfpu=fpv4-sp-d16", "-O2", "-ffreestanding",
          "-fno-math-errno", "-nostdlib", "-nostartfiles", "-ffunction-sections", "-fdata-sections",
          "-Wall", "-Wextra", "-Wdouble-promotion"]
PINNED = ROOT / "fw-build" / "arm" / "bin"          # release/setup-toolchain.sh; else arm-none-eabi-* from PATH
def tool(name): return str(PINNED / name) if (PINNED / name).exists() else name
LIBS = os.environ.get("GP5_DSP_OBJECTS", "").split() + ["-lgcc"]   # a firmware's prebuilt objects; the compiler's own
                                         # helpers (64-bit division, double maths); no C library


# The DSP's stack is 4 KB and its variables lie right below it, so an overflow changes them silently (a test
# reverb's did). No function may need more than STACK_MAX bytes of it (the compiler's own count, -fstack-usage); the build stops
# and names the function otherwise. "dynamic" frames (alloca, variable-length arrays) are refused too: their size is
# unknown. And the deepest chain of calls (the compiler's call graph, -fcallgraph-info) must leave STACK_SPARE bytes for
# the start-up code and the tick interrupt. OpenGP5 1.1.
STACK_MAX, STACK_SIZE, STACK_SPARE = 1024, 4096, 512
def chain_depth(d):
    """the deepest chain of calls the compiler can see, in bytes, and the chain"""
    frame, calls = {}, {}
    for ci in Path(d).glob("*.ci"):
        for m in re.finditer(r'node: \{ title: "([^"]+)" label: "([^"]*)"', ci.read_text()):
            sz = re.search(r"\\n(\d+) bytes", m.group(2))
            frame[m.group(1)] = max(frame.get(m.group(1), 0), int(sz.group(1)) if sz else 0)
        for m in re.finditer(r'edge: \{ sourcename: "([^"]+)" targetname: "([^"]+)"', ci.read_text()):
            calls.setdefault(m.group(1), set()).add(m.group(2))
    memo = {}
    def deep(f, seen):
        if f in memo: return memo[f]
        if f in seen: return (0, [f + " (recursion)"])
        best = (0, [])
        for g in calls.get(f, ()):
            r = deep(g, seen | {f})
            if r[0] > best[0]: best = r
        memo[f] = (frame.get(f, 0) + best[0], [f] + best[1])
        return memo[f]
    worst = (0, [])
    for f in list(frame):
        r = deep(f, frozenset())
        if r[0] > worst[0]: worst = r
    return worst
def stack_check(d):
    worst, bad = ("", 0), []
    for su in Path(d).glob("*.su"):
        for line in su.read_text().splitlines():
            where, size, kind = line.rsplit("\t", 2)
            size = int(size); fn = where.rsplit(":", 1)[-1]
            if size > worst[1]: worst = (fn, size)
            if size > STACK_MAX or "dynamic" in kind: bad.append(f"{fn} {size} bytes ({kind})")
    if bad:
        msg = ("DSP stack: these functions need more than %d bytes of the 4 KB stack (move big arrays to static "
               "or GP5_LARGE memory):\n  " % STACK_MAX + "\n  ".join(bad))
        if os.environ.get("GP5_STACK_STRICT", "1") != "0": sys.exit(msg)   # 0: written before 1.1, only a warning
        print("warning: " + msg + "\n  (an error for firmwares written for platform 1.1 or later)")
    depth, chain = chain_depth(d)
    name = lambda f: f.rsplit(":", 1)[-1]
    if depth > STACK_SIZE - STACK_SPARE:
        sys.exit(f"DSP stack: a chain of calls needs {depth} bytes, more than {STACK_SIZE - STACK_SPARE} of the 4 KB stack: "
                 + " > ".join(map(name, chain)))
    print(f"DSP stack: every function within {STACK_MAX} bytes (largest: {worst[0]}, {worst[1]}); deepest chain {depth} "
          f"bytes of {STACK_SIZE} ({' > '.join(map(name, chain))})")


def main():
    import argparse
    ap = argparse.ArgumentParser(); ap.add_argument("stock", metavar="[BASE] OUT"); ap.add_argument("out", nargs="?")
    ap.add_argument("--src", default="hello.c", help="firmware source in this directory")
    ap.add_argument("-D", dest="defines", action="append", default=[], help="extra -D for the firmware")
    ap.add_argument("--gp50-raw", action="store_true", help="build the GP-50 DSP section for emulation")
    ap.add_argument("--firmware", help="name under firmwares/ or a firmware folder: builds its dsp/firmware.h in (needs responder.c "
                                       "with -D AUDIO_PASSTHROUGH -D AUDIO_LEVEL)")
    a = ap.parse_args()
    base, out = (a.stock, a.out) if a.out else (None, a.stock)
    defines = {d.split("=", 1)[0] for d in a.defines}
    if "GP50_BOARD" in defines:
        ap.error("select the GP-50 with --gp50-raw")
    if a.gp50_raw:
        if base or a.src != "responder.c" or not a.firmware:
            ap.error("--gp50-raw requires --src responder.c and --firmware")
        if defines & {"RESIDENT_TICK_PATCH", "AUDIO_SPI1"}:
            ap.error("GP-50 builds use analog audio and no resident patch")
        a.defines += ["GP50_BOARD", "AUDIO_PASSTHROUGH", "AUDIO_LEVEL"]
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        elf = d / "hello.elf"
        fw = []
        if a.firmware:
            inc = Path(a.firmware).resolve() / "dsp"
            if not (inc / "firmware.h").is_file(): inc = ROOT / "firmwares" / a.firmware / "dsp"
            assert (inc / "firmware.h").is_file(), f"no {inc}/firmware.h"
            fw = [f"-I{inc}", f"-I{HERE}", "-DGP5_FIRMWARE"]
            sys.path.insert(0, str(HERE.parent)); import manifest
            m = manifest.load(inc.parent)                   # firmware.json: the settings come from it
            assert m, f"no {inc.parent}/firmware.json: OpenGP5 1.0 firmwares describe themselves there (docs/platform/api.md)"
            if a.gp50_raw:
                if m["audio"]["sample_rate"] != 44100 or (m["audio"]["link"] and os.environ.get("GP50_USB_AUDIO") != "1"):
                    ap.error("--gp50-raw requires 44.1 kHz, and the audio link only with GP50_USB_AUDIO=1 (the pins USB "
                             "audio proved)")
                m = manifest.on_gp50(m)
            fw += manifest.flags(m, inc.parent) + [f"-I{inc.parent}"] + (["-DAUDIO_SPI1"] if m["audio"]["link"] or m.get("usb_audio") else [])
        srcs = [str(HERE / a.src)] + ([str(HERE / "gp5_math.c")] if a.src == "responder.c" else [])
        subprocess.run([tool("arm-none-eabi-gcc"), *CFLAGS, "-fstack-usage", "-fcallgraph-info=su", f"-I{HERE}", *fw, *[f"-D{x}" for x in a.defines],
                        f"-Wl,-T,{HERE/'link.ld'}", "-Wl,--gc-sections", *srcs, *LIBS, "-o", str(elf)], check=True, cwd=d)
        stack_check(d)
        if os.environ.get("GP5_KEEP_ELF"): shutil.copy(elf, os.environ["GP5_KEEP_ELF"])   # (to read the code: objdump)
        binf = d / "hello.bin"
        subprocess.run([tool("arm-none-eabi-objcopy"), "-O", "binary", "--only-section=.text", "--only-section=.data",
                        "--only-section=.code_ram",
                        str(elf), str(binf)], check=True)
        used = {}
        for l in subprocess.check_output([tool("arm-none-eabi-objdump"), "-h", str(elf)]).decode().splitlines():
            f = l.split()
            if len(f) >= 3 and f[1] in (".data", ".bss", ".large", ".code_ram"): used[f[1]] = int(f[2], 16)
        print(f"DSP RAM: variables {used.get('.data', 0) + used.get('.bss', 0)} of 19968 bytes, "
              f"GP5_LARGE {used.get('.large', 0) + used.get('.code_ram', 0)} of 124928 bytes")
        img = binf.read_bytes()
        sp, reset = struct.unpack_from("<2I", img, 0)
        assert 0x20000000 < sp <= 0x20008000 and reset & 1 and VTOR < reset < VTOR + len(img), (hex(sp), hex(reset))

        version, size = (b"V105", GP50_SEC_LEN) if a.gp50_raw else (b"V106", SEC_LEN)
        header = b"\xff" * 8 + version + struct.pack("<I", VTOR) + bytes(HDR_LEN - 16)
        assert HDR_LEN + len(img) <= size
        if a.gp50_raw and VTOR + len(img) > 0xC000:
            print(f"warning: the GP-50 DSP image ends at {VTOR + len(img):#x}; none ending above 0xc000 has started on a pedal yet")
        new = header + img + b"\xff" * (size - HDR_LEN - len(img))
        if a.gp50_raw:
            blob = new
        elif base:
            blob = gp5tool.combine(open(base, "rb").read(), {0x63: new})
        else:
            blob = gp5tool.make_image({0x63: new})
        open(out, "wb").write(blob)
        print(f"DSP {a.src}: {len(img)} bytes @0x{VTOR:x}, reset=0x{reset:x}, section 0x63 len 0x{len(new):x} -> {out}")


if __name__ == "__main__":
    main()
