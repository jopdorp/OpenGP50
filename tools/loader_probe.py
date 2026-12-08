#!/usr/bin/env python3
"""loader_probe.py <GP-50 probe image> --out DIR [--variants 1,7,...] [--dry-run EMULATOR_TRACE [--dry-loader N]]

Runs the loader-entry variants of a GP50_LOADER_PROBE build (platform/nds32/loader_probe.c) in order on the pedal,
unattended: the pedal must run exactly that image, confirmed. First it copies flash 0x0-0xFFFF (the factory loader)
with the read-only 7E 05 into DIR/loader-0000-ffff.bin. Then, per variant: 7E 1C <v>, wait for the factory loader
(84ef:018b) or the app (1209:0001) on the same USB port; back in the app, read the boot record of that start (7E 1B 0)
and the DSP's version (7E 00). Stops at the first variant that reaches the loader and leaves the pedal there. Prints
one table row per variant and writes it to DIR/probe.txt. Same device rules as iterate.py: only the GP-50 OpenGP5 app
or the GP-50 factory loader is opened, a GP-50 on Valeton's firmware stops it. --dry-run replays the boot records of
`stock_control_emu.py --gp50-app ... --gp50-probe TRACE` instead of USB."""
import argparse
import re
import struct
import sys
import time
from pathlib import Path

import gp50_flash as flash
import iterate
from gp5_proto import CLASS_CMD, build_sysex, parse_sysex
from gp5tool import Problem

ORDER = (1, 7, 3, 2, 6, 5, 9, 8, 4)        # PROBE_ORDER in stock_control_emu.py
WAIT = 30.0
CAUSES = ("power-on", "pin", "watchdog", "LVD", "debug", "system")   # stock's names for 0x4002200C bits 0..5


def ask(link, payload, prefix, wait=1.0):
    link.flush()
    link.send(build_sysex(CLASS_CMD, 0, payload))
    end = time.monotonic() + wait
    while (raw := link.recv(max(0.0, end - time.monotonic()))) is not None:
        cls, _, _, got, valid = parse_sysex(raw)
        if valid and cls == CLASS_CMD and got.startswith(prefix):
            return got
    return None


def record(link):
    got = ask(link, b"\x7e\x1b\x00", b"\x7e\x1b\x01")
    if not got or len(got) < 36:
        return None
    return struct.unpack("<8I", got[4:36])


def dsp_version(link):
    got = ask(link, b"\x7e\x00", b"\x7e\x00\x01", 2.0)
    return struct.unpack_from("<I", got, 3)[0] if got and len(got) >= 7 else None


def dump_loader(link, path, say):
    data = bytearray()
    for addr in range(0, 0x10000, 64):
        got = ask(link, b"\x7e\x05" + struct.pack("<IB", addr, 64), b"\x7e\x05")
        if not got or got[2] != 1 or len(got) != 67:
            say(f"loader copy: no answer at {addr:#x}")
            return False
        data += got[3:]
    path.write_bytes(data)
    say(f"loader copy: {path} ({'all FF: not readable from the app' if data.count(0xFF) == len(data) else 'has data'})")
    return True


def row(v, result, seconds, rec, dsp):
    if rec is None:
        return f"V{v}  {result:<7} {seconds:5.1f} s  no boot record"
    cause = ",".join(n for i, n in enumerate(CAUSES) if rec[2] >> i & 1) or "none"
    ram = f"starts {rec[5]} after V{rec[6]}" if rec[6] != 0xFF else "RAM lost"
    now = f"{dsp:#x}" if dsp is not None else "no answer"
    return (f"V{v}  {result:<7} {seconds:5.1f} s  flags {rec[1]:#010x}  cause {rec[2] & 0x3F:#04x} ({cause})  "
            f"mark {rec[3]:#x}  {ram}  DSP at start {rec[7]:#x}  DSP now {now}")


