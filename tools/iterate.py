#!/usr/bin/env python3
"""iterate.py <GP-50 package> [--dry-run good|spin|nolink]: flash an OpenGP5 GP-50 build and check it came up, unattended.

Checks the image (GP-50 package, the build's identity block, board), puts the pedal into the factory loader (`11 6F`
to the running OpenGP5 app, or takes a pedal already in the loader), writes the DSP and app sections
(gp50_flash.run_session), waits for the app to come back and answer `7E 1A` with this image's build and confirmed
(boot_guard.c), and prints PASS or FAIL with timings. On FAIL the pedal is left in the loader: asked over USB when the
app still answers, else by its boot guard after its trial starts run out. Only a USB device that is exactly the GP-50
OpenGP5 app (1209:0001 "GP-50 Open FW") or the GP-50 factory loader (84ef:018b) is opened; anything else stops it.
--dry-run runs the same steps against a simulated pedal (the loader protocol, and an app that is good, spins before
confirming, or never answers) instead of USB."""
import argparse
import struct
import sys
import time
from pathlib import Path

import gp50_flash as flash
from gp5_proto import CLASS_CMD, build_sysex
from gp5tool import Problem

BOARD = "GP-50 Open FW"
TRIALS = 3                  # BOOT_TRIALS in platform/nds32/boot_guard.h
LOADER_WAIT, APP_WAIT, CONFIRM_WAIT, GUARD_WAIT = 20.0, 45.0, 30.0, 240.0   # guard: 3 trials of up to ~63 s


def identity(app):
    at = app.find(b"GP5IDNT\0")
    if at < 0:
        raise ValueError("no build identity in the app: built without the boot guard")
    built, board, sha = struct.unpack_from("<I16s16s", app, at + 8)
    return built, board.split(b"\0")[0].decode(), sha.split(b"\0")[0].decode()


def to_loader(link):
    link.flush()
    link.send(build_sysex(CLASS_CMD, 0, b"\x11\x6f"))
    return flash.reply(link, b"\x14\x08", 3, flash.Timing.reply) == b"\x14\x08\x00"


class Clock:
    now = staticmethod(time.monotonic)
    sleep = staticmethod(time.sleep)


class Usb:
    """The real pedal: ALSA raw MIDI, identities from sysfs (gp50_flash.endpoints)."""
    def __init__(self):
        if not sys.platform.startswith("linux"):
            raise Problem("needs Linux ALSA raw MIDI")

    def find(self):
        found = [(kind, e) for kind, ident in (("app", flash.OPEN_USB), ("loader", flash.LOADER_USB))
                 for e in flash.endpoints(ident)]
        if flash.endpoints(flash.STOCK_USB):
            raise Problem("a GP-50 runs Valeton's firmware: flash the first OpenGP5 image by hand (bench checklist)")
        if len(found) != 1:
            raise Problem(f"expected exactly one GP-50 (OpenGP5 app or factory loader), found {len(found)}")
        return found[0]

    def wait(self, kind, port, clock, timeout):
        ident = flash.OPEN_USB if kind == "app" else flash.LOADER_USB
        end = clock.now() + timeout
        while clock.now() < end:
            for e in flash.endpoints(ident):
                if e.usb_port == port:
                    return e
            clock.sleep(flash.Timing.poll)
        return None

    def open(self, kind, endpoint):
        return flash.RawMidi(endpoint, flash.OPEN_USB if kind == "app" else flash.LOADER_USB)


def run(image, usb, clock, say):
    t0 = clock.now()
    marks = []

    def mark(label):
        marks.append(f"{label} {clock.now() - t0:.1f} s")

    sections = flash.candidate(image)
    built, board, sha = identity(dict(sections)[0x62])
    if board != BOARD:
        raise Problem(f"image is for {board!r}, not {BOARD!r}")
    say(f"image: {board}, build {sha} of {time.strftime('%Y-%m-%d %H:%M:%S', time.gmtime(built))} UTC")

    kind, device = usb.find()
    port = device.usb_port
    if kind == "app":
        link = usb.open(kind, device)
        try:
            before = flash.app_status(link, flash.Timing.reply)
            say(f"running: {before[4] if before else 'no 7E 1A answer'}")
            if not to_loader(link):
                raise Problem("the app did not acknowledge 11 6F")
        finally:
            link.close()
        device = usb.wait("loader", port, clock, LOADER_WAIT)
        if device is None:
            raise Problem("the factory loader did not appear after 11 6F")
    mark("loader")

    link = usb.open("loader", device)
    try:
        flash.run_session(link, sections, say)
    finally:
        link.close()
    mark("written")

    ok = False
    device = usb.wait("app", port, clock, APP_WAIT)
    if device is not None:
        mark("app on USB")
        link = usb.open("app", device)
        try:
            end = clock.now() + CONFIRM_WAIT
            while clock.now() < end:
                got = flash.app_status(link, flash.Timing.reply)
                if got and got[2:] == (built, board, sha) and got[0] == 0:
                    ok = True
                    break
                if got and got[2:] != (built, board, sha):
                    say(f"running build {got[4]}, expected {sha}")
                    break
                clock.sleep(0.5)
            if not ok:
                to_loader(link)
        except (OSError, EOFError):
            pass
        finally:
            link.close()
    if ok:
        mark("confirmed")
        say("PASS  " + ", ".join(marks))
        return 0
    loader = usb.wait("loader", port, clock, GUARD_WAIT)
    say("FAIL  " + ", ".join(marks) + ("; pedal is in the factory loader" if loader else
                                        "; pedal NOT back in the loader: hold FS-A (external footswitch) at power-up"))
    return 1


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("image", type=Path)
    parser.add_argument("--dry-run", choices=("good", "spin", "nolink"), help="a simulated pedal instead of USB")
    args = parser.parse_args(argv)
    try:
        if args.dry_run:
            import test_iterate
            test_iterate.fast()
            pedal = test_iterate.Pedal(args.dry_run)
            return run(args.image, pedal, pedal, print)
        return run(args.image, Usb(), Clock, lambda line: print(line, flush=True))
    except (OSError, EOFError, Problem, ValueError) as error:
        print(f"FAIL  {error}", flush=True)
        return 1


if __name__ == "__main__":
    sys.exit(main())
