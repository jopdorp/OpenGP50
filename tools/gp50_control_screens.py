#!/usr/bin/env python3
"""gp50_control_screens.py control.elf outdir [timeout s]: boot the GP-50 control image in the Andes gdb simulator past USB start-up,
with the DSP link, USB and the clock stubbed, drive the shift-chain inputs (left knob, middle knob, FS2, FS1) by main
loop pass, record every SPI transfer to the panel and render the panel at chosen passes."""
import re, subprocess, sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
import stock_control_emu as emu
from PIL import Image

elf, out = Path(sys.argv[1]), Path(sys.argv[2]); out.mkdir(parents=True, exist_ok=True)
andes = emu.ANDES
tlb = emu.open_elf_tlb(andes, elf, gp50=True)
spi_bin = out / "spi.bin"; spi_bin.write_bytes(b"")
REST = 0xffff
# input word per pass: (first pass, last pass) -> function of pass giving the shift-in word (active low)
def stub(name, body):
    return f"break *{name}\ncommands\n  silent\n{body}\n  set $pc = $lp\n  continue\nend\n"
# left knob (bits 4/5) 3 detents from pass 120, middle (bits 0/1) -2 detents from pass 150, FS2 (bit 15) 180..185,
# FS1 (bit 14) 210..216
inputs = r"""
  set $in = 0xffff
  if $pass >= 120 && $pass < 132
    set $q = ($pass - 120) % 4
    set $ab = $q == 0 ? 2 : $q == 1 ? 0 : $q == 2 ? 1 : 3
    set $in = ($in & ~0x30) | ($ab << 4)
  end
  if $pass >= 150 && $pass < 158
    set $q = ($pass - 150) % 4
    set $ab = $q == 0 ? 1 : $q == 1 ? 0 : $q == 2 ? 2 : 3
    set $in = ($in & ~0x3) | $ab
  end
  if $pass >= 180 && $pass < 186
    set $in = $in & ~0x8000
  end
  if $pass >= 210 && $pass < 217
    set $in = $in & ~0x4000
  end
  set $r0 = $in"""
SX = "".join(stub(n, "") for n in ("usb_midi_init", "dsp_link_init", "gp5_adc_init", "gp5_tick_setup")) + stub("gp5_flash_service", "  set $r0 = 0")
S0 = stub("shift_controls", inputs)
S1 = stub("gp5_ms", "  set $r0 = $pass * 5")
S2 = stub("usb_midi_poll", '''  set $pass = $pass + 1
  printf "PASS %u\\n", $pass
  if $pass > 250
    quit
  end''')
S3 = stub("usb_midi_read", "  set $r0 = 0")
S4 = stub("usb_midi_write", "  set $r0 = 1")
S5 = stub("dsp_link_version", "  set $r0 = 0x00010000")
S6 = stub("dsp_link_send", "  set $r0 = 1")
S7 = stub("dsp_link_query", "  set $r0 = 0")
S8 = stub("dsp_link_raw", "  set {unsigned char}$r5 = 0x14\n  set $r0 = 4")
S9 = stub("dsp_link_poll", "")
S10 = stub("gp5_link_check", "")
S11 = stub("gp5_adc_read", "  set $r0 = 2048")
S12 = stub("gp5_log", "")
script = f"""set pagination off
set height 0
{emu.SIM}
load
tbreak *{tlb:#x}
run
{emu.tlb_fixture(tlb)}
set {{unsigned int}} 0x40023010 = 2
set {{unsigned int}} 0x40021078 = 1
set {{unsigned int}} 0x40026034 = 1
set {{unsigned int}} 0x40032034 = 1
set {{unsigned int}} 0x40010000 = 0x8000
set {{unsigned int}} 0x40010030 = 0x10
set $pass = 0
set $a = 0x163000
while $a < 0x165000
  set {{unsigned int}}$a = 0xffffffff
  set $a = $a + 4
end
break *gp5_delay_ms
commands
  silent
  set $pc = $lp
  continue
end
break *delay_ms
commands
  silent
  set $pc = $lp
  continue
end
break *gp5_spim_send
commands
  silent
  printf "SPI %u %u\\n", (*(unsigned int *)0x40010004 >> 7) & 1, $r1
  append binary memory {spi_bin} $r0 $r0+$r1
  set $pc = $lp
  continue
end
{SX}{S0}
{S1}
{S2}
{S3}
{S4}
{S5}
{S6}
{S7}
{S8}
{S9}
{S10}
{S11}
{S12}
continue
"""
(out / "screens.gdb").write_text(script)
with open(out / "trace.txt", "w") as t:
    try: subprocess.run([andes / "nds32le-elf-gdb", "-nx", "-batch", str(elf), "-x", str(out / "screens.gdb")],
                        stdout=t, stderr=subprocess.STDOUT, timeout=int(sys.argv[3]) if len(sys.argv) > 3 else 200)
    except subprocess.TimeoutExpired: print("timed out")
trace = (out / "trace.txt").read_text().splitlines()
data = spi_bin.read_bytes(); pos = 0
W, H = 160, 128
fb = [[(0, 0, 0)] * W for _ in range(H)]
cmd = None; win = [0, W - 1, 0, H - 1]; px = py = 0; pending = b""
shots = {"boot": 5, "main": 115, "knobs": 170, "footswitches": 245}
saved = []
def save(name):
    im = Image.new("RGB", (W, H)); im.putdata([c for row in fb for c in row])
    im.resize((W * 3, H * 3), Image.NEAREST).save(out / f"{name}.png"); saved.append(name)
for line in trace:
    m = re.match(r"PASS (\d+)", line)
    if m:
        for name, p in shots.items():
            if int(m[1]) == p: save(name)
        continue
    m = re.match(r"SPI (\d) (\d+)", line)
    if not m: continue
    dc, n = int(m[1]), int(m[2]); b = data[pos:pos + n]; pos += n
    if dc == 0: cmd = b[0]; args = b""; continue
    if cmd in (0x2A, 0x2B) and n == 4:
        lo, hi = (b[0] << 8) | b[1], (b[2] << 8) | b[3]
        if cmd == 0x2A: win[0:2] = [lo, hi]
        else: win[2:4] = [lo, hi]; px, py = win[0], win[2]
        continue
    if cmd == 0x2C:
        b = pending + b; i = 0
        while i + 1 < len(b):
            v = (b[i] << 8) | b[i + 1]; i += 2
            # BGR 5-6-5 (main.c rgb(): blue in the high bits)
            r5, g6, b5 = v & 0x1F, (v >> 5) & 0x3F, v >> 11
            if 0 <= py < H and 0 <= px < W: fb[py][px] = (r5 * 255 // 31, g6 * 255 // 63, b5 * 255 // 31)
            px += 1
            if px > win[1]: px = win[0]; py += 1
        pending = b[i:]
print("passes", max([int(x[5:]) for x in trace if x.startswith("PASS ")] or [0]), "spi bytes", len(data), "shots", saved)