def run(image, variants, out, usb, clock, say, copy=True):
    sections = flash.candidate(image)
    want = iterate.identity(dict(sections)[0x62])
    kind, device = usb.find()
    if kind != "app":
        raise Problem("the pedal is in the factory loader: flash the probe image first")
    port = device.usb_port
    link = usb.open("app", device)
    try:
        got = flash.app_status(link, flash.Timing.reply)
        if not got or got[2:] != want or got[0] != 0:
            raise Problem(f"the pedal must run the probe image {want[2]}, confirmed; it answered {got}")
        if copy:
            dump_loader(link, out / "loader-0000-ffff.bin", say)
        rows = [row(0, "start", 0.0, record(link), dsp_version(link))]
    finally:
        link.close()
    say(rows[0])
    for v in variants:
        link = usb.open("app", device)
        try:
            if ask(link, bytes([0x7E, 0x1C, v]), b"\x7e\x1c") != bytes([0x7E, 0x1C, 1]):
                raise Problem(f"the probe image does not know variant {v}")
        finally:
            link.close()
        t0 = clock.now()
        while clock.now() - t0 < WAIT and any(e.address == getattr(device, "address", None) for e in flash.endpoints(flash.OPEN_USB)):
            clock.sleep(0.05)
        loader = app = None
        while clock.now() - t0 < WAIT and not (loader or app):
            loader = usb.wait("loader", port, clock, 0.2)
            app = None if loader else usb.wait("app", port, clock, 0.2)
        seconds = clock.now() - t0
        if loader:
            rows.append(f"V{v}  LOADER  {seconds:5.1f} s  84ef:018b on {port}: pedal left in update mode")
            say(rows[-1])
            break
        if not app:
            rows.append(f"V{v}  gone    {seconds:5.1f} s  neither the app nor the loader came back: power cycle")
            say(rows[-1])
            break
        device = app
        clock.sleep(2.0)                         # udev sets the node's ACL a moment after it appears
        link = usb.open("app", device)
        try:
            end = clock.now() + 10.0
            while clock.now() < end and not flash.app_status(link, flash.Timing.reply):
                clock.sleep(0.5)
            rows.append(row(v, "app", seconds, record(link), dsp_version(link)))
        finally:
            link.close()
        say(rows[-1])
    (out / "probe.txt").write_text("\n".join(rows) + "\n")
    return 0 if rows[-1].split()[1] == "LOADER" else 1


class Replay:
    """--dry-run: the emulator's records (REC lines after each variant) behind the same calls as iterate.Usb."""
    def __init__(self, trace, image, loader_at):
        text = Path(trace).read_text()
        self.records = {int(v): tuple(int(x, 16) for x in rec.split()[1:])
                        for v, rec in re.findall(r"^END (\d+) pc=.*?\n(?:.*\n)*?REC (.*)$", text, re.M)}
        self.ident = iterate.identity(dict(flash.candidate(image))[0x62])
        self.loader_at, self.kind, self.t, self.last = loader_at, "app", 0.0, None

    def now(self): return self.t
    def sleep(self, s): self.t += max(s, 0.01)
    def find(self): return self.kind, iterate_port()

    def wait(self, kind, port, clock, timeout):
        self.t += timeout if self.t - self.left < 4.5 else 0.0
        return iterate_port() if self.t - self.left >= 4.5 and self.kind == kind else None

    def open(self, kind, endpoint): return self

    def send(self, raw):
        p = parse_sysex(raw)[3]
        built, board, sha = self.ident
        answers = {
            b"\x7e\x1a": b"\x7e\x1a\x01\x00\x01\x03" + struct.pack("<I", built) + board.encode() + b"\0" + sha.encode() + b"\0",
            b"\x7e\x00": b"\x7e\x00\x01" + struct.pack("<I", 0x10000),
            b"\x7e\x1b\x00": b"\x7e\x1b\x01\x01" + struct.pack("<8I", *(self.records.get(self.last) or (0x50520000,) + (0,) * 7)),
        }
        if p[:2] == b"\x7e\x05":
            self.q = [build_sysex(CLASS_CMD, 0, b"\x7e\x05\x01" + b"\xff" * 64)]
        elif p[:2] == b"\x7e\x1c":
            self.q = [build_sysex(CLASS_CMD, 0, b"\x7e\x1c\x01")]
            self.last, self.left = p[2], self.t
            self.kind = "loader" if p[2] == self.loader_at else "app"
        else:
            self.q = [build_sysex(CLASS_CMD, 0, answers[p])] if p in answers else []

    def recv(self, timeout): return self.q.pop(0) if self.q else None
    def flush(self): self.q = []
    def close(self): pass


def iterate_port():
    class Port:
        usb_port = "3-4"
    return Port()


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--variants", default=",".join(map(str, ORDER)))
    parser.add_argument("--no-copy", action="store_true", help="skip the loader copy (if a read of 0x0-0xFFFF hung the app)")
    parser.add_argument("--dry-run", type=Path, metavar="EMULATOR_TRACE")
    parser.add_argument("--dry-loader", type=int, default=0, help="dry run: the variant that reaches the loader")
    args = parser.parse_args(argv)
    args.out.mkdir(parents=True, exist_ok=True)
    variants = [int(v) for v in args.variants.split(",")]
    try:
        if args.dry_run:
            import test_iterate
            test_iterate.fast()
            pedal = Replay(args.dry_run, args.image, args.dry_loader)
            pedal.left = -10.0
            flash.Timing.reply = 0.0
            return run(args.image, variants, args.out, pedal, pedal, print, not args.no_copy)
        return run(args.image, variants, args.out, iterate.Usb(), iterate.Clock, lambda line: print(line, flush=True),
                   not args.no_copy)
    except (OSError, EOFError, Problem, ValueError) as error:
        print(f"FAIL  {error}", flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
