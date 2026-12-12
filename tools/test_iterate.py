"""tools/iterate.py against a simulated GP-50 (the factory loader of test_gp5tool and an app with the boot guard's rules),
on a virtual clock. Also the pedal behind `iterate.py --dry-run`."""
import struct
import unittest
from unittest.mock import patch

import gp50_flash as flash
import iterate
from gp5_proto import CLASS_CMD, build_sysex, parse_sysex
from test_gp5tool import FakeLink, FakePedal, MODE_LOADER, fast

BUILT, SHA = 1796400000, "1234abcd5678+"
BOOT_S, CONFIRM_S, WDG_S, WINDOW_S = 2.0, 5.0, 1.0, 60.0     # main.c: tick 2 s after reset, confirm after 5 s, window


def app_section(board=iterate.BOARD, sha=SHA):
    return b"\xff" * 64 + b"GP5IDNT\0" + struct.pack("<I16s16s", BUILT, board.encode(), sha.encode())


class Port:
    usb_port = "3-6"


class Pedal:
    """good: confirms once asked; spin: hangs before USB (watchdog); nolink: on USB, never answers (trial window)."""
    def __init__(self, new_app):
        self.new_app, self.t = new_app, 0.0
        self.kind, self.ident = "app", (BUILT - 1, iterate.BOARD, "old")      # running a confirmed older build
        self.loader = None
        self.tries = 0
        self.confirmed = True

    def now(self):
        return self.t

    def sleep(self, s):
        self.t += max(s, 0.01)
        self.step()

    def boot(self):
        self.booted, self.kind = self.t, "app"
        if not self.confirmed:
            if self.tries >= iterate.TRIALS:
                self.kind = "loader"
            else:
                self.tries += 1

    def step(self):
        if self.kind == "app" and not self.confirmed and self.new_app != "good":
            life = BOOT_S + WDG_S + (8.0 if self.new_app == "spin" else WINDOW_S)
            while self.kind == "app" and self.t - self.booted >= life:
                self.booted += life
                self.t, t = self.booted, self.t
                self.boot()
                self.t = t

    def find(self):
        return self.kind, Port()

    def wait(self, kind, port, clock, timeout):
        end = self.t + timeout
        while self.t < end:
            if self.kind == kind and (kind == "loader" or self.new_app != "spin" or self.confirmed):
                return Port()
            self.sleep(0.5)
        return None

    def open(self, kind, endpoint):
        if kind == "loader":
            self.loader = FakePedal(mode=MODE_LOADER)
            return LoaderLink(self)
        return AppLink(self)


class LoaderLink(FakeLink):
    def __init__(self, pedal):
        super().__init__(pedal.loader)
        self.pedal = pedal

    def send(self, raw):
        super().send(raw)
        if self.pedal.loader.ended:
            self.pedal.ident = iterate.identity(self.pedal.loader.written[0x62])
            self.pedal.tries, self.pedal.confirmed = 0, False
            self.pedal.boot()


class AppLink:
    def __init__(self, pedal):
        self.p, self.q = pedal, []

    def send(self, raw):
        p = self.p
        payload = parse_sysex(raw)[3]
        if p.confirmed or p.new_app == "good":
            if payload == b"\x11\x6f":
                self.q.append(build_sysex(CLASS_CMD, 0, b"\x14\x08\x00"))
                p.kind = "loader"
            elif payload == b"\x7e\x1a":
                if not p.confirmed and p.t - p.booted >= BOOT_S + CONFIRM_S:
                    p.confirmed = True
                built, board, sha = p.ident
                self.q.append(build_sysex(CLASS_CMD, 0, b"\x7e\x1a\x01" + bytes([not p.confirmed, p.tries, iterate.TRIALS])
                                          + struct.pack("<I", built) + board.encode() + b"\0" + sha.encode() + b"\0"))

    def recv(self, timeout): return self.q.pop(0) if self.q else None
    def flush(self): self.q.clear()
    def close(self): pass


class Iterate(unittest.TestCase):
    def setUp(self):
        fast()
        timer = patch.multiple(flash.Timing, settle=0, begin_settle=0, reply=0.01)
        timer.start()
        self.addCleanup(timer.stop)

    def iterate(self, new_app, board=iterate.BOARD):
        pedal = Pedal(new_app)
        sections = ((0x63, b"dsp" * 100), (0x62, app_section(board)))
        lines = []
        with patch.object(flash, "candidate", return_value=sections):
            code = iterate.run("image.bin", pedal, pedal, lines.append)
        return code, pedal, lines[-1]

    def test_a_good_build_passes_and_a_failing_one_ends_in_the_loader_without_hands(self):
        code, pedal, last = self.iterate("good")
        self.assertEqual((code, pedal.kind, pedal.confirmed), (0, "app", True), last)
        for bad in ("spin", "nolink"):
            code, pedal, last = self.iterate(bad)
            self.assertEqual((code, pedal.kind, pedal.tries), (1, "loader", iterate.TRIALS), last)
            self.assertIn("pedal is in the factory loader", last)

    def test_wrong_board_is_refused_before_the_pedal_is_touched(self):
        pedal = Pedal("good")
        with patch.object(flash, "candidate", return_value=((0x63, b""), (0x62, app_section("OpenGP5")))), \
                patch.object(pedal, "find", side_effect=AssertionError("touched the pedal")):
            with self.assertRaisesRegex(iterate.Problem, "not 'GP-50 Open FW'"):
                iterate.run("image.bin", pedal, pedal, lambda _: None)


if __name__ == "__main__":
    unittest.main()
